#include "detail/sys.h"

#include <cerrno>
#include <cstring>

#if defined(PULSE_PLATFORM_POSIX)
#  include <fcntl.h>
#endif

namespace pulse {
namespace detail {

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

std::error_code lastSocketError() noexcept {
#if defined(PULSE_PLATFORM_WINDOWS)
    return std::error_code(::WSAGetLastError(), std::system_category());
#else
    return std::error_code(errno, std::system_category());
#endif
}

bool wouldBlock(const std::error_code& ec) noexcept {
    if (ec.category() != std::system_category()) return false;
#if defined(PULSE_PLATFORM_WINDOWS)
    return ec.value() == WSAEWOULDBLOCK;
#else
    return ec.value() == EAGAIN || ec.value() == EWOULDBLOCK;
#endif
}

bool connectInProgress(const std::error_code& ec) noexcept {
    if (ec.category() != std::system_category()) return false;
#if defined(PULSE_PLATFORM_WINDOWS)
    return ec.value() == WSAEWOULDBLOCK || ec.value() == WSAEINPROGRESS;
#else
    return ec.value() == EINPROGRESS;
#endif
}

bool interrupted(const std::error_code& ec) noexcept {
    if (ec.category() != std::system_category()) return false;
#if defined(PULSE_PLATFORM_WINDOWS)
    return ec.value() == WSAEINTR;
#else
    return ec.value() == EINTR;
#endif
}

// ---------------------------------------------------------------------------
// Set-up (PL-02)
// ---------------------------------------------------------------------------

#if defined(PULSE_PLATFORM_WINDOWS)
namespace {
struct WinsockInit {
    WinsockInit() {
        WSADATA data;
        result = ::WSAStartup(MAKEWORD(2, 2), &data);
    }
    ~WinsockInit() {
        if (result == 0) ::WSACleanup();
    }
    int result;
};
} // namespace

std::error_code initSockets() noexcept {
    static WinsockInit init; // thread-safe in C++11; cleaned up at exit
    if (init.result != 0) return std::error_code(init.result, std::system_category());
    return std::error_code();
}
#else
std::error_code initSockets() noexcept { return std::error_code(); }
#endif

// ---------------------------------------------------------------------------
// Sockets
// ---------------------------------------------------------------------------

NativeHandle openSocket(int family, int type, int protocol, std::error_code& ec) noexcept {
    ec = initSockets();
    if (ec) return kInvalidHandle;
#if defined(PULSE_PLATFORM_WINDOWS)
    SOCKET s = ::WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        ec = lastSocketError();
        return kInvalidHandle;
    }
    u_long nonBlocking = 1;
    if (::ioctlsocket(s, FIONBIO, &nonBlocking) != 0) {
        ec = lastSocketError();
        ::closesocket(s);
        return kInvalidHandle;
    }
    return static_cast<NativeHandle>(s);
#elif defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    const int s = ::socket(family, type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
    if (s < 0) ec = lastSocketError();
    return s;
#else
    const int s = ::socket(family, type, protocol);
    if (s < 0) {
        ec = lastSocketError();
        return kInvalidHandle;
    }
    if (::fcntl(s, F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(s, F_SETFL, ::fcntl(s, F_GETFL) | O_NONBLOCK) != 0) {
        ec = lastSocketError();
        ::close(s);
        return kInvalidHandle;
    }
#  if defined(SO_NOSIGPIPE)
    const int one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one); // CC-09 on macOS
#  endif
    return s;
#endif
}

void closeSocket(NativeHandle s) noexcept {
    if (s == kInvalidHandle) return;
#if defined(PULSE_PLATFORM_WINDOWS)
    ::closesocket(static_cast<SOCKET>(s));
#else
    ::close(s);
#endif
}

NativeHandle acceptSocket(NativeHandle listener, Endpoint* peer, std::error_code& ec) noexcept {
    sockaddr_storage addr;
    socklen_type len = sizeof addr;
    std::memset(&addr, 0, sizeof addr);
    sockaddr* sa = reinterpret_cast<sockaddr*>(&addr);
#if defined(PULSE_PLATFORM_WINDOWS)
    SOCKET s = ::accept(static_cast<SOCKET>(listener), sa, &len);
    if (s == INVALID_SOCKET) {
        ec = lastSocketError();
        return kInvalidHandle;
    }
    u_long nonBlocking = 1;
    ::ioctlsocket(s, FIONBIO, &nonBlocking);
    const NativeHandle h = static_cast<NativeHandle>(s);
#elif defined(PULSE_PLATFORM_LINUX) || defined(PULSE_PLATFORM_FREEBSD)
    const int h = ::accept4(listener, sa, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (h < 0) {
        ec = lastSocketError();
        return kInvalidHandle;
    }
#else
    const int h = ::accept(listener, sa, &len);
    if (h < 0) {
        ec = lastSocketError();
        return kInvalidHandle;
    }
    ::fcntl(h, F_SETFD, FD_CLOEXEC);
    ::fcntl(h, F_SETFL, ::fcntl(h, F_GETFL) | O_NONBLOCK);
#  if defined(SO_NOSIGPIPE)
    const int one = 1;
    ::setsockopt(h, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#  endif
#endif
    ec.clear();
    if (peer) *peer = fromSockaddr(sa);
    return h;
}

std::error_code setOptionRaw(NativeHandle s, int level, int name, const void* value, std::size_t size) noexcept {
#if defined(PULSE_PLATFORM_WINDOWS)
    if (::setsockopt(static_cast<SOCKET>(s), level, name, static_cast<const char*>(value), static_cast<int>(size)) != 0)
#else
    if (::setsockopt(s, level, name, value, static_cast<socklen_t>(size)) != 0)
#endif
        return lastSocketError();
    return std::error_code();
}

std::error_code setOption(NativeHandle s, int level, int name, int value) noexcept {
#if defined(PULSE_PLATFORM_WINDOWS)
    const DWORD v = static_cast<DWORD>(value);
    return setOptionRaw(s, level, name, &v, sizeof v);
#else
    return setOptionRaw(s, level, name, &value, sizeof value);
#endif
}

int getOption(NativeHandle s, int level, int name, std::error_code& ec) noexcept {
    int value = 0;
    socklen_type len = sizeof value;
#if defined(PULSE_PLATFORM_WINDOWS)
    if (::getsockopt(static_cast<SOCKET>(s), level, name, reinterpret_cast<char*>(&value), &len) != 0) {
#else
    if (::getsockopt(s, level, name, &value, &len) != 0) {
#endif
        ec = lastSocketError();
        return 0;
    }
    ec.clear();
    return value;
}

std::error_code socketError(NativeHandle s) noexcept {
    std::error_code ec;
    const int err = getOption(s, SOL_SOCKET, SO_ERROR, ec);
    if (ec) return ec;
    return err == 0 ? std::error_code() : std::error_code(err, std::system_category());
}

std::error_code bindSocket(NativeHandle s, const Endpoint& local) noexcept {
    sockaddr_storage addr;
    const int len = toSockaddr(local, addr);
#if defined(PULSE_PLATFORM_WINDOWS)
    if (::bind(static_cast<SOCKET>(s), reinterpret_cast<const sockaddr*>(&addr), len) != 0)
#else
    if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), static_cast<socklen_t>(len)) != 0)
#endif
        return lastSocketError();
    return std::error_code();
}

std::error_code connectSocket(NativeHandle s, const Endpoint& remote) noexcept {
    sockaddr_storage addr;
    const int len = toSockaddr(remote, addr);
    for (;;) {
#if defined(PULSE_PLATFORM_WINDOWS)
        if (::connect(static_cast<SOCKET>(s), reinterpret_cast<const sockaddr*>(&addr), len) == 0)
#else
        if (::connect(s, reinterpret_cast<const sockaddr*>(&addr), static_cast<socklen_t>(len)) == 0)
#endif
            return std::error_code();
        const std::error_code ec = lastSocketError();
        if (!interrupted(ec)) return ec;
    }
}

namespace {
template <class Fn> Endpoint queryName(NativeHandle s, Fn fn, std::error_code& ec) noexcept {
    sockaddr_storage addr;
    std::memset(&addr, 0, sizeof addr);
    socklen_type len = sizeof addr;
#if defined(PULSE_PLATFORM_WINDOWS)
    if (fn(static_cast<SOCKET>(s), reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
#else
    if (fn(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
#endif
        ec = lastSocketError();
        return Endpoint();
    }
    ec.clear();
    return fromSockaddr(reinterpret_cast<sockaddr*>(&addr));
}
} // namespace

Endpoint localEndpoint(NativeHandle s, std::error_code& ec) noexcept { return queryName(s, ::getsockname, ec); }
Endpoint peerEndpoint(NativeHandle s, std::error_code& ec) noexcept { return queryName(s, ::getpeername, ec); }

long readv(NativeHandle s, IoVec* vecs, int count, std::error_code& ec) noexcept {
    for (;;) {
#if defined(PULSE_PLATFORM_WINDOWS)
        DWORD received = 0;
        DWORD flags = 0;
        if (::WSARecv(static_cast<SOCKET>(s), vecs, static_cast<DWORD>(count), &received, &flags, nullptr, nullptr) ==
            0)
            return static_cast<long>(received);
#else
        const ssize_t n = ::readv(s, vecs, count);
        if (n >= 0) return static_cast<long>(n);
#endif
        ec = lastSocketError();
        if (!interrupted(ec)) return -1;
    }
}

long writev(NativeHandle s, const IoVec* vecs, int count, std::error_code& ec) noexcept {
    for (;;) {
#if defined(PULSE_PLATFORM_WINDOWS)
        DWORD sent = 0;
        if (::WSASend(static_cast<SOCKET>(s), const_cast<IoVec*>(vecs), static_cast<DWORD>(count), &sent, 0, nullptr,
                      nullptr) == 0)
            return static_cast<long>(sent);
#else
        msghdr msg;
        std::memset(&msg, 0, sizeof msg);
        msg.msg_iov = const_cast<IoVec*>(vecs);
        msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(count);
#  if defined(MSG_NOSIGNAL)
        const ssize_t n = ::sendmsg(s, &msg, MSG_NOSIGNAL); // CC-09
#  else
        const ssize_t n = ::sendmsg(s, &msg, 0); // SO_NOSIGPIPE is set at open
#  endif
        if (n >= 0) return static_cast<long>(n);
#endif
        ec = lastSocketError();
        if (!interrupted(ec)) return -1;
    }
}

// ---------------------------------------------------------------------------
// Addresses
// ---------------------------------------------------------------------------

int toSockaddr(const Endpoint& ep, sockaddr_storage& out) noexcept {
    std::memset(&out, 0, sizeof out);
    if (ep.isV4()) {
        sockaddr_in* sin = reinterpret_cast<sockaddr_in*>(&out);
        sin->sin_family = AF_INET;
#if defined(PULSE_PLATFORM_MACOS) || defined(PULSE_PLATFORM_FREEBSD)
        sin->sin_len = sizeof(sockaddr_in); // checked inside group_req (multicast joins)
#endif
        sin->sin_port = htons(ep.port());
        std::memcpy(&sin->sin_addr, ep.address().bytes(), 4);
        return static_cast<int>(sizeof(sockaddr_in));
    }
    sockaddr_in6* sin6 = reinterpret_cast<sockaddr_in6*>(&out);
    sin6->sin6_family = AF_INET6;
#if defined(PULSE_PLATFORM_MACOS) || defined(PULSE_PLATFORM_FREEBSD)
    sin6->sin6_len = sizeof(sockaddr_in6);
#endif
    sin6->sin6_port = htons(ep.port());
    std::memcpy(&sin6->sin6_addr, ep.address().bytes(), 16);
    sin6->sin6_scope_id = ep.address().scopeId();
    return static_cast<int>(sizeof(sockaddr_in6));
}

Endpoint fromSockaddr(const sockaddr* sa) noexcept {
    if (sa->sa_family == AF_INET) {
        const sockaddr_in* sin = reinterpret_cast<const sockaddr_in*>(sa);
        return Endpoint(IpAddress::fromV4Bytes(reinterpret_cast<const unsigned char*>(&sin->sin_addr)),
                        ntohs(sin->sin_port));
    }
    if (sa->sa_family == AF_INET6) {
        const sockaddr_in6* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
        return Endpoint(IpAddress::fromV6Bytes(reinterpret_cast<const unsigned char*>(&sin6->sin6_addr),
                                               static_cast<std::uint32_t>(sin6->sin6_scope_id)),
                        ntohs(sin6->sin6_port));
    }
    return Endpoint();
}

} // namespace detail
} // namespace pulse
