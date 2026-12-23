/*
 * Socket object functions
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
#include "viosock.h"

#if defined(EVENT_TRACING)
#include "Socket.tmh"
#endif

NTSTATUS
VIOSockBind(IN WDFREQUEST Request);

NTSTATUS
VIOSockConnect(IN WDFREQUEST Request);

NTSTATUS
VIOSockShutdown(IN WDFREQUEST Request);

NTSTATUS
VIOSockListen(IN WDFREQUEST Request);

NTSTATUS
VIOSockEnumNetEvents(IN WDFREQUEST Request, OUT size_t *pLength);

NTSTATUS
VIOSockEventSelect(IN WDFREQUEST Request);

NTSTATUS
VIOSockGetPeerName(IN WDFREQUEST Request, OUT size_t *pLength);

NTSTATUS
VIOSockGetSockName(IN WDFREQUEST Request, OUT size_t *pLength);

NTSTATUS
VIOSockGetSockOpt(IN WDFREQUEST Request, OUT size_t *pLength);

NTSTATUS
VIOSockSetSockOpt(IN WDFREQUEST Request);

NTSTATUS
VIOSockIoctl(IN WDFREQUEST Request, OUT size_t *pLength);

typedef struct _VIOSOCK_PENDED_CONTEXT
{
    WDFSOCKET ParentSocket;
    VIOSOCK_TIMER_ENTRY TimerEntry;
} VIOSOCK_PENDED_CONTEXT, *PVIOSOCK_PENDED_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(VIOSOCK_PENDED_CONTEXT, GetRequestPendedContext);

EVT_WDF_REQUEST_CANCEL VIOSockPendedRequestCancel;
EVT_WDF_TIMER VIOSockPendedTimerFunc;

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, VIOSockBoundListInit)
#pragma alloc_text(PAGE, VIOSockConnectedListInit)

#pragma alloc_text(PAGE, VIOSockEvtFileCleanup)

#pragma alloc_text(PAGE, VIOSockBind)
#pragma alloc_text(PAGE, VIOSockConnect)
#pragma alloc_text(PAGE, VIOSockShutdown)
#pragma alloc_text(PAGE, VIOSockListen)
#pragma alloc_text(PAGE, VIOSockEnumNetEvents)
#pragma alloc_text(PAGE, VIOSockEventSelect)
#pragma alloc_text(PAGE, VIOSockGetPeerName)
#pragma alloc_text(PAGE, VIOSockGetSockName)
#pragma alloc_text(PAGE, VIOSockGetSockOpt)
#pragma alloc_text(PAGE, VIOSockSetSockOpt)
#pragma alloc_text(PAGE, VIOSockIoctl)
#pragma alloc_text(PAGE, VIOSockCreate)

#pragma alloc_text(PAGE, VIOSockDeviceControl)
#pragma alloc_text(PAGE, VIOSockDeferAccept)
#endif

//////////////////////////////////////////////////////////////////////////

_Requires_lock_not_held_(pSocket->RxLock) __declspec(noinline) NTSTATUS VIOSockPendedRequestGetLocked(
                                                                                                    IN PSOCKET_CONTEXT pSocket,
                                                                                                    OUT WDFREQUEST *Request)
{
    NTSTATUS status;

    WdfSpinLockAcquire(pSocket->RxLock);
    status = VIOSockPendedRequestGet(pSocket, Request);
    WdfSpinLockRelease(pSocket->RxLock);

    return status;
}

_Requires_lock_not_held_(pSocket->RxLock) NTSTATUS VIOSockPendedRequestSetLocked(IN PSOCKET_CONTEXT pSocket,
                                                                                 IN WDFREQUEST Request,
                                                                                 IN LONGLONG Deadline)
{
    NTSTATUS status;

    WdfSpinLockAcquire(pSocket->RxLock);
    status = VIOSockPendedRequestSet(pSocket, Request, Deadline);
    WdfSpinLockRelease(pSocket->RxLock);

    return status;
}

_Requires_lock_not_held_(pSocket->RxLock) NTSTATUS VIOSockPendedRequestSetResumeLocked(IN PSOCKET_CONTEXT pSocket,
                                                                                       IN WDFREQUEST Request)
{
    NTSTATUS status;

    WdfSpinLockAcquire(pSocket->RxLock);
    status = VIOSockPendedRequestSetResume(pSocket, Request);
    WdfSpinLockRelease(pSocket->RxLock);

    return status;
}

NTSTATUS
VIOSockBoundListInit(IN WDFDEVICE hDevice)
{
    NTSTATUS status;
    PDEVICE_CONTEXT pContext = GetDeviceContext(hDevice);
    WDF_OBJECT_ATTRIBUTES collectionAttributes;

    PAGED_CODE();

    // Create collection for socket objects
    WDF_OBJECT_ATTRIBUTES_INIT(&collectionAttributes);
    collectionAttributes.ParentObject = hDevice;

    status = WdfCollectionCreate(&collectionAttributes, &pContext->BoundList);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "WdfCollectionCreate failed - 0x%x\n", status);
    }
    else
    {
        WDF_OBJECT_ATTRIBUTES lockAttributes;

        WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
        lockAttributes.ParentObject = hDevice;
        status = WdfSpinLockCreate(&lockAttributes, &pContext->BoundLock);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "WdfSpinLockCreate failed - 0x%x\n", status);
        }
    }
    return status;
}

_Requires_lock_held_(pContext->BoundLock) static NTSTATUS VIOSockBoundInsert(IN PDEVICE_CONTEXT pContext,
                                                                             IN PSOCKET_CONTEXT pSocket,
                                                                             IN ULONG32 svm_port)
{
    NTSTATUS status;

    // Cleanup sets SOCK_CLEANUP before VIOSockBoundRemove takes BoundLock, so a
    // socket inserted here is either seen as SOCK_BOUND there or refused here.
    if (VIOSockIsFlag(pSocket, SOCK_CLEANUP))
    {
        return STATUS_INVALID_HANDLE;
    }

    // IOCTLs are parallel: a concurrent bind/autobind on this socket may have won
    if (VIOSockIsFlag(pSocket, SOCK_BOUND))
    {
        return STATUS_INVALID_PARAMETER;
    }

    pSocket->src_port = svm_port;
    status = WdfCollectionAdd(pContext->BoundList, pSocket->ThisSocket);
    if (NT_SUCCESS(status))
    {
        VIOSockSetFlag(pSocket, SOCK_BOUND);
    }

    return status;
}

NTSTATUS
VIOSockBoundAdd(IN PSOCKET_CONTEXT pSocket, IN ULONG32 svm_port)
{
    PDEVICE_CONTEXT pContext = GetDeviceContextFromSocket(pSocket);
    static ULONG32 uSvmPort;
    ULONG uSeed = (ULONG)(ULONG_PTR)pSocket;
    NTSTATUS status = STATUS_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    if (svm_port == VMADDR_PORT_ANY)
    {
        BOOLEAN bFound = FALSE;
        ULONG i;

        for (i = 0; i < MAX_PORT_RETRIES; ++i)
        {
            if (!uSvmPort)
            {
                uSvmPort = RtlRandomEx((PULONG)&uSeed);
            }

            if (uSvmPort == VMADDR_PORT_ANY)
            {
                uSvmPort = 0;
                continue;
            }

            if (uSvmPort <= LAST_RESERVED_PORT)
            {
                uSvmPort += LAST_RESERVED_PORT + 1;
            }

            svm_port = uSvmPort++;

            WdfSpinLockAcquire(pContext->BoundLock);
            if (!VIOSockBoundFindByPort(pContext, svm_port))
            {
                bFound = TRUE;
                status = VIOSockBoundInsert(pContext, pSocket, svm_port);
            }
            WdfSpinLockRelease(pContext->BoundLock);

            if (bFound)
            {
                break;
            }
        }

        if (!bFound)
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "No ports available\n");
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    else
    {
        WdfSpinLockAcquire(pContext->BoundLock);
        if (VIOSockBoundFindByPort(pContext, svm_port))
        {
            TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Local port %u is already in use\n", svm_port);
            status = STATUS_ADDRESS_ALREADY_ASSOCIATED;
        }
        else
        {
            status = VIOSockBoundInsert(pContext, pSocket, svm_port);
        }
        WdfSpinLockRelease(pContext->BoundLock);
    }

    return status;
}

__inline VOID VIOSockBoundRemove(IN PSOCKET_CONTEXT pSocket)
{
    PDEVICE_CONTEXT pContext = GetDeviceContextFromSocket(pSocket);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    WdfSpinLockAcquire(pContext->BoundLock);
    if (VIOSockResetFlag(pSocket, SOCK_BOUND))
    {
        WdfCollectionRemove(pContext->BoundList, pSocket->ThisSocket);
    }
    WdfSpinLockRelease(pContext->BoundLock);
}

typedef BOOLEAN (*PSOCKET_CALLBACK)(IN PSOCKET_CONTEXT pSocket, IN PVOID pCallbackContext);

_Requires_lock_held_(pContext->BoundLock) PSOCKET_CONTEXT VIOSockBoundEnum(IN PDEVICE_CONTEXT pContext,
                                                                           IN PSOCKET_CALLBACK pEnumCallback,
                                                                           IN PVOID pCallbackContext)
{
    PSOCKET_CONTEXT pSocket = NULL;
    ULONG i, ItemCount;

    ItemCount = WdfCollectionGetCount(pContext->BoundList);
    for (i = 0; i < ItemCount; ++i)
    {
        PSOCKET_CONTEXT pCurrentSocket = GetSocketContext(WdfCollectionGetItem(pContext->BoundList, i));

        if (pEnumCallback(pCurrentSocket, pCallbackContext))
        {
            pSocket = pCurrentSocket;
            break;
        }
    }

    return pSocket;
}

static BOOLEAN VIOSockBoundFindByPortCallback(IN PSOCKET_CONTEXT pSocket, IN PVOID pCallbackContext)
{
    return pSocket->src_port == (ULONG32)(ULONG_PTR)pCallbackContext;
}

_Requires_lock_not_held_(pContext->BoundLock) PSOCKET_CONTEXT VIOSockBoundFindByPortLockedReferenced(
                                                                                                    IN PDEVICE_CONTEXT pContext,
                                                                                                    IN ULONG32 ulSrcPort)
{
    PSOCKET_CONTEXT pSocket;

    WdfSpinLockAcquire(pContext->BoundLock);
    pSocket = VIOSockBoundEnum(pContext, VIOSockBoundFindByPortCallback, (PVOID)ulSrcPort);
    if (pSocket)
    {
        VIOSockSocketObjectReference(pSocket);
    }
    WdfSpinLockRelease(pContext->BoundLock);

    return pSocket;
}

_Requires_lock_held_(pContext->BoundLock) PSOCKET_CONTEXT VIOSockBoundFindByPort(IN PDEVICE_CONTEXT pContext,
                                                                                 IN ULONG32 ulSrcPort)
{
    return VIOSockBoundEnum(pContext, VIOSockBoundFindByPortCallback, (PVOID)ulSrcPort);
}

NTSTATUS
VIOSockConnectedListInit(IN WDFDEVICE hDevice)
{
    NTSTATUS status;
    PDEVICE_CONTEXT pContext = GetDeviceContext(hDevice);
    WDF_OBJECT_ATTRIBUTES collectionAttributes;

    PAGED_CODE();

    // Create collection for socket objects
    WDF_OBJECT_ATTRIBUTES_INIT(&collectionAttributes);
    collectionAttributes.ParentObject = hDevice;

    status = WdfCollectionCreate(&collectionAttributes, &pContext->ConnectedList);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "WdfCollectionCreate failed - 0x%x\n", status);
    }
    else
    {
        WDF_OBJECT_ATTRIBUTES lockAttributes;

        WDF_OBJECT_ATTRIBUTES_INIT(&lockAttributes);
        lockAttributes.ParentObject = hDevice;
        status = WdfSpinLockCreate(&lockAttributes, &pContext->ConnectedLock);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_INIT, "WdfSpinLockCreate failed - 0x%x\n", status);
        }
    }

    return status;
}

__inline NTSTATUS VIOSockConnectedAdd(IN PSOCKET_CONTEXT pSocket)
{
    PDEVICE_CONTEXT pContext = GetDeviceContextFromSocket(pSocket);
    NTSTATUS status;

    WdfSpinLockAcquire(pContext->ConnectedLock);
    // Reject a connect/accept that raced a transport reset: it captured an older
    // ResetGeneration, so it would become a lost CONNECTED entry past the reset
    // drain (which bumps the generation under this same lock). Loopback does not
    // ride the transport, so a reset never invalidates it.
    if (!IsLoopbackSocket(pSocket) && pSocket->ConnectGeneration != pContext->ResetGeneration)
    {
        TraceEvents(TRACE_LEVEL_WARNING,
                    DBG_SOCKET,
                    "Socket %d: transport reset raced connect (gen %u != %u), failing\n",
                    pSocket->SocketId,
                    pSocket->ConnectGeneration,
                    pContext->ResetGeneration);
        status = STATUS_CONNECTION_RESET;
    }
    else
    {
        status = WdfCollectionAdd(pContext->ConnectedList, pSocket->ThisSocket);
        if (NT_SUCCESS(status))
        {
            pSocket->InConnectedList = TRUE;
            VIOSockSetFlag(pSocket, SOCK_PEER_KNOWN);
        }
    }
    WdfSpinLockRelease(pContext->ConnectedLock);
    return status;
}

__inline VOID VIOSockConnectedRemove(IN PSOCKET_CONTEXT pSocket)
{
    PDEVICE_CONTEXT pContext = GetDeviceContextFromSocket(pSocket);

    WdfSpinLockAcquire(pContext->ConnectedLock);
    // a transport reset may have removed it already; a second remove trips the WDF verifier
    if (pSocket->InConnectedList)
    {
        WdfCollectionRemove(pContext->ConnectedList, pSocket->ThisSocket);
        pSocket->InConnectedList = FALSE;
    }
    WdfSpinLockRelease(pContext->ConnectedLock);
}

_Requires_lock_held_(pContext->ConnectedLock) PSOCKET_CONTEXT VIOSockConnectedEnum(IN PDEVICE_CONTEXT pContext,
                                                                                   IN PSOCKET_CALLBACK pEnumCallback,
                                                                                   IN PVOID pCallbackContext)
{
    PSOCKET_CONTEXT pSocket = NULL;
    ULONG i, ItemCount;

    ItemCount = WdfCollectionGetCount(pContext->ConnectedList);
    for (i = 0; i < ItemCount; ++i)
    {
        PSOCKET_CONTEXT pCurrentSocket = GetSocketContext(WdfCollectionGetItem(pContext->ConnectedList, i));

        if (pEnumCallback(pCurrentSocket, pCallbackContext))
        {
            pSocket = pCurrentSocket;
            break;
        }
    }

    return pSocket;
}

static BOOLEAN VIOSockConnectedFindByRxPktCallback(IN PSOCKET_CONTEXT pSocket, IN PVOID pCallbackContext)
{
    PVIRTIO_VSOCK_HDR pPkt = (PVIRTIO_VSOCK_HDR)pCallbackContext;
    return (pPkt->src_cid == pSocket->dst_cid && pPkt->src_port == pSocket->dst_port &&
            pPkt->dst_port == pSocket->src_port);
}

_Requires_lock_not_held_(pContext->ConnectedLock) PSOCKET_CONTEXT VIOSockConnectedFindByRxPktLockedReferenced(
                                                                                                    IN PDEVICE_CONTEXT pContext,
                                                                                                    IN PVIRTIO_VSOCK_HDR pPkt)
{
    PSOCKET_CONTEXT pSocket;

    WdfSpinLockAcquire(pContext->ConnectedLock);
    pSocket = VIOSockConnectedEnum(pContext, VIOSockConnectedFindByRxPktCallback, pPkt);
    if (pSocket)
    {
        VIOSockSocketObjectReference(pSocket);
    }
    WdfSpinLockRelease(pContext->ConnectedLock);

    return pSocket;
}

_Requires_lock_held_(pSocket->StateLock) static BOOLEAN VIOSockStateTransitionValid(IN PSOCKET_CONTEXT pSocket,
                                                                                    IN VIOSOCK_STATE PrevState,
                                                                                    IN VIOSOCK_STATE NewState)
{
    if (PrevState == NewState)
    {
        return TRUE;
    }

    switch (NewState)
    {
        case VIOSOCK_STATE_CLOSE:
            return TRUE;

        case VIOSOCK_STATE_CONNECTING:
        case VIOSOCK_STATE_LISTEN:
            // The cleanup sets SOCK_CLEANUP before it takes this lock to close the socket
            return PrevState == VIOSOCK_STATE_CLOSE && !VIOSockIsFlag(pSocket, SOCK_CLEANUP);

        case VIOSOCK_STATE_CONNECTED:
            return PrevState == VIOSOCK_STATE_CONNECTING;

        case VIOSOCK_STATE_CLOSING:
            return PrevState == VIOSOCK_STATE_CONNECTED;

        default:
            return FALSE;
    }
}

// A refused transition leaves the state as is: the caller acted on a stale state read and lost a race
_Requires_lock_held_(pSocket->StateLock) VIOSOCK_STATE VIOSockStateSet(IN PSOCKET_CONTEXT pSocket,
                                                                       IN VIOSOCK_STATE NewState)
{
    VIOSOCK_STATE PrevState = VIOSockStateGet(pSocket);

    if (!VIOSockStateTransitionValid(pSocket, PrevState, NewState))
    {
        TraceEvents(TRACE_LEVEL_WARNING,
                    DBG_SOCKET,
                    "Socket %d, %!State! --> %!State! refused\n",
                    pSocket->SocketId,
                    PrevState,
                    NewState);
        return PrevState;
    }

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_SOCKET,
                "Socket %d, %!State! --> %!State!\n",
                pSocket->SocketId,
                PrevState,
                NewState);

    // Full barrier for lock-free readers: fields set before the transition are visible with the new state
    InterlockedExchange((PLONG)&pSocket->State, NewState);

    // Keep the connected list in sync with the socket state: a socket is a member
    // iff its state is CONNECTED. It is added on entry to CONNECTED and removed as
    // soon as it leaves CONNECTED (peer close -> CLOSING, or reset/abort/app-close
    // -> CLOSE). Removing on CLOSING - not only on CLOSE - stops a dying socket
    // from shadowing a new connect() that reuses the same 4-tuple: the OP_REQUEST
    // would otherwise be matched to it and dropped instead of reaching the listener.
    // Loopback sockets are members too: loopback packets are routed to their
    // receiving socket through this list, like wire ones. The transport-reset
    // consumer filters loopback out at its own callsite.
    if (PrevState != NewState)
    {
        switch (NewState)
        {
            case VIOSOCK_STATE_CONNECTED:
                if (!NT_SUCCESS(VIOSockConnectedAdd(pSocket)))
                {
                    // Add refused (a transport reset raced this connect/accept, or
                    // OOM): do not leave a CONNECTED socket that is not in the list.
                    // The caller sees State != CONNECTED and fails the connect.
                    TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "VIOSockConnectedAdd refused; socket -> CLOSE\n");
                    InterlockedExchange((PLONG)&pSocket->State, VIOSOCK_STATE_CLOSE);
                }
                break;

            case VIOSOCK_STATE_CLOSING:
            case VIOSOCK_STATE_CLOSE:
                if (PrevState == VIOSOCK_STATE_CONNECTED)
                {
                    VIOSockConnectedRemove(pSocket);
                }
                break;

            default:
                break;
        }
    }

    return PrevState;
}

_Requires_lock_not_held_(pSocket->StateLock) VIOSOCK_STATE VIOSockStateSetLocked(IN PSOCKET_CONTEXT pSocket,
                                                                                 IN VIOSOCK_STATE NewState)
{
    VIOSOCK_STATE PrevState;

    WdfSpinLockAcquire(pSocket->StateLock);
    PrevState = VIOSockStateSet(pSocket, NewState);
    WdfSpinLockRelease(pSocket->StateLock);

    return PrevState;
}

__inline BOOLEAN VIOSockIsBound(IN PSOCKET_CONTEXT pSocket)
{
    return pSocket->src_port != VMADDR_PORT_ANY;
}

//////////////////////////////////////////////////////////////////////////
_Requires_lock_held_(pSocket->RxLock) static VOID VIOSockPendedRequestCleanup(PSOCKET_CONTEXT pSocket,
                                                                              PVIOSOCK_PENDED_CONTEXT pRequest)
{
    if (VIOSockTimerEntryIsSet(&pRequest->TimerEntry))
    {
        VIOSockTimerDeref(&pSocket->PendedTimer, TRUE);
    }
    pSocket->PendedRequest = WDF_NO_HANDLE;
    VIOSockSocketObjectDereference(pSocket);
}

static VOID VIOSockPendedRequestCancel(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pSocket;
    PVIOSOCK_PENDED_CONTEXT pRequest = GetRequestPendedContext(Request);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, Request: %p\n", __FUNCTION__, Request);

    ASSERT(pRequest->ParentSocket);
    pSocket = GetSocketContext(pRequest->ParentSocket);
    ASSERT(pSocket->PendedRequest == Request);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "Socket %d\n", pSocket->SocketId);

    WdfSpinLockAcquire(pSocket->RxLock);
    VIOSockPendedRequestCleanup(pSocket, pRequest);
    WdfSpinLockRelease(pSocket->RxLock);

    WdfRequestComplete(Request, STATUS_CANCELLED);
}

VOID VIOSockPendedTimerFunc(WDFTIMER Timer)
{
    PSOCKET_CONTEXT pSocket = GetSocketContext(WdfTimerGetParentObject(Timer));
    WDFREQUEST PendedRequest;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    //     ASSERT(VIOSockStateGet(pSocket) == VIOSOCK_STATE_CONNECTING);

    if (NT_SUCCESS(VIOSockPendedRequestGetLocked(pSocket, &PendedRequest)) && PendedRequest != WDF_NO_HANDLE)
    {
        WdfRequestComplete(PendedRequest, STATUS_IO_TIMEOUT);
        //        VIOSockTxCancel(GetDeviceContextFromSocket(pSocket), pSocket, STATUS_IO_TIMEOUT);
    }
}

_Requires_lock_held_(pSocket->RxLock) NTSTATUS VIOSockPendedRequestSet(IN PSOCKET_CONTEXT pSocket,
                                                                       IN WDFREQUEST Request,
                                                                       IN LONGLONG Deadline)
{
    NTSTATUS status;
    PSOCKET_CONTEXT pRequestSocket = GetSocketContextFromRequest(Request);
    PVIOSOCK_PENDED_CONTEXT pRequest = GetRequestPendedContext(Request);

    TraceEvents(TRACE_LEVEL_VERBOSE,
                DBG_SOCKET,
                "--> %s, Socket %d, Request %p\n",
                __FUNCTION__,
                pSocket->SocketId,
                Request);

    ASSERT(pSocket && pRequestSocket);
    ASSERT(pSocket->PendedRequest == WDF_NO_HANDLE);

    // Under RxLock: the cleanup cancels the pended request after setting the flag, so fail a late one alike
    if (VIOSockIsFlag(pSocket, SOCK_CLEANUP))
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Pend on closing socket %d\n", pSocket->SocketId);
        return STATUS_CANCELLED;
    }

    if (!pRequest)
    {
        WDF_OBJECT_ATTRIBUTES attributes;

        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, VIOSOCK_PENDED_CONTEXT);
        status = WdfObjectAllocateContext(Request, &attributes, &pRequest);

        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "WdfObjectAllocateContext failed: 0x%x\n", status);
            return status;
        }

        // store parent socket handle
        VIOSockTimerEntryInit(&pRequest->TimerEntry);
    }

    if (!Deadline)
    {
        ASSERT(VIOSockTimerEntryIsSet(&pRequest->TimerEntry));
        Deadline = pRequest->TimerEntry.Deadline;
    }

    if (VIOSockTimerDeadlineIsExpired(Deadline))
    {
        return STATUS_IO_TIMEOUT;
    }

    // The cancel routine takes the socket's RxLock, which lives as long as the socket object
    VIOSockSocketObjectReference(pSocket);
    pRequest->ParentSocket = pSocket->ThisSocket;
    pSocket->PendedRequest = Request;

    status = WdfRequestMarkCancelableEx(pSocket->PendedRequest, VIOSockPendedRequestCancel);
    if (!NT_SUCCESS(status))
    {
        ASSERT(status == STATUS_CANCELLED);
        // No timer reference yet: the timer starts below, and a resumed request's was dropped by the Get
        pSocket->PendedRequest = WDF_NO_HANDLE;
        VIOSockSocketObjectDereference(pSocket);

        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Pended request canceled: 0x%x\n", status);
    }
    else if (Deadline != MAXLONGLONG)
    {
        VIOSockTimerStartDeadline(&pSocket->PendedTimer, &pRequest->TimerEntry, Deadline);
    }

    return status;
}

_Requires_lock_held_(pSocket->RxLock) NTSTATUS VIOSockPendedRequestGet(IN PSOCKET_CONTEXT pSocket,
                                                                       OUT WDFREQUEST *Request)
{
    NTSTATUS status = STATUS_SUCCESS;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, Socket %d\n", __FUNCTION__, pSocket->SocketId);

    *Request = pSocket->PendedRequest;
    if (*Request != WDF_NO_HANDLE)
    {
        status = WdfRequestUnmarkCancelable(*Request);
        if (!NT_SUCCESS(status))
        {
            ASSERT(status == STATUS_CANCELLED && pSocket->PendedRequest == WDF_NO_HANDLE);
            *Request = WDF_NO_HANDLE; // do not complete canceled request
            status = STATUS_CANCELLED;
            TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Pended request canceled\n");
        }
        else
        {
            PVIOSOCK_PENDED_CONTEXT pRequest = GetRequestPendedContext(*Request);

            ASSERT(pRequest->ParentSocket == pSocket->ThisSocket);
            VIOSockPendedRequestCleanup(pSocket, pRequest);
        }
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, pended request: %p\n", __FUNCTION__, *Request);

    return status;
}

//////////////////////////////////////////////////////////////////////////
_IRQL_requires_max_(DISPATCH_LEVEL) static VOID VIOSockSocketAbort(IN PSOCKET_CONTEXT pSocket);

_Requires_lock_not_held_(pSocket->StateLock) static VOID VIOSockEventRegister(IN PSOCKET_CONTEXT pSocket,
                                                                              IN LONG lNetworkEvents,
                                                                              IN PKEVENT pEvent);

_IRQL_requires_max_(DISPATCH_LEVEL) static NTSTATUS VIOSockStreamSocketInit(IN PSOCKET_CONTEXT pSocket);

static PSOCKET_CONTEXT VIOSockAcceptCreateChild(IN PSOCKET_CONTEXT pListenSocket, IN PVIRTIO_VSOCK_HDR pPkt)
{
    PDEVICE_CONTEXT pContext = GetDeviceContextFromSocket(pListenSocket);
    PSOCKET_CONTEXT pChild;

    if (!NT_SUCCESS(VIOSockSocketObjectCreate(pListenSocket->Device, &pChild)))
    {
        return NULL;
    }

    pChild->type = pListenSocket->type;
    if (!NT_SUCCESS(VIOSockStreamSocketInit(pChild)))
    {
        VIOSockSocketObjectDelete(pChild);
        return NULL;
    }

    // CONNECTING without SOCK_CONNECT until the RESPONSE is sent. Without a file it cannot
    // connect() again, so a child reset to CLOSE never comes back
    pChild->State = VIOSOCK_STATE_CONNECTING;
    pChild->src_port = pListenSocket->src_port;
    pChild->dst_cid = (ULONG32)pPkt->src_cid;
    pChild->dst_port = pPkt->src_port;
    pChild->peer_buf_alloc = pPkt->buf_alloc;
    pChild->peer_fwd_cnt = pPkt->fwd_cnt;
    // The connection is born now, so a later transport reset makes it stale
    pChild->ConnectGeneration = pContext->ResetGeneration;

    pChild->ConnectTimeout = pListenSocket->ConnectTimeout;
    pChild->BufferMinSize = pListenSocket->BufferMinSize;
    pChild->BufferMaxSize = pListenSocket->BufferMaxSize;
    pChild->buf_alloc = pListenSocket->buf_alloc;

    if (VIOSockIsFlag(pListenSocket, SOCK_CONDITIONAL_ACCEPT))
    {
        VIOSockSetFlag(pChild, SOCK_CONDITIONAL_ACCEPT);
    }

    if (VIOSockIsLocalCid(pChild->dst_cid, pContext->Config.guest_cid))
    {
        VIOSockSetFlag(pChild, SOCK_LOOPBACK);
    }

    return pChild;
}

// From CONNECTED on the Rx path finds the child, so the peer may send data before the accept
_Requires_lock_not_held_(pChild->StateLock) static BOOLEAN VIOSockAcceptEstablish(IN PSOCKET_CONTEXT pChild)
{
    BOOLEAN bConnected;

    WdfSpinLockAcquire(pChild->StateLock);
    VIOSockStateSet(pChild, VIOSOCK_STATE_CONNECTED);
    bConnected = (VIOSockStateGet(pChild) == VIOSOCK_STATE_CONNECTED);
    WdfSpinLockRelease(pChild->StateLock);

    if (!bConnected)
    {
        return FALSE; // a transport reset raced the connection
    }

    VIOSockSendResponse(pChild);
    return TRUE;
}

// A child that will never be accepted; a connection still alive gets a reset
static VOID VIOSockAcceptDrop(IN PSOCKET_CONTEXT pChild)
{
    VIOSockSocketAbort(pChild);
    VIOSockSocketObjectDelete(pChild);
}

_Requires_lock_held_(pListenSocket->RxLock) static VOID VIOSockAcceptUnlink(IN PSOCKET_CONTEXT pListenSocket,
                                                                            IN PSOCKET_CONTEXT pChild)
{
    RemoveEntryList(&pChild->AcceptLink);
    if (!VIOSockResetFlag(pChild, SOCK_ACCEPT_OFFERED))
    {
        InterlockedDecrement(&pListenSocket->AcceptReady);
    }
    InterlockedDecrement(&pListenSocket->AcceptCount);
}

_Requires_lock_held_(pListenSocket->RxLock) static PSOCKET_CONTEXT VIOSockAcceptFindOffered(IN PSOCKET_CONTEXT pListenSocket,
                                                                                            IN ULONG32 Sequence)
{
    PLIST_ENTRY pEntry;

    for (pEntry = pListenSocket->AcceptList.Flink; pEntry != &pListenSocket->AcceptList; pEntry = pEntry->Flink)
    {
        PSOCKET_CONTEXT pChild = CONTAINING_RECORD(pEntry, SOCKET_CONTEXT, AcceptLink);

        if ((ULONG32)pChild->SocketId == Sequence && VIOSockIsFlag(pChild, SOCK_ACCEPT_OFFERED))
        {
            return pChild;
        }
    }

    return NULL;
}

_Requires_lock_not_held_(pListenSocket->RxLock) VOID VIOSockAcceptRequest(IN PSOCKET_CONTEXT pListenSocket,
                                                                          IN PVIRTIO_VSOCK_HDR pPkt)
{
    PSOCKET_CONTEXT pChild = NULL;
    BOOLEAN bQueued = FALSE;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    if (InterlockedIncrement(&pListenSocket->AcceptCount) <= pListenSocket->Backlog)
    {
        pChild = VIOSockAcceptCreateChild(pListenSocket, pPkt);
    }
    else
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Accept list is full\n");
    }

    // A conditional-accept child stays CONNECTING until the app accepts it
    if (pChild && !VIOSockIsFlag(pChild, SOCK_CONDITIONAL_ACCEPT))
    {
        if (!VIOSockAcceptEstablish(pChild))
        {
            VIOSockAcceptDrop(pChild);
            pChild = NULL;
        }
    }

    if (pChild)
    {
        // The cleanup sets SOCK_CLEANUP before it detaches the list under this lock
        WdfSpinLockAcquire(pListenSocket->RxLock);
        if (VIOSockStateGet(pListenSocket) == VIOSOCK_STATE_LISTEN && !VIOSockIsFlag(pListenSocket, SOCK_CLEANUP))
        {
            InsertTailList(&pListenSocket->AcceptList, &pChild->AcceptLink);
            InterlockedIncrement(&pListenSocket->AcceptReady);
            bQueued = TRUE;
        }
        WdfSpinLockRelease(pListenSocket->RxLock);

        if (!bQueued)
        {
            VIOSockAcceptDrop(pChild);
        }
    }
    else
    {
        VIOSockSendResetNoSock(GetDeviceContextFromSocket(pListenSocket), pPkt);
    }

    if (!bQueued)
    {
        InterlockedDecrement(&pListenSocket->AcceptCount);
        return;
    }

    VIOSockEventSetBitLocked(pListenSocket, FD_ACCEPT_BIT, STATUS_SUCCESS);
    VIOSockAcceptProcessQueue(pListenSocket);
}

_Requires_lock_not_held_(pListenSocket->RxLock) VOID VIOSockAcceptReset(IN PSOCKET_CONTEXT pListenSocket,
                                                                        IN PVIRTIO_VSOCK_HDR pPkt)
{
    PSOCKET_CONTEXT pChild = NULL;
    PLIST_ENTRY pEntry;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    // A CONNECTED child is found through ConnectedList, so only a CONNECTING one gets here
    WdfSpinLockAcquire(pListenSocket->RxLock);
    for (pEntry = pListenSocket->AcceptList.Flink; pEntry != &pListenSocket->AcceptList; pEntry = pEntry->Flink)
    {
        PSOCKET_CONTEXT pCurrent = CONTAINING_RECORD(pEntry, SOCKET_CONTEXT, AcceptLink);

        if (VIOSockStateGet(pCurrent) == VIOSOCK_STATE_CONNECTING && pCurrent->dst_cid == pPkt->src_cid &&
            pCurrent->dst_port == pPkt->src_port)
        {
            VIOSockAcceptUnlink(pListenSocket, pCurrent);
            pChild = pCurrent;
            break;
        }
    }
    WdfSpinLockRelease(pListenSocket->RxLock);

    if (pChild)
    {
        VIOSockStateSetLocked(pChild, VIOSOCK_STATE_CLOSE); // the peer has reset it already
        VIOSockAcceptDrop(pChild);
    }
}

// The accepted socket takes the listener's settings as of the accept, as in Winsock
static VOID VIOSockAcceptInherit(IN PSOCKET_CONTEXT pChild, IN PSOCKET_CONTEXT pListenSocket)
{
    LONG lEventsMask;
    PKEVENT pEvent = NULL;

    if (VIOSockIsNonBlocking(pListenSocket))
    {
        VIOSockSetFlag(pChild, SOCK_NON_BLOCK);
    }

    if (VIOSockIsFlag(pListenSocket, SOCK_LINGER))
    {
        pChild->LingerTime = pListenSocket->LingerTime;
        VIOSockSetFlag(pChild, SOCK_LINGER);
    }

    WdfSpinLockAcquire(pListenSocket->StateLock);
    lEventsMask = ~FD_ACCEPT & pListenSocket->EventsMask;
    if (lEventsMask && pListenSocket->EventObject)
    {
        // Dropped by VIOSockFileObjectCleanup
        ObReferenceObject(pListenSocket->EventObject);
        pEvent = pListenSocket->EventObject;
    }
    WdfSpinLockRelease(pListenSocket->StateLock);

    if (lEventsMask)
    {
        // Registering re-records what already happened, e.g. data received before the accept
        VIOSockEventRegister(pChild, lEventsMask, pEvent);
    }
}

static NTSTATUS VIOSockAccept(IN PSOCKET_CONTEXT pListenSocket, IN ULONG32 Sequence, IN WDFFILEOBJECT File)
{
    PSOCKET_CONTEXT pChild;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, sequence: %u\n", __FUNCTION__, Sequence);

    if (VIOSockStateGet(pListenSocket) != VIOSOCK_STATE_LISTEN)
    {
        return STATUS_INVALID_PARAMETER;
    }

    WdfSpinLockAcquire(pListenSocket->RxLock);
    pChild = VIOSockAcceptFindOffered(pListenSocket, Sequence);
    if (pChild)
    {
        VIOSockAcceptUnlink(pListenSocket, pChild);
    }
    WdfSpinLockRelease(pListenSocket->RxLock);

    if (!pChild)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "No offered connection %u\n", Sequence);
        return STATUS_CONNECTION_ABORTED;
    }

    // A transport reset took the connection before the peer got a response: the lib waits for the next one
    if (VIOSockStateGet(pChild) == VIOSOCK_STATE_CONNECTING && !VIOSockAcceptEstablish(pChild))
    {
        VIOSockAcceptDrop(pChild);
        return STATUS_CONNECTION_ABORTED;
    }

    // The queue's owner reference passes to the file
    GetFileContext(File)->Socket = pChild;
    pChild->File = File;

    if (VIOSockStateGet(pChild) == VIOSOCK_STATE_CONNECTED)
    {
        VIOSockEventSetBitLocked(pChild, FD_WRITE_BIT, STATUS_SUCCESS);
    }
    // Last: the inherited event is signalled once, for everything recorded so far
    VIOSockAcceptInherit(pChild, pListenSocket);

    return STATUS_SUCCESS;
}

// The state check, the accept fields and LISTEN change at once: of concurrent listens one sets the
// socket up, the others only update the backlog, and the Rx path never sees a half-set listener
_Requires_lock_not_held_(pListenSocket->StateLock) static NTSTATUS VIOSockListenClaim(IN PSOCKET_CONTEXT pListenSocket,
                                                                                      IN int Backlog,
                                                                                      IN WDFQUEUE AcceptQueue)
{
    VIOSOCK_STATE State;
    NTSTATUS status = STATUS_SUCCESS;

    WdfSpinLockAcquire(pListenSocket->StateLock);

    State = VIOSockStateGet(pListenSocket);
    if (State == VIOSOCK_STATE_LISTEN)
    {
        pListenSocket->Backlog = Backlog;
    }
    else if (State != VIOSOCK_STATE_CLOSE)
    {
        status = STATUS_CONNECTION_ACTIVE;
    }
    else if (VIOSockIsFlag(pListenSocket, SOCK_CLEANUP)) // set before the cleanup takes this lock
    {
        status = STATUS_INVALID_HANDLE;
    }
    else
    {
        pListenSocket->Backlog = Backlog;
        InitializeListHead(&pListenSocket->AcceptList);
        pListenSocket->AcceptCount = 0;
        pListenSocket->AcceptReady = 0;
        pListenSocket->AcceptMatchInProgress = 0;
        pListenSocket->AcceptQueue = AcceptQueue;
        AcceptQueue = WDF_NO_HANDLE;

        VIOSockStateSet(pListenSocket, VIOSOCK_STATE_LISTEN);
    }

    WdfSpinLockRelease(pListenSocket->StateLock);

    if (AcceptQueue != WDF_NO_HANDLE) // the claim consumes the queue: one the socket did not take is dropped here
    {
        WdfObjectDelete(AcceptQueue);
    }

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_WARNING,
                    DBG_SOCKET,
                    "Socket %d, listen in state %!State!: 0x%x\n",
                    pListenSocket->SocketId,
                    State,
                    status);
    }

    return status;
}

_Requires_lock_not_held_(pListenSocket->StateLock) static NTSTATUS VIOSockListenSocketInit(IN PSOCKET_CONTEXT pListenSocket,
                                                                                           IN int Backlog)
{
    WDFDEVICE hDevice = pListenSocket->Device;
    WDF_IO_QUEUE_CONFIG queueConfig;
    WDF_OBJECT_ATTRIBUTES queueAttributes;
    WDFQUEUE AcceptQueue;
    NTSTATUS status;

    WDF_IO_QUEUE_CONFIG_INIT(&queueConfig, WdfIoQueueDispatchManual);

    // Power-managed: a parked WAIT_FOR_LISTEN is framework-owned, so it does not hold
    // the D0->Dx transition (no EvtIoStop needed - same rationale as the read queue).
    queueConfig.PowerManaged = WdfTrue;

    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttributes);
    queueAttributes.ParentObject = pListenSocket->ThisSocket;

    __analysis_assume(queueConfig.EvtIoStop != 0);
    status = WdfIoQueueCreate(hDevice, &queueConfig, &queueAttributes, &AcceptQueue);
    __analysis_assume(queueConfig.EvtIoStop == 0);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "WdfIoQueueCreate failed (Accept Queue): 0x%x\n", status);
        return status;
    }

    // The queue is made before the lock (PASSIVE only) and dropped if a concurrent listen won
    return VIOSockListenClaim(pListenSocket, Backlog, AcceptQueue);
}

static __inline BOOLEAN VIOSockAcceptDequeueAlreadyActive(IN PSOCKET_CONTEXT pListenSocket)
{
    return InterlockedIncrement(&pListenSocket->AcceptMatchInProgress) != 1;
}

// Re-arm the counter for another worker pass.
static __inline VOID VIOSockAcceptDequeueReset(IN PSOCKET_CONTEXT pListenSocket)
{
    InterlockedExchange(&pListenSocket->AcceptMatchInProgress, 1);
}

// Try to finish the worker by clearing 1->0. Returns FALSE when it cleared (the value
// was exactly 1, no bump arrived during the pass, so the worker may stop) and TRUE when
// a bump pushed the count past 1 during the pass (take another pass).
static __inline BOOLEAN VIOSockAcceptDequeueWorkArrived(IN PSOCKET_CONTEXT pListenSocket)
{
    return (BOOLEAN)(InterlockedCompareExchange(&pListenSocket->AcceptMatchInProgress, 0, 1) != 1);
}

// Hands the first child not offered yet to the first parked WAIT_FOR_LISTEN
static BOOLEAN VIOSockAcceptProcessNextRequest(IN PSOCKET_CONTEXT pListenSocket)
{
    WDFREQUEST Request = WDF_NO_HANDLE;
    PSOCKET_CONTEXT pChild = NULL;
    VIRTIO_VSOCK_LISTEN_RESPONSE Response = {0};
    PVIRTIO_VSOCK_LISTEN_RESPONSE pResponse;
    PLIST_ENTRY pEntry;
    NTSTATUS status;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    WdfSpinLockAcquire(pListenSocket->RxLock);
    for (pEntry = pListenSocket->AcceptList.Flink; pEntry != &pListenSocket->AcceptList; pEntry = pEntry->Flink)
    {
        PSOCKET_CONTEXT pCurrent = CONTAINING_RECORD(pEntry, SOCKET_CONTEXT, AcceptLink);

        if (!VIOSockIsFlag(pCurrent, SOCK_ACCEPT_OFFERED))
        {
            pChild = pCurrent;
            break;
        }
    }

    // A non-blocking listener fails a waiter that has nothing to take
    if ((pChild || VIOSockIsNonBlocking(pListenSocket)) &&
        NT_SUCCESS(WdfIoQueueRetrieveNextRequest(pListenSocket->AcceptQueue, &Request)) && pChild)
    {
        VIOSockSetFlag(pChild, SOCK_ACCEPT_OFFERED);
        InterlockedDecrement(&pListenSocket->AcceptReady);
        Response.Sequence = (ULONG32)pChild->SocketId;
        Response.RemoteCid = pChild->dst_cid;
        Response.RemotePort = pChild->dst_port;
        Response.LocalCid = IsLoopbackSocket(pChild) ? VMADDR_CID_LOCAL
                                                     : (ULONG32)GetDeviceContextFromSocket(pChild)->Config.guest_cid;
        Response.LocalPort = pChild->src_port;
    }
    WdfSpinLockRelease(pListenSocket->RxLock);

    if (Request == WDF_NO_HANDLE)
    {
        return FALSE;
    }

    if (!pChild)
    {
        WdfRequestComplete(Request, STATUS_CANT_WAIT);
        return TRUE;
    }

    // The size was checked before the request was queued
    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*pResponse), &pResponse, NULL);
    if (NT_SUCCESS(status))
    {
        *pResponse = Response;
    }
    WdfRequestCompleteWithInformation(Request, status, NT_SUCCESS(status) ? sizeof(*pResponse) : 0);

    if (VIOSockAcceptReady(pListenSocket))
    {
        VIOSockEventSetBitLocked(pListenSocket, FD_ACCEPT_BIT, STATUS_SUCCESS);
    }

    return TRUE;
}

VOID VIOSockAcceptProcessQueue(IN PSOCKET_CONTEXT pListenSocket)
{
    BOOLEAN bRestart;

    if (VIOSockAcceptDequeueAlreadyActive(pListenSocket))
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Dequeue worker already running, bump and return\n");
        return;
    }

    do
    {
        VIOSockAcceptDequeueReset(pListenSocket);
        bRestart = VIOSockAcceptProcessNextRequest(pListenSocket);
    } while (bRestart || VIOSockAcceptDequeueWorkArrived(pListenSocket));
}

static NTSTATUS VIOSockWaitForListen(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pListenSocket = GetSocketContextFromRequest(Request);
    PVIRTIO_VSOCK_LISTEN_RESPONSE pResponse;
    NTSTATUS status;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*pResponse), &pResponse, NULL);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    // Raced with the close: fail it as the cleanup's purge fails the parked ones
    if (VIOSockIsFlag(pListenSocket, SOCK_CLEANUP))
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Accept on closing socket %d\n", pListenSocket->SocketId);
        return STATUS_CANCELLED;
    }

    if (VIOSockStateGet(pListenSocket) != VIOSOCK_STATE_LISTEN)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_SOCKET, "Invalid listen socket state\n");
        return STATUS_INVALID_PARAMETER;
    }

    status = WdfRequestForwardToIoQueue(Request, pListenSocket->AcceptQueue);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "WdfRequestForwardToIoQueue failed: 0x%x\n", status);
        return status;
    }

    VIOSockAcceptProcessQueue(pListenSocket);
    return STATUS_PENDING;
}

static NTSTATUS VIOSockAcceptGiveBack(IN PSOCKET_CONTEXT pListenSocket, IN PVIRTIO_VSOCK_DEFER_ACCEPT pDefer)
{
    PSOCKET_CONTEXT pChild;

    if (VIOSockStateGet(pListenSocket) != VIOSOCK_STATE_LISTEN || pDefer->Action > VIRTIO_VSOCK_DEFER_REJECT)
    {
        return STATUS_INVALID_PARAMETER;
    }

    WdfSpinLockAcquire(pListenSocket->RxLock);
    pChild = VIOSockAcceptFindOffered(pListenSocket, pDefer->Sequence);
    if (pChild && pDefer->Action == VIRTIO_VSOCK_DEFER_REJECT)
    {
        VIOSockAcceptUnlink(pListenSocket, pChild);
    }
    else if (pChild)
    {
        VIOSockResetFlag(pChild, SOCK_ACCEPT_OFFERED);
        InterlockedIncrement(&pListenSocket->AcceptReady);
    }
    WdfSpinLockRelease(pListenSocket->RxLock);

    // The peer or a transport reset took the connection
    if (!pChild)
    {
        return STATUS_CONNECTION_ABORTED;
    }

    if (pDefer->Action == VIRTIO_VSOCK_DEFER_REJECT)
    {
        VIOSockAcceptDrop(pChild);
        return STATUS_SUCCESS;
    }

    if (pDefer->Action == VIRTIO_VSOCK_DEFER_RETURN)
    {
        VIOSockEventSetBitLocked(pListenSocket, FD_ACCEPT_BIT, STATUS_SUCCESS);
    }
    else
    {
        // An accept that returned WSATRY_AGAIN does not re-enable FD_ACCEPT, but select and poll see the connection
        WdfSpinLockAcquire(pListenSocket->StateLock);
        VIOSockSelectRun(pListenSocket);
        WdfSpinLockRelease(pListenSocket->StateLock);
    }
    VIOSockAcceptProcessQueue(pListenSocket);

    return STATUS_SUCCESS;
}

NTSTATUS
VIOSockDeferAccept(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pListenSocket;
    PVIRTIO_VSOCK_DEFER_ACCEPT pDefer;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pDefer), &pDefer, NULL);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = VIOSockGetRequestSocket(Request, pDefer->Socket, &pListenSocket);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if (!pListenSocket)
    {
        return STATUS_NOT_SOCKET;
    }

    status = VIOSockAcceptGiveBack(pListenSocket, pDefer);
    VIOSockPutRequestSocket(pListenSocket, pDefer->Socket);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);
    return status;
}

_Requires_lock_not_held_(pListenSocket->RxLock) static VOID VIOSockAcceptCleanup(IN PSOCKET_CONTEXT pListenSocket)
{
    LIST_ENTRY CleanupList;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    // Cancel every parked WAIT_FOR_LISTEN (the framework completes each with
    // STATUS_CANCELLED) and wait for them to drain.
    if (pListenSocket->AcceptQueue != WDF_NO_HANDLE)
    {
        WdfIoQueuePurgeSynchronously(pListenSocket->AcceptQueue);
    }

    InitializeListHead(&CleanupList);

    WdfSpinLockAcquire(pListenSocket->RxLock);
    while (!IsListEmpty(&pListenSocket->AcceptList))
    {
        PSOCKET_CONTEXT pChild = CONTAINING_RECORD(pListenSocket->AcceptList.Flink, SOCKET_CONTEXT, AcceptLink);

        VIOSockAcceptUnlink(pListenSocket, pChild);
        InsertTailList(&CleanupList, &pChild->AcceptLink);
    }
    WdfSpinLockRelease(pListenSocket->RxLock);

    while (!IsListEmpty(&CleanupList))
    {
        VIOSockAcceptDrop(CONTAINING_RECORD(RemoveHeadList(&CleanupList), SOCKET_CONTEXT, AcceptLink));
    }
}

_IRQL_requires_max_(DISPATCH_LEVEL) NTSTATUS VIOSockSocketObjectCreate(IN WDFDEVICE hDevice,
                                                                       OUT PSOCKET_CONTEXT *ppSocket)
{
    NTSTATUS status;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDFOBJECT Socket;
    PSOCKET_CONTEXT pSocket;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, SOCKET_CONTEXT);
    Attributes.ParentObject = (WDFOBJECT)hDevice;

    status = WdfObjectCreate(&Attributes, &Socket);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "WdfObjectCreate failed (Socket) - 0x%x\n", status);
        return status;
    }

    pSocket = GetSocketContext(Socket);
    pSocket->ThisSocket = Socket;
    pSocket->Device = hDevice;
    pSocket->RefCount = 1;
    pSocket->SocketId = InterlockedIncrement(&GetDeviceContext(hDevice)->SocketId);

    *ppSocket = pSocket;
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID VIOSockSocketObjectDereference(IN PSOCKET_CONTEXT pSocket)
{
    if (InterlockedDecrement(&pSocket->RefCount) != 0)
    {
        return;
    }

    if (!VIOSockIsFlag(pSocket, SOCK_DELETED))
    {
        // An unbalanced dereference dropped the owner's reference: leak the socket rather than free it under the owner
        TraceEvents(TRACE_LEVEL_CRITICAL, DBG_SOCKET, "Socket %d released before its delete\n", pSocket->SocketId);
        return;
    }

    // At DISPATCH_LEVEL WDF defers the dispose of the queues and timers to its PASSIVE_LEVEL worker
    WdfObjectDelete(pSocket->ThisSocket);
}

// Drops the owner's reference; the object goes away with the last temporary one
_IRQL_requires_max_(DISPATCH_LEVEL) VOID VIOSockSocketObjectDelete(IN PSOCKET_CONTEXT pSocket)
{
    if (VIOSockSetFlag(pSocket, SOCK_DELETED))
    {
        // A second delete would drop a reference the owner no longer holds
        TraceEvents(TRACE_LEVEL_CRITICAL,
                    DBG_SOCKET,
                    "Socket %d deleted twice, refs %d\n",
                    pSocket->SocketId,
                    pSocket->RefCount);
        return;
    }

    VIOSockSocketObjectDereference(pSocket);
}

_IRQL_requires_max_(DISPATCH_LEVEL) static NTSTATUS VIOSockStreamSocketInit(IN PSOCKET_CONTEXT pSocket)
{
    NTSTATUS status = STATUS_SUCCESS;
    WDF_OBJECT_ATTRIBUTES Attributes;
    WDFCOLLECTION LockParent;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_CREATE_CLOSE, "%s\n", __FUNCTION__);
    pSocket->ReadDequeueInProgress = 0;
    pSocket->WriteEnqueueInProgress = 0;
    pSocket->BytesUnsent = 0;
    KeInitializeEvent(&pSocket->TxIdleEvent, NotificationEvent, TRUE);

    TraceEvents(TRACE_LEVEL_INFORMATION,
                DBG_SOCKET,
                "Stream socket %d (%p) initializing\n",
                pSocket->SocketId,
                pSocket->ThisSocket);

    ASSERT(pSocket->ThisSocket);

    KeInitializeEvent(&pSocket->CloseEvent, NotificationEvent, FALSE);

    // The socket locks are parented to an otherwise unused collection, a child of the socket object, rather than
    // to the socket object itself. Static Driver Verifier has no model for WdfObjectCreate (sdv_WdfObjectCreate is
    // declared but has no body), so the socket handle is an arbitrary value to it, which the ParentObjectCheckLock
    // rule cannot tell from its "no parent set" marker: every lock parented to the socket is reported as a lock with
    // the default (driver) parent. A collection is created by a modelled DDI and gives the locks a parent SDV can
    // see. Lifetime is unchanged: the locks are grandchildren of the socket object, deleted together with it, and
    // still valid in its EvtCleanupCallback, since children are destroyed only after the parent's cleanup.
    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = pSocket->ThisSocket;
    status = WdfCollectionCreate(&Attributes, &LockParent);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "WdfCollectionCreate failed (LockParent) - 0x%x\n", status);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = LockParent;
    status = WdfSpinLockCreate(&Attributes, &pSocket->StateLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "WdfSpinLockCreate failed (StateLock) - 0x%x\n", status);
        return status;
    }

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = LockParent;
    status = WdfSpinLockCreate(&Attributes, &pSocket->RxLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "WdfSpinLockCreate failed (RxLock) - 0x%x\n", status);
        return status;
    }

    status = VIOSockReadSocketQueueInit(pSocket);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    InitializeListHead(&pSocket->RxCbList);
    pSocket->RxBytes = 0;
    pSocket->RcvLowat = 1; // SO_RCVLOWAT default: any byte makes the socket readable

    WDF_OBJECT_ATTRIBUTES_INIT(&Attributes);
    Attributes.ParentObject = LockParent;
    status = WdfSpinLockCreate(&Attributes, &pSocket->TxLock);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "WdfSpinLockCreate failed (TxLock) - 0x%x\n", status);
        return status;
    }
    status = VIOSockWriteSocketQueueInit(pSocket);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    status = VIOSockTimerCreate(&pSocket->PendedTimer, pSocket->ThisSocket, VIOSockPendedTimerFunc);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "VIOSockTimerCreate failed (PendedTimer) - 0x%x\n", status);
        return status;
    }
    pSocket->PendedRequest = WDF_NO_HANDLE;

    pSocket->src_port = VMADDR_PORT_ANY; // set unbound state
    pSocket->dst_port = VMADDR_PORT_ANY;
    pSocket->dst_cid = VMADDR_CID_ANY;

    pSocket->State = VIOSOCK_STATE_CLOSE;

    pSocket->ConnectTimeout = VSOCK_DEFAULT_CONNECT_TIMEOUT;
    pSocket->BufferMinSize = VSOCK_DEFAULT_BUFFER_MIN_SIZE;
    pSocket->BufferMaxSize = VSOCK_DEFAULT_BUFFER_MAX_SIZE;
    pSocket->SendTimeout = MAXLONGLONG;
    pSocket->RecvTimeout = MAXLONGLONG;

    pSocket->buf_alloc = VSOCK_DEFAULT_BUFFER_SIZE;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_CREATE_CLOSE, "<-- %s\n", __FUNCTION__);
    return status;
}

NTSTATUS VIOSockCreate(IN WDFDEVICE WdfDevice, IN WDFREQUEST Request)
{
    WDFFILEOBJECT File = WdfRequestGetFileObject(Request);
    PDEVICE_CONTEXT pContext = GetDeviceContext(WdfDevice);
    NTSTATUS status = STATUS_SUCCESS;
    WDF_REQUEST_PARAMETERS parameters;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_CREATE_CLOSE, "%s\n", __FUNCTION__);

    ASSERT(File);
    if (WDF_NO_HANDLE == File)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "NULL File\n");
        return STATUS_UNSUCCESSFUL;
    }

    WDF_REQUEST_PARAMETERS_INIT(&parameters);

    // check EA presents
    WdfRequestGetParameters(Request, &parameters);

    if (parameters.Parameters.Create.EaLength)
    {
        PFILE_FULL_EA_INFORMATION EaBuffer = (PFILE_FULL_EA_INFORMATION)WdfRequestWdmGetIrp(Request)->AssociatedIrp.SystemBuffer;

        ASSERT(EaBuffer);

        if (EaBuffer->EaValueLength >= sizeof(VIRTIO_VSOCK_PARAMS))
        {
            PSOCKET_CONTEXT pSocket;
            PVIRTIO_VSOCK_PARAMS pParams = (PVIRTIO_VSOCK_PARAMS)((PCHAR)EaBuffer +
                                                                  ((ULONG_PTR)UFIELD_OFFSET(FILE_FULL_EA_INFORMATION,
                                                                                            EaName) +
                                                                   1 + EaBuffer->EaNameLength));

            // accept() names a connection queued on a listen socket: the file takes its child socket
            if (pParams->Socket && !pParams->Sequence)
            {
                TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "Accept without a sequence: outdated viosocklib\n");
                status = STATUS_NOT_SUPPORTED;
            }
            else if (pParams->Socket)
            {
                WDFFILEOBJECT ListenFile = VIOSockGetFileFromHandle(pContext,
                                                                    pParams->Socket,
                                                                    WdfRequestIsFrom32BitProcess(Request),
                                                                    WdfRequestGetRequestorMode(Request));

                if (ListenFile != WDF_NO_HANDLE)
                {
                    PSOCKET_CONTEXT pListenSocket = GetSocketContextFromFile(ListenFile);

                    status = VIOSockAccept(pListenSocket, pParams->Sequence, File);
                    VIOSockDereferenceFileObject(pListenSocket);
                }
                else
                {
                    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_CREATE_CLOSE, "Invalid listen socket\n");
                    status = STATUS_INVALID_PARAMETER;
                }
            }
            else if (pParams->Type == VIRTIO_VSOCK_TYPE_STREAM)
            {
                status = VIOSockSocketObjectCreate(WdfDevice, &pSocket);
                if (!NT_SUCCESS(status))
                {
                    return status;
                }

                GetFileContext(File)->Socket = pSocket;
                pSocket->File = File;
                pSocket->type = pParams->Type;
                status = VIOSockStreamSocketInit(pSocket);
            }
            else
            {
                TraceEvents(TRACE_LEVEL_WARNING, DBG_CREATE_CLOSE, "Unsupported socket type: %u\n", pParams->Type);
                status = STATUS_NOT_SUPPORTED;
            }
        }
        else
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_CREATE_CLOSE, "Invalid EA length\n");
            status = STATUS_INVALID_PARAMETER;
        }
    }
    else
    {
        // Control file for select and config retrieve, no socket behind it
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_CREATE_CLOSE, "Control file %p opened\n", File);
        status = STATUS_SUCCESS;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_CREATE_CLOSE, "<-- %s\n", __FUNCTION__);
    return status;
}

VOID VIOSockDoClose(PSOCKET_CONTEXT pSocket)
{
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    pSocket->PeerShutdown = VIRTIO_VSOCK_SHUTDOWN_MASK;

    if (!VIOSockRxHasData(pSocket))
    {
        VIOSockStateSetLocked(pSocket, VIOSOCK_STATE_CLOSING);
    }

    KeSetEvent(&pSocket->CloseEvent, IO_NO_INCREMENT, FALSE);
}

VOID VIOSockEvtFileCleanup(IN WDFFILEOBJECT File)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromFile(File);
    WDFREQUEST Request;
    VIOSOCK_STATE PrevState;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_CREATE_CLOSE, "--> %s\n", __FUNCTION__);

    if (!pSocket)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION, DBG_CREATE_CLOSE, "Control file %p closed\n", File);
        return;
    }

    // Before VIOSockBoundRemove: a bind/connect IOCTL still in flight must not re-add us
    VIOSockSetFlag(pSocket, SOCK_CLEANUP);
    VIOSockBoundRemove(pSocket);

    if (VIOSockStateGet(pSocket) == VIOSOCK_STATE_CONNECTED || VIOSockStateGet(pSocket) == VIOSOCK_STATE_CLOSING)
    {
        TraceEvents(TRACE_LEVEL_INFORMATION,
                    DBG_CREATE_CLOSE,
                    "Socket %d, peershutdown: %x\n",
                    pSocket->SocketId,
                    pSocket->PeerShutdown);

        /* Already received SHUTDOWN from peer, reply with RST */
        if ((pSocket->PeerShutdown & VIRTIO_VSOCK_SHUTDOWN_MASK) == VIRTIO_VSOCK_SHUTDOWN_MASK)
        {
            if (VIOSockStateGet(pSocket) != VIOSOCK_STATE_CLOSING)
            {
                VIOSockSendReset(pSocket, FALSE);
            }
        }
        else if (VIOSockIsFlag(pSocket, SOCK_LINGER) && pSocket->LingerTime == 0)
        {
            // SO_LINGER with a zero timeout is the documented hard close:
            // discard whatever is pending and reset the connection.
            VIOSockSendReset(pSocket, FALSE);
            VIOSockDoClose(pSocket);
        }
        else
        {
            if ((pSocket->Shutdown & VIRTIO_VSOCK_SHUTDOWN_MASK) != VIRTIO_VSOCK_SHUTDOWN_MASK)
            {
                VIOSockSendShutdown(pSocket, VIRTIO_VSOCK_SHUTDOWN_MASK);
            }

            // Never wait for the peer's teardown ack: it may legally take
            // forever (the peer replies only once it has read the data out).
            // The wire converges without us: the peer's eventual SHUTDOWN or
            // RST is answered at the device level. A lingering close
            // (Linux virtio_transport_wait_close parity) waits only for the
            // unsent bytes to drain, bounded by the linger timeout.
            if (VIOSockIsFlag(pSocket, SOCK_LINGER))
            {
                LARGE_INTEGER liTimeout;

                liTimeout.QuadPart = -WDF_ABS_TIMEOUT_IN_SEC(pSocket->LingerTime);
                if (KeWaitForSingleObject(&pSocket->TxIdleEvent, Executive, KernelMode, FALSE, &liTimeout) ==
                    STATUS_TIMEOUT)
                {
                    TraceEvents(TRACE_LEVEL_WARNING,
                                DBG_CREATE_CLOSE,
                                "Socket %d, linger timeout expires with unsent data\n",
                                pSocket->SocketId);
                }
            }
        }
    }

    PrevState = VIOSockStateSetLocked(pSocket, VIOSOCK_STATE_CLOSE);

    VIOSockPendedRequestGetLocked(pSocket, &Request);
    if (Request != WDF_NO_HANDLE)
    {
        WdfRequestComplete(Request, STATUS_CANCELLED);
    }

    // Loopback CONNECTING close: emit RST via the generic path so the pending
    // accept entry on the listener gets cleaned up (VIOSockRxPktHandleListen).
    if (IsLoopbackSocket(pSocket) && PrevState == VIOSOCK_STATE_CONNECTING)
    {
        VIOSockSendReset(pSocket, FALSE);
    }

    if (PrevState == VIOSOCK_STATE_LISTEN)
    {
        VIOSockAcceptCleanup(pSocket);
    }
    else
    {
        // Whatever reached the TxList is considered sent and drains on its
        // own; only the parked WriteQueue needs attention — the pump's
        // per-bite validation sees the CLOSE state and completes each request.
        VIOSockWriteProcessQueue(pSocket);
        VIOSockReadProcessQueue(pSocket);
        VIOSockReadCleanupCb(pSocket);
    }

    TraceEvents(TRACE_LEVEL_INFORMATION, DBG_CREATE_CLOSE, "Socket %d closed\n", pSocket->SocketId);

    if (pSocket->SelectRefs[FDSET_READ] || pSocket->SelectRefs[FDSET_WRITE] || pSocket->SelectRefs[FDSET_EXCPT])
    {
        VIOSockSelectEnqueueWorkItem(GetDeviceContextFromSocket(pSocket));
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_CREATE_CLOSE, "<-- %s\n", __FUNCTION__);
}

