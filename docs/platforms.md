# Platform behaviour {#platforms}

Pulse hides the readiness mechanism of each OS behind one API, but some
socket behaviour differs by platform. Where Pulse can make the platforms
agree, it does, and this page says how. Where it cannot, this page says what
to expect (PL-05, NF-11). Tests that depend on a difference are marked with
the platforms they run on.

## Event backends

| Platform | Backend | Timers | Notes |
| --- | --- | --- | --- |
| Linux | `epoll`, edge-triggered | `timerfd` with an absolute deadline: nanosecond resolution | `eventfd` wake-up |
| macOS, FreeBSD | `kqueue` with `EV_CLEAR` | `kevent()` timeout in nanoseconds | `EVFILT_USER` wake-up |
| Windows | AFD polling through an I/O completion port | `GetQueuedCompletionStatusEx` timeout, rounded up to whole milliseconds; actual wake-up follows the system timer resolution (1 ms to 15.6 ms) | see [the AFD backend](#windows-afd) |
| Any POSIX (`make BACKEND=poll`) | `poll()` | `poll()` timeout, rounded up to whole milliseconds | for testing; O(handles) per wait |

`EventManager::backendName()` reports which one is in use. On every backend
a timer never fires early.

## TCP

| Behaviour | Linux | macOS / FreeBSD | Windows |
| --- | --- | --- | --- |
| `TcpServerOptions::reuseAddress` (default on) | `SO_REUSEADDR`: rebinding a port in `TIME_WAIT` works | same | **not set**: on Windows `SO_REUSEADDR` would let another process take over a port that is in use |
| `TcpServerOptions::reusePort` | `SO_REUSEPORT`: the kernel balances new connections across the listeners | `SO_REUSEPORT`: several listeners allowed, but connections are not load-balanced between them | `pulse::error::not_supported` |
| Half-close: `shutdown()` | `shutdown(SHUT_WR)` once the queue drains; the peer reads end of stream | same | `shutdown(SD_SEND)`, same effect |
| Peer half-closes | `onPeerShutdown` if set; otherwise the queue is flushed and the connection closes | same | same |
| Writing to a closed peer | never raises `SIGPIPE` (`MSG_NOSIGNAL`); the write fails with `connection_reset` or `broken_pipe` | never raises `SIGPIPE` (`SO_NOSIGPIPE`) | no signals on Windows |
| Connecting to a closed port on the same host | refused at once | refused at once | refused after about 2 seconds: Windows retries the SYN before reporting `connection_refused` |
| Keep-alive (`TcpKeepAlive`) | idle, interval and count in seconds | idle via `TCP_KEEPALIVE` on macOS | idle and interval via `SIO_KEEPALIVE_VALS`; count via `TCP_KEEPCNT` where the SDK defines it (Windows 10 version 1703 and later), else `not_supported` |
| Descriptor exhaustion while accepting (`EMFILE`) | the pending connection is reset and the server keeps accepting (TS-05) | same | not applicable: Windows has no per-process descriptor limit of this kind |

## UDP

| Behaviour | Linux | macOS | FreeBSD | Windows |
| --- | --- | --- | --- | --- |
| Batched receive and send | `recvmmsg` / `sendmmsg` | one datagram per system call | `recvmmsg` / `sendmmsg` | one datagram per system call |
| ICMP "port unreachable" after a send | reported to `onError` as `connection_refused` on a connected socket (tested) | may be reported on a connected socket (not tested) | same as macOS | reported to `onError` as `connection_reset`, also on unconnected sockets: Windows reports it on the next receive |
| `UdpOptions::bindDevice` | `SO_BINDTODEVICE` | `not_supported` | `not_supported` | `not_supported` |
| `UdpOptions::reusePort` | `SO_REUSEPORT`, load-balanced | `SO_REUSEPORT` | `SO_REUSEPORT` | `not_supported` |
| `UdpOptions::receiveDestination` | `IP_PKTINFO` / `IPV6_PKTINFO` | `IP_PKTINFO` / `IPV6_PKTINFO` | `IP_RECVDSTADDR` / `IPV6_PKTINFO` | `IP_PKTINFO` / `IPV6_PKTINFO` through `WSARecvMsg` |

A datagram larger than `UdpOptions::maxDatagramSize` is delivered truncated,
with `Datagram::truncated` set, on every platform.

## Multicast

| Behaviour | Linux | macOS / FreeBSD | Windows |
| --- | --- | --- | --- |
| Several sockets on one group and port (`UdpOptions::reuseAddress`) | `SO_REUSEADDR` | Pulse sets `SO_REUSEADDR` and `SO_REUSEPORT`: BSD shares a wildcard-bound port only with `SO_REUSEPORT` | `SO_REUSEADDR` |
| Which groups a wildcard-bound socket receives | Linux would deliver every group any socket on the host joined on that port; Pulse turns that off (`IP_MULTICAST_ALL` = 0, and `IPV6_MULTICAST_ALL` on Linux 4.20 and later), so a socket receives only its own groups, as elsewhere | own groups only | own groups only |
| `multicastLoopback` default (-1 leaves the OS default) | on | on | on |
| What `multicastLoopback` controls | whether this socket's **sent** datagrams loop back to the host | same | whether this socket **receives** looped-back datagrams. To turn loopback off portably, set it on both the sending and the receiving socket |
| `multicastTtl` default | 1 | 1 | 1 |
| Group and source-specific joins | `MCAST_JOIN_GROUP` / `MCAST_JOIN_SOURCE_GROUP` | same; macOS packs `group_req` to 4-byte alignment, which Pulse handles | same |

## Addresses

- IPv6 link-local addresses carry a scope id (`fe80::1%eth0`); Pulse adds the
  scope only for link-local destinations.
- `IpAddress` and `Endpoint` take numeric addresses only; Pulse does no DNS.
  Resolve host names before passing them in.
- Windows sockets are initialised on first use (`WSAStartup`) and cleaned up
  at exit; there is nothing to call.

## The AFD backend {#windows-afd}

The Windows backend polls sockets through `IOCTL_AFD_POLL`, the driver
interface that `WSAPoll` uses, and receives the results on an I/O
completion port. This is the approach of wepoll, libuv's `uv_poll` and
Rust's mio: it gives epoll-like readiness with completion-port scalability,
so the connection code above the backend is the same as on Linux.

The interface is undocumented. It has been stable since Windows Vista, and
CI runs the full test suite on it on every commit. If a Windows update ever
breaks it, the backend can be replaced without changing the public API: see
[the IOCP fallback design](iocp-fallback.md).
