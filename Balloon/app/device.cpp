#include "stdafx.h"

#define BALLOON_OPEN_RETRY_MS     1000

// Retry delay when there is no write to wait for.
#define BALLOON_STATS_INTERVAL_MS 1000

CDevice::CDevice()
{
    m_pMemStat = NULL;
    m_pService = NULL;
    m_hThread = NULL;
    m_hDevice = INVALID_HANDLE_VALUE;
    m_RegisteringDevice = FALSE;
    m_evtWrite = NULL;
    m_WritePending = FALSE;
    m_evtDeviceAvailable = NULL;
    m_evtSessionEnd = NULL;
    m_evtQueryRemoveResolved = NULL;
    m_evtShutdown = NULL;

    InitializeSRWLock(&m_DeviceLock);
}

CDevice::~CDevice()
{
    if (m_hThread)
    {
        CloseHandle(m_hThread);
    }

    if (m_evtWrite)
    {
        CloseHandle(m_evtWrite);
    }

    if (m_evtDeviceAvailable)
    {
        CloseHandle(m_evtDeviceAvailable);
    }

    if (m_evtSessionEnd)
    {
        CloseHandle(m_evtSessionEnd);
    }

    if (m_evtQueryRemoveResolved)
    {
        CloseHandle(m_evtQueryRemoveResolved);
    }

    if (m_evtShutdown)
    {
        CloseHandle(m_evtShutdown);
    }

    delete m_pMemStat;
}

BOOL CDevice::Init(CService *Service)
{
    m_pMemStat = new CMemStat();
    if (!m_pMemStat || !m_pMemStat->Init())
    {
        return FALSE;
    }

    m_evtWrite = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!m_evtWrite)
    {
        return FALSE;
    }

    // Coalesce arrivals while the worker is busy into one later probe.
    m_evtDeviceAvailable = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!m_evtDeviceAvailable)
    {
        return FALSE;
    }

    // Keep removal signaled until the worker has finished the session.
    m_evtSessionEnd = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!m_evtSessionEnd)
    {
        return FALSE;
    }

    m_evtQueryRemoveResolved = CreateEvent(NULL, TRUE, TRUE, NULL);
    if (!m_evtQueryRemoveResolved)
    {
        return FALSE;
    }

    m_evtShutdown = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!m_evtShutdown)
    {
        return FALSE;
    }

    m_pService = Service;

    m_hThread = CreateThread(NULL, 0, DeviceThread, this, 0, NULL);
    if (!m_hThread)
    {
        DWORD error = GetLastError();
        PrintMessage("Failed to create Balloon worker thread.");
        SetLastError(error);
        return FALSE;
    }

    return TRUE;
}

HANDLE CDevice::GetWorkerHandle() const
{
    return m_hThread;
}

BOOL CDevice::WaitForShutdown(DWORD timeout, DWORD &error)
{
    error = NO_ERROR;
    if (!m_hThread)
    {
        return TRUE;
    }

    DWORD waitrc = WaitForSingleObject(m_hThread, timeout);
    if (waitrc != WAIT_OBJECT_0)
    {
        error = waitrc == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
        PrintMessage("Failed to join Balloon worker thread.");
        return FALSE;
    }

    if (!GetExitCodeThread(m_hThread, &error))
    {
        error = GetLastError();
    }

    // The completion can arrive after the worker stops waiting.
    if (m_WritePending)
    {
        waitrc = WaitForSingleObject(m_evtWrite, 0);
        if (waitrc != WAIT_OBJECT_0)
        {
            DWORD waitError = waitrc == WAIT_FAILED ? GetLastError() : ERROR_TIMEOUT;
            if (error == NO_ERROR)
            {
                error = waitError;
            }
            PrintMessage("Balloon write still pending at shutdown.");
            return FALSE;
        }
    }

    AcquireSRWLockShared(&m_DeviceLock);
    BOOL deviceClosed = m_hDevice == INVALID_HANDLE_VALUE;
    ReleaseSRWLockShared(&m_DeviceLock);
    if (!deviceClosed && error == NO_ERROR)
    {
        error = ERROR_GEN_FAILURE;
    }
    return deviceClosed;
}