// Runs on the last close and on a failed create alike, so the file's reference is dropped once
VOID VIOSockFileObjectCleanup(IN WDFOBJECT Object)
{
    PFILE_CONTEXT pFileContext = GetFileContext(Object);
    PSOCKET_CONTEXT pSocket = pFileContext->Socket;
    PKEVENT pEvent = NULL;

    if (!pSocket)
    {
        return;
    }

    // The event belongs to the handle, while the socket may outlive the file and the Rx path still signals it.
    // A create that failed before the lock was made has no event either.
    if (pSocket->StateLock)
    {
        WdfSpinLockAcquire(pSocket->StateLock);
        pEvent = pSocket->EventObject;
        pSocket->EventObject = NULL;
        pSocket->EventsMask = 0;
        WdfSpinLockRelease(pSocket->StateLock);
    }

    if (pEvent)
    {
        ObDereferenceObject(pEvent);
    }

    pFileContext->Socket = NULL;
    VIOSockSocketObjectDelete(pSocket);
}

// Abortive teardown: a connection still alive gets a reset
_IRQL_requires_max_(DISPATCH_LEVEL) static VOID VIOSockSocketAbort(IN PSOCKET_CONTEXT pSocket)
{
    VIOSockSetFlag(pSocket, SOCK_CLEANUP);
    VIOSockBoundRemove(pSocket);

    // Only children get here: a CONNECTING one has not sent the RESPONSE yet
    if (VIOSockStateGet(pSocket) == VIOSOCK_STATE_CONNECTED || VIOSockStateGet(pSocket) == VIOSOCK_STATE_CONNECTING)
    {
        VIOSockSendReset(pSocket, FALSE);
    }

    ASSERT(VIOSockStateGet(pSocket) != VIOSOCK_STATE_LISTEN);
    VIOSockStateSetLocked(pSocket, VIOSOCK_STATE_CLOSE);
    VIOSockReadCleanupCb(pSocket);
}

