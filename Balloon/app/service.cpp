#include "stdafx.h"

// Allow for a worker that is blocked in WMI and for notification cleanup.
#define BALLOON_WORKER_JOIN_TIMEOUT_MS 20000
#define BALLOON_STOP_WAIT_HINT_MS      (BALLOON_WORKER_JOIN_TIMEOUT_MS + 5000)

CService::CService()
{
    m_hDevNotify = NULL;
    m_evTerminate = NULL;
    m_Stopping = FALSE;
    m_StatusHandle = NULL;
    m_pDev = NULL;

    InitializeSRWLock(&m_StateLock);
}

DWORD __stdcall CService::HandlerExThunk(CService *service, DWORD ctlcode, DWORD evtype, PVOID evdata)
{
    switch (ctlcode)
    {

        case SERVICE_CONTROL_DEVICEEVENT:
        case SERVICE_CONTROL_HARDWAREPROFILECHANGE:
            return service->ServiceHandleDeviceChange(evtype);

        case SERVICE_CONTROL_POWEREVENT:
            return service->ServiceHandlePowerEvent(evtype, (DWORD)((DWORD_PTR)evdata));

        default:
            service->ServiceCtrlHandler(ctlcode);
            return NO_ERROR;
    }
}

void __stdcall CService::ServiceMainThunk(CService *service, DWORD argc, TCHAR *argv[])
{
    service->ServiceMain(argc, argv);
}

BOOL CService::SendStatusToSCM(DWORD dwCurrentState,
                               DWORD dwWin32ExitCode,
                               DWORD dwServiceSpecificExitCode,
                               DWORD dwCheckPoint,
                               DWORD dwWaitHint)
{
    SERVICE_STATUS serviceStatus;

    serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS | SERVICE_INTERACTIVE_PROCESS;
    serviceStatus.dwCurrentState = dwCurrentState;

    serviceStatus.dwControlsAccepted = dwCurrentState == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN
                                                                         : 0;

    if (dwServiceSpecificExitCode == 0)
    {
        serviceStatus.dwWin32ExitCode = dwWin32ExitCode;
    }
    else
    {
        serviceStatus.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
    }

    serviceStatus.dwServiceSpecificExitCode = dwServiceSpecificExitCode;
    serviceStatus.dwCheckPoint = dwCheckPoint;
    serviceStatus.dwWaitHint = dwWaitHint;

    return SetServiceStatus(m_StatusHandle, &serviceStatus);
}

void CService::StopService()
{
    AcquireSRWLockExclusive(&m_StateLock);
    if (m_evTerminate && !m_Stopping)
    {
        m_Stopping = TRUE;
        SendStatusToSCM(SERVICE_STOP_PENDING, NO_ERROR, 0, 1, BALLOON_STOP_WAIT_HINT_MS);
        SetEvent(m_evTerminate);
    }
    ReleaseSRWLockExclusive(&m_StateLock);
}

void CService::terminate(DWORD error)
{
    StopService();

    CDevice *dev = m_pDev;
    if (dev)
    {
        DWORD shutdownError = dev->Shutdown();
        if (error == NO_ERROR)
        {
            error = shutdownError;
        }
    }

    // Unregister and join outside the lock so callbacks can finish.
    if (m_hDevNotify)
    {
        DWORD unregisterError = UnregisterNotification(m_hDevNotify);
        if (error == NO_ERROR)
        {
            error = unregisterError;
        }
        m_hDevNotify = NULL;
    }

    DWORD workerError = NO_ERROR;
    BOOL safeToDelete = !dev || dev->WaitForShutdown(BALLOON_WORKER_JOIN_TIMEOUT_MS, workerError);
    if (error == NO_ERROR)
    {
        error = workerError;
    }

    if (safeToDelete)
    {
        // Detach under the lock so no callback can access the freed device.
        AcquireSRWLockExclusive(&m_StateLock);
        m_pDev = NULL;
        if (m_evTerminate)
        {
            CloseHandle(m_evTerminate);
            m_evTerminate = NULL;
        }
        ReleaseSRWLockExclusive(&m_StateLock);

        delete dev;
    }

    // Incomplete cleanup leaves the device reachable until process exit.
    if (m_StatusHandle)
    {
        SendStatusToSCM(SERVICE_STOPPED, error, 0, 0, 0);
    }
}

void CService::ServiceCtrlHandler(DWORD controlCode)
{
    if (controlCode == SERVICE_CONTROL_STOP || controlCode == SERVICE_CONTROL_SHUTDOWN)
    {
        StopService();
    }
}

DWORD CService::ServiceHandleDeviceChange(DWORD evtype)
{
    DWORD result = ERROR_SUCCESS;
    AcquireSRWLockExclusive(&m_StateLock);

    if (m_pDev != NULL)
    {
        switch (evtype)
        {
            case DBT_DEVICEARRIVAL:
                m_pDev->Start();
                break;

            case DBT_DEVICEQUERYREMOVEFAILED:
                m_pDev->QueryRemoveFailed();
                break;

            case DBT_DEVICEQUERYREMOVE:
                if (m_pDev->Stop(TRUE) != NO_ERROR)
                {
                    // Queue a reopen in case Windows skips QUERYREMOVEFAILED after our veto.
                    m_pDev->QueryRemoveFailed();
                    result = ERROR_CANCELLED;
                }
                break;

            case DBT_DEVICEREMOVEPENDING:
            case DBT_DEVICEREMOVECOMPLETE:
                m_pDev->Stop(FALSE);
                break;

            default:
                break;
        }
    }

    ReleaseSRWLockExclusive(&m_StateLock);

    return result;
}

