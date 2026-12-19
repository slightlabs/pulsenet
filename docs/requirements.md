# Pulse: C++ networking library requirements {#requirements}

Dec 13, 2026

Online version: https://claude.ai/artifact/HJGiu5DrncHAuTGkX3kWNy

## Purpose and scope

Pulse is a high-performance library that gives C++ applications non-blocking TCP, UDP and multicast networking driven by one single-threaded event loop per thread, with timers and sockets dispatched through user callbacks.

**Original requirement:** "A C++ networking library with TCP server and client classes. One event manager per thread that listens to timers, servers and clients in the same thread and provides callbacks as required. UDP and multicast support is also required."

**In scope**

- `EventManager`: a per-thread reactor that multiplexes I/O readiness, timers and cross-thread tasks.
- Timers: one-shot and periodic, cancellable.
- TCP: listening server, accepted connections, outbound client with connect timeout and optional reconnect.
- UDP: unicast send and receive, broadcast.
- Multicast: join and leave groups (IPv4 and IPv6), any-source and source-specific.
- Callback-based API for C++11 and later, IPv4 and IPv6, Linux, macOS and Windows, built with GNU Make and packaged with Conan.

**Primary users:** application developers building low-latency services, market-data or telemetry consumers, and embedded or Linux daemons that want a small dependency-free alternative to Boost.Asio or libevent.

## Analysis of the original requirement

The original statement fixes the threading model (one loop per thread) and the transports, but leaves eleven decisions open; this spec takes a default for each, listed below and revisited under Open questions.

| Topic | Gap in the original statement | Assumption taken in this spec |
| --- | --- | --- |
| Platform | No OS named | Linux, macOS and Windows in v1 behind one backend interface (epoll, kqueue, AFD polling on Windows); FreeBSD through kqueue |
| C++ standard | Not stated | C++11 minimum; C++14/17/20 features used only behind feature-test macros |
| Async style | "Callbacks" only | `std::function`-style callbacks; coroutines are a later extension |
| Cross-thread use | Silent on calls from other threads | Objects are thread-affine; other threads use `EventManager::post()` |
| Message framing | TCP is a byte stream; no framing named | Library delivers raw bytes; optional length-prefix and delimiter framers |
| Back-pressure | Not mentioned | Per-connection send buffer with high/low watermarks and a callback |
| Error reporting | Not mentioned | `std::error_code` in callbacks; no exceptions on the I/O path |
| Object lifetime | Not mentioned | Handles owned by the user; destruction from inside a callback is safe |
| Reconnect | Not mentioned | Optional client auto-reconnect with back-off |
| TLS | Not mentioned | Out of scope for v1; an extension point is reserved |
| Name resolution | Not mentioned | Numeric addresses in v1; blocking DNS only via a helper off the loop thread |

## Architecture overview

The library is a reactor: each thread owns one `EventManager`, and every socket and timer created on that thread is registered with it and called back on it.

![Architecture: one loop thread](architecture.png)

Handles register their file descriptors with the Poller; the loop waits once for I/O, timer expiry or a posted task, then calls user callbacks on the same thread, so application code needs no locks. Scaling across cores means running several loop threads, each with its own handles.

**Glossary**

- **EventManager** (event loop): the per-thread reactor that waits for and dispatches events.
- **Handle**: any object registered with a loop: `TcpServer`, `TcpConnection`, `TcpClient`, `UdpSocket`, timer.
- **Callback**: a user function the loop calls when an event occurs on a handle.
- **Loop thread**: the thread that created an `EventManager` and calls its `run()`.
- **Back-pressure**: slowing a producer when the send queue grows past a watermark.

## EventManager requirements

Each `EventManager` is a reactor bound to exactly one thread; every timer, socket and callback registered with it runs on that thread.