__inline BOOLEAN VIOSockIsGuestAddrValid(IN PSOCKADDR_VM pAddr)
{
    return (pAddr->svm_family == AF_VSOCK) && (pAddr->svm_cid != VMADDR_CID_HYPERVISOR) &&
           (pAddr->svm_cid != VMADDR_CID_LOCAL) && (pAddr->svm_cid != VMADDR_CID_HOST);
}

__inline BOOLEAN VIOSockIsHostAddrValid(IN PSOCKADDR_VM pAddr, IN ULONG32 ulSrcCid)
{
    return (pAddr->svm_family == AF_VSOCK) &&
           (pAddr->svm_cid == VMADDR_CID_HYPERVISOR || pAddr->svm_cid == VMADDR_CID_HOST ||
            VIOSockIsLocalCid(pAddr->svm_cid, ulSrcCid));
}

static NTSTATUS VIOSockBind(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PDEVICE_CONTEXT pContext = GetDeviceContextFromRequest(Request);
    PSOCKADDR_VM pAddr;
    SIZE_T stAddrLen;
    NTSTATUS status;
    static ULONG32 uSvmPort;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pAddr), &pAddr, &stAddrLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stAddrLen >= sizeof(*pAddr));

    if (!VIOSockIsGuestAddrValid(pAddr))
    {
        TraceEvents(TRACE_LEVEL_WARNING,
                    DBG_SOCKET,
                    "Invalid addr to bind, cid: %u, port: %u\n",
                    pAddr->svm_cid,
                    pAddr->svm_port);
        return STATUS_INVALID_ADDRESS_COMPONENT;
    }

    if (pAddr->svm_cid != (ULONG32)pContext->Config.guest_cid && pAddr->svm_cid != VMADDR_CID_ANY)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Invalid cid: %u\n", pAddr->svm_cid);
        return STATUS_INVALID_ADDRESS_COMPONENT;
    }

    if (VIOSockIsBound(pSocket))
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Socket %d already bound\n", pSocket->SocketId);
        return STATUS_INVALID_PARAMETER;
    }

    if (VIOSockStateGet(pSocket) != VIOSOCK_STATE_CLOSE)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Invalid socket state: %u\n", VIOSockStateGet(pSocket));
        return STATUS_UNSUCCESSFUL;
    }

    status = VIOSockBoundAdd(pSocket, pAddr->svm_port);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "VIOSockBoundAdd failed: 0x%x\n", status);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);

    return status;
}

