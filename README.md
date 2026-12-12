# Pulse

High-performance, cross-platform C++ networking library: one event loop per thread handling timers, TCP servers and clients, UDP and multicast through callbacks.

- C++11 and later (tested at C++11, 14, 17 and 20)
- Linux (epoll), macOS and FreeBSD (kqueue), Windows (AFD polling)
- GNU Make and Conan; no CMake

Installed names use **pulsenet** (`#include <pulsenet/pulsenet.h>`, `-lpulsenet`, pkg-config `pulsenet`, Conan package `pulsenet`) so they never collide with PulseAudio's `libpulse` and `include/pulse/`. The C++ namespace is `pulse::`.

Requirements: [docs/requirements.md](docs/requirements.md).

**Status:** project skeleton. The build, packaging, error handling and `ByteView` exist; the event loop, timers and sockets do not yet.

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