BOOL CDevice::Start()
{
    return SetEvent(m_evtDeviceAvailable);
}

DWORD CDevice::Stop(BOOL queryRemove)
{
    if (queryRemove)
    {
        ResetEvent(m_evtQueryRemoveResolved);
    }

    SetEvent(m_evtSessionEnd);
    DWORD error = ReleaseDevice(queryRemove ? ERROR_BUSY : NO_ERROR);

    if (!queryRemove)
    {
        SetEvent(m_evtQueryRemoveResolved);
    }

    return error;
}

VOID CDevice::QueryRemoveFailed()
{
    SetEvent(m_evtQueryRemoveResolved);
    Start();
}

DWORD CDevice::Shutdown()
{
    // Tell the worker to stop before releasing the device it may be opening.
    if (m_evtShutdown)
    {
        SetEvent(m_evtShutdown);
    }

    if (m_evtSessionEnd)
    {
        SetEvent(m_evtSessionEnd);
    }

    // The worker can be stuck in WMI, but must keep a registering handle valid.
    return ReleaseDevice();
}

DWORD CDevice::ReleaseDevice(DWORD deferredResult)
{
    DWORD error = NO_ERROR;

    AcquireSRWLockExclusive(&m_DeviceLock);
    HANDLE device = m_hDevice;
    if (m_RegisteringDevice)
    {
        error = deferredResult;
    }
    else if (device != INVALID_HANDLE_VALUE)
    {
        // A pending write can keep the outgoing device open after CloseHandle.
        if (!CancelIoEx(device, NULL) && GetLastError() != ERROR_NOT_FOUND)
        {
            PrintMessage("Failed to cancel Balloon device I/O.");
        }
        if (CloseHandle(device))
        {
            m_hDevice = INVALID_HANDLE_VALUE;
        }
        else
        {
            error = GetLastError();
            PrintMessage("Failed to close Balloon device handle.");
        }
    }
    ReleaseSRWLockExclusive(&m_DeviceLock);
    return error;
}

BOOL CDevice::SessionEnding(DWORD &error, DWORD timeout)
{
    HANDLE waitfor[] = {m_evtSessionEnd, m_evtShutdown};

    DWORD waitrc = WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, timeout);
    if (waitrc == WAIT_FAILED)
    {
        error = GetLastError();
        PrintMessage("Failed to check whether the Balloon session is ending.");
    }
    return waitrc != WAIT_TIMEOUT;
}

DWORD CDevice::WorkerLoop()
{
    HANDLE waitfor[] = {m_evtShutdown, m_evtDeviceAvailable};

    for (;;)
    {
        DWORD waitrc = WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, INFINITE);

        if (waitrc != WAIT_OBJECT_0 + 1)
        {
            if (waitrc == WAIT_FAILED)
            {
                DWORD error = GetLastError();
                PrintMessage("Failed to wait for Balloon device availability.");
                return error;
            }
            return NO_ERROR;
        }

        DWORD error = RunSession();
        if (error != NO_ERROR || m_WritePending)
        {
            return error;
        }
    }
}