// The state check, the connection fields and CONNECTING change at once: a concurrent
// connect writes nothing, and Rx or a transport reset never see a half-set CONNECTING socket
_Requires_lock_not_held_(pSocket->StateLock) static NTSTATUS VIOSockConnectClaim(IN PSOCKET_CONTEXT pSocket,
                                                                                 IN PDEVICE_CONTEXT pContext,
                                                                                 IN PSOCKADDR_VM pAddr)
{
    VIOSOCK_STATE State;
    NTSTATUS status;

    WdfSpinLockAcquire(pSocket->StateLock);

    State = VIOSockStateGet(pSocket);
    switch (State)
    {
        case VIOSOCK_STATE_CONNECTING:
            status = STATUS_CONNECTION_ESTABLISHING;
            break;
        case VIOSOCK_STATE_CONNECTED:
        case VIOSOCK_STATE_CLOSING:
            status = STATUS_CONNECTION_ACTIVE;
            break;
        case VIOSOCK_STATE_LISTEN:
            status = STATUS_INVALID_PARAMETER;
            break;
        default:
            // The cleanup sets the flag before it takes this lock
            status = VIOSockIsFlag(pSocket, SOCK_CLEANUP) ? STATUS_INVALID_HANDLE : STATUS_SUCCESS;
    }

    if (NT_SUCCESS(status))
    {
        VIOSockEventClearBit(pSocket, FD_CONNECT_BIT);

        // A new peer: getpeername fails until this connect succeeds
        VIOSockResetFlag(pSocket, SOCK_PEER_KNOWN);

        // Local dst stored as VMADDR_CID_LOCAL: survives Config.guest_cid mutation on migration.
        pSocket->dst_cid = VIOSockIsLocalCid(pAddr->svm_cid, pContext->Config.guest_cid) ? VMADDR_CID_LOCAL
                                                                                         : pAddr->svm_cid;
        pSocket->dst_port = pAddr->svm_port;

        if (VIOSockIsLocalCid(pSocket->dst_cid, pContext->Config.guest_cid))
        {
            TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "Connect to local socket (loopback)\n");
            VIOSockSetFlag(pSocket, SOCK_LOOPBACK);
        }
        else
        {
            VIOSockResetFlag(pSocket, SOCK_LOOPBACK);
        }

        // Mark this as an outbound socket: FD_CONNECT applies only to a socket that
        // issued connect(), never to an accepted one.
        VIOSockSetFlag(pSocket, SOCK_CONNECT);

        // Capture the reset generation this connect rides; VIOSockConnectedAdd fails
        // the connect later if a transport reset bumped the generation meanwhile.
        pSocket->ConnectGeneration = pContext->ResetGeneration;

        VIOSockStateSet(pSocket, VIOSOCK_STATE_CONNECTING);
    }

    WdfSpinLockRelease(pSocket->StateLock);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_WARNING,
                    DBG_SOCKET,
                    "Socket %d, connect in state %!State!: 0x%x\n",
                    pSocket->SocketId,
                    State,
                    status);
    }

    return status;
}