DWORD CService::ServiceHandlePowerEvent(DWORD evtype, DWORD flags)
{
    PrintMessage("ServiceHandlePowerEvent");
    return NO_ERROR;
}

void CService::ServiceMain(DWORD argc, LPTSTR *argv)
{
    if (!m_StatusHandle)
    {
        terminate(GetLastError());
        return;
    }

    if (!SendStatusToSCM(SERVICE_START_PENDING, NO_ERROR, 0, 1, 5000))
    {
        terminate(GetLastError());
        return;
    }

    m_evTerminate = CreateEvent(NULL, TRUE, FALSE, NULL);
    if (!m_evTerminate)
    {
        terminate(GetLastError());
        return;
    }

    m_pDev = new CDevice();
    if (!m_pDev || !m_pDev->Init(this))
    {
        terminate(GetLastError());
        return;
    }

    // Register before probing so arrivals cannot fall between the two calls.
    m_hDevNotify = RegisterDeviceInterfaceNotification();
    if (m_hDevNotify == NULL)
    {
        terminate(GetLastError());
        return;
    }

    if (!m_pDev->Start())
    {
        terminate(GetLastError());
        return;
    }

    if (!SendStatusToSCM(SERVICE_RUNNING, NO_ERROR, 0, 0, 0))
    {
        terminate(GetLastError());
        return;
    }

    // Worker failures must reach SCM even when no stop was requested.
    HANDLE waitfor[] = {m_evTerminate, m_pDev->GetWorkerHandle()};
    DWORD waitrc = WaitForMultipleObjects(ARRAYSIZE(waitfor), waitfor, FALSE, INFINITE);
    terminate(waitrc == WAIT_FAILED ? GetLastError() : NO_ERROR);
}

void CService::GetStatus(SC_HANDLE service)
{
    SERVICE_STATUS status;

    if (!QueryServiceStatus(service, &status))
    {
        printf("Failed to get service status.\n");
        return;
    }

    switch (status.dwCurrentState)
    {
        case SERVICE_RUNNING:
            printf("Service RUNNING.\n");
            break;
        case SERVICE_STOPPED:
            printf("Service STOPPED.\n");
            break;
        case SERVICE_CONTINUE_PENDING:
            printf("Service is resuming...\n");
            break;
        case SERVICE_START_PENDING:
            printf("Service is starting...\n");
            break;
        case SERVICE_STOP_PENDING:
            printf("Service is stopping...\n");
            break;
        default:
            return;
    }
}

DWORD WINAPI CService::DeviceNotificationCallback(HCMNOTIFICATION Notify,
                                                  PVOID Context,
                                                  CM_NOTIFY_ACTION Action,
                                                  PCM_NOTIFY_EVENT_DATA EventData,
                                                  DWORD EventDataSize)
{
    CService *pThis = reinterpret_cast<CService *>(Context);
    DWORD event = 0;

    switch (Action)
    {
        case CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL:
            event = DBT_DEVICEARRIVAL;
            break;

        case CM_NOTIFY_ACTION_DEVICEQUERYREMOVE:
            event = DBT_DEVICEQUERYREMOVE;
            break;

        case CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED:
            event = DBT_DEVICEQUERYREMOVEFAILED;
            break;

        // Surprise removal can skip query-remove.
        case CM_NOTIFY_ACTION_DEVICEREMOVEPENDING:
            event = DBT_DEVICEREMOVEPENDING;
            break;

        case CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE:
            event = DBT_DEVICEREMOVECOMPLETE;
            break;

        default:
            break;
    }

    if (event > 0)
    {
        return pThis->ServiceHandleDeviceChange(event);
    }

    return ERROR_SUCCESS;
}

HCMNOTIFICATION CService::RegisterDeviceInterfaceNotification()
{
    HCMNOTIFICATION handle = NULL;

    CM_NOTIFY_FILTER filter;
    CONFIGRET cr;

    ::ZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
    filter.u.DeviceInterface.ClassGuid = GUID_DEVINTERFACE_BALLOON;

    cr = CM_Register_Notification(&filter, this, CService::DeviceNotificationCallback, &handle);

    if (cr != CR_SUCCESS)
    {
        PrintMessage("Failed to register Balloon device interface notification.");
        SetLastError(CM_MapCrToWin32Err(cr, ERROR_NOT_SUPPORTED));
    }

    return handle;
}

HCMNOTIFICATION CService::RegisterDeviceHandleNotification(HANDLE DeviceHandle)
{
    HCMNOTIFICATION handle = NULL;

    CM_NOTIFY_FILTER filter;
    CONFIGRET cr;

    ::ZeroMemory(&filter, sizeof(filter));
    filter.cbSize = sizeof(filter);
    filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE;
    filter.u.DeviceHandle.hTarget = DeviceHandle;

    cr = CM_Register_Notification(&filter, this, CService::DeviceNotificationCallback, &handle);

    if (cr != CR_SUCCESS)
    {
        SetLastError(CM_MapCrToWin32Err(cr, ERROR_NOT_SUPPORTED));
    }

    return handle;
}

// CM waits for in-flight callbacks, so call from outside callbacks and locks.
DWORD CService::UnregisterNotification(HCMNOTIFICATION Handle)
{
    CONFIGRET cr = CM_Unregister_Notification(Handle);
    if (cr != CR_SUCCESS)
    {
        PrintMessage("Failed to unregister Balloon device notification.");
        return CM_MapCrToWin32Err(cr, ERROR_GEN_FAILURE);
    }

    return NO_ERROR;
}