| ID | Requirement | Priority |
| --- | --- | --- |
| EM-01 | At most one `EventManager` per thread; creating a second on the same thread fails with an error. `EventManager::current()` returns the thread's instance or null. | Must |
| EM-02 | `run()` blocks and dispatches events until `stop()` is called or no handles remain (configurable). | Must |
| EM-03 | `runOnce(timeout)` processes ready events once, for integration into an existing loop. | Must |
| EM-04 | `stop()` is callable from any thread and wakes the loop (eventfd on Linux, a kqueue user event on macOS/BSD, a completion-port post on Windows). | Must |
| EM-05 | `post(task)` queues a callable from any thread to run on the loop thread, in FIFO order. | Must |
| EM-06 | `dispatch(task)` runs inline if already on the loop thread, otherwise posts. | Should |
| EM-07 | Watches readable, writable, error and hang-up on file descriptors; edge- or level-triggered chosen internally per handle type. | Must |
| EM-08 | Raw-fd API (`watch(fd, events, cb)`) so users can add their own descriptors (pipes, serial ports, signalfd) on POSIX; sockets only on Windows. | Should |
| EM-09 | Dispatch order per iteration: I/O events, expired timers, then posted tasks. Order is documented and stable. | Must |
| EM-10 | Handles may be closed or destroyed inside any callback, including their own, without use-after-free. | Must |
| EM-11 | Starvation control: a cap on bytes read or events handled per handle per iteration. | Should |
| EM-12 | Backend abstraction (`Poller` interface) with epoll (Linux), kqueue (macOS, FreeBSD) and AFD polling (Windows) in v1, plus a portable `poll()` fallback for testing. | Must |
| EM-13 | Statistics: loop iterations, active handles, pending tasks, longest callback duration. | Could |
| EM-14 | Optional busy-poll mode (zero timeout) for latency-critical threads. | Could |

## Timer requirements

Timers run on the monotonic clock with millisecond resolution guaranteed and microsecond resolution where the backend allows.

| ID | Requirement | Priority |
| --- | --- | --- |
| TM-01 | One-shot timer: fire once after a `std::chrono::duration`. | Must |
| TM-02 | Periodic timer with fixed interval; choice of fixed-rate (catch up) or fixed-delay (no catch-up). | Must |
| TM-03 | `cancel()`, `restart()` and `reschedule(newInterval)`; cancel inside its own callback stops further firing. | Must |
| TM-04 | Uses `std::chrono::steady_clock`; wall-clock changes never shift timers. | Must |
| TM-05 | Timers due at the same instant fire in the order they were scheduled. | Must |
| TM-06 | Timer storage scales to 100,000 active timers per loop with O(log n) insert and cancel (heap) or O(1) (timing wheel). | Should |
| TM-07 | Lateness is reported to the callback (scheduled vs actual time). | Could |
| TM-08 | Convenience `runAfter(delay, cb)` and `runEvery(interval, cb)` on `EventManager`, returning a cancellable handle. | Should |

## TCP requirements

Three classes cover TCP: `TcpServer` listens and accepts, `TcpConnection` carries one established stream, and `TcpClient` opens and optionally re-opens an outbound `TcpConnection`.

### TcpServer

| ID | Requirement | Priority |
| --- | --- | --- |
| TS-01 | Bind and listen on an IPv4 or IPv6 address and port; port 0 picks an ephemeral port, readable via `localEndpoint()`. | Must |
| TS-02 | Options: `SO_REUSEADDR`, `SO_REUSEPORT`, backlog, `IPV6_V6ONLY`. | Must |
| TS-03 | `onAccept(conn)` callback per new connection; returning false or calling `close()` rejects it. | Must |
| TS-04 | Accept loop drains all pending connections per readiness event, bounded by EM-11. | Must |
| TS-05 | Handles `EMFILE`/`ENFILE` without a busy loop (reserve-fd technique) and reports the error. | Must |
| TS-06 | Maximum connection limit; connections over it are closed immediately. | Should |
| TS-07 | Accepted connections stay on the server's loop by default; an optional hand-off places them on a pool of other loops (round robin). | Should |
| TS-08 | `stop()` stops accepting; existing connections are unaffected. | Must |
| TS-09 | An optional selector, given the peer's address, chooses each accepted connection's loop instead of the round robin. | Should |
| TS-10 | After an `accept()` error that leaves connections waiting (`ENOBUFS`, `ENOMEM`, ...), accepting resumes by itself after a delay with back-off. | Must |

### TcpConnection