static NTSTATUS VIOSockConnect(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PDEVICE_CONTEXT pContext = GetDeviceContextFromRequest(Request);
    PSOCKADDR_VM pAddr;
    SIZE_T stAddrLen;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pAddr), &pAddr, &stAddrLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stAddrLen >= sizeof(*pAddr));

    if (!VIOSockIsHostAddrValid(pAddr, (ULONG32)pContext->Config.guest_cid))
    {
        TraceEvents(TRACE_LEVEL_WARNING,
                    DBG_SOCKET,
                    "Invalid addr to connect, cid: %u, port: %u\n",
                    pAddr->svm_cid,
                    pAddr->svm_port);
        return STATUS_INVALID_ADDRESS_COMPONENT;
    }

    // Only a CLOSE socket can be unbound, the state is checked under the lock below
    if (!VIOSockIsBound(pSocket))
    {
        // autobind
        status = VIOSockBoundAdd(pSocket, VMADDR_PORT_ANY);
        if (status == STATUS_INVALID_PARAMETER)
        {
            // A concurrent bind() won the race: connect from the port it bound
            status = STATUS_SUCCESS;
        }
        else if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "VIOSockBoundAdd failed: 0x%x\n", status);
            return status;
        }
    }

    status = VIOSockConnectClaim(pSocket, pContext, pAddr);
    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if (!VIOSockIsNonBlocking(pSocket))
    {
        ASSERT(pSocket->ConnectTimeout && pSocket->ConnectTimeout != MAXLONGLONG);
        status = VIOSockPendedRequestSetLocked(pSocket,
                                               Request,
                                               VIOSockTimerTimeoutToDeadline(pSocket->ConnectTimeout));
        if (!NT_SUCCESS(status))
        {
            VIOSockStateSetLocked(pSocket, VIOSOCK_STATE_CLOSE);
            return status;
        }
    }

    status = VIOSockSendConnect(pSocket);

    if (!NT_SUCCESS(status))
    {
        VIOSockStateSetLocked(pSocket, VIOSOCK_STATE_CLOSE);
        if (!VIOSockIsNonBlocking(pSocket))
        {
            if (!NT_SUCCESS(VIOSockPendedRequestGetLocked(pSocket, &Request)))
            {
                status = STATUS_PENDING; // do not complete canceled request
            }
        }
    }
    else
    {
        status = VIOSockIsNonBlocking(pSocket) ? STATUS_CANT_WAIT : STATUS_PENDING;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);

    return status;
}

_Requires_lock_not_held_(pSocket->StateLock) BOOLEAN VIOSockShutdownFromPeer(PSOCKET_CONTEXT pSocket, ULONG uFlags)
{
    BOOLEAN bRes;
    ULONG32 uDrain;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, uFlags: 0x%x\n", __FUNCTION__, uFlags);

    WdfSpinLockAcquire(pSocket->StateLock);
    uDrain = ~pSocket->PeerShutdown & uFlags;
    pSocket->PeerShutdown |= uFlags;
    bRes = (pSocket->PeerShutdown & VIRTIO_VSOCK_SHUTDOWN_MASK) == VIRTIO_VSOCK_SHUTDOWN_MASK;
    WdfSpinLockRelease(pSocket->StateLock);
    if (uDrain & VIRTIO_VSOCK_SHUTDOWN_SEND)
    {
        // Peer closed its send: no more data will arrive, so wake every parked recv.
        // The matcher drains the whole queue in one pass now - each request completes
        // with EOF and keeps the worker going - so a single call empties it.
        VIOSockReadProcessQueue(pSocket);

        // Raise the graceful FD_CLOSE indication. Per Winsock this fires when the
        // peer performs shutdown(SD_SEND) or closesocket (read-side close), not
        // only on a full both-directions close, and the close is signaled by
        // FD_CLOSE rather than a final FD_READ. uDrain gates this to the first
        // send-shutdown so the edge-triggered event is recorded exactly once.
        if (!VIOSockIsDone(pSocket))
        {
            VIOSockEventSetBitLocked(pSocket, FD_CLOSE_BIT, STATUS_SUCCESS);
        }
    }

    if (uDrain & VIRTIO_VSOCK_SHUTDOWN_RCV)
    {
        // Peer closed its receive side: parked sends can never proceed, the
        // pump completes them via the per-bite validation (WSAESHUTDOWN).
        VIOSockWriteProcessQueue(pSocket);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, bRes: %u\n", __FUNCTION__, bRes);

    return bRes;
}

_Requires_lock_not_held_(pSocket->StateLock) static NTSTATUS VIOSockStateValidateShutdown(PSOCKET_CONTEXT pSocket,
                                                                                          ULONG32 uHow)
{
    NTSTATUS status;

    WdfSpinLockAcquire(pSocket->StateLock);

    if ((pSocket->Shutdown & uHow) == uHow)
    {
        status = STATUS_LOCAL_DISCONNECT;
    }
    else if (pSocket->PeerShutdown & VIRTIO_VSOCK_SHUTDOWN_MASK)
    {
        status = STATUS_SUCCESS;
    }
    else if (VIOSockStateGet(pSocket) == VIOSOCK_STATE_CLOSING)
    {
        status = STATUS_CONNECTION_RESET;
    }
    else if (VIOSockStateGet(pSocket) != VIOSOCK_STATE_CONNECTED)
    {
        status = STATUS_CONNECTION_INVALID;
    }
    else
    {
        status = STATUS_SUCCESS;
    }

    WdfSpinLockRelease(pSocket->StateLock);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);

    return status;
}

static NTSTATUS VIOSockShutdown(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    int *pHow;
    SIZE_T stHowLen;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pHow), &pHow, &stHowLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stHowLen >= sizeof(*pHow));

    /* User level uses SD_RECEIVE (0) and SD_SEND (1), but the kernel uses
     * VIRTIO_VSOCK_SHUTDOWN_RCV (1) and VIRTIO_VSOCK_SHUTDOWN_SEND (2),
     * so we must increment mode here like the other address families do.
     * Note also that the increment makes SD_BOTH (2) into
     * RCV_SHUTDOWN | SEND_SHUTDOWN (3), which is what we want.
     */

    (*pHow)++;
    if ((*pHow & ~VIRTIO_VSOCK_SHUTDOWN_MASK) || !*pHow)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "Invalid shutdown flags: %u\n", *pHow);
        return STATUS_INVALID_PARAMETER;
    }

    status = VIOSockStateValidateShutdown(pSocket, *pHow);

    if (NT_SUCCESS(status))
    {
        ULONG32 uDrain = ~pSocket->Shutdown & (ULONG32)*pHow;

        pSocket->Shutdown |= (ULONG32)*pHow;
        status = VIOSockSendShutdown(pSocket, *pHow);

        if (uDrain & VIRTIO_VSOCK_SHUTDOWN_RCV)
        {
            // We closed our own receive side: drop whatever is buffered (its credit
            // goes back to the peer) and wake every parked recv - the matcher fails
            // each with WSAESHUTDOWN and drains the rest.
            VIOSockReadDiscardCb(pSocket);
            VIOSockReadProcessQueue(pSocket);
        }

        if (uDrain & VIRTIO_VSOCK_SHUTDOWN_SEND)
        {
            // We closed our own send side: parked sends complete via the
            // per-bite validation (PIPE_DISCONNECTED -> WSAESHUTDOWN).
            VIOSockWriteProcessQueue(pSocket);
        }
    }
    else if (status == STATUS_LOCAL_DISCONNECT)
    {
        status = STATUS_SUCCESS;
    }

    return status;
}

static NTSTATUS VIOSockListen(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    int *pBacklog, Backlog;
    SIZE_T stBacklogLen;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pBacklog), &pBacklog, &stBacklogLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stBacklogLen >= sizeof(*pBacklog));

    if (*pBacklog < 0)
    {
        // SOMAXCONN_HINT(N) passes -N: N clipped to [VIOSOCK_BACKLOG_MAX, VIOSOCK_BACKLOG_HINT_MAX]
        Backlog = (*pBacklog < -VIOSOCK_BACKLOG_HINT_MAX) ? VIOSOCK_BACKLOG_HINT_MAX
                                                          : max(-*pBacklog, VIOSOCK_BACKLOG_MAX);
    }
    else
    {
        // Windows TCP queues one connection for a backlog of 0 as well; SOMAXCONN gets a reasonable maximum
        Backlog = min(max(*pBacklog, 1), VIOSOCK_BACKLOG_MAX);
    }

    // A listening socket only gets the new backlog
    if (VIOSockStateGet(pSocket) == VIOSOCK_STATE_LISTEN)
    {
        pSocket->Backlog = Backlog;
        return STATUS_SUCCESS;
    }

    // Only a CLOSE socket can be unbound, the state is checked under the lock in the init
    if (!VIOSockIsBound(pSocket))
    {
        return STATUS_INVALID_PARAMETER;
    }

    return VIOSockListenSocketInit(pSocket, Backlog);
}

PKEVENT
VIOSockGetEventFromHandle(IN ULONGLONG uEvent, IN BOOLEAN bIs32BitProcess, IN KPROCESSOR_MODE AccessMode)
{
    NTSTATUS status;
    PKEVENT pEvent = NULL;
    HANDLE hEvent;

#ifdef _WIN64
    if (bIs32BitProcess)
    {
        hEvent = Handle32ToHandle((void *POINTER_32)(ULONG)uEvent);
    }
    else
#endif //_WIN64
    {
        hEvent = (HANDLE)uEvent;
    }

    status = ObReferenceObjectByHandle(hEvent,
                                       EVENT_MODIFY_STATE,
                                       *ExEventObjectType,
                                       AccessMode,
                                       (PVOID)&pEvent,
                                       NULL);

    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "ObReferenceObjectByHandle failed: 0x%x\n", status);
    }

    return pEvent;
}

_Requires_lock_not_held_(pSocket->StateLock) static VOID VIOSockEventUnregister(IN PSOCKET_CONTEXT pSocket,
                                                                                IN PVIRTIO_VSOCK_NETWORK_EVENTS lpNetworkEvents,
                                                                                IN PKEVENT pEvent)
{
    WdfSpinLockAcquire(pSocket->StateLock);
    if (pEvent)
    {
        pSocket->EventObject = NULL;
    }
    lpNetworkEvents->NetworkEvents = pSocket->Events & pSocket->EventsMask;
    RtlCopyMemory(lpNetworkEvents->Status, pSocket->EventsStatus, sizeof(pSocket->EventsStatus));
    pSocket->Events = 0;
    WdfSpinLockRelease(pSocket->StateLock);

    if (pEvent)
    {
        KeClearEvent(pEvent);
        ObDereferenceObject(pEvent);
    }
}

_Requires_lock_not_held_(pSocket->StateLock) static VOID VIOSockEventsReport(IN PSOCKET_CONTEXT pSocket,
                                                                             IN PVIRTIO_VSOCK_NETWORK_EVENTS lpNetworkEvents,
                                                                             IN PKEVENT pEvent)
{
    WdfSpinLockAcquire(pSocket->StateLock);
    lpNetworkEvents->NetworkEvents = pSocket->Events & pSocket->EventsMask;
    RtlCopyMemory(lpNetworkEvents->Status, pSocket->EventsStatus, sizeof(pSocket->EventsStatus));
    pSocket->Events = 0;
    if (pEvent)
    {
        KeClearEvent(pEvent);
    }

    WdfSpinLockRelease(pSocket->StateLock);
}

