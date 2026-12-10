/*
 * Placeholder for the provider functions
 *
 * Copyright (c) 2019 Virtuozzo International GmbH
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met :
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and / or other materials provided with the distribution.
 * 3. Neither the names of the copyright holders nor the names of their contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#include "precomp.h"
#include "viosocklib.h"

#if defined(EVENT_TRACING)
#include "viosocklib.tmh"
#endif

volatile LONG g_StartupRef = 0;
WSAPROTOCOL_INFOW g_ProtocolInfo;
WSPUPCALLTABLE g_UpcallTable;

#define VIOSOCK_PROTOCOL L"Virtio Vsock Protocol"

C_ASSERT(sizeof(VIOSOCK_PROTOCOL) / sizeof(VIOSOCK_PROTOCOL[0]) <= 0xFF);

__inline int WspError(_Out_ LPINT lpErrno, _In_ INT Errno)
{
    *lpErrno = Errno;
    return SOCKET_ERROR;
}

#define WSP_ERROR(err) WspError(lpErrno, (err))

_Must_inspect_result_ int WSPAPI WSPStartup(_In_ WORD wVersionRequested,
                                            _In_ LPWSPDATA lpWSPData,
                                            _In_ LPWSAPROTOCOL_INFOW lpProtocolInfo,
                                            _In_ WSPUPCALLTABLE UpcallTable,
                                            _Out_ LPWSPPROC_TABLE lpProcTable)
{
    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "--> %s\n", __FUNCTION__);

    /* Make sure that the version requested is >= 2.2.  */
    if ((LOBYTE(wVersionRequested) < 2) || ((LOBYTE(wVersionRequested) == 2) && (HIBYTE(wVersionRequested) < 2)))
    {
        return WSAVERNOTSUPPORTED;
    }

    if (lpWSPData == NULL || lpProcTable == NULL)
    {
        return WSAEFAULT;
    }

    /* Since we only support 2.2, set both wVersion and  */
    /* wHighVersion to 2.2.                              */

    lpWSPData->wVersion = MAKEWORD(2, 2);
    lpWSPData->wHighVersion = MAKEWORD(2, 2);

    _ASSERT(g_StartupRef >= 0);
    if (InterlockedIncrement(&g_StartupRef) == 1)
    {
        memcpy(&g_ProtocolInfo, lpProtocolInfo, sizeof(g_ProtocolInfo));
        g_UpcallTable = UpcallTable;
    }

    StringCbCopy(lpWSPData->szDescription,
                 sizeof(lpWSPData->szDescription) - sizeof(lpWSPData->szDescription[0]),
                 VIOSOCK_PROTOCOL);

    memset(lpProcTable, 0, sizeof(*lpProcTable));

    lpProcTable->lpWSPAccept = VIOSockAccept;
    lpProcTable->lpWSPAddressToString = VIOSockAddressToString;
    lpProcTable->lpWSPAsyncSelect = VIOSockAsyncSelect;
    lpProcTable->lpWSPBind = VIOSockBind;
    lpProcTable->lpWSPCancelBlockingCall = VIOSockCancelBlockingCall;
    lpProcTable->lpWSPCleanup = VIOSockCleanup;
    lpProcTable->lpWSPCloseSocket = VIOSockCloseSocket;
    lpProcTable->lpWSPConnect = VIOSockConnect;
    lpProcTable->lpWSPDuplicateSocket = VIOSockDuplicateSocket;
    lpProcTable->lpWSPEnumNetworkEvents = VIOSockEnumNetworkEvents;
    lpProcTable->lpWSPEventSelect = VIOSockEventSelect;
    lpProcTable->lpWSPGetOverlappedResult = VIOSockGetOverlappedResult;
    lpProcTable->lpWSPGetPeerName = VIOSockGetPeerName;
    lpProcTable->lpWSPGetSockName = VIOSockGetSockName;
    lpProcTable->lpWSPGetSockOpt = VIOSockGetSockOpt;
    lpProcTable->lpWSPGetQOSByName = VIOSockGetQOSByName;
    lpProcTable->lpWSPIoctl = VIOSockIoctl;
    lpProcTable->lpWSPJoinLeaf = VIOSockJoinLeaf;
    lpProcTable->lpWSPListen = VIOSockListen;
    lpProcTable->lpWSPRecv = VIOSockRecv;
    lpProcTable->lpWSPRecvDisconnect = VIOSockRecvDisconnect;
    lpProcTable->lpWSPRecvFrom = VIOSockRecvFrom;
    lpProcTable->lpWSPSelect = VIOSockSelect;
    lpProcTable->lpWSPSend = VIOSockSend;
    lpProcTable->lpWSPSendDisconnect = VIOSockSendDisconnect;
    lpProcTable->lpWSPSendTo = VIOSockSendTo;
    lpProcTable->lpWSPSetSockOpt = VIOSockSetSockOpt;
    lpProcTable->lpWSPShutdown = VIOSockShutdown;
    lpProcTable->lpWSPSocket = VIOSockSocket;
    lpProcTable->lpWSPStringToAddress = VIOSockStringToAddress;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_INIT, "<-- %s\n", __FUNCTION__);

    return ERROR_SUCCESS;
}

// Returns a handed-out connection to the driver: rejected (RST) or put back in the queue
static BOOL VIOSockAcceptGiveBack(_In_ SOCKET s,
                                  _In_ ULONG32 Sequence,
                                  _In_ VIRTIO_VSOCK_DEFER_ACTION Action,
                                  _Out_ LPINT lpErrno)
{
    VIRTIO_VSOCK_DEFER_ACCEPT Defer = {Sequence, Action, (ULONGLONG)(ULONG_PTR)s};
    HANDLE hControl;
    BOOL bRes;

    // Not on s: another thread's pended WAIT_FOR_LISTEN holds a synchronous listener's file
    hControl = VIOSockCreateFile(NULL, TRUE, lpErrno);
    if (hControl == INVALID_HANDLE_VALUE)
    {
        return FALSE;
    }

    bRes = VIOSockDeviceControlEx((SOCKET)hControl,
                                  TRUE,
                                  IOCTL_SOCKET_DEFER_ACCEPT,
                                  &Defer,
                                  sizeof(Defer),
                                  NULL,
                                  0,
                                  NULL,
                                  NULL,
                                  NULL,
                                  0,
                                  lpErrno);
    CloseHandle(hControl);
    if (bRes)
    {
        return TRUE;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "IOCTL_SOCKET_DEFER_ACCEPT failed: %d\n", *lpErrno);
    // The connection is already gone (peer or transport reset)
    return *lpErrno == WSAECONNABORTED;
}