| ID | Requirement | Priority |
| --- | --- | --- |
| TC-01 | Callbacks: `onData(conn, buffer)`, `onWriteComplete`, `onClose(conn, error_code)`, `onHighWatermark(bytesQueued)`. | Must |
| TC-02 | `send()` never blocks: writes immediately when possible, queues the remainder and flushes on writable. | Must |
| TC-03 | `send()` accepts `pulse::ByteView`, contiguous bytes, scatter-gather spans and moved-in buffers (no copy). | Must |
| TC-04 | Graceful `shutdown()` (half-close after pending data is flushed) and immediate `close()` (optionally with `SO_LINGER` 0 / RST). | Must |
| TC-05 | Peer half-close is reported; the connection may keep sending. | Should |
| TC-06 | Socket options: `TCP_NODELAY` (default on), keep-alive with idle/interval/count, send/receive buffer sizes. | Must |
| TC-07 | Read pause/resume (`pauseRead()`, `resumeRead()`) for application back-pressure. | Must |
| TC-08 | Idle timeout: close or notify after N ms with no traffic. | Should |
| TC-09 | User context slot (`std::shared_ptr<void>` or typed pointer) attached to the connection. | Should |
| TC-10 | Peer and local addresses and a unique connection id available. | Must |
| TC-11 | A live server-side connection can move to another loop without closing the socket or losing or reordering data; a callback reports when it has arrived. | Should |
| TC-12 | The send queue is bounded (`sendQueueLimit`): a send that would exceed it closes the connection with `send_queue_full`. | Must |

### TcpClient

| ID | Requirement | Priority |
| --- | --- | --- |
| TL-01 | Non-blocking `connect()` to an address; `onConnect(conn)` or `onConnectError(error_code)`. | Must |
| TL-02 | Connect timeout. | Must |
| TL-03 | Optional bind to a local address/port or interface before connecting. | Should |
| TL-04 | Auto-reconnect with exponential back-off (initial, max, jitter) after failure or disconnect; can be disabled. | Should |
| TL-05 | A list of endpoints tried in order (failover). | Could |
| TL-06 | `disconnect()` stops reconnecting and closes the connection. | Must |

### Connection states

A connection moves through `Connecting → Connected → Disconnecting → Disconnected`; `send()` in any state other than `Connected` returns an error and queues nothing.

## UDP and multicast requirements

`UdpSocket` handles unicast and broadcast datagrams; `MulticastReceiver` and `MulticastSender` build on it for group traffic, and each datagram is delivered whole, never split or merged.

### UdpSocket

| ID | Requirement | Priority |
| --- | --- | --- |
| UD-01 | Bind to address/port (or ephemeral); unbound send-only sockets allowed. | Must |
| UD-02 | `onDatagram(socket, data, sourceEndpoint)` callback, one call per datagram. | Must |
| UD-03 | `sendTo(endpoint, data)` non-blocking; on `EAGAIN` the datagram is queued up to a limit or dropped, by policy, and counted. | Must |
| UD-04 | Optional `connect()` to a default peer, then `send(data)`. | Should |
| UD-05 | Batch I/O with `recvmmsg`/`sendmmsg` on Linux and FreeBSD; a per-datagram loop elsewhere. | Should |
| UD-06 | Truncated datagrams (`MSG_TRUNC`) are detected and reported. | Must |
| UD-07 | Options: `SO_BROADCAST`, `SO_RCVBUF`/`SO_SNDBUF`, `SO_REUSEADDR`/`SO_REUSEPORT`, DSCP/TOS, bind to device. | Must |
| UD-08 | Optional kernel receive timestamps (`SO_TIMESTAMPNS`) passed to the callback. | Could |
| UD-09 | Configurable maximum datagram size (default 65,507 bytes IPv4). | Must |

### Multicast

| ID | Requirement | Priority |
| --- | --- | --- |
| MC-01 | Join and leave any-source groups (IGMP/MLD) on IPv4 and IPv6. | Must |
| MC-02 | Source-specific multicast join/leave (`IP_ADD_SOURCE_MEMBERSHIP`, `MCAST_JOIN_SOURCE_GROUP`). | Should |
| MC-03 | Select the interface by name, index or local address for both receive and send. | Must |
| MC-04 | Several groups on one socket, and several sockets on the same group and port (`SO_REUSEADDR`/`SO_REUSEPORT`). | Must |
| MC-05 | Sender options: TTL / hop limit, loopback on or off. | Must |
| MC-06 | Groups are left automatically when the socket is closed. | Must |
| MC-07 | Received datagrams report destination group (`IP_PKTINFO` / `IP_RECVDSTADDR`) so one socket can tell groups apart. | Should |
| MC-08 | Optional sequence-gap detection hook for applications that number their packets. | Could |

## Cross-cutting requirements

Thread affinity, safe lifetimes and explicit error codes apply to every class; breaking any of them is a defect, not a usage error.

