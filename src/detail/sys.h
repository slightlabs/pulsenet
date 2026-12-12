// Platform socket headers and thin portable wrappers. Not installed.
//
// Everything above this layer (endpoint.cpp, tcp_*.cpp, udp_socket.cpp) is
// written against these names, so a port touches this file and sys.cpp.
#pragma once

#include "pulsenet/config.h"
#include "pulsenet/endpoint.h"
#include "pulsenet/native_handle.h"

#if defined(PULSE_PLATFORM_WINDOWS)
// Windows 7 or later: inet_pton, if_nametoindex, group_req, FILE_SKIP_SET_EVENT_ON_HANDLE.
#  if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0601
#    undef _WIN32_WINNT
#    define _WIN32_WINNT 0x0601
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <mswsock.h>
#  include <mstcpip.h>
#  include <iphlpapi.h>
#  include <netioapi.h>
#  ifndef IF_NAMESIZE
#    define IF_NAMESIZE 256
#  endif
#  ifndef WSA_FLAG_NO_HANDLE_INHERIT
#    define WSA_FLAG_NO_HANDLE_INHERIT 0x80
#  endif
#else
#  include <arpa/inet.h>
#  include <net/if.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <sys/uio.h>
#  include <unistd.h>
#endif

#include <cstddef>
#include <system_error>

namespace pulse {
namespace detail {

#if defined(PULSE_PLATFORM_WINDOWS)
typedef int socklen_type;
typedef WSABUF IoVec;
#else
typedef socklen_t socklen_type;
typedef struct iovec IoVec;
#endif

inline void setIoVec(IoVec& v, const void* data, std::size_t size) {
#if defined(PULSE_PLATFORM_WINDOWS)
    v.buf = static_cast<CHAR*>(const_cast<void*>(data));
    v.len = static_cast<ULONG>(size);
#else
    v.iov_base = const_cast<void*>(data);
    v.iov_len = size;
#endif
}

// The last socket error (errno or WSAGetLastError) in system_category.
std::error_code lastSocketError() noexcept;
// True for EAGAIN / EWOULDBLOCK / WSAEWOULDBLOCK.
bool wouldBlock(const std::error_code& ec) noexcept;
// True for EINPROGRESS (or WSAEWOULDBLOCK from connect on Windows).
bool connectInProgress(const std::error_code& ec) noexcept;
bool interrupted(const std::error_code& ec) noexcept;

// Process-wide one-time set-up (Winsock start-up, PL-02). Cheap after the first call.
std::error_code initSockets() noexcept;

// A non-blocking, close-on-exec socket; SIGPIPE suppressed where the
// platform needs a socket option for it (CC-09).
NativeHandle openSocket(int family, int type, int protocol, std::error_code& ec) noexcept;
void closeSocket(NativeHandle s) noexcept;

// accept() returning a non-blocking, close-on-exec socket.
NativeHandle acceptSocket(NativeHandle listener, Endpoint* peer, std::error_code& ec) noexcept;

std::error_code setOption(NativeHandle s, int level, int name, int value) noexcept;
std::error_code setOptionRaw(NativeHandle s, int level, int name, const void* value, std::size_t size) noexcept;
int getOption(NativeHandle s, int level, int name, std::error_code& ec) noexcept;
// The pending error (SO_ERROR), cleared by reading it.
std::error_code socketError(NativeHandle s) noexcept;

std::error_code bindSocket(NativeHandle s, const Endpoint& local) noexcept;
std::error_code connectSocket(NativeHandle s, const Endpoint& remote) noexcept;
Endpoint localEndpoint(NativeHandle s, std::error_code& ec) noexcept;
Endpoint peerEndpoint(NativeHandle s, std::error_code& ec) noexcept;

// Scatter read / gather write. Return bytes moved, or -1 with `ec` set.
// Writes never raise SIGPIPE (CC-09).
long readv(NativeHandle s, IoVec* vecs, int count, std::error_code& ec) noexcept;
long writev(NativeHandle s, const IoVec* vecs, int count, std::error_code& ec) noexcept;

// sockaddr conversions.
int toSockaddr(const Endpoint& ep, sockaddr_storage& out) noexcept; // returns the length
Endpoint fromSockaddr(const sockaddr* sa) noexcept;
inline int familyOf(const Endpoint& ep) { return ep.isV4() ? AF_INET : AF_INET6; }

} // namespace detail
} // namespace pulse