static NTSTATUS VIOSockEnumNetEvents(IN WDFREQUEST Request, OUT size_t *pLength)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PULONGLONG pEventObject;
    SIZE_T stEventObjectLen;
    PVIRTIO_VSOCK_NETWORK_EVENTS lpNetworkEvents;
    SIZE_T stNetworkEventsLen;
    NTSTATUS status;
    PKEVENT pEvent = NULL;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pEventObject), &pEventObject, &stEventObjectLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stEventObjectLen >= sizeof(*pEventObject));

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*lpNetworkEvents), &lpNetworkEvents, &stNetworkEventsLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveOutputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveOutputBuffer above
    _Analysis_assume_(stNetworkEventsLen >= sizeof(*lpNetworkEvents));

    if (*pEventObject)
    {
        pEvent = VIOSockGetEventFromHandle(*pEventObject,
                                           WdfRequestIsFrom32BitProcess(Request),
                                           WdfRequestGetRequestorMode(Request));
        if (!pEvent)
        {
            return STATUS_INVALID_PARAMETER;
        }
    }

    if (pEvent && pEvent != pSocket->EventObject)
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_SOCKET, "Invalid event handle\n");
        ObDereferenceObject(pEvent);
        return STATUS_INVALID_PARAMETER;
    }

    VIOSockEventsReport(pSocket, lpNetworkEvents, pEvent);
    if (pEvent)
    {
        ObDereferenceObject(pEvent);
    }

    *pLength = sizeof(*lpNetworkEvents);

    return STATUS_SUCCESS;
}

__inline NTSTATUS VIOSockSetNonBlocking(IN PSOCKET_CONTEXT pSocket, IN BOOLEAN bNonBlocking)
{
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, bNonBlocking: %u\n", __FUNCTION__, bNonBlocking);

    if (bNonBlocking)
    {
        // VIOSockSetFlag returns the previous masked value: 0 on first set (blocking→non-blocking
        // transition), non-zero when the flag was already set. Drain queued blocking ops only
        // on the transition.
        if (!VIOSockSetFlag(pSocket, SOCK_NON_BLOCK))
        {
            // Parked blocking sends: the pump re-evaluates them — whatever
            // the credit admits is sliced, the rest completes with partial
            // Information or WSAEWOULDBLOCK.
            if (VIOSockStateGet(pSocket) == VIOSOCK_STATE_LISTEN)
            {
                VIOSockAcceptProcessQueue(pSocket);
            }
            else
            {
                VIOSockWriteProcessQueue(pSocket);
                VIOSockReadProcessQueue(pSocket);
            }
        }
    }
    else
    {
        if (pSocket->EventsMask)
        {
            return STATUS_INVALID_DEVICE_STATE;
        }
        VIOSockResetFlag(pSocket, SOCK_NON_BLOCK);
    }

    return STATUS_SUCCESS;
}

_Requires_lock_not_held_(pSocket->StateLock) static VOID VIOSockEventRegister(IN PSOCKET_CONTEXT pSocket,
                                                                              IN LONG lNetworkEvents,
                                                                              IN PKEVENT pEvent)
{
    WdfSpinLockAcquire(pSocket->StateLock);
    pSocket->EventsMask = lNetworkEvents;
    if (pSocket->EventObject)
    {
        ObDereferenceObject(pSocket->EventObject);
    }

    pSocket->EventObject = pEvent;

    /* Persistence of network events: re-record on arm any event that already
     * happened, from the socket's durable state, so a re-arm after
     * WSAEnumNetworkEvents (which zeroed Events) reactivates it. */
    if ((lNetworkEvents & FD_READ) && VIOSockRxReadReady(pSocket))
    {
        VIOSockEventMarkBit(pSocket, FD_READ_BIT, STATUS_SUCCESS);
    }
    if ((lNetworkEvents & FD_ACCEPT) && VIOSockAcceptReady(pSocket))
    {
        VIOSockEventMarkBit(pSocket, FD_ACCEPT_BIT, STATUS_SUCCESS);
    }
    if ((lNetworkEvents & FD_CLOSE) && (pSocket->PeerShutdown & VIRTIO_VSOCK_SHUTDOWN_SEND))
    {
        VIOSockEventMarkBit(pSocket, FD_CLOSE_BIT, pSocket->EventsStatus[FD_CLOSE_BIT]);
    }
    if ((lNetworkEvents & FD_CONNECT) && VIOSockIsFlag(pSocket, SOCK_CONNECT))
    {
        // Outbound connect that already completed: CONNECTED = success,
        // CLOSE with a non-success status = failure. CONNECTING is still in
        // flight, so there is nothing to persist yet. The SOCK_CONNECT guard
        // keeps accepted sockets (also CONNECTED) out of this.
        VIOSOCK_STATE state = VIOSockStateGet(pSocket);
        if (state == VIOSOCK_STATE_CONNECTED)
        {
            VIOSockEventMarkBit(pSocket, FD_CONNECT_BIT, STATUS_SUCCESS);
        }
        else if (state == VIOSOCK_STATE_CLOSE && !NT_SUCCESS(pSocket->EventsStatus[FD_CONNECT_BIT]))
        {
            VIOSockEventMarkBit(pSocket, FD_CONNECT_BIT, pSocket->EventsStatus[FD_CONNECT_BIT]);
        }
    }

    if (pSocket->EventObject && (pSocket->Events & pSocket->EventsMask) != 0)
    {
        KeSetEvent(pSocket->EventObject, IO_NO_INCREMENT, FALSE);
    }

    WdfSpinLockRelease(pSocket->StateLock);
}

static NTSTATUS VIOSockEventSelect(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PVIRTIO_VSOCK_EVENT_SELECT pEventSelect;
    SIZE_T stEventSelectLen;
    NTSTATUS status;
    PKEVENT pEvent = NULL;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pEventSelect), &pEventSelect, &stEventSelectLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stEventSelectLen >= sizeof(*pEventSelect));

    if (pEventSelect->lNetworkEvents)
    {
        if (!pEventSelect->hEventObject)
        {
            TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTLS, "Invalid hEventObject\n");
            return STATUS_INVALID_PARAMETER;
        }

        pEvent = VIOSockGetEventFromHandle(pEventSelect->hEventObject,
                                           WdfRequestIsFrom32BitProcess(Request),
                                           WdfRequestGetRequestorMode(Request));
        if (!pEvent)
        {
            return STATUS_INVALID_PARAMETER;
        }
    }

    VIOSockSetNonBlocking(pSocket, TRUE);

    VIOSockEventRegister(pSocket, pEventSelect->lNetworkEvents, pEvent);

    return STATUS_SUCCESS;
}

BOOLEAN VIOSockEventMarkBit(IN PSOCKET_CONTEXT pSocket, IN ULONG uSetBit, IN NTSTATUS Status)
{
    ULONG uEvent = (1 << uSetBit);
    BOOLEAN bSetEvent;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, uSetBit: 0x%x\n", __FUNCTION__, uSetBit);

    bSetEvent = !!(~pSocket->Events & uEvent & pSocket->EventsMask);

    pSocket->Events |= uEvent;
    pSocket->EventsStatus[uSetBit] = Status;

    if (!NT_SUCCESS(Status))
    {
        // keep the failure for getsockopt(SO_ERROR): a failed connect or a
        // reset is otherwise visible only through the network event status
        pSocket->SoError = Status;
    }

    return bSetEvent;
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID VIOSockEventNotify(IN PSOCKET_CONTEXT pSocket, IN BOOLEAN bSetEvent)
{
    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s, bSetEvent: 0x%x\n", __FUNCTION__, bSetEvent);

    VIOSockSelectRun(pSocket);

    if (bSetEvent && pSocket->EventObject)
    {
        KeSetEvent(pSocket->EventObject, IO_NO_INCREMENT, FALSE);
    }
}

VOID VIOSockEventSetBit(IN PSOCKET_CONTEXT pSocket, IN ULONG uSetBit, IN NTSTATUS Status)
{
    BOOLEAN bSetEvent = VIOSockEventMarkBit(pSocket, uSetBit, Status);
    VIOSockEventNotify(pSocket, bSetEvent);
}

_Requires_lock_not_held_(pSocket->StateLock) VOID VIOSockEventSetBitLocked(IN PSOCKET_CONTEXT pSocket,
                                                                           IN ULONG uSetBit,
                                                                           IN NTSTATUS Status)
{
    WdfSpinLockAcquire(pSocket->StateLock);
    VIOSockEventSetBit(pSocket, uSetBit, Status);
    WdfSpinLockRelease(pSocket->StateLock);
}

_Requires_lock_not_held_(pSocket->StateLock) VOID VIOSockEventClearBitLocked(IN PSOCKET_CONTEXT pSocket,
                                                                             IN ULONG uClearBit)
{
    WdfSpinLockAcquire(pSocket->StateLock);
    VIOSockEventClearBit(pSocket, uClearBit);
    WdfSpinLockRelease(pSocket->StateLock);
}

static NTSTATUS VIOSockGetPeerName(IN WDFREQUEST Request, OUT size_t *pLength)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PSOCKADDR_VM pAddr;
    SIZE_T stAddrLen;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*pAddr), &pAddr, &stAddrLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveOutputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stAddrLen >= sizeof(*pAddr));

    switch (VIOSockStateGet(pSocket))
    {
        case VIOSOCK_STATE_CONNECTED:
        case VIOSOCK_STATE_CLOSING:
        case VIOSOCK_STATE_CLOSE:
            // Keep answering after the connection went down: WSPAccept
            // fetches the peer name right after accepting, and the peer may
            // legally have closed/reset by then (deterministically so on
            // loopback).
            if (VIOSockIsFlag(pSocket, SOCK_PEER_KNOWN) && pSocket->dst_port != VMADDR_PORT_ANY)
            {
                RtlZeroBytes(pAddr, sizeof(*pAddr));
                pAddr->svm_family = AF_VSOCK;
                pAddr->svm_cid = pSocket->dst_cid;
                pAddr->svm_port = pSocket->dst_port;
                *pLength = sizeof(*pAddr);
                status = STATUS_SUCCESS;
                break;
            }
            __fallthrough;
        default:
            status = STATUS_INVALID_CONNECTION; // WSAENOTCONN
    }

    return status;
}

static NTSTATUS VIOSockGetSockName(IN WDFREQUEST Request, OUT size_t *pLength)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PDEVICE_CONTEXT pContext = GetDeviceContextFromRequest(Request);
    PSOCKADDR_VM pAddr;
    SIZE_T stAddrLen;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*pAddr), &pAddr, &stAddrLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveOutputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stAddrLen >= sizeof(*pAddr));

    if (VIOSockIsBound(pSocket))
    {
        RtlZeroBytes(pAddr, sizeof(*pAddr));
        pAddr->svm_family = AF_VSOCK;
        pAddr->svm_cid = IsLoopbackSocket(pSocket) ? VMADDR_CID_LOCAL : (ULONG32)pContext->Config.guest_cid;
        pAddr->svm_port = pSocket->src_port;
        *pLength = sizeof(*pAddr);
        status = STATUS_SUCCESS;
    }
    else
    {
        status = STATUS_INVALID_DEVICE_STATE;
    }

    return status;
}
/*
 * Structure used for manipulating linger option.
 */
typedef struct _LINGER
{
    USHORT l_onoff;  /* option on/off */
    USHORT l_linger; /* linger time */
} LINGER, *PLINGER;

#define SO_ACCEPTCONN         0x0002 /* socket has had listen() */
#define SO_LINGER             0x0080 /* linger on close if data present */
#define SO_RCVLOWAT           0x1004 /* receive low-water mark */
#define SO_CONDITIONAL_ACCEPT 0x3002 /* enable true conditional accept */

#define SOCK_STREAM           1

/*
 * Structure used in select() call, taken from the BSD file sys/time.h.
 */
struct timeval
{
    long tv_sec;  /* seconds */
    long tv_usec; /* and microseconds */
};

#define USEC_PER_SEC 1000000L

// SO_VM_SOCKETS_* live at level AF_VSOCK (as in Linux), all other options at SOL_SOCKET.
// Winsock: an unknown level is WSAEINVAL, an option its level lacks WSAENOPROTOOPT.
static NTSTATUS VIOSockSockOptLevelCheck(IN int Level, IN int OptName)
{
    BOOLEAN bVsockOpt;

    if (Level != SOL_SOCKET && Level != AF_VSOCK)
    {
        return STATUS_INVALID_PARAMETER;
    }

    switch (OptName)
    {
        case SO_VM_SOCKETS_BUFFER_SIZE:
        case SO_VM_SOCKETS_BUFFER_MAX_SIZE:
        case SO_VM_SOCKETS_BUFFER_MIN_SIZE:
        case SO_VM_SOCKETS_CONNECT_TIMEOUT:
            bVsockOpt = TRUE;
            break;
        default:
            bVsockOpt = FALSE;
            break;
    }

    return (Level == AF_VSOCK) == bVsockOpt ? STATUS_SUCCESS : STATUS_NOT_IMPLEMENTED;
}

// SoError read-and-clear under StateLock, kept out of the paged getsockopt
// handler so the spinlock is not taken in pageable code (SDV C28150).
static NTSTATUS VIOSockReadClearSoError(IN PSOCKET_CONTEXT pSocket)
{
    NTSTATUS SoError;

    WdfSpinLockAcquire(pSocket->StateLock);
    SoError = pSocket->SoError;
    pSocket->SoError = STATUS_SUCCESS;
    WdfSpinLockRelease(pSocket->StateLock);

    return SoError;
}

static NTSTATUS VIOSockGetSockOpt(IN WDFREQUEST Request, OUT size_t *pLength)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PVIRTIO_VSOCK_OPT pOpt;
    SIZE_T stOptLen;
    PVOID pOptVal;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pOpt), &pOpt, &stOptLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stOptLen >= sizeof(*pOpt));

    status = WdfRequestRetrieveOutputBuffer(Request, sizeof(*pOpt), &pOpt, &stOptLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveOutputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stOptLen >= sizeof(*pOpt));

    status = VIOSockSockOptLevelCheck(pOpt->level, pOpt->optname);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTLS, "Option 0x%04x at level 0x%x\n", pOpt->optname, pOpt->level);
        return status;
    }

    if (!pOpt->optlen || !pOpt->optval)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTLS, "Invalid *optval\n");
        return pOpt->optval ? STATUS_BUFFER_TOO_SMALL : STATUS_ACCESS_VIOLATION;
    }

#ifdef _WIN64
    if (WdfRequestIsFrom32BitProcess(Request))
    {
        pOptVal = Ptr32ToPtr((void *POINTER_32)(ULONG)pOpt->optval);
    }
    else