| ID | Area | Requirement | Priority |
| --- | --- | --- | --- |
| CC-01 | Threading | Every handle belongs to the loop it was created on. Calling its methods from another thread is detected in debug builds (assert) and documented as undefined in release. | Must |
| CC-02 | Threading | Thread-safe entry points are limited to `post()`, `dispatch()`, `stop()` and `TcpConnection::sendFromAnyThread()` (posts a copy). | Must |
| CC-03 | Threading | `EventLoopThread` and `EventLoopThreadPool` helpers start N threads, each with its own loop, and hand out loops round robin. | Should |
| CC-04 | Buffers | Growable read/write `Buffer` with prepend space, `readable()`, `retrieve(n)` and zero-copy views. | Must |
| CC-05 | Buffers | Optional framing codecs: length-prefixed (1/2/4/8 bytes, endianness), delimiter-based, fixed size. | Should |
| CC-06 | Buffers | Pluggable allocator or buffer pool to avoid heap allocation on the hot path. | Could |
| CC-07 | Errors | Callbacks receive `std::error_code`; constructors and setup calls may throw `std::system_error` or offer `error_code` overloads. | Must |
| CC-08 | Errors | An exception escaping a user callback is caught, logged and passed to a loop-level handler (`EventManager::setUnhandledExceptionHandler()`); default policy terminates. | Must |
| CC-09 | Errors | `SIGPIPE` never kills the process (`MSG_NOSIGNAL` / `SO_NOSIGPIPE`). | Must |
| CC-10 | Lifetime | Connections are held by `std::shared_ptr`; callbacks receive a shared pointer so a connection outlives its callback. Servers, clients, timers and UDP sockets are owned by the user (RAII); their destructor unregisters them. | Must |
| CC-11 | Lifetime | Destroying an `EventManager` with live handles closes them and fires their close callbacks once. | Must |
| CC-12 | Addressing | `Endpoint` type for IPv4/IPv6 address + port, parse/format, plus interface lookup by name. | Must |
| CC-13 | Logging | Pluggable log sink with levels; no output by default; no dependency on a logging library. | Should |
| CC-14 | Metrics | Per-connection and per-socket counters: bytes and messages in/out, drops, errors. | Could |

## Non-functional requirements

The targets below are starting proposals for v1 on Linux x86-64 and should be confirmed against the real workload.

| ID | Area | Requirement |
| --- | --- | --- |
| NF-01 | Platform | Linux 3.10+, macOS 10.15+ and Windows 10 / Server 2016+ in v1; FreeBSD 12+ as a Should. x86-64 and ARM64, Apple Silicon included. Features from newer kernels (for example `MSG_ZEROCOPY`) are detected at run time. |
| NF-02 | Language | C++11 minimum; every commit builds and passes tests at C++11, 14, 17 and 20 (see C++11 compatibility). Compilers: GCC 4.8.5+, Clang 3.4+, Apple Clang (Xcode 11+), MSVC 2015 (19.0)+, MinGW-w64 GCC; warning-free at `-Wall -Wextra -Werror` or `/W4 /WX`. |
| NF-03 | Dependencies | None at run time beyond the C++11 standard library and the OS socket API (Winsock 2 on Windows). Test and benchmark dependencies come through Conan and must build at C++11 (for example GoogleTest 1.12.x or doctest). |
| NF-04 | Build | GNU Make and Conan only, on every platform; no CMake required (see Build and packaging). |
| NF-05 | Scalability | 10,000 concurrent TCP connections on one loop thread. |
| NF-06 | Latency | Loopback TCP echo median under 20 µs added by the library on a modern Linux server CPU; macOS and Windows figures are measured and published, targets set after the first release. |
| NF-07 | Throughput | At least 1 GB/s on one loopback TCP connection; at least 1 million small UDP datagrams/s per loop with batching (Linux). |
| NF-08 | Allocation | No heap allocation per message on the steady-state receive path. |
| NF-09 | Robustness | Clean under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer; no leaks under Valgrind (Linux) or the MSVC debug heap (Windows). |
| NF-10 | Quality | Line coverage at least 85% for core classes; clang-tidy and clang-format enforced in CI. |
| NF-11 | Documentation | Doxygen API reference, a threading-model guide, a per-platform behaviour guide, and examples: echo server, chat client, UDP ping, multicast publisher/subscriber, timers. |
| NF-12 | Versioning | Semantic versioning; the shared library soname (or DLL name) follows the major version; ABI stability not promised before 1.0. |
| NF-13 | Licence | MIT. |

## Performance requirements

The loop thread's steady-state path takes no locks, makes no heap allocations and throws no exceptions; every requirement below serves that rule or the targets NF-05 to NF-07.