DWORD CDevice::RunSession()
{
    DWORD error = NO_ERROR;
    HANDLE device;
    BOOL retrying = FALSE;
    for (;;)
    {
        PWCHAR devicePath = GetDevicePath((LPGUID)&GUID_DEVINTERFACE_BALLOON);
        if (devicePath == NULL)
        {
            return NO_ERROR;
        }

        if (!retrying)
        {
            // Clear the old stop signal once so retries can still be interrupted.
            ResetEvent(m_evtSessionEnd);
        }
        if (SessionEnding(error))
        {
            free(devicePath);
            return error;
        }

        device = CreateFile(devicePath,
                            GENERIC_WRITE,
                            0,
                            NULL,
                            OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
                            NULL);
        DWORD openError = device == INVALID_HANDLE_VALUE ? GetLastError() : NO_ERROR;
        free(devicePath);

        if (device != INVALID_HANDLE_VALUE)
        {
            break;
        }

        if (!retrying)
        {
            char message[96];
            StringCchPrintfA(message, ARRAYSIZE(message), "Failed to open Balloon device (%lu). Retrying.", openError);
            PrintMessage(message);
            retrying = TRUE;
        }
        if (SessionEnding(error, BALLOON_OPEN_RETRY_MS))
        {
            return error;
        }
    }

    // A PnP callback can arrive before registration returns.
    AcquireSRWLockExclusive(&m_DeviceLock);
    BOOL ending = SessionEnding(error);
    m_hDevice = device;
    m_RegisteringDevice = !ending;
    ReleaseSRWLockExclusive(&m_DeviceLock);

    if (ending)
    {
        DWORD closeError = ReleaseDevice();
        return error != NO_ERROR ? error : closeError;
    }

    HCMNOTIFICATION notification = m_pService->RegisterDeviceHandleNotification(device);
    AcquireSRWLockExclusive(&m_DeviceLock);
    m_RegisteringDevice = FALSE;
    ReleaseSRWLockExclusive(&m_DeviceLock);

    if (notification == NULL)
    {
        PrintMessage("Failed to register handle notification.");
        return ReleaseDevice();
    }

    error = WriteLoop();
    DWORD closeError = ReleaseDevice();
    if (error == NO_ERROR)
    {
        error = closeError;
    }
    if (error == NO_ERROR)
    {
        error = DrainPendingWrite();
    }
    if (error == NO_ERROR)
    {
        // Keep the registration alive so QUERYREMOVEFAILED can queue a reopen.
        HANDLE waitfor[] = {m_evtShutdown, m_evtQueryRemoveResolved};
        if (WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, INFINITE) == WAIT_FAILED)
        {
            error = GetLastError();
            PrintMessage("Failed to wait for Balloon query-remove outcome.");
        }
    }

    // An old callback could act on the next handle if unregistration fails.
    DWORD unregisterError = m_pService->UnregisterNotification(notification);
    return error != NO_ERROR ? error : unregisterError;
}

DWORD CDevice::WriteLoop()
{
    HANDLE waitfor[] = {m_evtSessionEnd, m_evtShutdown, m_evtWrite};
    DWORD timeout;
    DWORD waitrc;

    DWORD error = NO_ERROR;
    while (!SessionEnding(error))
    {
        timeout = BALLOON_STATS_INTERVAL_MS;

        BOOL updated = m_pMemStat->Update();

        if (updated && !m_WritePending)
        {
            // Keep handle use serialized with removal without holding the
            // lock across WMI or a completion wait.
            AcquireSRWLockShared(&m_DeviceLock);
            if (m_hDevice != INVALID_HANDLE_VALUE && !SessionEnding(error))
            {
                ResetEvent(m_evtWrite);
                ZeroMemory(&m_Overlapped, sizeof(m_Overlapped));
                m_Overlapped.hEvent = m_evtWrite;

                BOOL writerc = WriteFile(m_hDevice,
                                         m_pMemStat->GetBuffer(),
                                         (DWORD)m_pMemStat->GetSize(),
                                         NULL,
                                         &m_Overlapped);
                DWORD writeError = writerc ? ERROR_SUCCESS : GetLastError();

                if (writerc || writeError == ERROR_IO_PENDING)
                {
                    m_WritePending = TRUE;
                }
            }
            ReleaseSRWLockShared(&m_DeviceLock);
            if (error != NO_ERROR)
            {
                break;
            }
        }

        // A pending write owns the stats buffer until its event is signaled.
        DWORD waitCount = ARRAYSIZE(waitfor);
        if (m_WritePending)
        {
            timeout = INFINITE;
        }
        else
        {
            --waitCount;
        }

        waitrc = WaitForMultipleObjects(waitCount, waitfor, FALSE, timeout);

        if (waitrc == WAIT_OBJECT_0 || waitrc == WAIT_OBJECT_0 + 1)
        {
            break;
        }
        else if (waitrc == WAIT_OBJECT_0 + 2)
        {
            DWORD written = 0;

            m_WritePending = FALSE;

            AcquireSRWLockShared(&m_DeviceLock);
            BOOL failed = m_hDevice != INVALID_HANDLE_VALUE &&
                          (!GetOverlappedResult(m_hDevice, &m_Overlapped, &written, FALSE) ||
                           written != m_pMemStat->GetSize());
            ReleaseSRWLockShared(&m_DeviceLock);

            if (failed)
            {
                PrintMessage("Failed to write stats.");
            }
        }
        else if (waitrc == WAIT_FAILED)
        {
            error = GetLastError();
            PrintMessage("Failed to wait for Balloon write completion.");
            break;
        }
    }
    return error;
}