// Asks the application about the connection; ERROR_SUCCESS means accept it
static int VIOSockAcceptCondition(_In_ SOCKET s,
                                  _In_ PVIRTIO_VSOCK_LISTEN_RESPONSE pConnection,
                                  _In_ LPCONDITIONPROC lpfnCondition,
                                  _In_opt_ DWORD_PTR dwCallbackData,
                                  _Out_ LPINT lpErrno)
{
    SOCKADDR_VM CallerAddr = {AF_VSOCK, 0, pConnection->RemotePort, pConnection->RemoteCid};
    SOCKADDR_VM CalleeAddr = {AF_VSOCK, 0, pConnection->LocalPort, pConnection->LocalCid};
    WSABUF CallerId = {sizeof(CallerAddr), (char *)&CallerAddr};
    WSABUF CalleeId = {sizeof(CalleeAddr), (char *)&CalleeAddr};
    GROUP g = 0;
    int iVerdict;

    iVerdict = lpfnCondition(&CallerId, NULL, NULL, NULL, &CalleeId, NULL, &g, dwCallbackData);
    if (iVerdict == CF_ACCEPT)
    {
        *lpErrno = ERROR_SUCCESS;
        return ERROR_SUCCESS;
    }

    // Anything but CF_DEFER refuses the connection
    if (!VIOSockAcceptGiveBack(s,
                               pConnection->Sequence,
                               (iVerdict == CF_DEFER) ? VIRTIO_VSOCK_DEFER_POSTPONE : VIRTIO_VSOCK_DEFER_REJECT,
                               lpErrno))
    {
        return SOCKET_ERROR;
    }

    *lpErrno = (iVerdict == CF_REJECT) ? WSAECONNREFUSED : (iVerdict == CF_DEFER) ? WSATRY_AGAIN : WSAEINVAL;
    return SOCKET_ERROR;
}

// Takes a connection queued on the listen socket and creates the accepted socket's file for it
static HANDLE VIOSockAcceptConnection(_In_ SOCKET s,
                                      _In_opt_ LPCONDITIONPROC lpfnCondition,
                                      _In_opt_ DWORD_PTR dwCallbackData,
                                      _Out_ PVIRTIO_VSOCK_LISTEN_RESPONSE pConnection,
                                      _Out_ LPINT lpErrno)
{
    VIRTIO_VSOCK_PARAMS SocketParams = {0};
    HANDLE hFile = INVALID_HANDLE_VALUE;
    // Queried before the wait: on a synchronous listener another thread's pended wait holds the file lock
    BOOL bSyncIo = VIOSockIsSyncSocket(s);

    SocketParams.Socket = s;

    // The create fails with WSAECONNABORTED when the connection went away after the wait
    do
    {
        if (!VIOSockDeviceControl(s,
                                  IOCTL_SOCKET_WAIT_FOR_LISTEN,
                                  NULL,
                                  0,
                                  pConnection,
                                  sizeof(*pConnection),
                                  NULL,
                                  lpErrno))
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "IOCTL_SOCKET_WAIT_FOR_LISTEN failed: %d\n", *lpErrno);
            return INVALID_HANDLE_VALUE;
        }

        if (lpfnCondition &&
            VIOSockAcceptCondition(s, pConnection, lpfnCondition, dwCallbackData, lpErrno) != ERROR_SUCCESS)
        {
            return INVALID_HANDLE_VALUE;
        }

        SocketParams.Sequence = pConnection->Sequence;
        hFile = VIOSockCreateFile(&SocketParams, bSyncIo, lpErrno);
    } while (hFile == INVALID_HANDLE_VALUE && *lpErrno == WSAECONNABORTED);

    // The connection is still offered to us: let another accept take it
    if (hFile == INVALID_HANDLE_VALUE)
    {
        int iGiveBackErrno;

        VIOSockAcceptGiveBack(s, pConnection->Sequence, VIRTIO_VSOCK_DEFER_RETURN, &iGiveBackErrno);
    }

    return hFile;
}

_Must_inspect_result_ SOCKET WSPAPI VIOSockAccept(_In_ SOCKET s,
                                                  _Out_writes_bytes_to_opt_(*addrlen,
                                                                            *addrlen) struct sockaddr FAR *addr,
                                                  _Inout_opt_ LPINT addrlen,
                                                  _In_opt_ LPCONDITIONPROC lpfnCondition,
                                                  _In_opt_ DWORD_PTR dwCallbackData,
                                                  _Out_ LPINT lpErrno)
{
    HANDLE hFile;
    VIRTIO_VSOCK_LISTEN_RESPONSE Connection = {0};

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    if (addr && addrlen && *addrlen < sizeof(SOCKADDR_VM))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid addrlen\n");
        *lpErrno = WSAEFAULT;
        return INVALID_SOCKET;
    }

    if (s == 0 || s == INVALID_SOCKET)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid listen socket\n");
        *lpErrno = WSAENOTSOCK;
        return INVALID_SOCKET;
    }

    hFile = VIOSockAcceptConnection(s, lpfnCondition, dwCallbackData, &Connection, lpErrno);
    if (INVALID_HANDLE_VALUE == hFile)
    {
        return INVALID_SOCKET;
    }

    s = g_UpcallTable.lpWPUModifyIFSHandle(g_ProtocolInfo.dwCatalogEntryId, (SOCKET)hFile, lpErrno);
    if (INVALID_SOCKET == s)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "g_UpcallTable.lpWPUModifyIFSHandle failed: %u\n", *lpErrno);
        CloseHandle(hFile);
    }
    else if (addr && addrlen)
    {
        PSOCKADDR_VM pAddr = (PSOCKADDR_VM)addr;

        ZeroMemory(pAddr, sizeof(*pAddr));
        pAddr->svm_family = AF_VSOCK;
        pAddr->svm_cid = Connection.RemoteCid;
        pAddr->svm_port = Connection.RemotePort;
        *addrlen = sizeof(*pAddr);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return s;
}

int WSPAPI VIOSockAddressToString(_In_reads_bytes_(dwAddressLength) LPSOCKADDR lpsaAddress,
                                  _In_ DWORD dwAddressLength,
                                  _In_opt_ LPWSAPROTOCOL_INFOW lpProtocolInfo,
                                  _Out_writes_to_(*lpdwAddressStringLength,
                                                  *lpdwAddressStringLength) LPWSTR lpszAddressString,
                                  _Inout_ LPDWORD lpdwAddressStringLength,
                                  _Out_ LPINT lpErrno)
{
    // Max: "<UINT>:<UINT>\0" = 10 + 1 + 10 + 1 = 22 WCHAR
    WCHAR buf[_MAX_ULTOSTR_BASE10_COUNT + _MAX_ULTOSTR_BASE10_COUNT];
    PSOCKADDR_VM pAddr;
    size_t len;
    DWORD required;

    UNREFERENCED_PARAMETER(lpProtocolInfo);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    if (!lpsaAddress || dwAddressLength < sizeof(SOCKADDR_VM) || !lpdwAddressStringLength)
    {
        return WSP_ERROR(WSAEINVAL);
    }

    pAddr = (PSOCKADDR_VM)lpsaAddress;
    if (pAddr->svm_family != AF_VSOCK)
    {
        return WSP_ERROR(WSAEINVAL);
    }

    if (FAILED(StringCchPrintfW(buf, ARRAYSIZE(buf), L"%u:%u", pAddr->svm_cid, pAddr->svm_port)))
    {
        return WSP_ERROR(WSAEINVAL);
    }
    StringCchLengthW(buf, ARRAYSIZE(buf), &len);
    required = (DWORD)len + 1;

    if (!lpszAddressString || *lpdwAddressStringLength < required)
    {
        *lpdwAddressStringLength = required;
        return WSP_ERROR(WSAEFAULT);
    }

    memcpy(lpszAddressString, buf, required * sizeof(WCHAR));
    *lpdwAddressStringLength = required;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s: %ws\n", __FUNCTION__, buf);
    return ERROR_SUCCESS;
}

int WSPAPI
VIOSockAsyncSelect(_In_ SOCKET s, _In_ HWND hWnd, _In_ unsigned int wMsg, _In_ long lEvent, _Out_ LPINT lpErrno)
{
    UNREFERENCED_PARAMETER(hWnd);
    UNREFERENCED_PARAMETER(wMsg);
    UNREFERENCED_PARAMETER(lEvent);

    TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    return WSP_ERROR(WSAEOPNOTSUPP);
}