| ID | Requirement | Priority |
| --- | --- | --- |
| PF-01 | No locks, heap allocation, exceptions or system calls beyond the I/O itself on the steady-state send and receive path. | Must |
| PF-02 | Edge-triggered epoll on Linux and `EV_CLEAR` kqueue on macOS/BSD; one wait call per iteration into a reused event array (size configurable). On Windows, completions are dequeued in batches with `GetQueuedCompletionStatusEx`. | Must |
| PF-03 | Reads go straight into the connection `Buffer` with scatter reads (`readv`, `WSARecv`) so one system call drains the socket; writes use gather writes (`writev`, `WSASend`) to send queued buffers together. | Must |
| PF-04 | `post()` uses a lock-free multi-producer, single-consumer queue; the backend wake-up is signalled only when the queue goes from empty to non-empty. | Must |
| PF-05 | Hot-path callbacks are stored in a small-buffer `pulse::Function` that does not allocate for small captures; `std::function` is accepted at setup time and converted. | Should |
| PF-06 | One timer source per loop (timerfd on Linux, otherwise the wait timeout), re-armed only when the earliest deadline changes; timers kept in a 4-ary heap or hierarchical timing wheel. | Must |
| PF-07 | UDP batching with `recvmmsg` and `sendmmsg` on Linux and FreeBSD, batch size configurable. | Must |
| PF-08 | Per-loop pools for buffers and connection objects; freed objects are reused, not returned to the allocator. | Should |
| PF-09 | Hot per-connection state is packed for cache locality; data owned by one loop is never written by another thread (no false sharing). | Should |
| PF-10 | Optional CPU affinity per loop thread and busy-poll mode (EM-14) on every platform; `SO_BUSY_POLL` on Linux. | Should |
| PF-11 | Optional zero-copy sends where the OS offers them: `MSG_ZEROCOPY` and `sendfile` on Linux, `sendfile` on macOS/FreeBSD, `TransmitFile` on Windows. | Could |
| PF-12 | Builds and runs without RTTI; an optional no-exceptions mode reports every error through `std::error_code`. | Should |
| PF-13 | A benchmark suite (`make bench`) compares Pulse with Boost.Asio and libevent on the same machine, on each platform; a regression over 5% fails CI. | Must |
| PF-14 | Corking: several small sends are written with one system call, automatically for replies to a batch of frames. | Should |

## C++11 compatibility

The library and its public headers compile at `-std=c++11`; a newer standard may enable faster or more convenient paths, but never changes the public types or the ABI.

| Newer feature (standard) | What Pulse uses instead |
| --- | --- |
| `std::string_view` (17), `std::span` (20) | `pulse::StringView`, `pulse::ByteView` (pointer + size); implicit conversion from `std::string_view` when compiled at C++17 or later |
| `std::optional` (17) | `pulse::Optional`, or a return value plus `std::error_code` |
| `std::any` (17) | `void*` user context or `std::shared_ptr<void>` |
| `std::make_unique` (14) | `pulse::makeUnique` |
| Generic lambdas, `auto` return types (14) | Not used in public headers; examples use explicit parameter types |
| Chrono literals such as `1s` (14) | `std::chrono::seconds(1)` |
| Designated initializers (20) | Option structs filled field by field, or fluent setters |
| `[[nodiscard]]`, `[[maybe_unused]]` (17) | `PULSE_NODISCARD`, `PULSE_UNUSED` macros, empty under C++11 |
| `if constexpr`, structured bindings, inline variables (17) | Not used |

## Platform support

Pulse v1 offers the same public API on Linux, macOS and Windows, with FreeBSD sharing the macOS backend; platform differences stay inside the backends.

| Concern | Linux | macOS, FreeBSD | Windows |
| --- | --- | --- | --- |
| Readiness backend | epoll, edge-triggered | kqueue | AFD polling through a completion port (see PL-07) |
| Cross-thread wake-up | eventfd | kqueue `EVFILT_USER` | `PostQueuedCompletionStatus` |
| Timers | timerfd | wait timeout from the timer heap | wait timeout from the timer heap |
| UDP batching | `recvmmsg` / `sendmmsg` | FreeBSD: `recvmmsg`; macOS: one datagram per call | one datagram per call |
| Multicast destination address | `IP_PKTINFO` | `IP_RECVDSTADDR` | `IP_PKTINFO` through `WSARecvMsg` |
| SIGPIPE suppression | `MSG_NOSIGNAL` | `SO_NOSIGPIPE` | not needed |
| Port sharing | `SO_REUSEPORT` spreads load | `SO_REUSEPORT` shares, no load spreading | `SO_REUSEADDR`; servers use `SO_EXCLUSIVEADDRUSE` |
| Socket handle | `int` | `int` | `SOCKET` |