DWORD CDevice::DrainPendingWrite()
{
    if (!m_WritePending)
    {
        return NO_ERROR;
    }

    // The completion event stays valid after the device handle closes.
    HANDLE waitfor[] = {m_evtWrite, m_evtShutdown};
    DWORD waitrc = WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, INFINITE);

    if (waitrc == WAIT_OBJECT_0)
    {
        m_WritePending = FALSE;
    }
    else if (waitrc == WAIT_FAILED)
    {
        DWORD error = GetLastError();
        PrintMessage("Failed to drain pending Balloon write.");
        return error;
    }
    return NO_ERROR;
}

DWORD WINAPI CDevice::DeviceThread(LPVOID lParam)
{
    CDevice *pDev = reinterpret_cast<CDevice *>(lParam);

    return pDev->WorkerLoop();
}

PTCHAR CDevice::GetDevicePath(IN LPGUID InterfaceGuid)
{
    PWSTR DeviceInterfaceList = NULL;
    ULONG DeviceInterfaceListLength = 0;
    PTCHAR DevicePath = NULL;
    CONFIGRET cr;

    do
    {
        cr = CM_Get_Device_Interface_List_Size(&DeviceInterfaceListLength,
                                               InterfaceGuid,
                                               NULL,
                                               CM_GET_DEVICE_INTERFACE_LIST_PRESENT);

        if (cr != CR_SUCCESS)
        {
            break;
        }

        if (DeviceInterfaceList != NULL)
        {
            HeapFree(GetProcessHeap(), 0, DeviceInterfaceList);
        }

        DeviceInterfaceList = (PWSTR)HeapAlloc(GetProcessHeap(),
                                               HEAP_ZERO_MEMORY,
                                               DeviceInterfaceListLength * sizeof(WCHAR));

        if (DeviceInterfaceList == NULL)
        {
            cr = CR_OUT_OF_MEMORY;
            break;
        }

        cr = CM_Get_Device_Interface_List(InterfaceGuid,
                                          NULL,
                                          DeviceInterfaceList,
                                          DeviceInterfaceListLength,
                                          CM_GET_DEVICE_INTERFACE_LIST_PRESENT);

    } while (cr == CR_BUFFER_SMALL);

    if (cr == CR_SUCCESS && DeviceInterfaceList[0] != L'\0')
    {
        DevicePath = _tcsdup(DeviceInterfaceList);
    }
    else if (cr != CR_SUCCESS)
    {
        PrintMessage("Failed to enumerate Balloon device interfaces.");
    }

    if (DeviceInterfaceList != NULL)
    {
        HeapFree(GetProcessHeap(), 0, DeviceInterfaceList);
    }

    return DevicePath;
}
