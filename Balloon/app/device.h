#ifndef DEVICE_H
#define DEVICE_H

#include <wtypes.h>

class CMemStat;
class CService;

class CDevice
{
  public:
    CDevice();
    ~CDevice();
    BOOL Init(CService *Service);

    HANDLE GetWorkerHandle() const;

    // Call after Shutdown(). Retain the object if cleanup is incomplete.
    // The error can report a worker failure even when deletion is safe.
    BOOL WaitForShutdown(DWORD timeout, DWORD &error);

    BOOL Start();

    DWORD Stop(BOOL queryRemove);
    VOID QueryRemoveFailed();

    DWORD Shutdown();

  protected:
    PTCHAR GetDevicePath(IN LPGUID InterfaceGuid);

  private:
    static DWORD WINAPI DeviceThread(LPVOID lParam);
    DWORD WorkerLoop();
    DWORD RunSession();
    DWORD WriteLoop();
    DWORD DrainPendingWrite();
    DWORD ReleaseDevice(DWORD deferredResult = NO_ERROR);
    BOOL SessionEnding(DWORD &error, DWORD timeout = 0);

    CMemStat *m_pMemStat;
    CService *m_pService;

    HANDLE m_hThread;

    // Serializes device handle use with cancellation and close. WMI and
    // completion waits run outside this lock.
    SRWLOCK m_DeviceLock;
    HANDLE m_hDevice;
    BOOL m_RegisteringDevice;

    // Keep the event and buffer alive with the request until completion.
    OVERLAPPED m_Overlapped;
    HANDLE m_evtWrite;
    BOOL m_WritePending;

    HANDLE m_evtDeviceAvailable;
    HANDLE m_evtSessionEnd;
    HANDLE m_evtQueryRemoveResolved;
    HANDLE m_evtShutdown;
};

#endif