| ID | Requirement | Priority |
| --- | --- | --- |
| PL-01 | Public headers include no platform headers (`<sys/socket.h>`, `<winsock2.h>`); platform types hide behind `pulse::NativeHandle` and opaque structs. | Must |
| PL-02 | Winsock is initialised automatically once per process (reference-counted) and cleaned up at exit. | Must |
| PL-03 | System errors map to `std::error_code`: errno through `std::system_category` on POSIX, WSA and Win32 codes through a Pulse Windows category; portable `pulse::errc` values (connection reset, timed out, address in use) compare equal on every platform. | Must |
| PL-04 | An option a platform lacks (keep-alive tuning, `SO_BUSY_POLL`, bind to device, zero-copy) returns `pulse::errc::not_supported`; it never fails silently. | Must |
| PL-05 | Behaviour that differs by platform (port sharing, half-close, multicast loopback defaults) is documented per platform and tested on each. | Must |
| PL-06 | Windows on ARM64 builds and passes tests. | Could |
| PL-07 | The Windows backend uses AFD polling (`IOCTL_AFD_POLL`) through one I/O completion port per loop, the approach proven by wepoll and Rust's mio: readiness matches epoll, and reads and writes go straight into Pulse buffers with no per-connection overlapped buffers. | Must |
| PL-08 | Because AFD polling is undocumented, the Windows backend stays behind the `Poller` interface, runs in CI on every supported Windows release, and has a documented IOCP fallback design (zero-byte `WSARecv` for readiness, `AcceptEx`, `ConnectEx`) ready if a Windows update breaks it. | Must |
| PL-09 | Sockets are polled through their base provider handle (`SIO_BASE_HANDLE`) so layered service providers cannot break polling. | Must |

## Build and packaging

Pulse builds with GNU Make alone and ships as a Conan package; no CMake or autotools step is required.

| ID | Requirement | Priority |
| --- | --- | --- |
| BP-01 | GNU Make 3.82+ builds a static and a shared library on every platform: `libpulsenet.a` / `libpulsenet.so` with a versioned soname (Linux, FreeBSD), `libpulsenet.a` / `libpulsenet.dylib` (macOS), `pulsenet_static.lib` and `pulsenet.dll` with its import library `pulsenet.lib` (MSVC), `libpulsenet.a` and `pulsenet.dll` (MinGW-w64). | Must |
| BP-02 | Targets: `all`, `static`, `shared`, `test`, `bench`, `examples`, `install`, `clean`. | Must |
| BP-03 | Make variables: `TOOLCHAIN` (`gcc`, `clang`, `msvc`), `CXX`, `CXXSTD` (default `c++11`; also `c++14`, `c++17`, `c++20`), `BUILD` (`release`, `debug`, `asan`, `tsan`), `LTO=1`, `PREFIX`, `DESTDIR`. | Must |
| BP-04 | Out-of-source build directory per platform and configuration, automatic header dependencies, safe with `make -j`. | Must |
| BP-05 | The Makefile detects the platform itself and keeps per-toolchain settings in small include files (`mk/gcc.mk`, `mk/clang.mk`, `mk/msvc.mk`). | Must |
| BP-06 | Windows supports both toolchains: GNU Make drives MinGW-w64 GCC, or MSVC `cl.exe` / `link.exe` from a Visual Studio developer prompt; shell commands in the Makefile run under MSYS2 `sh`. | Must |
| BP-07 | `make install` puts headers in `include/pulsenet/`, the libraries in `lib/` (DLLs in `bin/` on Windows), and a `pulsenet.pc` pkg-config file. | Must |
| BP-08 | One Conan recipe (`conanfile.py`, package `pulsenet`) works on both Conan 1.x (1.60 or later) and Conan 2 by using only the `conan.tools` API. It builds through the Makefile on every platform, honours the `shared`, `fPIC`, `compiler` and `compiler.cppstd` settings, and passes Conan's toolchain flags to Make. | Must |
| BP-09 | A Conan `test_package` builds a small Make-based consumer to prove the package links on each platform, under both Conan versions. | Must |
| BP-10 | Test and benchmark dependencies (test framework, Google Benchmark, Boost.Asio and libevent for comparison) come from Conan as test or build requirements; the library itself requires none. | Must |
| BP-11 | CI matrix: Linux (oldest and newest GCC and Clang), macOS (Apple Clang), Windows (MSVC and MinGW-w64), each at C++11, 14, 17 and 20, in release and sanitizer builds where the toolchain has them; the Conan package is built with both Conan 1.x and Conan 2. | Must |
| BP-12 | Every installed name uses `pulsenet` (headers, library files, pkg-config, Conan package), because PulseAudio already installs `libpulse` and `include/pulse/` on most Linux systems. The project is still called Pulse and the C++ namespace stays `pulse::`. | Must |

