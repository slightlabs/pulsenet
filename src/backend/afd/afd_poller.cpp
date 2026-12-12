// Windows backend: AFD polling through an I/O completion port (PL-07..PL-09).
//
// The approach of wepoll and Rust's mio: each socket's readiness is
// requested from the AFD driver with IOCTL_AFD_POLL, an overlapped request
// that completes on the loop's completion port. A request is one-shot, so
// after it completes the socket is re-polled at the start of the next
// wait().
//
// - Level-triggered handles are re-polled for their whole interest.
// - Edge-triggered handles: a direction that was just reported is left out
//   of the next request until the caller says it hit would-block
//   (Poller::rearm). Without that, a writable socket would complete every
//   request at once and spin the loop.
// - Sockets are polled through their base provider handle (SIO_BASE_HANDLE)
//   so layered service providers cannot break polling (PL-09).
// - Wake-up posts a completion packet (EM-04); timers use the wait timeout
//   (millisecond resolution).
//
// IOCTL_AFD_POLL is undocumented; it is used by wepoll, libuv and mio and has
// been stable since Windows Vista (PL-08).
#include "detail/poller.h"
#include "detail/sys.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace pulse {
namespace detail {

namespace {

// --- NT definitions (kept local: winternl.h differs between SDKs) -----------

typedef LONG PulseNtStatus;

struct PulseIoStatusBlock {
    union {
        PulseNtStatus Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
};

struct PulseUnicodeString {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};

struct PulseObjectAttributes {
    ULONG Length;
    HANDLE RootDirectory;
    PulseUnicodeString* ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
};

typedef VOID(NTAPI* PulseIoApcRoutine)(PVOID, PulseIoStatusBlock*, ULONG);

typedef PulseNtStatus(NTAPI* NtCreateFileFn)(PHANDLE, ACCESS_MASK, PulseObjectAttributes*, PulseIoStatusBlock*,
                                              PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
typedef PulseNtStatus(NTAPI* NtDeviceIoControlFileFn)(HANDLE, HANDLE, PulseIoApcRoutine, PVOID, PulseIoStatusBlock*,
                                                       ULONG, PVOID, ULONG, PVOID, ULONG);
typedef PulseNtStatus(NTAPI* NtCancelIoFileExFn)(HANDLE, PulseIoStatusBlock*, PulseIoStatusBlock*);
typedef ULONG(NTAPI* RtlNtStatusToDosErrorFn)(PulseNtStatus);

const PulseNtStatus kStatusSuccess = 0;
const PulseNtStatus kStatusPending = 0x00000103;
const PulseNtStatus kStatusCancelled = static_cast<PulseNtStatus>(0xC0000120L);
const PulseNtStatus kStatusNotFound = static_cast<PulseNtStatus>(0xC0000225L);

inline bool ntSuccess(PulseNtStatus s) { return s >= 0; }

const ULONG kIoctlAfdPoll = 0x00012024;

const ULONG kAfdPollReceive = 0x0001;
const ULONG kAfdPollReceiveExpedited = 0x0002;
const ULONG kAfdPollSend = 0x0004;
const ULONG kAfdPollDisconnect = 0x0008;
const ULONG kAfdPollAbort = 0x0010;
const ULONG kAfdPollLocalClose = 0x0020;
const ULONG kAfdPollAccept = 0x0080;
const ULONG kAfdPollConnectFail = 0x0100;

struct AfdPollHandleInfo {
    HANDLE Handle;
    ULONG Events;
    PulseNtStatus Status;
};

struct AfdPollInfo {
    LARGE_INTEGER Timeout;
    ULONG NumberOfHandles;
    ULONG Exclusive;
    AfdPollHandleInfo Handles[1];
};

struct NtApi {
    NtCreateFileFn createFile;
    NtDeviceIoControlFileFn deviceIoControlFile;
    NtCancelIoFileExFn cancelIoFileEx;
    RtlNtStatusToDosErrorFn statusToDosError;
    bool loaded;
};

const NtApi& ntApi() {
    static NtApi api = [] {
        NtApi a;
        std::memset(&a, 0, sizeof a);
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (ntdll != nullptr) {
            a.createFile = reinterpret_cast<NtCreateFileFn>(
                reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtCreateFile")));
            a.deviceIoControlFile = reinterpret_cast<NtDeviceIoControlFileFn>(
                reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtDeviceIoControlFile")));
            a.cancelIoFileEx = reinterpret_cast<NtCancelIoFileExFn>(
                reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtCancelIoFileEx")));
            a.statusToDosError = reinterpret_cast<RtlNtStatusToDosErrorFn>(
                reinterpret_cast<void*>(::GetProcAddress(ntdll, "RtlNtStatusToDosError")));
        }
        a.loaded = a.createFile && a.deviceIoControlFile && a.cancelIoFileEx && a.statusToDosError;
        return a;
    }();
    return api;
}

std::error_code ntError(PulseNtStatus status) {
    return std::error_code(static_cast<int>(ntApi().statusToDosError(status)), std::system_category());
}

std::error_code win32Error() { return std::error_code(static_cast<int>(::GetLastError()), std::system_category()); }

// The base provider handle (PL-09); falls back for unusual LSP stacks.
SOCKET baseSocket(SOCKET s) {
    const DWORD ioctls[] = {0x48000022 /* SIO_BASE_HANDLE */, 0x4800001C /* SIO_BSP_HANDLE_SELECT */,
                            0x4800001D /* SIO_BSP_HANDLE_POLL */, 0x4800001B /* SIO_BSP_HANDLE */};
    for (std::size_t i = 0; i < sizeof ioctls / sizeof ioctls[0]; ++i) {
        SOCKET base = INVALID_SOCKET;
        DWORD bytes = 0;
        if (::WSAIoctl(s, ioctls[i], nullptr, 0, &base, sizeof base, &bytes, nullptr, nullptr) == 0 &&
            base != INVALID_SOCKET)
            return base;
    }
    return s;
}

const ULONG_PTR kWakeKey = 1;

// Per-socket state. Its memory is owned by the kernel while a poll request
// is in flight, so a removed socket's state lives on until its cancelled
// request completes.
struct SockState {
    SockState() : socket(INVALID_SOCKET), base(INVALID_SOCKET), context(nullptr), interest(0), suspended(0),
                  pending(false), pendingEvents(0), removed(false), queued(false) {
        std::memset(&iosb, 0, sizeof iosb);
        std::memset(&info, 0, sizeof info);
    }

    PulseIoStatusBlock iosb; // first member: completions are mapped back by address
    AfdPollInfo info;
    SOCKET socket;
    SOCKET base;
    void* context;
    unsigned interest;  // PollFlags, including kPollEdgeTriggered
    unsigned suspended; // edge-triggered directions waiting for rearm()
    bool pending;       // a poll request is in flight
    ULONG pendingEvents; // AFD events of the request in flight
    bool removed;
    bool queued; // in the update queue
};

ULONG afdEventsFor(unsigned wanted) {
    // Errors and hang-ups are always requested, like epoll reports them.
    ULONG ev = kAfdPollLocalClose | kAfdPollAbort | kAfdPollConnectFail;
    if (wanted & kPollReadable) ev |= kAfdPollReceive | kAfdPollReceiveExpedited | kAfdPollAccept | kAfdPollDisconnect;
    if (wanted & kPollWritable) ev |= kAfdPollSend;
    return ev;
}

unsigned pollFlagsFor(ULONG afd) {
    unsigned f = 0;
    if (afd & (kAfdPollReceive | kAfdPollReceiveExpedited | kAfdPollAccept)) f |= kPollReadable;
    if (afd & kAfdPollSend) f |= kPollWritable;
    if (afd & kAfdPollDisconnect) f |= kPollReadable | kPollHangup;
    if (afd & kAfdPollAbort) f |= kPollReadable | kPollWritable | kPollHangup | kPollError;
    if (afd & kAfdPollConnectFail) f |= kPollReadable | kPollWritable | kPollError;
    return f;
}

class AfdPoller : public Poller {
public:
    AfdPoller() : iocp_(nullptr), afd_(INVALID_HANDLE_VALUE) {}

    ~AfdPoller() override {
        // Cancel what is in flight and wait for those completions, so the
        // kernel no longer references any SockState when it is freed.
        for (std::unordered_map<SOCKET, SockState*>::iterator it = sockets_.begin(); it != sockets_.end(); ++it) {
            SockState* s = it->second;
            s->removed = true;
            if (s->pending) {
                cancel(s);
                zombies_.push_back(s);
            } else {
                delete s;
            }
        }
        sockets_.clear();
        for (int rounds = 0; !zombies_.empty() && iocp_ != nullptr && rounds < 100; ++rounds) {
            OVERLAPPED_ENTRY entries[64];
            ULONG n = 0;
            if (!::GetQueuedCompletionStatusEx(iocp_, entries, 64, &n, 100, FALSE)) continue;
            for (ULONG i = 0; i < n; ++i) {
                if (entries[i].lpCompletionKey == kWakeKey) continue;
                releaseZombie(reinterpret_cast<SockState*>(entries[i].lpOverlapped));
            }
        }
        // Anything left never completed; leak it rather than free memory
        // the kernel may still write to.
        zombies_.clear();
        if (afd_ != INVALID_HANDLE_VALUE) ::CloseHandle(afd_);
        if (iocp_ != nullptr) ::CloseHandle(iocp_);
    }

    std::error_code init() {
        std::error_code ec = initSockets();
        if (ec) return ec;
        if (!ntApi().loaded) return std::make_error_code(std::errc::function_not_supported);

        iocp_ = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
        if (iocp_ == nullptr) return win32Error();

        // A handle to the AFD driver; any name under \Device\Afd works.
        static wchar_t name[] = L"\\Device\\Afd\\PulseNet";
        PulseUnicodeString uname;
        uname.Length = static_cast<USHORT>(sizeof(name) - sizeof(wchar_t));
        uname.MaximumLength = static_cast<USHORT>(sizeof(name));
        uname.Buffer = name;
        PulseObjectAttributes attrs;
        std::memset(&attrs, 0, sizeof attrs);
        attrs.Length = sizeof attrs;
        attrs.ObjectName = &uname;
        attrs.Attributes = 0x40; // OBJ_CASE_INSENSITIVE
        PulseIoStatusBlock iosb;
        std::memset(&iosb, 0, sizeof iosb);
        const PulseNtStatus status = ntApi().createFile(&afd_, SYNCHRONIZE, &attrs, &iosb, nullptr, 0,
                                                        FILE_SHARE_READ | FILE_SHARE_WRITE, 1 /* FILE_OPEN */, 0,
                                                        nullptr, 0);
        if (!ntSuccess(status)) {
            afd_ = INVALID_HANDLE_VALUE;
            return ntError(status);
        }
        if (::CreateIoCompletionPort(afd_, iocp_, 0, 0) == nullptr) return win32Error();
        if (!::SetFileCompletionNotificationModes(afd_, FILE_SKIP_SET_EVENT_ON_HANDLE)) return win32Error();
        return std::error_code();
    }

    std::error_code add(NativeHandle handle, unsigned interest, void* context) override {
        if (context == nullptr) return std::make_error_code(std::errc::invalid_argument);
        const SOCKET s = static_cast<SOCKET>(handle);
        if (sockets_.count(s) != 0) return std::make_error_code(std::errc::file_exists);
        SockState* state = new SockState();
        state->socket = s;
        state->base = baseSocket(s);
        state->context = context;
        state->interest = interest;
        sockets_[s] = state;
        enqueue(state);
        return std::error_code();
    }

    std::error_code modify(NativeHandle handle, unsigned interest, void* context) override {
        SockState* state = find(handle);
        if (state == nullptr) return std::make_error_code(std::errc::no_such_file_or_directory);
        state->context = context;
        state->interest = interest;
        state->suspended &= interest;
        enqueue(state);
        return std::error_code();
    }

    std::error_code remove(NativeHandle handle) override {
        std::unordered_map<SOCKET, SockState*>::iterator it = sockets_.find(static_cast<SOCKET>(handle));
        if (it == sockets_.end()) return std::error_code();
        SockState* state = it->second;
        sockets_.erase(it);
        state->removed = true;
        dequeue(state);
        if (state->pending) {
            cancel(state);
            zombies_.push_back(state); // freed when the cancelled request completes
        } else {
            delete state;
        }
        return std::error_code();
    }

    void rearm(NativeHandle handle, unsigned directions) override {
        SockState* state = find(handle);
        if (state == nullptr || !(state->suspended & directions)) return;
        state->suspended &= ~directions;
        enqueue(state);
    }

    int wait(PollEvent* out, int maxEvents, Nanos deadline, std::error_code& ec) override {
        flushUpdates(ec);
        if (ec) return 0;

        DWORD timeoutMs = INFINITE;
        if (deadline != kNoDeadline) {
            Nanos left = deadline - nowNs();
            if (left <= 0) {
                timeoutMs = 0;
            } else {
                const Nanos ms = (left + 999999) / 1000000; // round up: never wake early
                timeoutMs = ms >= static_cast<Nanos>(INFINITE) ? INFINITE - 1 : static_cast<DWORD>(ms);
            }
        }

        if (maxEvents < 1) maxEvents = 1;
        if (entries_.size() < static_cast<std::size_t>(maxEvents)) entries_.resize(static_cast<std::size_t>(maxEvents));
        ULONG n = 0;
        if (!::GetQueuedCompletionStatusEx(iocp_, entries_.data(), static_cast<ULONG>(maxEvents), &n, timeoutMs,
                                           FALSE)) {
            const DWORD err = ::GetLastError();
            if (err != WAIT_TIMEOUT) ec = std::error_code(static_cast<int>(err), std::system_category());
            return 0;
        }

        int count = 0;
        for (ULONG i = 0; i < n; ++i) {
            const OVERLAPPED_ENTRY& e = entries_[i];
            if (e.lpCompletionKey == kWakeKey) continue;
            SockState* state = reinterpret_cast<SockState*>(e.lpOverlapped);
            state->pending = false;
            if (state->removed) {
                releaseZombie(state);
                continue;
            }

            const PulseNtStatus status = state->iosb.Status;
            unsigned flags = 0;
            if (status == kStatusCancelled) {
                // Cancelled to change the request: just re-poll.
            } else if (!ntSuccess(status)) {
                flags = kPollError | kPollReadable | kPollWritable;
            } else if (state->info.NumberOfHandles >= 1) {
                const ULONG afd = state->info.Handles[0].Events;
                if (afd & kAfdPollLocalClose) {
                    // The socket was closed without remove(): forget it.
                    sockets_.erase(state->socket);
                    delete state;
                    continue;
                }
                flags = pollFlagsFor(afd);
            }

            const unsigned wanted = state->interest | kPollError | kPollHangup;
            flags &= wanted;
            if (state->interest & kPollEdgeTriggered) {
                state->suspended |= flags & (kPollReadable | kPollWritable);
            }
            enqueue(state); // re-poll at the next wait()
            if (flags == 0) continue;
            out[count].context = state->context;
            out[count].events = flags;
            ++count;
        }
        return count;
    }

    void wakeup() noexcept override { ::PostQueuedCompletionStatus(iocp_, 0, kWakeKey, nullptr); }

    const char* name() const noexcept override { return "afd"; }

private:
    SockState* find(NativeHandle handle) {
        std::unordered_map<SOCKET, SockState*>::iterator it = sockets_.find(static_cast<SOCKET>(handle));
        return it == sockets_.end() ? nullptr : it->second;
    }

    void enqueue(SockState* state) {
        if (state->queued) return;
        state->queued = true;
        updates_.push_back(state);
    }

    void dequeue(SockState* state) {
        if (!state->queued) return;
        state->queued = false;
        for (std::size_t i = 0; i < updates_.size(); ++i) {
            if (updates_[i] == state) {
                updates_[i] = updates_.back();
                updates_.pop_back();
                break;
            }
        }
    }

    void cancel(SockState* state) {
        PulseIoStatusBlock cancelIosb;
        const PulseNtStatus status = ntApi().cancelIoFileEx(afd_, &state->iosb, &cancelIosb);
        // STATUS_NOT_FOUND: the request already completed; its packet is queued.
        (void)status;
        (void)kStatusNotFound;
    }

    void releaseZombie(SockState* state) {
        for (std::size_t i = 0; i < zombies_.size(); ++i) {
            if (zombies_[i] == state) {
                zombies_[i] = zombies_.back();
                zombies_.pop_back();
                break;
            }
        }
        delete state;
    }

    // Submit or adjust poll requests for every socket whose wanted events changed.
    void flushUpdates(std::error_code& ec) {
        std::vector<SockState*> work;
        work.swap(updates_);
        for (std::size_t i = 0; i < work.size(); ++i) {
            SockState* state = work[i];
            state->queued = false;
            const unsigned wanted = state->interest & ~state->suspended & (kPollReadable | kPollWritable);
            const ULONG events = afdEventsFor(wanted);
            if (state->pending) {
                // A request is in flight. If it asks for something we no longer
                // want, cancel it; the completion re-queues the socket.
                if ((state->pendingEvents & ~events) != 0) cancel(state);
                else if ((events & ~state->pendingEvents) != 0) cancel(state);
                continue;
            }
            std::error_code e = submit(state, events);
            if (e) {
                // The socket is unusable (e.g. closed): report it as an error.
                if (!ec) ec = std::error_code();
                state->suspended = 0;
            }
        }
    }

    std::error_code submit(SockState* state, ULONG events) {
        state->info.Timeout.QuadPart = INT64_MAX;
        state->info.NumberOfHandles = 1;
        state->info.Exclusive = FALSE;
        state->info.Handles[0].Handle = reinterpret_cast<HANDLE>(state->base);
        state->info.Handles[0].Status = 0;
        state->info.Handles[0].Events = events;
        state->iosb.Status = kStatusPending;
        const PulseNtStatus status =
            ntApi().deviceIoControlFile(afd_, nullptr, nullptr, &state->iosb, &state->iosb, kIoctlAfdPoll,
                                        &state->info, sizeof state->info, &state->info, sizeof state->info);
        if (status == kStatusSuccess || status == kStatusPending) {
            // Completes through the port either way.
            state->pending = true;
            state->pendingEvents = events;
            return std::error_code();
        }
        return ntError(status);
    }

    HANDLE iocp_;
    HANDLE afd_;
    std::unordered_map<SOCKET, SockState*> sockets_;
    std::vector<SockState*> updates_;
    std::vector<SockState*> zombies_;
    std::vector<OVERLAPPED_ENTRY> entries_;
};

} // namespace

std::unique_ptr<Poller> createPoller(std::error_code& ec) {
    std::unique_ptr<AfdPoller> poller(new AfdPoller());
    ec = poller->init();
    if (ec) return std::unique_ptr<Poller>();
    return std::unique_ptr<Poller>(poller.release());
}

} // namespace detail
} // namespace pulse
