# Pulse

High-performance, cross-platform C++ networking library: one event loop per thread handling timers, TCP servers and clients, UDP and multicast through callbacks.

- C++11 and later (tested at C++11, 14, 17 and 20)
- Linux (epoll), macOS and FreeBSD (kqueue), Windows (AFD polling)
- GNU Make and Conan; no CMake

Installed names use **pulsenet** (`#include <pulsenet/pulsenet.h>`, `-lpulsenet`, pkg-config `pulsenet`, Conan package `pulsenet`) so they never collide with PulseAudio's `libpulse` and `include/pulse/`. The C++ namespace is `pulse::`.

Documentation: [API reference, spec, perf report and coverage](https://slightlabs.github.io/pulsenet/) (built from `main` by the Pages workflow). In the repository: [requirements](docs/requirements.md), [threading model](docs/threading.md), [platform behaviour](docs/platforms.md), [Windows IOCP fallback design](docs/iocp-fallback.md) and [performance](docs/perf.md).

**Status:** event loop, timers, descriptor watchers, TCP, UDP and multicast work on Linux (epoll), macOS (kqueue) and Windows (AFD, with MSVC or MinGW-w64); CI tests all three on every push. FreeBSD uses the kqueue backend but has no CI yet. `bench_perf` measures TCP and UDP latency and throughput; it fills a 1 Gbit/s link with one connection (see [performance](docs/perf.md)). Line coverage is about 95% on Linux.

## Example

One thread serving a TCP echo server, a timer and a multicast feed (valid C++11):

```cpp
#include <pulsenet/pulsenet.h>

int main() {
    pulse::EventManager loop; // one per thread

    pulse::TcpServer server(loop, pulse::Endpoint("0.0.0.0", 9000));
    server.onData([](const pulse::TcpConnectionPtr& conn, pulse::Buffer& in) {
        conn->send(in); // never blocks; queues what the socket cannot take yet
    });
    server.start();

    pulse::TimerHandle heartbeat = loop.runEvery(std::chrono::seconds(1), [] { /* ... */ });

    pulse::UdpOptions options;
    options.reuseAddress = true;
    pulse::UdpSocket feed(loop, options);
    feed.bind(pulse::Endpoint("0.0.0.0", 30001));
    feed.joinGroup(pulse::IpAddress("239.1.1.1"), pulse::Interface::byName("eth0"));
    feed.onDatagram([](pulse::UdpSocket&, const pulse::Datagram& d) { /* d.data, d.from */ });

    loop.run();
}
```

More in `examples/`:

| Example | Shows |
| --- | --- |
| `echo_server`, `echo_client` | TCP server with an optional loop pool; client with auto-reconnect |
| `line_server` | `DelimiterCodec` framing |
| `chat_server`, `chat_client` | Broadcast to many connections; feeding stdin into the loop from another thread with `post()` |
| `udp_ping` | UDP echo server and a client that measures round-trip time with a `Timer` |
| `multicast_publisher`, `multicast_listener` | Sending to and receiving from a multicast group |
| `timers` | One-shot, repeating, fixed-rate, restartable and rescheduled timers |

What may be called from which thread is described in [the threading model](docs/threading.md).

The main classes:

| Class | Purpose |
| --- | --- |
| `EventManager` | The loop: `run()`, `runOnce()`, `stop()`, `post()` and `dispatch()` from any thread, `runAfter()`/`runEvery()` |
| `Timer`, `TimerHandle` | Owned restartable timer; handle to a loop timer |
| `IoWatcher` | Readiness callbacks for your own descriptors (pipes, signalfd, ...) |
| `TcpServer`, `TcpClient`, `TcpConnection` | TCP with back-pressure, half-close, idle timeout, keep-alive, reconnect with back-off |
| `EventLoopThread`, `EventLoopThreadPool` | Loops on their own threads; a `TcpServer` can hand accepted connections to a pool round robin, or to the loop a selector picks, and a connection can move to another loop later (`moveTo()`) |
| `LengthPrefixCodec`, `DelimiterCodec`, `FixedSizeCodec`, `framed()` | Message framing over TCP: 1/2/4/8-byte length prefixes in either byte order, delimiters and text lines, fixed-size records |
| `setLogSink()`, `LogLevel`, `logf()` | Optional logging through your own sink; off by default |
| `UdpSocket` | Datagrams with `recvmmsg` batching and `sendBatch()` over `sendmmsg`, broadcast, multicast (any-source and source-specific) |
| `Endpoint`, `IpAddress`, `Interface`, `Buffer` | Addressing and byte buffers |

To use several cores, either run one loop per thread with a `TcpServer` on each (`reusePort`, so the kernel spreads connections), or accept on one loop and hand connections to a pool:

```cpp
pulse::EventManager loop;
pulse::EventLoopThreadPool pool(loop, 4); // 4 I/O threads
pool.start();
pulse::TcpServer server(loop, pulse::Endpoint("0.0.0.0", 9000));
server.setLoopPool(pool); // each connection lives on one pool thread
server.onData([](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) { c->send(in); });
server.start();
loop.run();
```

A connection's callbacks run on its own loop's thread, so with a pool they may run on several threads at once. To place connections yourself, use `server.setLoopSelector(...)`; to move a live connection to another loop, `conn->moveTo(loop, onMoved)`. See [the threading model](docs/threading.md#threading).

TCP delivers a byte stream; a codec turns it into messages. `framed()` makes an `onData` callback that is called once per complete message, however the bytes arrive:

```cpp
const pulse::LengthPrefixCodec codec;            // 4-byte big-endian length, then the payload
server.onData(pulse::framed(codec, [codec](const pulse::TcpConnectionPtr& c, pulse::ByteView msg) {
    codec.send(*c, msg);                         // reply with one framed message
}));
```

A malformed stream (a frame over `maxFrameSize`, say) aborts the connection, or calls an error handler given as a third argument. `examples/line_server.cpp` serves text lines with `DelimiterCodec::lines()`.

The library logs nothing until you install a sink, which receives records at the level you choose and above (trace, debug, info, warn, error):

```cpp
pulse::setLogSink(pulse::stderrLogSink(), pulse::LogLevel::Info);   // or your own logger:
pulse::setLogSink([](const pulse::LogRecord& r) { /* r.level, r.component, r.message, r.length */ },
                  pulse::LogLevel::Debug);
```

The sink is called on the logging thread, so it must be thread-safe. `include/pulsenet/log.h` lists what each level reports; `-DPULSE_NO_LOGGING` compiles it all out.

Every handle may be closed or destroyed inside any callback, including its own. Errors are `std::error_code`; compare with `pulse::errc` values for portable checks.

## Layout

| Path | Contents |
| --- | --- |
| `include/pulsenet/` | Public headers (installed) |
| `src/` | Library sources |
| `src/detail/poller.h` | Internal backend interface |
| `src/backend/{epoll,kqueue,afd,poll}/` | One readiness backend per platform, plus a portable `poll()` fallback |
| `tests/` | Unit tests (doctest) |
| `examples/`, `bench/` | Examples, the loopback suite, and Google Benchmark microbenchmarks (`bench/micro/`) |
| `ci/` | Scripts CI runs, e.g. the CentOS 7 build with the oldest supported compilers |
| `mk/` | Platform detection and per-compiler settings |
| `conanfile.py`, `test_package/` | Conan recipe (Conan 1.60+ and 2) and its consumer test |

## Build with Make

```sh
make                          # static + shared library, C++11, release
make CXXSTD=c++17 BUILD=debug
make TOOLCHAIN=clang
make examples && build/linux-gcc-c++11-release/bin/version
make install PREFIX=$HOME/.local
make info                     # show the resolved configuration
make BACKEND=poll test        # POSIX: run the tests on the poll() fallback backend
make format-check tidy        # clang-format and clang-tidy, as CI runs them
```

Variables: `TOOLCHAIN` (`gcc`, `clang`, `msvc`), `CXX`, `CXXSTD` (`c++11` to `c++20`), `BUILD` (`release`, `debug`, `asan`, `tsan`, `perf`, `coverage`), `LTO=1`, `NATIVE=0`, `WERROR=0`, `BACKEND=poll`, `MSVC_LEGACY=1` (Visual Studio 2015), `TEST_CXXFLAGS`, `BUILDDIR`, `PREFIX`, `DESTDIR`. Outputs go to `build/<platform>-<toolchain>-<std>-<build>/` (with `-poll` appended for the poll backend).

On Windows, run GNU Make from MSYS2 `sh`: with MinGW-w64 GCC (`TOOLCHAIN=gcc`, the default), or with MSVC (`TOOLCHAIN=msvc`) from a Visual Studio developer prompt.

## Tests

Tests use doctest, which Conan provides:

```sh
conan install . --output-folder=build/conan -s compiler.cppstd=11 --build=missing
. build/conan/build-release/conan/conanbuild.sh
make test
```

Or point at any doctest checkout: `make test DOCTEST_INCLUDE=/path/to/doctest`.

Memory checks (NF-09): `make memcheck BUILD=debug` runs the tests under Valgrind. An MSVC debug build (`TOOLCHAIN=msvc BUILD=debug`) runs them on the CRT debug heap, which fails the run on heap corruption or on memory still allocated at exit.

Coverage (needs [gcovr](https://gcovr.com)) and the API reference (needs Doxygen):

```sh
make coverage BUILD=coverage   # HTML report in build/<...>-coverage/coverage/
make docs                      # build/docs/api/
```

## Performance

```sh
make bench BUILD=perf          # -O3, LTO, -march=native; loopback suite
build/linux-gcc-c++11-perf/bin/bench_perf server                      # on one machine
build/linux-gcc-c++11-perf/bin/bench_perf client --host <server> --test tcp-latency   # on another
```

Tests: `tcp-latency`, `tcp-throughput`, `udp-latency`, `udp-throughput`. Methods and results are in [docs/perf.md](docs/perf.md).

Microbenchmarks of the building blocks (buffers, codecs, timers, task posting) use Google Benchmark, which Conan provides:

```sh
conan install bench --build=missing -s "benchmark/*:compiler.cppstd=17" \
  --deployer=direct_deploy --deployer-folder=build/conan-bench
make micro BUILD=perf BENCHMARK_DIR=$PWD/build/conan-bench/direct_deploy/benchmark
```

## Conan package

```sh
conan create . -s compiler.cppstd=11                      # static
conan create . -s compiler.cppstd=11 -o "pulsenet/*:shared=True"
```

The recipe builds through the Makefile, runs the unit tests (skip with `-c tools.build:skip_test=True`), and `test_package/` links a small Make-based consumer against the result.

## License

MIT. See [LICENSE](LICENSE).