## API sketch

The v1 public API, abridged; the [API reference](https://slightlabs.github.io/pulsenet/) has every class. `Function` is Pulse's small-buffer callable (PF-05), used in place of `std::function`.

```cpp
namespace pulse {

class EventManager {
public:
    explicit EventManager(const EventManagerOptions& = EventManagerOptions()); // binds to the calling thread
    static EventManager* current();
    void run();
    bool runOnce(std::chrono::nanoseconds timeout);
    void stop();                                  // any thread
    void post(Task task);                         // any thread
    void dispatch(Task task);                     // any thread
    TimerHandle runAfter(std::chrono::nanoseconds delay, Task cb);
    TimerHandle runEvery(std::chrono::nanoseconds interval, Task cb, TimerMode = TimerMode::FixedDelay);
    void setUnhandledExceptionHandler(Function<void(std::exception_ptr)>);
};

class EventLoopThreadPool {                       // CC-03
public:
    EventLoopThreadPool(EventManager& base, std::size_t threads);
    void start();
    EventManager& next();                         // round robin
};

class TcpServer {
public:
    TcpServer(EventManager&, const Endpoint& listenOn, const TcpServerOptions& = TcpServerOptions());
    void setLoopPool(EventLoopThreadPool&);       // TS-07, optional
    void setLoopSelector(Function<EventManager*(const Endpoint& peer)>); // TS-09, optional
    void onAccept(Function<bool(const TcpConnectionPtr&)>); // false rejects
    void onData(Function<void(const TcpConnectionPtr&, Buffer&)>);
    void onClose(Function<void(const TcpConnectionPtr&, std::error_code)>);
    std::error_code start();
    void stop();
    Endpoint localEndpoint() const;
};

class TcpClient {
public:
    TcpClient(EventManager&, const Endpoint& remote, const TcpClientOptions& = TcpClientOptions());
    void onConnect(Function<void(const TcpConnectionPtr&)>);
    void onConnectError(Function<void(std::error_code)>);
    void onData(Function<void(const TcpConnectionPtr&, Buffer&)>);
    void connect();
    void disconnect();
};

class UdpSocket {
public:
    UdpSocket(EventManager&, const UdpOptions& = UdpOptions());
    std::error_code bind(const Endpoint& local);
    std::error_code joinGroup(const IpAddress& group, const Interface& itf = Interface());
    std::error_code joinSourceGroup(const IpAddress& group, const IpAddress& source, const Interface& itf = Interface());
    void onDatagram(Function<void(UdpSocket&, const Datagram&)>); // data, from, destination, truncated
    std::error_code sendTo(const Endpoint& to, ByteView data);
    std::error_code sendBatch(const UdpMessage* messages, std::size_t count); // sendmmsg (PF-07)
};

// Framing (CC-05): LengthPrefixCodec, DelimiterCodec, FixedSizeCodec.
template <class Codec, class OnFrame> TcpDataCallback framed(const Codec&, OnFrame);

// Logging hooks (CC-13).
void setLogSink(LogSink sink, LogLevel minLevel = LogLevel::Info);

} // namespace pulse
```

```cpp
// One thread: a TCP echo server, a heartbeat timer and a multicast listener (valid C++11).
pulse::EventManager loop;

pulse::TcpServer server(loop, pulse::Endpoint("0.0.0.0", 9000));
server.onData([](const pulse::TcpConnectionPtr& conn, pulse::Buffer& buf) {
    conn->send(buf);
});
server.start();

pulse::TimerHandle hb = loop.runEvery(std::chrono::seconds(1), [] { /* heartbeat */ });

pulse::UdpOptions opts;
opts.reuseAddress = true;
pulse::UdpSocket feed(loop, opts);
feed.bind(pulse::Endpoint("0.0.0.0", 30001));
feed.joinGroup(pulse::IpAddress("239.1.1.1"), pulse::Interface::byName("eth0"));
feed.onDatagram([](pulse::UdpSocket&, const pulse::Datagram& d) {
    /* d.data, d.from */
});

loop.run();
```

## Out of scope for v1

These items are excluded from v1 but the design must not block them.

- TLS/DTLS (planned as a decorator over `TcpConnection` using OpenSSL or mbedTLS).
- Asynchronous DNS resolution.
- C++20 coroutine (`co_await`) adapters.
- Platforms other than Linux, macOS, Windows and FreeBSD (for example Solaris event ports, AIX).
- io_uring backend and kernel-bypass (DPDK, ef_vi, Onload).
- Unix domain sockets, SCTP, QUIC.
- HTTP, WebSocket or other application protocols.

## Open questions

Settled during implementation:

- [x] Loop pool (TS-07): optional. Connections stay on the server's loop unless `TcpServer::setLoopPool()` is called.
- [x] UDP sends that would block: queued by default (`UdpSendPolicy::Queue`, bounded by `sendQueueLimit`); `UdpSendPolicy::Drop` is available.
- [x] Exceptions: both. Errors on the I/O path are `std::error_code`; builds with `-fno-exceptions` work (PF-12).
- [x] Licence: MIT.
- [x] IPv4 and IPv6 multicast, any-source and source-specific: all implemented.

Still open:

- [ ] Is FreeBSD needed in v1 with its own CI, and is Windows on ARM64 in scope? (FreeBSD builds with the kqueue backend but is not tested in CI.)
- [ ] What are the real latency and throughput targets, and which workload sets them (market data, telemetry, RPC)?
- [ ] Is TLS needed in v1?

## Implementation status

Requirements not yet met, as of Dec 13, 2026. Everything else is implemented and tested.

| ID | Priority | Gap |
| --- | --- | --- |
| PF-13, BP-10 | Must | No comparison benchmarks against Boost.Asio or libevent (so neither comes from Conan yet) and no 5% regression gate in CI. doctest and Google Benchmark come from Conan. |
| NF-07 | Must | 1 M small datagrams/s per loop not reached on the hardware at hand: one loop received 0.88 M/s on an Intel N100 with its core 97% busy, 79% of it in the kernel ([performance](perf.md)). UDP GSO/GRO would lower the kernel's per-packet cost. |
| NF-06 | Must | Library-added latency not isolated on a modern server; loopback p50 round trip is 22 µs on a 2013 laptop CPU, kernel included. |
| PL-08 | Must | The IOCP fallback design is written ([docs/iocp-fallback.md](iocp-fallback.md)); CI runs only the current Windows Server image, not every supported Windows release. |
| TC-08 | Should | The idle timeout closes the connection; there is no notify-only mode. |
| TL-03 | Should | A client can bind a local address and port, not an interface by name. |
| TM-06 | Should | Timer heap is O(log n); tested with 1,000 timers, not 100,000. |
| PF-08 | Should | Buffers are pooled per loop; connection objects are not. |
| PF-10 | Should | No CPU affinity for loop threads and no `SO_BUSY_POLL`. |
| NF-01 | — | No FreeBSD CI. |
| EM-13, TM-07, UD-08, MC-08, CC-06, CC-14, PF-11, PL-06 | Could | Not implemented (CC-14: byte counters only). |

## Acceptance criteria and test plan

v1 is accepted when every Must requirement has a passing automated test and the benchmarks meet NF-05 to NF-07, with the full suite passing at C++11, 14, 17 and 20 on Linux, macOS and Windows.

| Level | What is tested | Examples |
| --- | --- | --- |
| Unit | Buffer, Endpoint parsing, timer ordering, framing codecs | TM-05 same-instant ordering; CC-05 partial frames |
| Integration (loopback) | TCP accept/connect/send/close, half-close, back-pressure, reconnect, UDP send/receive, multicast join/leave | TC-02 with a slow reader; TL-04 server restarts; MC-04 two sockets on one group |
| Lifetime | Close and destroy from inside callbacks, loop destruction with live handles | EM-10, CC-11 under ASan |
| Concurrency | `post()` and `stop()` from many threads, loop pool hand-off | EM-04, EM-05, TS-07 under TSan |
| Fault injection | `EMFILE`, `ECONNRESET`, connect timeout, truncated datagrams | TS-05, TL-02, UD-06 |
| Performance | Echo latency, single-connection throughput, connection count, UDP packet rate | NF-05 to NF-07, tracked per release |
| Soak | 24-hour run with churned connections and timers | No leak, no fd growth, stable latency |