#endif //_WIN64
    {
        pOptVal = (PVOID)pOpt->optval;
    }

    if (WdfRequestGetRequestorMode(Request) == UserMode)
    {
        WDFMEMORY Memory;
        status = WdfRequestProbeAndLockUserBufferForWrite(Request, pOptVal, pOpt->optlen, &Memory);

        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR,
                        DBG_IOCTLS,
                        "WdfRequestProbeAndLockUserBufferForWrite failed: 0x%x\n",
                        status);
            return status;
        }
        pOptVal = WdfMemoryGetBuffer(Memory, NULL);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "OptName: 0x%04x\n", pOpt->optname);

    switch (pOpt->optname)
    {
        case SO_ACCEPTCONN:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONG)pOptVal = (VIOSockStateGet(pSocket) == VIOSOCK_STATE_LISTEN);
            pOpt->optlen = sizeof(ULONG);
            break;

        case SO_CONDITIONAL_ACCEPT:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONG)pOptVal = !!VIOSockIsFlag(pSocket, SOCK_CONDITIONAL_ACCEPT);
            pOpt->optlen = sizeof(ULONG);
            break;

        case SO_TYPE:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONG)pOptVal = SOCK_STREAM;
            pOpt->optlen = sizeof(ULONG);
            break;

        case SO_ERROR:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            // read-and-clear, as the option is specified; the value is the
            // NTSTATUS of the failure, viosocklib maps it to a Winsock error
            *(PULONG)pOptVal = (ULONG)VIOSockReadClearSoError(pSocket);
            pOpt->optlen = sizeof(ULONG);
            break;

        case SO_LINGER:
            if (pOpt->optlen < sizeof(LINGER))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            ((PLINGER)pOptVal)->l_onoff = VIOSockIsFlag(pSocket, SOCK_LINGER);
            ((PLINGER)pOptVal)->l_linger = pSocket->LingerTime;

            pOpt->optlen = sizeof(LINGER);
            break;

        case SO_SNDTIMEO:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONG)pOptVal = pSocket->SendTimeout == MAXLONGLONG ? 0
                                                                   : (ULONG)(pSocket->SendTimeout / WDF_TIMEOUT_TO_MS);
            pOpt->optlen = sizeof(ULONG);
            break;

        case SO_RCVTIMEO:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONG)pOptVal = pSocket->RecvTimeout == MAXLONGLONG ? 0
                                                                   : (ULONG)(pSocket->RecvTimeout / WDF_TIMEOUT_TO_MS);
            pOpt->optlen = sizeof(ULONG);
            break;

        case SO_RCVLOWAT:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONG)pOptVal = pSocket->RcvLowat;
            pOpt->optlen = sizeof(ULONG);
            break;

        case SO_VM_SOCKETS_BUFFER_SIZE:
            if (pOpt->optlen < sizeof(ULONGLONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONGLONG)pOptVal = pSocket->buf_alloc;
            pOpt->optlen = sizeof(ULONGLONG);
            break;

        case SO_VM_SOCKETS_BUFFER_MAX_SIZE:
            if (pOpt->optlen < sizeof(ULONGLONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONGLONG)pOptVal = pSocket->BufferMaxSize;
            pOpt->optlen = sizeof(ULONGLONG);
            break;

        case SO_VM_SOCKETS_BUFFER_MIN_SIZE:
            if (pOpt->optlen < sizeof(ULONGLONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            *(PULONGLONG)pOptVal = pSocket->BufferMinSize;
            pOpt->optlen = sizeof(ULONGLONG);
            break;

        case SO_VM_SOCKETS_CONNECT_TIMEOUT:
            if (pOpt->optlen < sizeof(struct timeval))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            else
            {
                struct timeval *tv = (struct timeval *)pOptVal;

                tv->tv_sec = (long)NANO_TO_SEC(pSocket->ConnectTimeout);
                tv->tv_usec = (long)NANO_TO_USEC(pSocket->ConnectTimeout - SEC_TO_NANO((LONGLONG)tv->tv_sec));

                pOpt->optlen = sizeof(*tv);
            }
            break;
        default:
            status = STATUS_NOT_IMPLEMENTED;
    }

    if (NT_SUCCESS(status))
    {
        *pLength = sizeof(*pOpt);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);

    return status;
}

__inline VOID VIOSockSetLinger(IN PSOCKET_CONTEXT pSocket, IN PLINGER pLinger)
{
    if (pLinger->l_onoff)
    {
        pSocket->LingerTime = pLinger->l_linger;
        VIOSockSetFlag(pSocket, SOCK_LINGER);
    }
    else
    {
        VIOSockResetFlag(pSocket, SOCK_LINGER);
    }
}

static VOID VIOSockRxUpdateBufferSize(IN PSOCKET_CONTEXT pSocket, IN ULONG uBufferSize)
{
    if (uBufferSize > pSocket->BufferMaxSize)
    {
        uBufferSize = pSocket->BufferMaxSize;
    }

    if (uBufferSize < pSocket->BufferMinSize)
    {
        uBufferSize = pSocket->BufferMinSize;
    }

    if (uBufferSize != pSocket->buf_alloc)
    {
        pSocket->buf_alloc = uBufferSize;
        VIOSockSendCreditUpdate(pSocket);
    }
}

// Not pageable - acquires RxLock, which raises IRQL to DISPATCH_LEVEL, so it must
// not sit in the PAGE section like its paged caller VIOSockSetSockOpt. Applies the
// SO_RCVLOWAT mark (coercing 0 to 1 like Linux), then reconciles the sticky FD_READ
// event against the new mark and kicks a credit update if the sender is unaware of
// bytes we already consumed.
static VOID VIOSockSetRcvLowat(IN PSOCKET_CONTEXT pSocket, IN ULONG Val)
{
    BOOLEAN bSendUpdate;
    BOOLEAN bReadReady;

    if (Val == 0)
    {
        Val = 1; // mirror Linux 'val ? : 1'
    }

    WdfSpinLockAcquire(pSocket->RxLock);
    // Kick the sender if we don't have enough buffered to satisfy the new low-water
    // mark and the peer is unaware of bytes we already consumed.
    bSendUpdate = (pSocket->RxBytes < Val) && (pSocket->fwd_cnt != pSocket->last_fwd_cnt);
    pSocket->RcvLowat = Val;
    bReadReady = VIOSockRxReadReady(pSocket);
    WdfSpinLockRelease(pSocket->RxLock);

    // The FD_READ event bit is sticky, unlike Linux which recomputes readability from
    // rx_bytes on every poll. Reconcile it against the new mark: data may already be
    // buffered (it can arrive before this call), so set FD_READ when the mark is now
    // met and clear it otherwise.
    if (bReadReady)
    {
        VIOSockEventSetBitLocked(pSocket, FD_READ_BIT, STATUS_SUCCESS);
    }
    else
    {
        VIOSockEventClearBitLocked(pSocket, FD_READ_BIT);
    }

    if (bSendUpdate)
    {
        VIOSockSendCreditUpdate(pSocket);
    }
}

static NTSTATUS VIOSockSetSockOpt(IN WDFREQUEST Request)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PVIRTIO_VSOCK_OPT pOpt;
    SIZE_T stOptLen;
    PVOID pOptVal;
    NTSTATUS status;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pOpt), &pOpt, &stOptLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stOptLen >= sizeof(*pOpt));

    status = VIOSockSockOptLevelCheck(pOpt->level, pOpt->optname);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTLS, "Option 0x%04x at level 0x%x\n", pOpt->optname, pOpt->level);
        return status;
    }

    if (!pOpt->optlen || !pOpt->optval)
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_IOCTLS, "Invalid *optval\n");
        return pOpt->optval ? STATUS_BUFFER_TOO_SMALL : STATUS_ACCESS_VIOLATION;
    }

#ifdef _WIN64
    if (WdfRequestIsFrom32BitProcess(Request))
    {
        pOptVal = Ptr32ToPtr((void *POINTER_32)(ULONG)pOpt->optval);
    }
    else
