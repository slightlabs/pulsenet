# Windows: IOCP fallback design {#iocp-fallback}

**Status: design only, not implemented.** This is the plan to follow if a
Windows update breaks the AFD backend (PL-08).

## Why a fallback is needed

The Windows backend (`src/backend/afd/`) gets socket readiness from
`IOCTL_AFD_POLL`, an undocumented driver request. wepoll, libuv and Rust's
mio depend on it too, and it has not changed since Windows Vista. Still,
Microsoft does not promise to keep it. CI runs the full test suite on
Windows for every commit, so a break would show up there, or as
`EventManager` construction failing on a user's machine.

## Constraint: keep the readiness model

Everything above `pulse::detail::Poller` assumes readiness: "this socket is
readable, call `recv()` until it would block". The fallback keeps that
contract, so `TcpConnection`, `TcpServer`, `TcpClient`, `UdpSocket` and the
public API do not change. The fallback is a second `Poller` built from
documented completion-port operations, in `src/backend/iocp/`, chosen with
`make BACKEND=iocp` and, if AFD ever fails at start-up, at run time (see
below).

## Turning completions into readiness

Each socket registered with the poller is associated with the loop's
completion port (`CreateIoCompletionPort`). Readiness for each direction is
then signalled by an overlapped operation that moves no data:

| Readiness | Operation posted | Completes when | Reported as |
| --- | --- | --- | --- |
| TCP readable | zero-byte `WSARecv` | data or end of stream arrives; nothing is consumed | `kPollReadable` |
| UDP readable | `WSARecvFrom` with `MSG_PEEK` and a zero-length buffer | a datagram arrives (completes with `WSAEMSGSIZE`); the datagram stays queued | `kPollReadable` |
| Writable | zero-byte `WSASend`, posted only after a send would block | the send buffer has room again | `kPollWritable` |
| Listener readable | `AcceptEx` with a socket created in advance | a connection is accepted | `kPollReadable` |
| Connect finished | `ConnectEx` instead of `connect()` | the handshake succeeds or fails | `kPollWritable`, or `kPollError` with the status |
| Error or reset | any of the above fails | — | `kPollError`, plus `kPollHangup` for `WSAECONNRESET` / `WSAECONNABORTED` |

Zero-byte reads are the standard way to wait for data on IOCP without
pinning a receive buffer in non-paged memory for every idle connection.

The one-shot nature of these operations matches the edge-triggered contract
the AFD backend already has: a direction is reported once, and
`Poller::rearm()`, which the connection code calls when a `recv()` or
`send()` would block, posts the next zero-byte operation. Level-triggered
raw `IoWatcher`s are re-armed after every report.

## Accept and connect

`AcceptEx` and `ConnectEx` change how the socket is obtained, so they need
small Windows-only hooks in `src/sys.cpp`:

- **Accept.** The poller keeps one `AcceptEx` pending per listener (more under
  load, up to the backlog). On completion it calls `setsockopt(SO_UPDATE_ACCEPT_CONTEXT)`
  and stores the socket in a per-listener queue. Then it reports the listener
  as readable. `detail::acceptSocket()` takes from that queue first and
  returns would-block when it is empty, so `TcpServer::handleAccept()` is
  unchanged.
- **Connect.** `ConnectEx` needs a bound socket, so `detail::connectSocket()`
  binds to the wildcard address when the caller did not bind. It then starts
  `ConnectEx` and returns would-block, as a non-blocking `connect()` does.
  On completion the poller calls `setsockopt(SO_UPDATE_CONNECT_CONTEXT)` and
  reports writable or an error. `TcpClient` already waits for writable.

The `AcceptEx` and `ConnectEx` function pointers come from
`WSAIoctl(SIO_GET_EXTENSION_FUNCTION_POINTER)`, as `WSARecvMsg` already does
in `src/udp_socket.cpp`.

## Removal and lifetime

An operation in flight still completes after `Poller::remove()` or after the
socket is closed. As in the AFD backend, each socket's state is kept until
its last outstanding operation completes:

1. `remove()` marks the state dead and calls `CancelIoEx` on the socket.
2. The state stays on a zombie list.
3. Completions for dead state are dropped. The state is freed when its
   outstanding-operation count reaches zero.

Closing the socket also cancels its operations, so this covers sockets
closed without `remove()`.

## Unchanged parts

- **Wake-up:** `PostQueuedCompletionStatus` with a reserved key.
- **Timers:** the `GetQueuedCompletionStatusEx` timeout, rounded up to
  milliseconds.
- **Batch dequeue:** `GetQueuedCompletionStatusEx` takes up to
  `maxEventsPerWait` completions per call.

## Choosing the backend at run time

`createPoller()` on Windows would try AFD first. If opening `\Device\Afd` or
the first `IOCTL_AFD_POLL` fails with `STATUS_NOT_SUPPORTED` or
`STATUS_INVALID_DEVICE_REQUEST`, it would log once at `Warn` and build the
IOCP poller instead. `EventManager::backendName()` would then report
`"iocp"`, so tests and users can see which backend is in use.

## Costs compared with AFD

- One extra system call per direction when a socket goes idle: the zero-byte
  operation that re-arms it. AFD needs the same, since its poll requests are
  one-shot too.
- One pre-created socket per pending `AcceptEx`.
- Neither backend can watch handles that are not sockets on Windows.
  `IoWatcher` already documents this.

## How it would be verified

- The full test suite runs with `BACKEND=iocp` in the Windows CI jobs
  (MinGW-w64 and MSVC), alongside AFD.
- The `bench_perf` suite compares the two backends on the same machine.
