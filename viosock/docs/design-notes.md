# viosock design notes

What to know before changing the driver (`sys`), the Winsock provider (`lib`,
viosocklib.dll) or the kernel WSK library (`wsk`). Where MSDN and Linux
`af_vsock` disagree, viosock follows MSDN.

## Components ship as a set

- `sys/public.h` is an unversioned private ABI (IOCTL numbers, parameter
  blocks, create EAs). Build and deploy `sys`, `lib` and `wsk` from one tree.
  A mismatched DLL fails in odd ways, for example a renumbered IOCTL comes
  back as WSAENOTSOCK.
- An accept create without a connection sequence comes from an older lib and
  is refused with `STATUS_NOT_SUPPORTED`.

## I/O path matrix

| Request | Path |
|---|---|
| recv/send, one buffer <= 8K | `IOCTL_SOCKET_RECV` / `IOCTL_SOCKET_SEND`, METHOD_BUFFERED |
| larger, more than one WSABUF, or `MSG_ZEROCOPY` | `IOCTL_SOCKET_RECV_EX` / `SEND_EX`, locked MDL chain |
| `ReadFile` / `WriteFile` (`_open_osfhandle`) | `IRP_MJ_READ` / `IRP_MJ_WRITE`, Direct I/O; never used by recv/send |

- The lib routes by request shape (buffer count and size); the only flag that
  matters is `MSG_ZEROCOPY`, which forces `SEND_EX` because only its parameter
  block can carry the flag. The thresholds
  (`VIOSOCK_SMALL_RECV/SEND_THRESHOLD`, measured with vsock_perf) exist only in
  `lib/viosocklib.h`.
- In `_EX` the WSABUF array is inline in the input block, in a fixed wire
  layout that is the same for WoW64. The data pointers are locked only in
  `VIOSockEvtIoInCallerContext`. The byte count returns in `IRP.Information`,
  and an output buffer is rejected. Limits: 64 buffers and 64 MB pinned. A
  larger recv is truncated, except under `MSG_WAITALL`, which fails with
  WSAEOPNOTSUPP.
- `VIOSockDeviceControlEx(bSyncIo)` must match the handle's real mode
  (`VIOSockIsSyncSocket`). With FALSE the lib waits on its own event; TRUE on
  an overlapped handle gives a synchronous caller WSA_IO_PENDING.

## Socket lifetime

- A socket is a WDF object parented to the device, with a driver `RefCount`.
  The file context points to it. The owner drops its reference through
  `VIOSockSocketObjectDelete`. Code that uses a socket across a lock gap takes
  `VIOSockSocketObjectReference`. `WdfObjectReference` does not keep the child
  locks and queues alive. The last dereference may run at DISPATCH_LEVEL; KMDF
  defers the PASSIVE_LEVEL dispose.
- A create without EA opens a control file, with no socket behind it.
- `VIOSockGetFileFromHandle` resolves a handle to a socket in O(1):
  `ObReferenceObjectByHandle` in the requestor mode, plus a check that the file
  belongs to our FDO or PDO (viowsk opens the device interface).
- A request that arrives after cleanup has started (`SOCK_CLEANUP`) fails with
  `STATUS_CANCELLED`, like the requests the cleanup purges.
- The lib checks handle ownership (`IOCTL_SOCKET_INFO` on a per-call control
  file) only in WSPGetSockOpt, through which ws2_32 resolves an unknown
  handle. WSPCloseSocket closes without it: a leaked socket is worse than the
  unlikely close of a reused foreign handle.

## Accept and conditional accept

- OP_REQUEST creates a child socket at once and queues it on the listener.
  `IOCTL_SOCKET_WAIT_FOR_LISTEN` hands out a queued connection. The create
  naming the listener and the sequence adopts the child, or fails with
  `STATUS_CONNECTION_ABORTED` if the connection is gone, and the lib waits
  again.
- `SO_CONDITIONAL_ACCEPT` controls only when OP_RESPONSE is sent: without the
  option it is sent at once, with it only on accept. The WSAAccept condition
  function, CF_DEFER and CF_REJECT work in both modes.
- `IOCTL_SOCKET_DEFER_ACCEPT` gives a connection back: REJECT (RST), POSTPONE
  (CF_DEFER) or RETURN (a failed accept; re-arms FD_ACCEPT). It is a device
  IOCTL that names the listener by handle (0 = the target file). The lib sends
  it on a per-call control file because a pended WAIT_FOR_LISTEN holds a 
  synchronous listener's file.