#endif //_WIN64
    {
        pOptVal = (PVOID)pOpt->optval;
    }

    if (WdfRequestGetRequestorMode(Request) == UserMode)
    {
        WDFMEMORY Memory;
        status = WdfRequestProbeAndLockUserBufferForRead(Request, pOptVal, pOpt->optlen, &Memory);

        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR,
                        DBG_IOCTLS,
                        "WdfRequestProbeAndLockUserBufferForRead failed: 0x%x\n",
                        status);
            return status;
        }
        pOptVal = WdfMemoryGetBuffer(Memory, NULL);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "OptName: 0x%04x\n", pOpt->optname);

    switch (pOpt->optname)
    {
        case SO_LINGER:
            if (pOpt->optlen < sizeof(LINGER))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            VIOSockSetLinger(pSocket, (PLINGER)pOptVal);
            break;

        case SO_CONDITIONAL_ACCEPT:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            // Children already queued keep the mode they were created in
            if (VIOSockStateGet(pSocket) == VIOSOCK_STATE_LISTEN)
            {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            if (*(PULONG)pOptVal)
            {
                VIOSockSetFlag(pSocket, SOCK_CONDITIONAL_ACCEPT);
            }
            else
            {
                VIOSockResetFlag(pSocket, SOCK_CONDITIONAL_ACCEPT);
            }
            break;

        case SO_SNDTIMEO:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            pSocket->SendTimeout = *(PULONG)pOptVal ? WDF_ABS_TIMEOUT_IN_MS(*(PULONG)pOptVal) : MAXLONGLONG;
            break;

        case SO_RCVTIMEO:
            if (pOpt->optlen < sizeof(ULONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            pSocket->RecvTimeout = *(PULONG)pOptVal ? WDF_ABS_TIMEOUT_IN_MS(*(PULONG)pOptVal) : MAXLONGLONG;
            break;

        case SO_RCVLOWAT:
            {
                ULONG val;

                if (pOpt->optlen < sizeof(ULONG))
                {
                    status = STATUS_BUFFER_TOO_SMALL;
                    break;
                }

                val = *(PULONG)pOptVal;

                // Linux coerces a negative SO_RCVLOWAT to INT_MAX, which then fails the
                // "must not exceed the rx buffer" check; reject negatives the same way.
                if ((ULONG32)val > pSocket->buf_alloc)
                {
                    status = STATUS_INVALID_PARAMETER;
                    break;
                }

                VIOSockSetRcvLowat(pSocket, val);
                break;
            }

        case SO_VM_SOCKETS_BUFFER_SIZE:
            if (pOpt->optlen < sizeof(ULONGLONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            // BufferMinSize/MaxSize and buf_alloc are stored as ULONG32 (the wire
            // virtio_vsock_hdr.buf_alloc is u32); reject values that don't fit.
            if (*(PULONGLONG)pOptVal > MAXULONG32)
            {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            VIOSockRxUpdateBufferSize(pSocket, *(PULONG)pOptVal);
            break;

        case SO_VM_SOCKETS_BUFFER_MAX_SIZE:
            if (pOpt->optlen < sizeof(ULONGLONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            if (*(PULONGLONG)pOptVal > MAXULONG32)
            {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            pSocket->BufferMaxSize = *(PULONG)pOptVal;
            VIOSockRxUpdateBufferSize(pSocket, pSocket->buf_alloc);
            break;

        case SO_VM_SOCKETS_BUFFER_MIN_SIZE:
            if (pOpt->optlen < sizeof(ULONGLONG))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }

            if (*(PULONGLONG)pOptVal > MAXULONG32)
            {
                status = STATUS_INVALID_PARAMETER;
                break;
            }

            pSocket->BufferMinSize = *(PULONG)pOptVal;
            VIOSockRxUpdateBufferSize(pSocket, pSocket->buf_alloc);
            break;

        case SO_VM_SOCKETS_CONNECT_TIMEOUT:
            if (pOpt->optlen < sizeof(struct timeval))
            {
                status = STATUS_BUFFER_TOO_SMALL;
                break;
            }
            else
            {
                struct timeval *tv = (struct timeval *)pOptVal;
                LONGLONG llTimeout = 0;

                if (tv->tv_sec >= 0 && tv->tv_usec < USEC_PER_SEC && tv->tv_sec < (LONG_MAX / 1000 - 1))
                {
                    llTimeout = SEC_TO_NANO(tv->tv_sec) + USEC_TO_NANO(tv->tv_usec);
                }

                if (!llTimeout)
                {
                    llTimeout = VSOCK_DEFAULT_CONNECT_TIMEOUT;
                }

                pSocket->ConnectTimeout = llTimeout;
            }
            break;

        default:
            // an unknown option must fail, otherwise setsockopt silently
            // succeeds; WSAENOPROTOOPT (see NtStatusToWsaError)
            status = STATUS_NOT_IMPLEMENTED;
            break;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);

    return status;
}

static NTSTATUS VIOSockIoctl(IN WDFREQUEST Request, OUT size_t *pLength)
{
    PSOCKET_CONTEXT pSocket = GetSocketContextFromRequest(Request);
    PDEVICE_CONTEXT pContext = GetDeviceContextFromRequest(Request);
    PVIRTIO_VSOCK_IOCTL_IN pInParams;
    BOOLEAN bIs32BitProcess = FALSE;
    SIZE_T stInParamsLen;
    PVOID lpvOutBuffer = NULL;
    SIZE_T stOutBufferLen = 0;
    NTSTATUS status;
    PVOID lpvInBuffer = NULL;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    status = WdfRequestRetrieveInputBuffer(Request, sizeof(*pInParams), &pInParams, &stInParamsLen);
    if (!NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveInputBuffer failed: 0x%x\n", status);
        return status;
    }

    // minimum length guaranteed by WdfRequestRetrieveInputBuffer above
    _Analysis_assume_(stInParamsLen >= sizeof(*pInParams));

    if (pInParams->dwIoControlCode & IOC_OUT)
    {
        status = WdfRequestRetrieveOutputBuffer(Request, 0, &lpvOutBuffer, &stOutBufferLen);
        if (!NT_SUCCESS(status))
        {
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "WdfRequestRetrieveOutputBuffer failed: 0x%x\n", status);
            return status;
        }
    }

    if (pInParams->cbInBuffer)
    {
#ifdef _WIN64
        if (WdfRequestIsFrom32BitProcess(Request))
        {
            bIs32BitProcess = TRUE;
            lpvInBuffer = Ptr32ToPtr((void *POINTER_32)(ULONG)pInParams->lpvInBuffer);
        }
        else
#endif //_WIN64
        {
            lpvInBuffer = (PVOID)pInParams->lpvInBuffer;
        }

        if (lpvInBuffer)
        {
            if (WdfRequestGetRequestorMode(Request) == UserMode)
            {
                WDFMEMORY Memory;
                status = WdfRequestProbeAndLockUserBufferForRead(Request, lpvInBuffer, pInParams->cbInBuffer, &Memory);

                if (!NT_SUCCESS(status))
                {
                    TraceEvents(TRACE_LEVEL_ERROR,
                                DBG_IOCTLS,
                                "WdfRequestProbeAndLockUserBufferForRead failed: 0x%x\n",
                                status);
                    return status;
                }
                lpvInBuffer = WdfMemoryGetBuffer(Memory, NULL);
            }
        }
        else
        {
            status = STATUS_INVALID_PARAMETER;
        }
    }

    if (NT_SUCCESS(status))
    {
        TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "dwIoControlCode: 0x%08x\n", pInParams->dwIoControlCode);

        switch (pInParams->dwIoControlCode)
        {
            case FIONREAD:
                if (stOutBufferLen >= sizeof(ULONG))
                {
                    *(PULONG)lpvOutBuffer = VIOSockRxHasData(pSocket);
                    *pLength = sizeof(ULONG);
                    status = STATUS_SUCCESS;
                }
                else
                {
                    status = STATUS_INVALID_PARAMETER;
                }
                break;

            case SIO_VSOCK_OUTQ:
                if (stOutBufferLen >= sizeof(ULONG))
                {
                    // Bytes accepted from the application but not yet consumed
                    // by the host — Linux SIOCOUTQ (unsent_bytes) parity, NOT
                    // the peer-acked window (tx_cnt - peer_fwd_cnt): the value
                    // must drain to zero without the peer reading. Loopback
                    // delivery is synchronous, so loopback sockets report 0.
                    *(PULONG)lpvOutBuffer = (ULONG)pSocket->BytesUnsent;
                    *pLength = sizeof(ULONG);
                    status = STATUS_SUCCESS;
                }
                else
                {
                    status = STATUS_INVALID_PARAMETER;
                }
                break;

            case FIONBIO:
                if (pInParams->cbInBuffer >= sizeof(ULONG))
                {
                    status = VIOSockSetNonBlocking(pSocket, !!(*(PULONG)lpvInBuffer));
                }
                else
                {
                    status = STATUS_INVALID_PARAMETER;
                }
                break;

            case SIO_EXT_POLL:
                status = VIOSockPoll(Request,
                                     bIs32BitProcess,
                                     (PVIOSOCK_POLL_DATA)lpvInBuffer,
                                     pInParams->cbInBuffer,
                                     (PVIOSOCK_POLL_DATA)lpvOutBuffer,
                                     stOutBufferLen,
                                     pLength);
                break;

            case SIO_ADDRESS_LIST_QUERY:
                // The only local address is the guest CID. Return it as a flat
                // SOCKADDR_VM; the WSP library (which owns the user-mode output
                // buffer) wraps it into the caller's SOCKET_ADDRESS_LIST with a
                // valid user-mode lpSockaddr pointer.
                if (stOutBufferLen >= sizeof(SOCKADDR_VM))
                {
                    PSOCKADDR_VM pAddr = (PSOCKADDR_VM)lpvOutBuffer;

                    RtlZeroBytes(pAddr, sizeof(*pAddr));
                    pAddr->svm_family = AF_VSOCK;
                    pAddr->svm_cid = (ULONG32)pContext->Config.guest_cid;
                    pAddr->svm_port = 0;
                    *pLength = sizeof(SOCKADDR_VM);
                    status = STATUS_SUCCESS;
                }
                else
                {
                    *pLength = sizeof(SOCKADDR_VM);
                    status = STATUS_BUFFER_TOO_SMALL;
                }
                break;

            case SIO_ADDRESS_LIST_CHANGE:
                // Pend until the local address (guest CID) changes on a transport
                // reset; completed from VIOSockEvtVqProcess -> VIOSockAddressListChange.
                // The device-wide manual queue holds any number of pending requests
                // and owns their cancellation.
                status = WdfRequestForwardToIoQueue(Request, pContext->AddrChangeQueue);
                if (NT_SUCCESS(status))
                {
                    status = STATUS_PENDING;
                }
                break;

            default:
                status = STATUS_NOT_SUPPORTED;
                break;
        }
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);

    return status;
}

NTSTATUS
VIOSockDeviceControl(IN WDFREQUEST Request, IN ULONG IoControlCode, IN OUT size_t *pLength)
{
    NTSTATUS status = STATUS_SUCCESS;

    PAGED_CODE();

    TraceEvents(TRACE_LEVEL_VERBOSE,
                DBG_IOCTLS,
                "<-- %s, code: 0x%08x, socket %d\n",
                __FUNCTION__,
                IoControlCode,
                GetSocketContextFromRequest(Request)->SocketId);

    *pLength = 0;

    switch (IoControlCode)
    {
        case IOCTL_SOCKET_BIND:
            status = VIOSockBind(Request);
            break;
        case IOCTL_SOCKET_CONNECT:
            status = VIOSockConnect(Request);
            break;
        case IOCTL_SOCKET_RECV:
            status = VIOSockRecvBuffered(Request);
            break;
        case IOCTL_SOCKET_RECV_EX:
            status = VIOSockRecvEx(Request);
            break;
        case IOCTL_SOCKET_SEND:
            status = VIOSockSendBuffered(Request);
            break;
        case IOCTL_SOCKET_SEND_EX:
            status = VIOSockSendEx(Request);
            break;
        case IOCTL_SOCKET_WAIT_FOR_LISTEN:
            status = VIOSockWaitForListen(Request);
            break;
        case IOCTL_SOCKET_SHUTDOWN:
            status = VIOSockShutdown(Request);
            break;
        case IOCTL_SOCKET_LISTEN:
            status = VIOSockListen(Request);
            break;
        case IOCTL_SOCKET_ENUM_NET_EVENTS:
            status = VIOSockEnumNetEvents(Request, pLength);
            break;
        case IOCTL_SOCKET_EVENT_SELECT:
            status = VIOSockEventSelect(Request);
            break;
        case IOCTL_SOCKET_GET_PEER_NAME:
            status = VIOSockGetPeerName(Request, pLength);
            break;
        case IOCTL_SOCKET_GET_SOCK_NAME:
            status = VIOSockGetSockName(Request, pLength);
            break;
        case IOCTL_SOCKET_GET_SOCK_OPT:
            status = VIOSockGetSockOpt(Request, pLength);
            break;
        case IOCTL_SOCKET_SET_SOCK_OPT:
            status = VIOSockSetSockOpt(Request);
            break;
        case IOCTL_SOCKET_IOCTL:
            status = VIOSockIoctl(Request, pLength);
            break;
        default:
            TraceEvents(TRACE_LEVEL_ERROR, DBG_IOCTLS, "Invalid socket ioctl\n");
            status = STATUS_INVALID_DEVICE_REQUEST;
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_IOCTLS, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);
    return status;
}

_Requires_lock_not_held_(pSocket->StateLock) NTSTATUS VIOSockStateValidate(PSOCKET_CONTEXT pSocket, BOOLEAN bTx)
{
    NTSTATUS status;
    BOOLEAN bIsShutdown, bIsPeerShutdown;

    WdfSpinLockAcquire(pSocket->StateLock);

    if (bTx)
    {

        bIsShutdown = pSocket->Shutdown & VIRTIO_VSOCK_SHUTDOWN_SEND;
        bIsPeerShutdown = pSocket->PeerShutdown & VIRTIO_VSOCK_SHUTDOWN_RCV;
    }
    else
    {
        bIsShutdown = pSocket->Shutdown & VIRTIO_VSOCK_SHUTDOWN_RCV;
        bIsPeerShutdown = pSocket->PeerShutdown & VIRTIO_VSOCK_SHUTDOWN_SEND;
    }

    if (bIsShutdown)
    {
        status = STATUS_LOCAL_DISCONNECT;
    }
    else if (VIOSockIsFlag(pSocket, SOCK_RESET))
    {
        // Abortive close (peer RST / transport reset): both directions fail with
        // WSAECONNRESET, ahead of the PeerShutdown closed-marker that would
        // otherwise read as a graceful peer shutdown.
        status = STATUS_CONNECTION_RESET;
    }
    else if (bIsPeerShutdown)
    {
        status = STATUS_REMOTE_DISCONNECT;
    }
    else if (VIOSockStateGet(pSocket) == VIOSOCK_STATE_CLOSING)
    {
        status = STATUS_CONNECTION_RESET;
    }
    else if (VIOSockStateGet(pSocket) != VIOSOCK_STATE_CONNECTED)
    {
        status = STATUS_CONNECTION_INVALID;
    }
    else
    {
        status = STATUS_SUCCESS;
    }

    WdfSpinLockRelease(pSocket->StateLock);

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s, status: 0x%08x\n", __FUNCTION__, status);

    return status;
}

WDFFILEOBJECT
VIOSockGetFileFromHandle(IN PDEVICE_CONTEXT pContext,
                         IN ULONGLONG uSocket,
                         IN BOOLEAN bIs32BitProcess,
                         IN KPROCESSOR_MODE AccessMode)
{
    NTSTATUS status;
    PFILE_OBJECT pFileObj;
    HANDLE hSocket;

#ifdef _WIN64
    if (bIs32BitProcess)
    {
        hSocket = Handle32ToHandle((void *POINTER_32)(ULONG)uSocket);
    }
    else
#endif //_WIN64
    {
        hSocket = (HANDLE)uSocket;
    }

    // hSocket may come from an IOCTL input buffer (UserMode) or from an in-driver
    // caller (KernelMode); the caller passes its requestor mode so the per-process
    // handle-table lookup + access check is done against the right domain. Driver
    // Verifier catches KernelMode dereferences of user-scoped HANDLEs as 0xC4/0xF6.
    // Request no specific access — a socket file object grants only SYNCHRONIZE
    // to its user opener, so STANDARD_RIGHTS_REQUIRED under UserMode is refused.
    // The lookup itself is what we need; we do not use the reference for any
    // access-checked operation.
    status = ObReferenceObjectByHandle(hSocket, 0, *IoFileObjectType, AccessMode, (PVOID)&pFileObj, NULL);

    if (NT_SUCCESS(status))
    {
        // Resolve any socket of this device, whatever its state: a socket that left
        // CONNECTED (CLOSING, or CLOSE with data still buffered) is in neither the
        // connected nor the bound list, yet select/poll must still see its EOF/reset.
        WDFFILEOBJECT File = WDF_NO_HANDLE;

        // A socket file names either our FDO (viosocklib opens \Device\Viosock) or
        // the PDO (viosockwsk opens the device interface, a link to the PDO's name).
        if (pFileObj->DeviceObject == WdfDeviceWdmGetDeviceObject(pContext->ThisDevice) ||
            pFileObj->DeviceObject == WdfDeviceWdmGetPhysicalDevice(pContext->ThisDevice))
        {
            File = WdfDeviceGetFileObject(pContext->ThisDevice, pFileObj);
        }

        if (File != WDF_NO_HANDLE && GetSocketContextFromFile(File))
        {
            return File;
        }

        ObDereferenceObject(pFileObj);
    }
    else
    {
        TraceEvents(TRACE_LEVEL_WARNING, DBG_SOCKET, "ObReferenceObjectByHandle failed: 0x%x\n", status);
    }

    return WDF_NO_HANDLE;
}

// The socket named by uSocket, a handle in the caller's process (only a handle-table lookup:
// no I/O reaches it), else the request's own (NULL for a control file)
NTSTATUS
VIOSockGetRequestSocket(IN WDFREQUEST Request, IN ULONGLONG uSocket, OUT PSOCKET_CONTEXT *ppSocket)
{
    WDFFILEOBJECT File;

    if (!uSocket)
    {
        *ppSocket = GetSocketContextFromRequest(Request);
        return STATUS_SUCCESS;
    }

    File = VIOSockGetFileFromHandle(GetDeviceContextFromRequest(Request),
                                    uSocket,
                                    WdfRequestIsFrom32BitProcess(Request),
                                    WdfRequestGetRequestorMode(Request));
    if (File == WDF_NO_HANDLE)
    {
        return STATUS_INVALID_HANDLE;
    }

    *ppSocket = GetSocketContextFromFile(File);
    return STATUS_SUCCESS;
}

// Drop a listener's stale wire pends on a transport reset (OP_REQUEST predates
// it). Loopback pends and post-reset wire pends (current generation) survive.
// CONNECTED children are reset through ConnectedList and stay queued; CONNECTING ones go
_Requires_lock_not_held_(pListenSocket->RxLock) static VOID VIOSockAcceptDrainWire(IN PSOCKET_CONTEXT pListenSocket)
{
    PDEVICE_CONTEXT pContext = GetDeviceContextFromSocket(pListenSocket);
    LIST_ENTRY drainList;
    PLIST_ENTRY pEntry;

    InitializeListHead(&drainList);

    WdfSpinLockAcquire(pListenSocket->RxLock);
    for (pEntry = pListenSocket->AcceptList.Flink; pEntry != &pListenSocket->AcceptList;)
    {
        PSOCKET_CONTEXT pChild = CONTAINING_RECORD(pEntry, SOCKET_CONTEXT, AcceptLink);

        pEntry = pEntry->Flink;
        if (VIOSockStateGet(pChild) == VIOSOCK_STATE_CONNECTING && !IsLoopbackSocket(pChild) &&
            pChild->ConnectGeneration != pContext->ResetGeneration)
        {
            VIOSockAcceptUnlink(pListenSocket, pChild);
            InsertTailList(&drainList, &pChild->AcceptLink);
        }
    }
    WdfSpinLockRelease(pListenSocket->RxLock);

    while (!IsListEmpty(&drainList))
    {
        PSOCKET_CONTEXT pChild = CONTAINING_RECORD(RemoveHeadList(&drainList), SOCKET_CONTEXT, AcceptLink);

        VIOSockStateSetLocked(pChild, VIOSOCK_STATE_CLOSE); // as on a peer reset: nobody to send a reset to
        VIOSockAcceptDrop(pChild);
    }
}

VOID VIOSockHandleTransportReset(IN PDEVICE_CONTEXT pContext)
{
    LIST_ENTRY resetList;  // CONNECTED, removed from ConnectedList
    LIST_ENTRY listenList; // LISTEN, left in BoundList
    ULONG i;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_HW_ACCESS, "--> %s\n", __FUNCTION__);

    InitializeListHead(&resetList);
    InitializeListHead(&listenList);

    WdfSpinLockAcquire(pContext->ConnectedLock);
    // Bump the generation under the lock: a connect/accept whose VIOSockConnectedAdd
    // has not yet taken this lock will see the newer value and fail, instead of
    // becoming a lost CONNECTED socket this drain can no longer see.
    ++pContext->ResetGeneration;
    for (i = 0; i < WdfCollectionGetCount(pContext->ConnectedList);)
    {
        WDFSOCKET Socket = WdfCollectionGetItem(pContext->ConnectedList, i);
        PSOCKET_CONTEXT pCurrentSocket = GetSocketContext(Socket);

        if (IsLoopbackSocket(pCurrentSocket))
        {
            ++i;
            continue;
        }

        // Remove now (a late Rx mustn't match a torn-down socket); don't advance
        // i, the removed entry's successor slides into slot i.
        VIOSockSocketObjectReference(pCurrentSocket);
        WdfCollectionRemove(pContext->ConnectedList, Socket);
        pCurrentSocket->InConnectedList = FALSE;
        InsertTailList(&resetList, &pCurrentSocket->ResetLink);
    }
    WdfSpinLockRelease(pContext->ConnectedLock);

    // Model as a peer RST: SOCK_RESET makes recv/send report WSAECONNRESET (via
    // VIOSockStateValidate), plus the generic PeerShutdown closed-marker the
    // readiness predicate keys off.
    while (!IsListEmpty(&resetList))
    {
        PSOCKET_CONTEXT pCurrentSocket = CONTAINING_RECORD(RemoveHeadList(&resetList), SOCKET_CONTEXT, ResetLink);

        BOOLEAN bWasConnected;

        WdfSpinLockAcquire(pCurrentSocket->StateLock);
        bWasConnected = (VIOSockStateSet(pCurrentSocket, VIOSOCK_STATE_CLOSE) == VIOSOCK_STATE_CONNECTED);
        if (bWasConnected)
        {
            VIOSockSetFlag(pCurrentSocket, SOCK_RESET);
            pCurrentSocket->PeerShutdown = VIRTIO_VSOCK_SHUTDOWN_MASK;
            VIOSockEventSetBit(pCurrentSocket, FD_CLOSE_BIT, STATUS_CONNECTION_RESET);
        }
        WdfSpinLockRelease(pCurrentSocket->StateLock);

        // Drain parked blocking recvs: PeerShutdown is set, so they complete with
        // EOF now instead of hanging until the socket is closed.
        if (bWasConnected)
        {
            VIOSockReadProcessQueue(pCurrentSocket);
            // Parked blocking sends wait for credit that never comes after a reset;
            // the pump's per-bite validation fails them with WSAECONNRESET.
            VIOSockWriteProcessQueue(pCurrentSocket);
        }

        VIOSockSocketObjectDereference(pCurrentSocket);
    }

    // CONNECTING and LISTEN sockets live in BoundList; reference but do not remove
    // them - their port binding must survive the reset.
    WdfSpinLockAcquire(pContext->BoundLock);
    for (i = 0; i < WdfCollectionGetCount(pContext->BoundList); ++i)
    {
        WDFSOCKET Socket = WdfCollectionGetItem(pContext->BoundList, i);
        PSOCKET_CONTEXT pCurrentSocket = GetSocketContext(Socket);

        if (IsLoopbackSocket(pCurrentSocket))
        {
            continue;
        }

        switch (VIOSockStateGet(pCurrentSocket))
        {
            case VIOSOCK_STATE_CONNECTING:
                VIOSockSocketObjectReference(pCurrentSocket);
                InsertTailList(&resetList, &pCurrentSocket->ResetLink);
                break;
            case VIOSOCK_STATE_LISTEN:
                VIOSockSocketObjectReference(pCurrentSocket);
                InsertTailList(&listenList, &pCurrentSocket->ResetLink);
                break;
            default:
                break;
        }
    }
    WdfSpinLockRelease(pContext->BoundLock);

    // Fail each in-flight connect (FD_CONNECT + complete the pended IRP). The
    // RxLock pended-request slot arbitrates the race with a concurrent Rx.
    while (!IsListEmpty(&resetList))
    {
        PSOCKET_CONTEXT pCurrentSocket = CONTAINING_RECORD(RemoveHeadList(&resetList), SOCKET_CONTEXT, ResetLink);
        WDFREQUEST PendedRequest = WDF_NO_HANDLE;

        VIOSockPendedRequestGetLocked(pCurrentSocket, &PendedRequest);

        WdfSpinLockAcquire(pCurrentSocket->StateLock);
        if (VIOSockStateGet(pCurrentSocket) == VIOSOCK_STATE_CONNECTING)
        {
            VIOSockStateSet(pCurrentSocket, VIOSOCK_STATE_CLOSE);
            VIOSockEventSetBit(pCurrentSocket, FD_CONNECT_BIT, STATUS_CONNECTION_RESET);
        }
        WdfSpinLockRelease(pCurrentSocket->StateLock);

        if (PendedRequest != WDF_NO_HANDLE)
        {
            WdfRequestComplete(PendedRequest, STATUS_CONNECTION_RESET);
        }

        VIOSockSocketObjectDereference(pCurrentSocket);
    }

    // Drop each listener's stale wire pending connections.
    while (!IsListEmpty(&listenList))
    {
        PSOCKET_CONTEXT pCurrentSocket = CONTAINING_RECORD(RemoveHeadList(&listenList), SOCKET_CONTEXT, ResetLink);

        VIOSockAcceptDrainWire(pCurrentSocket);
        VIOSockSocketObjectDereference(pCurrentSocket);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_HW_ACCESS, "<-- %s\n", __FUNCTION__);
}

VOID VIOSockAddressListChange(IN PDEVICE_CONTEXT pContext)
{
    WDFREQUEST Request;

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "--> %s\n", __FUNCTION__);

    // The local address list (the guest CID) changed - complete every pended
    // SIO_ADDRESS_LIST_CHANGE notification. Runs at DISPATCH_LEVEL from the event
    // virtqueue path, so it must not be paged.
    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(pContext->AddrChangeQueue, &Request)))
    {
        WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, 0);
    }

    TraceEvents(TRACE_LEVEL_VERBOSE, DBG_SOCKET, "<-- %s\n", __FUNCTION__);
}
