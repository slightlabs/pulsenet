# Pulse

High-performance, cross-platform C++ networking library: one event loop per thread handling timers, TCP servers and clients, UDP and multicast through callbacks.

- C++11 and later (tested at C++11, 14, 17 and 20)
- Linux (epoll), macOS and FreeBSD (kqueue), Windows (AFD polling)
- GNU Make and Conan; no CMake

Installed names use **pulsenet** (`#include <pulsenet/pulsenet.h>`, `-lpulsenet`, pkg-config `pulsenet`, Conan package `pulsenet`) so they never collide with PulseAudio's `libpulse` and `include/pulse/`. The C++ namespace is `pulse::`.

Requirements: [docs/requirements.md](docs/requirements.md).

**Status:** event loop, timers, descriptor watchers, TCP, UDP and multicast work on Linux (epoll), macOS (kqueue) and Windows (AFD, with MSVC or MinGW-w64); CI tests all three on every push. FreeBSD uses the kqueue backend but has no CI yet. Not yet done: loop thread pools with connection hand-off, framing codecs, logging hooks and benchmarks.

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

More in `examples/`: `echo_server`, `echo_client` (auto-reconnect) and `multicast_listener`.

The main classes:

| Class | Purpose |
| --- | --- |
| `EventManager` | The loop: `run()`, `runOnce()`, `stop()`, `post()` and `dispatch()` from any thread, `runAfter()`/`runEvery()` |
| `Timer`, `TimerHandle` | Owned restartable timer; handle to a loop timer |
| `IoWatcher` | Readiness callbacks for your own descriptors (pipes, signalfd, ...) |
| `TcpServer`, `TcpClient`, `TcpConnection` | TCP with back-pressure, half-close, idle timeout, keep-alive, reconnect with back-off |
| `UdpSocket` | Datagrams with `recvmmsg`/`sendmmsg` batching, broadcast, multicast (any-source and source-specific) |
| `Endpoint`, `IpAddress`, `Interface`, `Buffer` | Addressing and byte buffers |

Every handle may be closed or destroyed inside any callback, including its own. Errors are `std::error_code`; compare with `pulse::errc` values for portable checks.

## Layout

| Path | Contents |
| --- | --- |
| `include/pulsenet/` | Public headers (installed) |
| `src/` | Library sources |
| `src/detail/poller.h` | Internal backend interface |
| `src/backend/{epoll,kqueue,afd}/` | One readiness backend per platform |
| `tests/` | Unit tests (doctest) |
| `examples/`, `bench/` | Examples and benchmarks |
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
```

Variables: `TOOLCHAIN` (`gcc`, `clang`, `msvc`), `CXX`, `CXXSTD` (`c++11` to `c++20`), `BUILD` (`release`, `debug`, `asan`, `tsan`), `LTO=1`, `WERROR=0`, `BUILDDIR`, `PREFIX`, `DESTDIR`. Outputs go to `build/<platform>-<toolchain>-<std>-<build>/`.

On Windows, run GNU Make from MSYS2 `sh`: with MinGW-w64 GCC (`TOOLCHAIN=gcc`, the default), or with MSVC (`TOOLCHAIN=msvc`) from a Visual Studio developer prompt.

## Tests

Tests use doctest, which Conan provides:

```sh
conan install . --output-folder=build/conan -s compiler.cppstd=11 --build=missing
. build/conan/build-release/conan/conanbuild.sh
make test
```

Or point at any doctest checkout: `make test DOCTEST_INCLUDE=/path/to/doctest`.

## Conan package

```sh
conan create . -s compiler.cppstd=11                      # static
conan create . -s compiler.cppstd=11 -o "pulsenet/*:shared=True"
```

The recipe builds through the Makefile, runs the unit tests (skip with `-c tools.build:skip_test=True`), and `test_package/` links a small Make-based consumer against the result.

## License

MIT. See [LICENSE](LICENSE).