- The backlog counts children. SOMAXCONN is capped at 200, `SOMAXCONN_HINT(N)`
  is clipped to 200..65535, and 0 queues one connection.

## State before event

- Set the socket state before raising the event that reports it. The
  select/poll predicates (`VIOSockSelectReadable/Writable/ConnectFailed`) read
  durable state without locks (state, `PeerShutdown`, `EventsStatus`).
- Every close path sets `PeerShutdown` to the full mask (`VIOSockDoClose`,
  transport reset). The readable predicate depends on it.

## Shutdown, reset, close

| Condition | recv | send |
|---|---|---|
| own shutdown of that direction | WSAESHUTDOWN (`SD_RECEIVE` discards buffered data) | WSAESHUTDOWN |
| peer shutdown of that direction | buffered data, then EOF | WSAESHUTDOWN |
| peer RST or transport reset (`SOCK_RESET`) | buffered data, then WSAECONNRESET | WSAECONNRESET |
| RST after the peer's full graceful shutdown | buffered data, then EOF | WSAESHUTDOWN |

- Linux gives EOF for recv after a peer RST; viosock gives WSAECONNRESET
  (MSDN).
- FD_CLOSE is raised on the peer's first send-shutdown (success), and on an RST
  (WSAECONNRESET unless the peer had already shut down both directions).
- A connect answered with RST fails with WSAECONNREFUSED.
- `closesocket` never waits for the peer's ack, which the peer may send only
  after reading its data. Without linger it sends SHUTDOWN. `SO_LINGER` 0
  sends RST. `SO_LINGER` N waits up to N s for the unsent bytes to drain
  (`TxIdleEvent`).
- A packet with no live socket gets an RST (`VIOSockRxPktNeedsReset`), unless
  it is an RST itself (no ping-pong) or CREDIT_UPDATE/REQUEST: a peer still
  reading after our close keeps sending credit packets, and an RST would cut
  off its unread data.
- Cleanup sends its outbound packets (SHUTDOWN, RST) before draining the
  queues.

## Transport reset

`VIOSockHandleTransportReset` (also replayed by QEMU on restore/migration):

- Takes a referenced snapshot of the CONNECTED, CONNECTING and LISTEN sockets
  under the collection locks, then handles each socket under its own
  StateLock.
- CONNECTED goes to CLOSE with `SOCK_RESET`, a full `PeerShutdown` and
  FD_CLOSE(reset), and its parked recv/send requests are woken. CONNECTING
  fails with a reset. Listeners survive; only their stale wire pending
  connections are dropped.
- `ResetGeneration` is bumped under ConnectedLock. Connect and accept (at
  OP_REQUEST time) record it, and `VIOSockConnectedAdd` refuses a stale
  generation, so no connection set up before the reset can turn CONNECTED
  after the drain.
- Loopback sockets are not touched. Their peer is stored as
  `VMADDR_CID_LOCAL`, so a CID change does not affect them.

## SO_ERROR and status mapping

- `SoError` is set only when an FD event is recorded with a failure status, and
  cleared only by `getsockopt(SO_ERROR)`. Successful calls do not clear it
  (MSDN). An unknown option returns `STATUS_NOT_IMPLEMENTED`, which the lib maps
  to WSAENOPROTOOPT.
- The `default` case of `NtStatusToWsaError` passes the raw NTSTATUS through.
  It stays as a canary. Add a row only when a real path delivers that status
  to user mode; for example `STATUS_REMOTE_DISCONNECT` never does (Rx turns it
  into EOF, Tx into `STATUS_PIPE_DISCONNECTED`, which is WSAESHUTDOWN).

## WSAPoll and address-list IOCTLs

- For an LSP, `ws2_32!WSAPoll` calls `WSPIoctl(SIO_EXT_POLL)`; there is no
  WSPPoll and no `IOCTL_AFD_POLL`. The lib forwards the call, and the kernel
  (`VIOSockPoll`) validates it (1..FD_SETSIZE fds) and waits using the select
  machinery. A peer close gives POLLHUP (graceful) or POLLERR (reset); a
  failed connect gives POLLERR; a closing socket or a bad handle gives
  POLLNVAL.