int WSPAPI VIOSockBind(_In_ SOCKET s,
                       _In_reads_bytes_(namelen) const struct sockaddr FAR *name,
                       _In_ int namelen,
                       _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (namelen < sizeof(SOCKADDR_VM))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid namelen\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!name)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid name\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!VIOSockDeviceControl(s, IOCTL_SOCKET_BIND, (PVOID)name, (DWORD)namelen, NULL, 0, NULL, lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockCancelBlockingCall(_Out_ LPINT lpErrno)
{
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    // WSPCancelBlockingCall is a leftover from Winsock 1.1 hooks. Winsock 2.2 uses
    // overlapped/event-driven I/O instead. The LSP has no blocking calls to cancel,
    // so just acknowledge.
    *lpErrno = ERROR_SUCCESS;
    return ERROR_SUCCESS;
}

int WSPAPI VIOSockCleanup(_Out_ LPINT lpErrno)
{
    int iRes = 0;

    *lpErrno = ERROR_SUCCESS;

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "--> %s\n", __FUNCTION__);

    LONG lRef = InterlockedDecrement(&g_StartupRef);
    if (lRef < 0)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "Invalid g_StartupRef value: %d\n", lRef);

        *lpErrno = WSANOTINITIALISED;
        iRes = -1;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_INIT, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockCloseSocket(_In_ SOCKET s, _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    VIRTIO_VSOCK_SOCKET_INFO Info;

    *lpErrno = ERROR_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    // A stale value may now name a foreign handle; refuse only a definite "not ours",
    // so our own sockets still close once the device is gone.
    if (VIOSockGetSocketInfo(s, &Info) == WSAENOTSOCK)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "%s: not a vsock socket\n", __FUNCTION__);
        return WSP_ERROR(WSAENOTSOCK);
    }

    if (!CloseHandle((HANDLE)s))
    {
        *lpErrno = WSAENOTSOCK;
        iRes = SOCKET_ERROR;
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "CloseHandle failed, socket: %p, error: %d\n", (PVOID)s, *lpErrno);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockConnect(_In_ SOCKET s,
                          _In_reads_bytes_(namelen) const struct sockaddr FAR *name,
                          _In_ int namelen,
                          _In_opt_ LPWSABUF lpCallerData,
                          _Out_opt_ LPWSABUF lpCalleeData,
                          _In_opt_ LPQOS lpSQOS,
                          _In_opt_ LPQOS lpGQOS,
                          _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;

    UNREFERENCED_PARAMETER(lpCallerData);
    UNREFERENCED_PARAMETER(lpCalleeData);
    UNREFERENCED_PARAMETER(lpSQOS);
    UNREFERENCED_PARAMETER(lpGQOS);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (namelen < sizeof(SOCKADDR_VM))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid namelen\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!name)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid name\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (name->sa_family != g_ProtocolInfo.iAddressFamily)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid sa_family: %hu\n", name->sa_family);
        return WSP_ERROR(WSAEAFNOSUPPORT);
    }

    if (!VIOSockDeviceControl(s, IOCTL_SOCKET_CONNECT, (PVOID)name, (DWORD)namelen, NULL, 0, NULL, lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockDuplicateSocket(_In_ SOCKET s,
                                  _In_ DWORD dwProcessId,
                                  _Out_ LPWSAPROTOCOL_INFOW lpProtocolInfo,
                                  _Out_ LPINT lpErrno)
{
    HANDLE hTarget;
    HANDLE hDup = NULL;
    BOOL bRes;
    INT infoLen = sizeof(*lpProtocolInfo);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p, pid: %u\n", __FUNCTION__, (PVOID)s, dwProcessId);

    if (!lpProtocolInfo)
    {
        return WSP_ERROR(WSAEINVAL);
    }

    // Route through SO_PROTOCOL_INFOW so that this stays a single source of truth
    // for per-socket protocol info. When SOCK_DGRAM/SOCK_MSG support is added,
    // VIOSockGetSockOpt will resolve the right protocol per socket.
    if (VIOSockGetSockOpt(s, SOL_SOCKET, SO_PROTOCOL_INFOW, (char *)lpProtocolInfo, &infoLen, lpErrno) != ERROR_SUCCESS)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockGetSockOpt(SO_PROTOCOL_INFOW) failed: %d\n", *lpErrno);
        return SOCKET_ERROR;
    }

    hTarget = OpenProcess(PROCESS_DUP_HANDLE, FALSE, dwProcessId);
    if (!hTarget)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "OpenProcess failed: %u\n", GetLastError());
        return WSP_ERROR(WSAEINVAL);
    }

    bRes = DuplicateHandle(GetCurrentProcess(), (HANDLE)s, hTarget, &hDup, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CloseHandle(hTarget);
    if (!bRes)
    {
        DWORD err = GetLastError();
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "DuplicateHandle failed: %u\n", err);
        return WSP_ERROR(err == ERROR_INVALID_HANDLE ? WSAENOTSOCK : WSAEINVAL);
    }

    // Per MSDN, 64-bit Windows guarantees handles fit in 32 bits across processes.
    // The duplicated handle now lives in the target's handle table. If the target
    // never calls WSASocket(&info,...) the handle leaks until the target exits.
    // This matches AFD/MS LSP-sample behavior and is required by the MSDN guarantee
    // that the duplicate stays valid even after the source process terminates.
    lpProtocolInfo->dwProviderReserved = (DWORD)(ULONG_PTR)hDup;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s: hDup=%p in pid %u\n", __FUNCTION__, hDup, dwProcessId);
    return ERROR_SUCCESS;
}

