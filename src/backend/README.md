# Backends

Each folder implements `pulse::detail::Poller` (see `src/detail/poller.h`) for one platform. The Makefile compiles only the folder for the current platform.

| Folder | Platforms | Mechanism | Requirements |
| --- | --- | --- | --- |
| `epoll/` | Linux | edge-triggered epoll, eventfd wake-up, timerfd | EM-07, EM-12, PF-02 |
| `kqueue/` | macOS, FreeBSD | kqueue with `EV_CLEAR`, `EVFILT_USER` wake-up | EM-12, PF-02 |
| `poll/` | any POSIX system, with `make BACKEND=poll` | level-triggered `poll()`, self-pipe wake-up; edge-triggered handles emulated by suspending a reported direction until `rearm()` (as `afd/` does) | EM-12 testing fallback |
| `afd/` | Windows | `IOCTL_AFD_POLL` through one I/O completion port per loop (the wepoll / mio approach); `PostQueuedCompletionStatus` wake-up | PL-07, PL-08, PL-09 |

The Windows backend relies on an undocumented driver interface. Keep it isolated here, and keep the IOCP fallback design in PL-08 current.