- `SIO_ADDRESS_LIST_QUERY`: the kernel returns a flat SOCKADDR_VM (guest CID),
  and the lib builds the SOCKET_ADDRESS_LIST. A METHOD_BUFFERED reply cannot
  carry the user-mode `lpSockaddr`.
- `SIO_ADDRESS_LIST_CHANGE` pends on `AddrChangeQueue` and completes when
  `guest_cid` changes. The driver rereads the CID on a transport reset event
  and on D0 entry; a reset or resume that keeps the CID does not complete it.
  The queue has no `EvtIoCanceledOnQueue`: KMDF completes a request canceled
  in a queue by itself.

## CID rules

- bind accepts the guest CID or `VMADDR_CID_ANY`. Bindings are port-only.
- connect accepts the hypervisor CID, the host CID, or a local CID (the
  guest's own or `VMADDR_CID_LOCAL`). A local CID makes a loopback connection
  that bypasses the virtqueues.
- getsockname returns the guest CID, or `VMADDR_CID_LOCAL` for a loopback
  socket. Accept reports a loopback peer as `VMADDR_CID_LOCAL`.

## Tx flow control

- Each socket has a `WriteQueue` and a slicer pump. Each bite reserves up to
  64K of peer credit before it joins the global `TxList`, so `TxList` holds
  only entries backed by credit and there is no head-of-line blocking. Control
  packets bypass credit; `VIOSockTxMoreReplies` throttles Rx to stop replies
  from flooding the Tx vq.
- The window is `min(peer_buf_alloc, buf_alloc) - (tx_cnt - peer_fwd_cnt)`,
  the same formula as Linux.
- A blocking send parks in the `WriteQueue` until it has credit (with
  `SO_SNDTIMEO`) and completes only when every byte is queued. A non-blocking
  send completes with the partial count, or with WSAEWOULDBLOCK and an armed
  FD_WRITE re-record (`SOCK_TX_WAIT`). Linux waits in the AF layer instead,
  with the same visible behaviour.
- Sends are copied into lookaside buffers by default, and the request
  completes once it is sliced. `MSG_ZEROCOPY` (the Linux value) pins the user
  pages and completes when the host has consumed them. It is refused on
  non-blocking sockets (stricter than Linux) and falls back to a copy on
  loopback.

## Rx

- The Rx pool uses 4K common buffers, and a packet of 128 bytes or less is
  merged into the previous buffer, as in Linux. Larger buffers would not save a
  copy and would increase pinned memory. The pool holds 1.5x the vq size
  because buffers held by sockets cannot be reposted and the DPC cannot
  allocate. An empty pool postpones refill; nothing is dropped.
- The read matcher (`VIOSockReadProcessQueue`) is a single-instance worker per
  socket. `ReadQueue` has no ready-notify. A request that cannot be filled is
  requeued and ends the pass (FIFO), so the worker cannot spin.

## DMA, power

- Tx payloads are passed to the device as raw physical addresses: lookaside
  memory via `MmGetPhysicalAddress`, zero-copy pages via the MDL PFNs. This is
  valid only without an IOMMU. Rx buffers, Tx headers and the event ring are
  common buffers.
- select/poll requests are driver-owned on a power-managed queue, so
  `EvtDeviceSelfManagedIoSuspend` completes them (WSAENETDOWN) to avoid a 0x9F
  bugcheck. Per-socket queues hold their requests framework-owned and are
  paused by WDF.
- Teardown sets `TxVq`/`RxVq` to NULL under their locks, and vq processing
  bails when it finds NULL. File cleanup is not power-managed.

## Performance

- `VIRTIO_RING_F_EVENT_IDX` is negotiated when it is offered. It reduces Rx
  interrupts and short reads; Tx is unaffected.
- 64K packets are a hard limit: vhost rejects larger ones.
- A `MSG_ZEROCOPY` call costs a full host round trip, so it pays off only for
  large sends.
- Guest CPU: without a vPMU (`-cpu ...,pmu=on`) ETW has no CPU sampling, only
  DPC/ISR and context-switch data. The `_Total` instance of
  `Win32_PerfRawData_PerfOS_Processor` is an average, so sum the per-CPU
  instances.
- The default `buf_alloc` is 256K. `SO_VM_SOCKETS_BUFFER_SIZE` is clamped to
  [MIN, MAX], so set `SO_VM_SOCKETS_BUFFER_MAX_SIZE` first.