int WSPAPI VIOSockEnumNetworkEvents(_In_ SOCKET s,
                                    _In_ WSAEVENT hEventObject,
                                    _Out_ LPWSANETWORKEVENTS lpNetworkEvents,
                                    _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    DWORD dwBytesReturned;
    ULONGLONG ulEvent = (ULONG_PTR)hEventObject;
    VIRTIO_VSOCK_NETWORK_EVENTS NetEvents = {0};

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (!VIOSockDeviceControl(s,
                              IOCTL_SOCKET_ENUM_NET_EVENTS,
                              (PVOID)&ulEvent,
                              (DWORD)sizeof(ulEvent),
                              &NetEvents,
                              sizeof(NetEvents),
                              &dwBytesReturned,
                              lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }
    else if (dwBytesReturned != sizeof(NetEvents))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "Invalid output len: %d\n", dwBytesReturned);
        iRes = WSP_ERROR(WSAEINVAL);
    }
    else
    {
        DWORD i;
        lpNetworkEvents->lNetworkEvents = NetEvents.NetworkEvents;
        for (i = 0; i < FD_MAX_EVENTS; ++i)
        {
            if (NetEvents.NetworkEvents & 1)
            {
                lpNetworkEvents->iErrorCode[i] = NtStatusToWsaError(NetEvents.Status[i]);
            }
            else
            {
                lpNetworkEvents->iErrorCode[i] = ERROR_SUCCESS;
            }

            NetEvents.NetworkEvents >>= 1;
        }
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockEventSelect(_In_ SOCKET s,
                              _In_opt_ WSAEVENT hEventObject,
                              _In_ long lNetworkEvents,
                              _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    VIRTIO_VSOCK_EVENT_SELECT EventSelect;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    EventSelect.hEventObject = (ULONG_PTR)hEventObject;
    EventSelect.lNetworkEvents = lNetworkEvents;

    if (!VIOSockDeviceControl(s,
                              IOCTL_SOCKET_EVENT_SELECT,
                              &EventSelect,
                              (DWORD)sizeof(EventSelect),
                              NULL,
                              0,
                              NULL,
                              lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

// ntstatus.h is not pulled into precomp.h; define locally.
#ifndef STATUS_CANCELLED
#define STATUS_CANCELLED ((NTSTATUS)0xC0000120L)
#endif

BOOL WSPAPI VIOSockGetOverlappedResult(_In_ SOCKET s,
                                       _In_ LPWSAOVERLAPPED lpOverlapped,
                                       _Out_ LPDWORD lpcbTransfer,
                                       _In_ BOOL fWait,
                                       _Out_ LPDWORD lpdwFlags,
                                       _Out_ LPINT lpErrno)
{
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    *lpErrno = ERROR_SUCCESS;

    if (!lpOverlapped || !lpcbTransfer || !lpdwFlags)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid argument\n");
        *lpErrno = WSAEFAULT;
        return FALSE;
    }

    *lpdwFlags = 0;

    if (GetOverlappedResult((HANDLE)s, (LPOVERLAPPED)lpOverlapped, lpcbTransfer, fWait))
    {
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, transferred: %u\n", __FUNCTION__, *lpcbTransfer);
        return TRUE;
    }

    // Mirrors mswsock!WSPGetOverlappedResult: re-map the NTSTATUS in
    // lpOverlapped->Internal via NtStatusToWsaError to keep WSA-compatible
    // codes (RtlNtStatusToDosError used inside GetOverlappedResult would yield
    // Win32 codes like ERROR_NETNAME_DELETED instead of WSAECONNRESET).
    if ((NTSTATUS)lpOverlapped->Internal == STATUS_CANCELLED)
    {
        *lpErrno = ERROR_OPERATION_ABORTED;
    }
    else if (fWait || GetLastError() != ERROR_IO_INCOMPLETE)
    {
        *lpErrno = NtStatusToWsaError((NTSTATUS)lpOverlapped->Internal);
    }
    else
    {
        *lpErrno = ERROR_IO_INCOMPLETE;
    }

    TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "<-- %s, err: %d\n", __FUNCTION__, *lpErrno);
    return FALSE;
}

int WSPAPI VIOSockGetPeerName(_In_ SOCKET s,
                              _Out_writes_bytes_to_(*namelen, *namelen) struct sockaddr FAR *name,
                              _Inout_ LPINT namelen,
                              _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (!namelen || *namelen < sizeof(SOCKADDR_VM))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid namelen\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!name)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid name\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!VIOSockDeviceControl(s, IOCTL_SOCKET_GET_PEER_NAME, NULL, 0, (PVOID)name, *namelen, (LPDWORD)namelen, lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockGetSockName(_In_ SOCKET s,
                              _Out_writes_bytes_to_(*namelen, *namelen) struct sockaddr FAR *name,
                              _Inout_ LPINT namelen,
                              _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (!namelen || *namelen < sizeof(SOCKADDR_VM))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid namelen\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!name)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid name\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!VIOSockDeviceControl(s, IOCTL_SOCKET_GET_SOCK_NAME, NULL, 0, (PVOID)name, *namelen, (LPDWORD)namelen, lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockGetSockOpt(_In_ SOCKET s,
                             _In_ int level,
                             _In_ int optname,
                             _Out_writes_bytes_(*optlen) char FAR *optval,
                             _Inout_ LPINT optlen,
                             _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    VIRTIO_VSOCK_OPT Opt = {0};
    VIRTIO_VSOCK_SOCKET_INFO Info;
    DWORD dwBytesReturned;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (!optlen)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid optlen\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!optval)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid optval\n");
        return WSP_ERROR(WSAEFAULT);
    }

    // ws2_32 binds an unknown handle to the provider that answers here: claim only a
    // confirmed socket (a zero handle names the control file itself, of Type 0)
    if (!s || VIOSockGetSocketInfo(s, &Info) != ERROR_SUCCESS || !Info.Type)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "%s: not a vsock socket\n", __FUNCTION__);
        return WSP_ERROR(WSAENOTSOCK);
    }

    if (level == SOL_SOCKET && optname == SO_PROTOCOL_INFOW)
    {
        if (*optlen < (int)sizeof(WSAPROTOCOL_INFOW))
        {
            *optlen = sizeof(WSAPROTOCOL_INFOW);
            return WSP_ERROR(WSAEFAULT);
        }
        memcpy(optval, &g_ProtocolInfo, sizeof(WSAPROTOCOL_INFOW));
        *optlen = sizeof(WSAPROTOCOL_INFOW);
        return ERROR_SUCCESS;
    }

    Opt.level = level;
    Opt.optname = optname;
    Opt.optval = (ULONGLONG)optval;
    Opt.optlen = *optlen;

    if (!VIOSockDeviceControl(s,
                              IOCTL_SOCKET_GET_SOCK_OPT,
                              &Opt,
                              sizeof(Opt),
                              &Opt,
                              sizeof(Opt),
                              &dwBytesReturned,
                              lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }
    else if (dwBytesReturned == sizeof(Opt))
    {
        *optlen = Opt.optlen;

        if (level == SOL_SOCKET && optname == SO_ERROR && Opt.optlen >= (int)sizeof(int))
        {
            // the driver reports the pending error as NTSTATUS
            *(int *)optval = NtStatusToWsaError(*(NTSTATUS *)optval);
        }
    }
    else
    {
        iRes = WSP_ERROR(WSAEINVAL);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

// QoS is not part of the vsock protocol — there is no template to look up. WSAEOPNOTSUPP
// is the correct, permanent return value.
BOOL WSPAPI VIOSockGetQOSByName(_In_ SOCKET s, _In_ LPWSABUF lpQOSName, _Out_ LPQOS lpQOS, _Out_ LPINT lpErrno)
{
    UNREFERENCED_PARAMETER(s);
    UNREFERENCED_PARAMETER(lpQOSName);
    UNREFERENCED_PARAMETER(lpQOS);

    TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    *lpErrno = WSAEOPNOTSUPP;
    return FALSE;
}

int WSPAPI VIOSockIoctl(_In_ SOCKET s,
                        _In_ DWORD dwIoControlCode,
                        _In_reads_bytes_opt_(cbInBuffer) LPVOID lpvInBuffer,
                        _In_ DWORD cbInBuffer,
                        _Out_writes_bytes_to_opt_(cbOutBuffer, *lpcbBytesReturned) LPVOID lpvOutBuffer,
                        _In_ DWORD cbOutBuffer,
                        _Out_ LPDWORD lpcbBytesReturned,
                        _Inout_opt_ LPWSAOVERLAPPED lpOverlapped,
                        _In_opt_ LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
                        _In_opt_ LPWSATHREADID lpThreadId,
                        _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    VIRTIO_VSOCK_IOCTL_IN InParams;

    UNREFERENCED_PARAMETER(lpThreadId);

    TraceEvents(TRACE_LEVEL_VERBOSE,
                DBG_SOCKET,
                "--> %s, socket: %p, dwIoControlCode: 0x%08x, cbInBuffer: %u, cbOutBuffer: %u\n",
                __FUNCTION__,
                (PVOID)s,
                dwIoControlCode,
                cbInBuffer,
                cbOutBuffer);

    if (cbInBuffer && !lpvInBuffer)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid lpvInBuffer\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (cbOutBuffer && !lpvOutBuffer)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid lpvOutBuffer\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!lpcbBytesReturned)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid lpcbBytesReturned\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (dwIoControlCode == SIO_BSP_HANDLE || dwIoControlCode == SIO_BSP_HANDLE_POLL ||
        dwIoControlCode == SIO_BSP_HANDLE_SELECT)
    {
        if (cbOutBuffer >= sizeof(s))
        {
            *(SOCKET *)lpvOutBuffer = s;
            *lpcbBytesReturned = sizeof(s);
            return ERROR_SUCCESS;
        }
        else
        {
            return WSP_ERROR(WSAEFAULT);
        }
    }

    //
    // SIO_ADDRESS_LIST_QUERY returns the local address list. For vsock the only
    // local address is the guest CID, so the list holds a single SOCKADDR_VM. The
    // kernel returns that address as a flat SOCKADDR_VM (it cannot embed a valid
    // user-mode lpSockaddr into a METHOD_BUFFERED output buffer); the provider owns
    // the caller's buffer here, so it wraps the address into a SOCKET_ADDRESS_LIST
    // with a correct user-mode lpSockaddr.
    //
    if (dwIoControlCode == SIO_ADDRESS_LIST_QUERY)
    {
        SOCKADDR_VM localAddr;
        DWORD localReturned = 0;
        VIRTIO_VSOCK_IOCTL_IN qParams;
        const DWORD required = sizeof(SOCKET_ADDRESS_LIST) + sizeof(SOCKADDR_VM);
        PSOCKET_ADDRESS_LIST pList;
        PSOCKADDR_VM pAddrSlot;

        qParams.dwIoControlCode = SIO_ADDRESS_LIST_QUERY;
        qParams.lpvInBuffer = 0;
        qParams.cbInBuffer = 0;
        if (!VIOSockDeviceControlEx(s,
                                    VIOSockIsSyncSocket(s),
                                    IOCTL_SOCKET_IOCTL,
                                    &qParams,
                                    sizeof(qParams),
                                    &localAddr,
                                    sizeof(localAddr),
                                    &localReturned,
                                    NULL,
                                    NULL,
                                    0,
                                    lpErrno))
        {
            return SOCKET_ERROR;
        }

        if (cbOutBuffer < required)
        {
            *lpcbBytesReturned = required;
            return WSP_ERROR(WSAEFAULT);
        }

        // Layout: [SOCKET_ADDRESS_LIST header][SOCKADDR_VM]; lpSockaddr points at
        // the trailing SOCKADDR_VM inside the caller's buffer.
        pList = (PSOCKET_ADDRESS_LIST)lpvOutBuffer;
        pAddrSlot = (PSOCKADDR_VM)((PUCHAR)lpvOutBuffer + sizeof(SOCKET_ADDRESS_LIST));
        *pAddrSlot = localAddr;
        pList->iAddressCount = 1;
        pList->Address[0].lpSockaddr = (LPSOCKADDR)pAddrSlot;
        pList->Address[0].iSockaddrLength = sizeof(SOCKADDR_VM);
        *lpcbBytesReturned = required;
        return ERROR_SUCCESS;
    }

    //
    // SIO_EXT_POLL is the documented LSP entry point for WSAPoll: ws2_32!WSAPoll
    // packs the caller's WSAPOLLFD array into a WSAPOLLDATA structure and dispatches
    // it through WSPIoctl. There is no WSPPoll in WSPPROC_TABLE, so without this
    // branch WSAPoll fails with WSAEOPNOTSUPP.
    //
    if (dwIoControlCode == SIO_EXT_POLL)
    {
        if (!lpvInBuffer || !lpvOutBuffer)
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "SIO_EXT_POLL: NULL buffer\n");
            return WSP_ERROR(WSAEFAULT);
        }

        TraceEvents(TRACE_LEVEL_VERBOSE,
                    DBG_SOCKET,
                    "SIO_EXT_POLL forward: cbIn=%u, cbOut=%u\n",
                    cbInBuffer,
                    cbOutBuffer);
        // Fall through to the default IOCTL_SOCKET_IOCTL forward path; the
        // kernel-side VIOSockIoctl parses WSAPOLLDATA and validates layout.
    }

    InParams.dwIoControlCode = dwIoControlCode;
    InParams.lpvInBuffer = (ULONGLONG)lpvInBuffer;
    InParams.cbInBuffer = cbInBuffer;

    if (!VIOSockDeviceControlEx(s,
                                VIOSockIsSyncSocket(s),
                                IOCTL_SOCKET_IOCTL,
                                &InParams,
                                sizeof(InParams),
                                lpvOutBuffer,
                                cbOutBuffer,
                                lpcbBytesReturned,
                                lpOverlapped,
                                lpCompletionRoutine,
                                0,
                                lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

// Multipoint sessions are not supported by vsock (it is point-to-point only). WSAEOPNOTSUPP
// is the correct, permanent return value.
_Must_inspect_result_ SOCKET WSPAPI VIOSockJoinLeaf(_In_ SOCKET s,
                                                    _In_reads_bytes_(namelen) const struct sockaddr FAR *name,
                                                    _In_ int namelen,
                                                    _In_opt_ LPWSABUF lpCallerData,
                                                    _Out_opt_ LPWSABUF lpCalleeData,
                                                    _In_opt_ LPQOS lpSQOS,
                                                    _In_opt_ LPQOS lpGQOS,
                                                    _In_ DWORD dwFlags,
                                                    _Out_ LPINT lpErrno)
{
    UNREFERENCED_PARAMETER(name);
    UNREFERENCED_PARAMETER(namelen);
    UNREFERENCED_PARAMETER(lpCallerData);
    UNREFERENCED_PARAMETER(lpCalleeData);
    UNREFERENCED_PARAMETER(lpSQOS);
    UNREFERENCED_PARAMETER(lpGQOS);
    UNREFERENCED_PARAMETER(dwFlags);

    TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    *lpErrno = WSAEOPNOTSUPP;
    return INVALID_SOCKET;
}

int WSPAPI VIOSockListen(_In_ SOCKET s, _In_ int backlog, _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (!VIOSockDeviceControl(s, IOCTL_SOCKET_LISTEN, &backlog, (DWORD)sizeof(backlog), NULL, 0, NULL, lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockSendRecvEx(_In_ SOCKET s,
                             _In_ DWORD dwIoControlCode,
                             _In_reads_(dwBufferCount) LPWSABUF lpBuffers,
                             _In_ DWORD dwBufferCount,
                             _Out_opt_ LPDWORD lpNumberOfBytesProcessed,
                             _In_ DWORD dwFlags,
                             _Inout_opt_ LPWSAOVERLAPPED lpOverlapped,
                             _In_opt_ LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
                             _Out_ LPINT lpErrno)
{
    DWORD dwNumberOfBytesProcessed, i;
    PVIRTIO_VSOCK_SEND_RECV_PARAMS pParams;
    DWORD dwParamsSize;
    BOOL bResult;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    dwParamsSize = (DWORD)(FIELD_OFFSET(VIRTIO_VSOCK_SEND_RECV_PARAMS, Buffers) +
                           sizeof(VIRTIO_VSOCK_WSABUF) * dwBufferCount);
    // _malloca: stack below _ALLOCA_S_THRESHOLD, heap above (and always heap in
    // debug builds) — must be paired with _freea
    pParams = _malloca(dwParamsSize);
    if (!pParams)
    {
        return WSP_ERROR(WSAENOBUFS);
    }
    pParams->dwFlags = dwFlags;
    pParams->dwBufferCount = dwBufferCount;

    for (i = 0; i < dwBufferCount; ++i)
    {
        pParams->Buffers[i].dwLen = lpBuffers[i].len;
        pParams->Buffers[i].lpBuffer = (ULONG_PTR)lpBuffers[i].buf;
        pParams->Buffers[i]._pad = 0;
    }

    // No output buffer: the driver returns the transferred byte count via
    // IRP.Information (lpBytesReturned here, OVERLAPPED.InternalHigh for async)
    bResult = VIOSockDeviceControlEx(s,
                                     FALSE,
                                     dwIoControlCode,
                                     pParams,
                                     dwParamsSize,
                                     NULL,
                                     0,
                                     &dwNumberOfBytesProcessed,
                                     lpOverlapped,
                                     lpCompletionRoutine,
                                     0,
                                     lpErrno);

    // The input block is captured to the system buffer synchronously, even when
    // the call pends — safe to release before looking at the outcome
    _freea(pParams);

    if (!bResult)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        return SOCKET_ERROR;
    }

    if (lpNumberOfBytesProcessed)
    {
        *lpNumberOfBytesProcessed = dwNumberOfBytesProcessed;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return ERROR_SUCCESS;
}

int WSPAPI VIOSockRecv(_In_ SOCKET s,
                       _In_reads_(dwBufferCount) LPWSABUF lpBuffers,
                       _In_ DWORD dwBufferCount,
                       _Out_opt_ LPDWORD lpNumberOfBytesRecvd,
                       _Inout_ LPDWORD lpFlags,
                       _Inout_opt_ LPWSAOVERLAPPED lpOverlapped,
                       _In_opt_ LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
                       _In_opt_ LPWSATHREADID lpThreadId,
                       _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    VIRTIO_VSOCK_READ_PARAMS ReadParams;
    DWORD dwNumberOfBytesRecvd = 0;
    DWORD dwFlags = 0;

    UNREFERENCED_PARAMETER(lpThreadId);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (lpNumberOfBytesRecvd)
    {
        *lpNumberOfBytesRecvd = 0;
    }

    if (!lpBuffers || !dwBufferCount)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid lpBuffers\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (lpFlags)
    {
        // MSG_PUSH_IMMEDIATE only asks the transport not to hold a partially
        // filled receive back; it is documented as a hint rather than a
        // guarantee, so take it and drop it instead of failing the call
        dwFlags = *lpFlags & ~MSG_PUSH_IMMEDIATE;

        if (dwFlags & ~(MSG_PEEK | MSG_WAITALL))
        {
            TraceEvents(TRACE_LEVEL_INFORMATION,
                        DBG_SOCKET,
                        "Unsupported flag(s): %x\n",
                        dwFlags & ~(MSG_PEEK | MSG_WAITALL));
            return WSP_ERROR(WSAEOPNOTSUPP);
        }

        // MSG_WAITALL combined with anything else is documented to fail with
        // WSAEOPNOTSUPP, not WSAEINVAL
        if (dwFlags & MSG_WAITALL && dwFlags & ~MSG_WAITALL)
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Incompatible flag(s): %x\n", dwFlags);
            return WSP_ERROR(WSAEOPNOTSUPP);
        }
    }

    // If the caller didn't assert sync but the handle is actually sync, drop
    // the completion routine — kernel ignores ApcRoutine on sync handles, which
    // would otherwise leak ApcContext.
    if (lpCompletionRoutine && VIOSockIsSyncSocket(s))
    {
        lpCompletionRoutine = NULL;
    }

    // Method routing by request shape only, so the same recv always takes the
    // same path regardless of which flags the caller happened to pass: a small
    // single buffer goes through the buffered IOCTL_SOCKET_RECV, everything
    // larger or scattered through IOCTL_SOCKET_RECV_EX. ReadFile/IRP_MJ_READ is
    // left to the file-API surface (_open_osfhandle and friends) and is never
    // used to serve recv.
    if (dwBufferCount > 1 || lpBuffers[0].len > VIOSOCK_SMALL_RECV_THRESHOLD)
    {
        return VIOSockSendRecvEx(s,
                                 IOCTL_SOCKET_RECV_EX,
                                 lpBuffers,
                                 dwBufferCount,
                                 lpNumberOfBytesRecvd,
                                 dwFlags,
                                 lpOverlapped,
                                 lpCompletionRoutine,
                                 lpErrno);
    }

    // NtDeviceIoControlFile turns a NULL buffer into a zero-length one, which the
    // driver takes as a legitimate 0-byte recv
    if (!lpBuffers[0].buf && lpBuffers[0].len)
    {
        return WSP_ERROR(WSAEFAULT);
    }

    ReadParams.Flags = dwFlags;

    if (!VIOSockDeviceControlEx(s,
                                FALSE,
                                IOCTL_SOCKET_RECV,
                                &ReadParams,
                                (DWORD)sizeof(ReadParams),
                                lpBuffers[0].buf,
                                lpBuffers[0].len,
                                &dwNumberOfBytesRecvd,
                                lpOverlapped,
                                lpCompletionRoutine,
                                0,
                                lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    if (lpNumberOfBytesRecvd)
    {
        *lpNumberOfBytesRecvd = dwNumberOfBytesRecvd;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockRecvDisconnect(_In_ SOCKET s, _In_opt_ LPWSABUF lpInboundDisconnectData, _Out_ LPINT lpErrno)
{
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    // vsock has no protocol-level disconnect data — signal "none" if caller passed a buffer.
    if (lpInboundDisconnectData)
    {
        lpInboundDisconnectData->len = 0;
    }

    return VIOSockShutdown(s, SD_RECEIVE, lpErrno);
}

int WSPAPI VIOSockRecvFrom(_In_ SOCKET s,
                           _In_reads_(dwBufferCount) LPWSABUF lpBuffers,
                           _In_ DWORD dwBufferCount,
                           _Out_opt_ LPDWORD lpNumberOfBytesRecvd,
                           _Inout_ LPDWORD lpFlags,
                           _Out_writes_bytes_to_opt_(*lpFromlen, *lpFromlen) struct sockaddr FAR *lpFrom,
                           _Inout_opt_ LPINT lpFromlen,
                           _Inout_opt_ LPWSAOVERLAPPED lpOverlapped,
                           _In_opt_ LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
                           _In_opt_ LPWSATHREADID lpThreadId,
                           _Out_ LPINT lpErrno)
{
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (lpFromlen)
    {
        _Analysis_assume_(lpFrom != NULL);
        if (VIOSockGetPeerName(s, lpFrom, lpFromlen, lpErrno) == SOCKET_ERROR)
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockGetPeerName failed: %u\n", *lpErrno);
            return SOCKET_ERROR;
        }
    }

    return VIOSockRecv(s,
                       lpBuffers,
                       dwBufferCount,
                       lpNumberOfBytesRecvd,
                       lpFlags,
                       lpOverlapped,
                       lpCompletionRoutine,
                       lpThreadId,
                       lpErrno);
}

static int CopyFromFdSet(_Out_ VIRTIO_VSOCK_FD_SET *Dst, _In_opt_ fd_set *Src)
{
    UINT i;

    Dst->fd_count = 0;
    if (!Src)
    {
        return 0;
    }

    if (Src->fd_count > FD_SETSIZE)
    {
        return SOCKET_ERROR;
    }

    Dst->fd_count = Src->fd_count;
    for (i = 0; i < Dst->fd_count; ++i)
    {
        Dst->fd_array[i] = (ULONGLONG)(ULONG_PTR)Src->fd_array[i];
    }

    return Dst->fd_count;
}

static int CopyToFdSet(_Out_opt_ fd_set *Dst, _In_ VIRTIO_VSOCK_FD_SET *Src)
{
    UINT i;

    if (!Dst)
    {
        return 0;
    }

    _ASSERT(Src->fd_count <= FD_SETSIZE && Src->fd_count <= Dst->fd_count);

    Dst->fd_count = Src->fd_count;
    for (i = 0; i < Dst->fd_count; ++i)
    {
        Dst->fd_array[i] = (SOCKET)(ULONG_PTR)Src->fd_array[i];
    }

    return Dst->fd_count;
}

int WSPAPI VIOSockSelect(_In_ int nfds,
                         _Inout_opt_ fd_set FAR *readfds,
                         _Inout_opt_ fd_set FAR *writefds,
                         _Inout_opt_ fd_set FAR *exceptfds,
                         _In_opt_ const struct timeval FAR *timeout,
                         _Out_ LPINT lpErrno)
{
    int iRes = 0, iReadCount, iWriteCount, iExceptCount;
    VIRTIO_VSOCK_SELECT Select = {0};
    HANDLE hFile;
    DWORD dwBytesReturned;

    UNREFERENCED_PARAMETER(nfds);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    if (!readfds && !writefds && !exceptfds)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "All three descriptor parameters are NULL\n");
        return WSP_ERROR(WSAEINVAL);
    }

    iReadCount = CopyFromFdSet(&Select.Fdss[FDSET_READ], readfds);
    if (iReadCount == SOCKET_ERROR)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid readfds parameter\n");
        return WSP_ERROR(WSAEFAULT);
    }

    iWriteCount = CopyFromFdSet(&Select.Fdss[FDSET_WRITE], writefds);
    if (iWriteCount == SOCKET_ERROR)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid writefds parameter\n");
        return WSP_ERROR(WSAEFAULT);
    }

    iExceptCount = CopyFromFdSet(&Select.Fdss[FDSET_EXCPT], exceptfds);
    if (iExceptCount == SOCKET_ERROR)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid exceptfds parameter\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if ((iReadCount + iWriteCount + iExceptCount) > FD_SETSIZE)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Input set is too large\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (timeout)
    {
        // timeout in 100-ns intervals
        Select.Timeout = (SEC_TO_NANO((LONGLONG)timeout->tv_sec) + USEC_TO_NANO(timeout->tv_usec));
    }
    else
    {
        Select.Timeout = VSOCK_TIMEOUT_INFINITE;
    }

    hFile = VIOSockCreateFile(NULL, TRUE, lpErrno);
    if (hFile != INVALID_HANDLE_VALUE)
    {
        if (!VIOSockDeviceControlEx((SOCKET)hFile,
                                    TRUE,
                                    IOCTL_SELECT,
                                    &Select,
                                    sizeof(Select),
                                    &Select,
                                    sizeof(Select),
                                    &dwBytesReturned,
                                    NULL,
                                    NULL,
                                    0,
                                    lpErrno))
        {
            iRes = SOCKET_ERROR;
            TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        }
        else if (dwBytesReturned == sizeof(Select))
        {
            // iRes == 0 if timed out
            iRes = CopyToFdSet(readfds, &Select.Fdss[FDSET_READ]) + CopyToFdSet(writefds, &Select.Fdss[FDSET_WRITE]) +
                   CopyToFdSet(exceptfds, &Select.Fdss[FDSET_EXCPT]);
        }
        else
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "Invalid output len: %u\n", dwBytesReturned);
            iRes = WSP_ERROR(WSAEINVAL);
        }

        CloseHandle(hFile);
    }
    else
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockCreateFile failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockSend(_In_ SOCKET s,
                       _In_reads_(dwBufferCount) LPWSABUF lpBuffers,
                       _In_ DWORD dwBufferCount,
                       _Out_opt_ LPDWORD lpNumberOfBytesSent,
                       _In_ DWORD dwFlags,
                       _Inout_opt_ LPWSAOVERLAPPED lpOverlapped,
                       _In_opt_ LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
                       _In_opt_ LPWSATHREADID lpThreadId,
                       _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    DWORD dwNumberOfBytesSent = 0;

    UNREFERENCED_PARAMETER(lpThreadId);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (lpNumberOfBytesSent)
    {
        *lpNumberOfBytesSent = 0;
    }

    if (!lpBuffers || !dwBufferCount)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid lpBuffers\n");
        return WSP_ERROR(WSAEFAULT);
    }

    // MSG_DONTROUTE is documented as ignorable by the provider (vsock has no
    // routing) — take it and drop it. MSG_ZEROCOPY (our extension, see
    // vio_sockets.h) rides to the driver in the SEND_EX params. The rest
    // (MSG_OOB, MSG_PARTIAL) is unsupported on a vsock stream, matching Linux.
    dwFlags &= ~(DWORD)MSG_DONTROUTE;
    if (dwFlags & ~(DWORD)MSG_ZEROCOPY)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Unsupported flag(s): %x\n", dwFlags);
        return WSP_ERROR(WSAEOPNOTSUPP);
    }

    // If the caller didn't assert sync but the handle is actually sync, drop
    // the completion routine — kernel ignores ApcRoutine on sync handles, which
    // would otherwise leak ApcContext.
    if (lpCompletionRoutine && VIOSockIsSyncSocket(s))
    {
        lpCompletionRoutine = NULL;
    }

    // Method routing by request shape, mirroring recv: a small single buffer
    // goes through the buffered IOCTL_SOCKET_SEND, everything larger or
    // gathered through IOCTL_SOCKET_SEND_EX. MSG_ZEROCOPY forces SEND_EX —
    // only its params block can carry the flag (the buffered path is a bare
    // payload).
    if (dwBufferCount > 1 || lpBuffers[0].len > VIOSOCK_SMALL_SEND_THRESHOLD || (dwFlags & MSG_ZEROCOPY))
    {
        return VIOSockSendRecvEx(s,
                                 IOCTL_SOCKET_SEND_EX,
                                 lpBuffers,
                                 dwBufferCount,
                                 lpNumberOfBytesSent,
                                 dwFlags,
                                 lpOverlapped,
                                 lpCompletionRoutine,
                                 lpErrno);
    }

    // NtDeviceIoControlFile turns a NULL buffer into a zero-length one, which the
    // driver takes as a legitimate 0-byte send
    if (!lpBuffers[0].buf && lpBuffers[0].len)
    {
        return WSP_ERROR(WSAEFAULT);
    }

    // The payload is the whole input buffer — no parameter block, the
    // io-manager capture is the only copy; the sent byte count comes back
    // via IRP.Information.
    if (!VIOSockDeviceControlEx(s,
                                FALSE,
                                IOCTL_SOCKET_SEND,
                                lpBuffers[0].buf,
                                lpBuffers[0].len,
                                NULL,
                                0,
                                &dwNumberOfBytesSent,
                                lpOverlapped,
                                lpCompletionRoutine,
                                0,
                                lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    if (lpNumberOfBytesSent)
    {
        *lpNumberOfBytesSent = dwNumberOfBytesSent;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockSendDisconnect(_In_ SOCKET s, _In_opt_ LPWSABUF lpOutboundDisconnectData, _Out_ LPINT lpErrno)
{
    // vsock has no protocol-level disconnect data — silently drop anything the caller passed.
    UNREFERENCED_PARAMETER(lpOutboundDisconnectData);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    return VIOSockShutdown(s, SD_SEND, lpErrno);
}

int WSPAPI VIOSockSendTo(_In_ SOCKET s,
                         _In_reads_(dwBufferCount) LPWSABUF lpBuffers,
                         _In_ DWORD dwBufferCount,
                         _Out_opt_ LPDWORD lpNumberOfBytesSent,
                         _In_ DWORD dwFlags,
                         _In_reads_bytes_opt_(iTolen) const struct sockaddr FAR *lpTo,
                         _In_ int iTolen,
                         _Inout_opt_ LPWSAOVERLAPPED lpOverlapped,
                         _In_opt_ LPWSAOVERLAPPED_COMPLETION_ROUTINE lpCompletionRoutine,
                         _In_opt_ LPWSATHREADID lpThreadId,
                         _Out_ LPINT lpErrno)
{
    UNREFERENCED_PARAMETER(lpTo);
    UNREFERENCED_PARAMETER(iTolen);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    return VIOSockSend(s,
                       lpBuffers,
                       dwBufferCount,
                       lpNumberOfBytesSent,
                       dwFlags,
                       lpOverlapped,
                       lpCompletionRoutine,
                       lpThreadId,
                       lpErrno);
}

int WSPAPI VIOSockSetSockOpt(_In_ SOCKET s,
                             _In_ int level,
                             _In_ int optname,
                             _In_reads_bytes_(optlen) const char FAR *optval,
                             _In_ int optlen,
                             _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;
    VIRTIO_VSOCK_OPT Opt = {0};

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (!optlen)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid optlen\n");
        return WSP_ERROR(WSAEFAULT);
    }

    if (!optval)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid optval\n");
        return WSP_ERROR(WSAEFAULT);
    }

    Opt.level = level;
    Opt.optname = optname;
    Opt.optval = (ULONGLONG)optval;
    Opt.optlen = optlen;

    if (!VIOSockDeviceControl(s, IOCTL_SOCKET_SET_SOCK_OPT, &Opt, sizeof(Opt), NULL, 0, NULL, lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

int WSPAPI VIOSockShutdown(_In_ SOCKET s, _In_ int how, _Out_ LPINT lpErrno)
{
    int iRes = ERROR_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, socket: %p\n", __FUNCTION__, (PVOID)s);

    if (!VIOSockDeviceControl(s, IOCTL_SOCKET_SHUTDOWN, &how, (DWORD)sizeof(how), NULL, 0, NULL, lpErrno))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockDeviceControl failed: %d\n", *lpErrno);
        iRes = SOCKET_ERROR;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return iRes;
}

_Must_inspect_result_ SOCKET WSPAPI VIOSockSocket(_In_ int af,
                                                  _In_ int type,
                                                  _In_ int protocol,
                                                  _In_opt_ LPWSAPROTOCOL_INFOW lpProtocolInfo,
                                                  _In_ GROUP g,
                                                  _In_ DWORD dwFlags,
                                                  _Out_ LPINT lpErrno)
{
    SOCKET s;
    HANDLE hFile;
    VIRTIO_VSOCK_PARAMS SocketParams = {0};

    UNREFERENCED_PARAMETER(g);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, dwFlags: 0x%08x\n", __FUNCTION__, dwFlags);

    // Duplicate-socket recovery path: source process called VIOSockDuplicateSocket and
    // shipped the protocol info to us; the duplicated handle is stashed in dwProviderReserved.
    if (lpProtocolInfo && lpProtocolInfo->dwProviderReserved != 0)
    {
        hFile = (HANDLE)(ULONG_PTR)lpProtocolInfo->dwProviderReserved;
        s = g_UpcallTable.lpWPUModifyIFSHandle(g_ProtocolInfo.dwCatalogEntryId, (SOCKET)hFile, lpErrno);
        if (INVALID_SOCKET == s)
        {
            CloseHandle(hFile);
            TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "WPUModifyIFSHandle failed: %u\n", *lpErrno);
        }
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s (from dup): %p\n", __FUNCTION__, (PVOID)s);
        return s;
    }

    if (af != AF_VSOCK)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Invalid AF!\n");
        *lpErrno = WSAEAFNOSUPPORT;
        return INVALID_SOCKET;
    }

    if (protocol != 0)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Unsupported protocol\n");
        *lpErrno = WSAEPROTONOSUPPORT;
        return INVALID_SOCKET;
    }

    if (type == SOCK_STREAM)
    {
        SocketParams.Type = VIRTIO_VSOCK_TYPE_STREAM;
    }
    else
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Unsupported socket type\n");
        *lpErrno = WSAESOCKTNOSUPPORT;
        return INVALID_SOCKET;
    }

    hFile = VIOSockCreateFile(&SocketParams, !(dwFlags & WSA_FLAG_OVERLAPPED), lpErrno);
    if (INVALID_HANDLE_VALUE == hFile)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockCreateFile failed: %u\n", *lpErrno);
        return INVALID_SOCKET;
    }

    s = g_UpcallTable.lpWPUModifyIFSHandle(g_ProtocolInfo.dwCatalogEntryId, (SOCKET)hFile, lpErrno);
    if (INVALID_SOCKET == s)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "g_UpcallTable.lpWPUModifyIFSHandle failed: %u\n", *lpErrno);
        CloseHandle(hFile);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
    return s;
}

int WSPAPI VIOSockStringToAddress(_In_ LPWSTR AddressString,
                                  _In_ INT AddressFamily,
                                  _In_opt_ LPWSAPROTOCOL_INFOW lpProtocolInfo,
                                  _Out_writes_bytes_to_(*lpAddressLength, *lpAddressLength) LPSOCKADDR lpAddress,
                                  _Inout_ LPINT lpAddressLength,
                                  _Out_ LPINT lpErrno)
{
    PSOCKADDR_VM pAddr;
    LPWSTR endptr;
    unsigned long cid, port;

    UNREFERENCED_PARAMETER(lpProtocolInfo);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    if (!AddressString || !lpAddress || !lpAddressLength)
    {
        return WSP_ERROR(WSAEINVAL);
    }

    if (AddressFamily != AF_VSOCK && AddressFamily != AF_UNSPEC)
    {
        return WSP_ERROR(WSAEINVAL);
    }

    if (*lpAddressLength < (INT)sizeof(SOCKADDR_VM))
    {
        *lpAddressLength = sizeof(SOCKADDR_VM);
        return WSP_ERROR(WSAEFAULT);
    }

    cid = wcstoul(AddressString, &endptr, 10);
    if (endptr == AddressString || *endptr != L':')
    {
        return WSP_ERROR(WSAEINVAL);
    }

    AddressString = endptr + 1;
    port = wcstoul(AddressString, &endptr, 10);
    if (endptr == AddressString || *endptr != L'\0')
    {
        return WSP_ERROR(WSAEINVAL);
    }

    pAddr = (PSOCKADDR_VM)lpAddress;
    RtlZeroMemory(pAddr, sizeof(*pAddr));
    pAddr->svm_family = AF_VSOCK;
    pAddr->svm_cid = (UINT)cid;
    pAddr->svm_port = (UINT)port;
    *lpAddressLength = sizeof(SOCKADDR_VM);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s: %u:%u\n", __FUNCTION__, (UINT)cid, (UINT)port);
    return ERROR_SUCCESS;
}
