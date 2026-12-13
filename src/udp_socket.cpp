// macOS hides the RFC 3542 IPv6 packet-info names (IPV6_RECVPKTINFO) unless
// asked, and the request must precede every system header.
#if defined(__APPLE__) && !defined(__APPLE_USE_RFC_3542)
#  define __APPLE_USE_RFC_3542 1
#endif

#include "pulsenet/udp_socket.h"
#include "pulsenet/error.h"
#include "pulsenet/io_watcher.h"
#include "pulsenet/timer.h"

#include "detail/log.h"
#include "detail/thread_check.h"
#include "detail/loop_impl.h"
#include "detail/sys.h"
#include "detail/tcp_impl.h" // AliveFlag

#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#if defined(PULSE_PLATFORM_LINUX) || defined(PULSE_PLATFORM_FREEBSD)
#  define PULSE_HAVE_MMSG 1
#else
#  define PULSE_HAVE_MMSG 0
#endif

namespace pulse {

namespace {

// Only link-local unicast (fe80::/10) and interface- or link-local multicast
// (ffx1::, ffx2::) carry a scope; a global address must compare equal to its
// parsed form.
inline bool needsScope(const unsigned char* a) {
    if (a[0] == 0xfe && (a[1] & 0xc0) == 0x80) return true;
    return a[0] == 0xff && ((a[1] & 0x0f) == 1 || (a[1] & 0x0f) == 2);
}

const std::size_t kControlSize = 128; // room for one pktinfo control message

struct Outgoing {
    bool hasAddress;
    Endpoint to;
    std::string data;
};

} // namespace

struct UdpSocket::Impl : detail::LoopResource {
    Impl(UdpSocket& socket, EventManager& eventManager, const UdpOptions& socketOptions)
        : owner(socket), loop(&eventManager), options(socketOptions), fd(kInvalidHandle), family(IpAddress::Family::V4),
          connected(false), watcher(eventManager), readLater(eventManager), queuedBytes(0) {
        if (options.maxDatagramSize == 0) options.maxDatagramSize = 65507;
        if (options.batchSize == 0) options.batchSize = 1;
        detail::LoopAccess::impl(eventManager).linkResource(this);
    }

    ~Impl() override {
        closeSocket();
        if (loop) detail::LoopAccess::impl(*loop).unlinkResource(this);
    }

    UdpSocket& owner;
    EventManager* loop;
    UdpOptions options;
    NativeHandle fd;
    IpAddress::Family family;
    bool connected;
    IoWatcher watcher;
    Timer readLater; // resumes reading after maxReadPerEvent (EM-11)
    DatagramCallback datagramCb;
    ErrorCallback errorCb;
    UdpStats stats;
    std::deque<Outgoing> queue;
    std::size_t queuedBytes;
    detail::AliveFlag alive;
#if defined(PULSE_PLATFORM_WINDOWS)
    LPFN_WSARECVMSG recvMsg = nullptr; // set when receiveDestination is on
#endif

    // Receive batch, allocated on first read.
    std::vector<char> data;
    std::vector<char> control;
    std::vector<sockaddr_storage> addrs;
#if defined(PULSE_PLATFORM_POSIX)
    std::vector<detail::IoVec> iovs;
#  if PULSE_HAVE_MMSG
    std::vector<mmsghdr> msgs;
#  else
    std::vector<msghdr> msgs;
#  endif
#endif

    std::error_code ensureOpen(IpAddress::Family f);
    std::error_code applyOptions();
    void closeSocket();
    void prepareBatch();
    void handleRead();
    void handleWrite();
    std::error_code sendNow(const Endpoint* to, ByteView data, bool& wouldBlock);
    std::error_code queueOrDrop(const Endpoint* to, ByteView data);
    void flushQueue();
    std::error_code membership(bool join, const IpAddress& group, const IpAddress* source, const Interface& itf);
    void reportError(std::error_code ec) {
        PULSE_LOG(Warn, "udp", "socket error: %s", ec.message().c_str());
        if (errorCb) errorCb(owner, ec);
    }

    void onLoopDestroyed() override {
        closeSocket();
        readLater.cancel();
        loop = nullptr;
    }
};

// --- open / close ----------------------------------------------------------

std::error_code UdpSocket::Impl::ensureOpen(IpAddress::Family f) {
    if (fd != kInvalidHandle) {
        if (f != family) return std::make_error_code(std::errc::address_family_not_supported);
        return std::error_code();
    }
    if (loop == nullptr) return make_error_code(error::no_event_manager);
    std::error_code ec;
    NativeHandle s = detail::openSocket(f == IpAddress::Family::V4 ? AF_INET : AF_INET6, SOCK_DGRAM, IPPROTO_UDP, ec);
    if (ec) return ec;
    fd = s;
    family = f;
    ec = applyOptions();
    if (!ec) {
        ec = watcher.start(fd, IoEvents::Readable | IoEvents::Writable | IoEvents::EdgeTriggered,
                           [this](unsigned events) {
                               detail::AliveGuard guard(alive);
                               if (events & (IoEvents::Readable | IoEvents::Error)) handleRead();
                               if (!guard.alive || fd == kInvalidHandle) return;
                               if (events & IoEvents::Writable) handleWrite();
                           });
    }
    if (ec) closeSocket();
    return ec;
}

std::error_code UdpSocket::Impl::applyOptions() {
    const bool v4 = family == IpAddress::Family::V4;
    std::error_code ec;
    if (options.reuseAddress && (ec = detail::setOption(fd, SOL_SOCKET, SO_REUSEADDR, 1))) return ec;
#if defined(PULSE_PLATFORM_MACOS) || defined(PULSE_PLATFORM_FREEBSD)
    // On BSD, SO_REUSEADDR lets several sockets share a port only when they
    // bind a multicast address; for wildcard binds SO_REUSEPORT is needed.
    // Set both so reuseAddress means the same on every platform (MC-04, PL-05).
    if (options.reuseAddress && (ec = detail::setOption(fd, SOL_SOCKET, SO_REUSEPORT, 1))) return ec;
#endif
    if (options.reusePort) {
#if defined(SO_REUSEPORT)
        if ((ec = detail::setOption(fd, SOL_SOCKET, SO_REUSEPORT, 1))) return ec;
#else
        return make_error_code(error::not_supported);
#endif
    }
    if (options.broadcast && (ec = detail::setOption(fd, SOL_SOCKET, SO_BROADCAST, 1))) return ec;
#if defined(PULSE_PLATFORM_LINUX)
        // Linux delivers to a wildcard-bound socket every group any socket on
        // the host joined on that port. Other systems deliver only the socket's
        // own groups; match them (PL-05). IPV6_MULTICAST_ALL needs Linux 4.20.
#  if defined(IP_MULTICAST_ALL)
    if (v4) (void)detail::setOption(fd, IPPROTO_IP, IP_MULTICAST_ALL, 0);
#  endif
#  if defined(IPV6_MULTICAST_ALL)
    if (!v4) (void)detail::setOption(fd, IPPROTO_IPV6, IPV6_MULTICAST_ALL, 0);
#  endif
#endif
    if (!v4 && options.v6Only >= 0 && (ec = detail::setOption(fd, IPPROTO_IPV6, IPV6_V6ONLY, options.v6Only ? 1 : 0)))
        return ec;
    if (options.receiveBufferSize > 0 && (ec = detail::setOption(fd, SOL_SOCKET, SO_RCVBUF, options.receiveBufferSize)))
        return ec;
    if (options.sendBufferSize > 0 && (ec = detail::setOption(fd, SOL_SOCKET, SO_SNDBUF, options.sendBufferSize)))
        return ec;
    if (options.tos >= 0) {
#if defined(IPV6_TCLASS)
        ec = v4 ? detail::setOption(fd, IPPROTO_IP, IP_TOS, options.tos)
                : detail::setOption(fd, IPPROTO_IPV6, IPV6_TCLASS, options.tos);
#else
        ec = v4 ? detail::setOption(fd, IPPROTO_IP, IP_TOS, options.tos) : make_error_code(error::not_supported);
#endif
        if (ec) return ec;
    }
    if (!options.bindDevice.empty()) {
#if defined(SO_BINDTODEVICE)
        ec = detail::setOptionRaw(fd, SOL_SOCKET, SO_BINDTODEVICE, options.bindDevice.c_str(),
                                  options.bindDevice.size() + 1);
        if (ec) return ec;
#else
        return make_error_code(error::not_supported);
#endif
    }
    if (options.receiveDestination) {
#if defined(PULSE_PLATFORM_WINDOWS)
        // Read through WSARecvMsg, which reports IP_PKTINFO / IPV6_PKTINFO.
        ec = v4 ? detail::setOption(fd, IPPROTO_IP, IP_PKTINFO, 1)
                : detail::setOption(fd, IPPROTO_IPV6, IPV6_PKTINFO, 1);
        if (ec) return ec;
        GUID guid = WSAID_WSARECVMSG;
        DWORD bytes = 0;
        if (::WSAIoctl(static_cast<SOCKET>(fd), SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof guid, &recvMsg,
                       sizeof recvMsg, &bytes, nullptr, nullptr) != 0)
            return detail::lastSocketError();
#else
        if (v4) {
#  if defined(IP_PKTINFO)
            ec = detail::setOption(fd, IPPROTO_IP, IP_PKTINFO, 1);
#  elif defined(IP_RECVDSTADDR)
            ec = detail::setOption(fd, IPPROTO_IP, IP_RECVDSTADDR, 1);
#  else
            ec = make_error_code(error::not_supported);
#  endif
        } else {
            ec = detail::setOption(fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, 1);
        }
        if (ec) return ec;
#endif
    }
    if (options.multicastTtl >= 0) {
        const int ttl = options.multicastTtl;
        options.multicastTtl = -1;
        if ((ec = owner.setMulticastTtl(ttl))) return ec;
        options.multicastTtl = ttl;
    }
    if (options.multicastLoopback >= 0 && (ec = owner.setMulticastLoopback(options.multicastLoopback != 0))) return ec;
    if (!options.multicastInterface.isAny() && (ec = owner.setMulticastInterface(options.multicastInterface)))
        return ec;
    return std::error_code();
}

void UdpSocket::Impl::closeSocket() {
    watcher.stop();
    readLater.cancel();
    detail::closeSocket(fd); // the kernel leaves every joined group (MC-06)
    fd = kInvalidHandle;
    connected = false;
    queue.clear();
    queuedBytes = 0;
}

// --- receive (UD-02, UD-05, UD-06, MC-07) --------------------------------------------

void UdpSocket::Impl::prepareBatch() {
    const std::size_t n = options.batchSize;
    if (data.size() == n * options.maxDatagramSize) return;
    data.assign(n * options.maxDatagramSize, 0);
    control.assign(n * kControlSize, 0);
    addrs.assign(n, sockaddr_storage());
#if defined(PULSE_PLATFORM_POSIX)
    iovs.resize(n);
    msgs.resize(n);
#endif
}

#if defined(PULSE_PLATFORM_POSIX)
namespace {
bool destinationOf(msghdr& msg, IpAddress& out) {
    for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
#  if defined(IP_PKTINFO)
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
            in_pktinfo info;
            std::memcpy(&info, CMSG_DATA(c), sizeof info);
            out = IpAddress::fromV4Bytes(reinterpret_cast<const unsigned char*>(&info.ipi_addr));
            return true;
        }
#  elif defined(IP_RECVDSTADDR)
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVDSTADDR) {
            out = IpAddress::fromV4Bytes(reinterpret_cast<const unsigned char*>(CMSG_DATA(c)));
            return true;
        }
#  endif
        if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
            in6_pktinfo info;
            std::memcpy(&info, CMSG_DATA(c), sizeof info);
            const unsigned char* a = reinterpret_cast<const unsigned char*>(&info.ipi6_addr);
            out = IpAddress::fromV6Bytes(a, needsScope(a) ? static_cast<std::uint32_t>(info.ipi6_ifindex) : 0);
            return true;
        }
    }
    return false;
}
} // namespace
#endif

void UdpSocket::Impl::handleRead() {
    if (fd == kInvalidHandle) return;
    prepareBatch();
    detail::AliveGuard guard(alive);
    std::size_t delivered = 0;
    const std::size_t batch = options.batchSize;

    for (;;) {
        if (delivered >= options.maxReadPerEvent) {
            readLater.startAfter(std::chrono::nanoseconds(0), [this] { handleRead(); });
            return;
        }
        Datagram d;
        int received = 0;
#if defined(PULSE_PLATFORM_POSIX)
        for (std::size_t i = 0; i < batch; ++i) {
            detail::setIoVec(iovs[i], &data[i * options.maxDatagramSize], options.maxDatagramSize);
#  if PULSE_HAVE_MMSG
            msghdr& m = msgs[i].msg_hdr;
            msgs[i].msg_len = 0;
#  else
            msghdr& m = msgs[i];
#  endif
            std::memset(&m, 0, sizeof m);
            m.msg_name = &addrs[i];
            m.msg_namelen = sizeof(sockaddr_storage);
            m.msg_iov = &iovs[i];
            m.msg_iovlen = 1;
            if (options.receiveDestination) {
                m.msg_control = &control[i * kControlSize];
                m.msg_controllen = kControlSize;
            }
        }
#  if PULSE_HAVE_MMSG
        received = ::recvmmsg(fd, &msgs[0], static_cast<unsigned>(batch), MSG_DONTWAIT, nullptr);
#  else
        {
            const ssize_t n = ::recvmsg(fd, &msgs[0], 0);
            if (n >= 0) {
                received = 1;
                msgs[0].msg_iovlen = 1;
                iovs[0].iov_len = static_cast<std::size_t>(n); // length kept in iov_len below
            } else {
                received = -1;
            }
        }
#  endif
        if (received < 0) {
            const std::error_code ec = detail::lastSocketError();
            if (detail::interrupted(ec)) continue;
            if (detail::wouldBlock(ec)) {
                watcher.rearm(IoEvents::Readable);
                return;
            }
            reportError(ec); // e.g. ECONNREFUSED from an earlier send on a connected socket
            if (!guard.alive || fd == kInvalidHandle) return;
            continue;
        }
        for (int i = 0; i < received; ++i) {
#  if PULSE_HAVE_MMSG
            msghdr& m = msgs[static_cast<std::size_t>(i)].msg_hdr;
            const std::size_t len = msgs[static_cast<std::size_t>(i)].msg_len;
#  else
            msghdr& m = msgs[0];
            const std::size_t len = iovs[0].iov_len;
#  endif
            d.data = ByteView(&data[static_cast<std::size_t>(i) * options.maxDatagramSize],
                              len < options.maxDatagramSize ? len : options.maxDatagramSize);
            d.from = detail::fromSockaddr(reinterpret_cast<sockaddr*>(&addrs[static_cast<std::size_t>(i)]));
            d.truncated = (m.msg_flags & MSG_TRUNC) != 0;
            d.hasDestination = options.receiveDestination && destinationOf(m, d.destination);
            if (!d.hasDestination) d.destination = IpAddress();
            ++stats.datagramsReceived;
            stats.bytesReceived += d.data.size();
            if (d.truncated) ++stats.truncated;
            ++delivered;
            if (datagramCb) {
                datagramCb(owner, d);
                if (!guard.alive || fd == kInvalidHandle) return;
            }
        }
#  if PULSE_HAVE_MMSG
        if (static_cast<std::size_t>(received) < batch) { // drained
            watcher.rearm(IoEvents::Readable);
            return;
        }
#  endif
        // Without recvmmsg each call returns one datagram: read on until
        // EAGAIN, since an edge-triggered backend will not report the rest.
#else
        // Windows: one datagram per call; truncation is WSAEMSGSIZE.
        (void)batch;
        bool truncated = false;
        bool hasDestination = false;
        IpAddress destination;
        std::size_t len = 0;
        int n;
        if (recvMsg != nullptr) {
            WSABUF buf;
            buf.buf = &data[0];
            buf.len = static_cast<ULONG>(options.maxDatagramSize);
            WSAMSG msg;
            std::memset(&msg, 0, sizeof msg);
            msg.name = reinterpret_cast<sockaddr*>(&addrs[0]);
            msg.namelen = sizeof(sockaddr_storage);
            msg.lpBuffers = &buf;
            msg.dwBufferCount = 1;
            msg.Control.buf = &control[0];
            msg.Control.len = static_cast<ULONG>(kControlSize);
            DWORD got = 0;
            n = recvMsg(static_cast<SOCKET>(fd), &msg, &got, nullptr, nullptr) == 0 ? static_cast<int>(got) : -1;
            if (n >= 0 && (msg.dwFlags & MSG_TRUNC)) truncated = true;
            for (WSACMSGHDR* c = WSA_CMSG_FIRSTHDR(&msg); c != nullptr && n >= 0; c = WSA_CMSG_NXTHDR(&msg, c)) {
                if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
                    IN_PKTINFO info;
                    std::memcpy(&info, WSA_CMSG_DATA(c), sizeof info);
                    destination = IpAddress::fromV4Bytes(reinterpret_cast<const unsigned char*>(&info.ipi_addr));
                    hasDestination = true;
                } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO) {
                    IN6_PKTINFO info;
                    std::memcpy(&info, WSA_CMSG_DATA(c), sizeof info);
                    const unsigned char* a = reinterpret_cast<const unsigned char*>(&info.ipi6_addr);
                    destination =
                        IpAddress::fromV6Bytes(a, needsScope(a) ? static_cast<std::uint32_t>(info.ipi6_ifindex) : 0);
                    hasDestination = true;
                }
            }
        } else {
            int addrLen = sizeof(sockaddr_storage);
            n = ::recvfrom(static_cast<SOCKET>(fd), &data[0], static_cast<int>(options.maxDatagramSize), 0,
                           reinterpret_cast<sockaddr*>(&addrs[0]), &addrLen);
        }
        if (n >= 0) {
            len = static_cast<std::size_t>(n);
        } else {
            const std::error_code ec = detail::lastSocketError();
            if (detail::wouldBlock(ec)) {
                watcher.rearm(IoEvents::Readable);
                return;
            }
            if (ec.value() == WSAEMSGSIZE) {
                truncated = true;
                len = options.maxDatagramSize;
            } else {
                reportError(ec);
                if (!guard.alive || fd == kInvalidHandle) return;
                continue;
            }
        }
        (void)received;
        d.data = ByteView(&data[0], len);
        d.from = detail::fromSockaddr(reinterpret_cast<sockaddr*>(&addrs[0]));
        d.truncated = truncated;
        d.hasDestination = hasDestination;
        d.destination = destination;
        ++stats.datagramsReceived;
        stats.bytesReceived += len;
        if (truncated) ++stats.truncated;
        ++delivered;
        if (datagramCb) {
            datagramCb(owner, d);
            if (!guard.alive || fd == kInvalidHandle) return;
        }
#endif
    }
}

// --- send (UD-03, UD-04, PF-07) ---------------------------------------------------------

std::error_code UdpSocket::Impl::sendNow(const Endpoint* to, ByteView bytes, bool& blocked) {
    blocked = false;
    sockaddr_storage addr;
    int addrLen = 0;
    if (to) addrLen = detail::toSockaddr(*to, addr);
    for (;;) {
#if defined(PULSE_PLATFORM_WINDOWS)
        const int n = ::sendto(static_cast<SOCKET>(fd), reinterpret_cast<const char*>(bytes.data()),
                               static_cast<int>(bytes.size()), 0,
                               to ? reinterpret_cast<const sockaddr*>(&addr) : nullptr, addrLen);
#else
#  if defined(MSG_NOSIGNAL)
        const int flags = MSG_NOSIGNAL;
#  else
        const int flags = 0;
#  endif
        const ssize_t n =
            ::sendto(fd, bytes.data(), bytes.size(), flags, to ? reinterpret_cast<const sockaddr*>(&addr) : nullptr,
                     static_cast<socklen_t>(addrLen));
#endif
        if (n >= 0) {
            ++stats.datagramsSent;
            stats.bytesSent += bytes.size();
            return std::error_code();
        }
        const std::error_code ec = detail::lastSocketError();
        if (detail::interrupted(ec)) continue;
        if (detail::wouldBlock(ec)) {
            blocked = true;
            return std::error_code();
        }
        return ec;
    }
}

std::error_code UdpSocket::Impl::queueOrDrop(const Endpoint* to, ByteView bytes) {
    if (options.sendPolicy == UdpSendPolicy::Drop) {
        ++stats.sendDrops;
        return std::error_code(); // dropped by policy, like a lost packet
    }
    if (queuedBytes + bytes.size() > options.sendQueueLimit) {
        ++stats.sendDrops;
        return make_error_code(error::send_queue_full);
    }
    Outgoing o;
    o.hasAddress = to != nullptr;
    if (to) o.to = *to;
    o.data.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const bool wasEmpty = queue.empty();
    queue.push_back(std::move(o));
    queuedBytes += bytes.size();
    if (wasEmpty) watcher.rearm(IoEvents::Writable); // wait for the socket to drain
    return std::error_code();
}

void UdpSocket::Impl::flushQueue() {
    while (!queue.empty() && fd != kInvalidHandle) {
#if PULSE_HAVE_MMSG
        // Send up to batchSize queued datagrams in one call (PF-07).
        const std::size_t n = queue.size() < options.batchSize ? queue.size() : options.batchSize;
        std::vector<mmsghdr> out(n);
        std::vector<detail::IoVec> vec(n);
        std::vector<sockaddr_storage> to(n);
        for (std::size_t i = 0; i < n; ++i) {
            Outgoing& o = queue[i];
            detail::setIoVec(vec[i], o.data.data(), o.data.size());
            std::memset(&out[i], 0, sizeof out[i]);
            out[i].msg_hdr.msg_iov = &vec[i];
            out[i].msg_hdr.msg_iovlen = 1;
            if (o.hasAddress) {
                out[i].msg_hdr.msg_name = &to[i];
                out[i].msg_hdr.msg_namelen = static_cast<socklen_t>(detail::toSockaddr(o.to, to[i]));
            }
        }
        const int sent = ::sendmmsg(fd, &out[0], static_cast<unsigned>(n), MSG_NOSIGNAL);
        if (sent < 0) {
            const std::error_code ec = detail::lastSocketError();
            if (detail::interrupted(ec)) continue;
            if (detail::wouldBlock(ec)) {
                watcher.rearm(IoEvents::Writable);
                return;
            }
            // Drop the datagram that failed and report it; keep going.
            queuedBytes -= queue.front().data.size();
            queue.pop_front();
            ++stats.sendDrops;
            reportError(ec);
            continue;
        }
        for (int i = 0; i < sent; ++i) {
            ++stats.datagramsSent;
            stats.bytesSent += queue.front().data.size();
            queuedBytes -= queue.front().data.size();
            queue.pop_front();
        }
        if (static_cast<std::size_t>(sent) < n) { // socket buffer full again
            watcher.rearm(IoEvents::Writable);
            return;
        }
#else
        Outgoing& o = queue.front();
        bool blocked = false;
        const std::error_code ec = sendNow(o.hasAddress ? &o.to : nullptr, ByteView(o.data), blocked);
        if (blocked) {
            watcher.rearm(IoEvents::Writable);
            return;
        }
        queuedBytes -= o.data.size();
        queue.pop_front();
        if (ec) {
            ++stats.sendDrops;
            reportError(ec);
        }
#endif
    }
}

void UdpSocket::Impl::handleWrite() {
    if (queue.empty()) return;
    detail::AliveGuard guard(alive);
    flushQueue();
}

// --- multicast (MC-01..MC-04) --------------------------------------------------------------

namespace {
// macOS packs group_req/group_source_req to 4 bytes, so their
// sockaddr_storage members are misaligned: fill an aligned copy, then memcpy.
void copySockaddr(const Endpoint& ep, sockaddr_storage* field) {
    sockaddr_storage aligned;
    std::memset(&aligned, 0, sizeof aligned);
    detail::toSockaddr(ep, aligned);
    std::memcpy(static_cast<void*>(field), &aligned, sizeof aligned);
}
} // namespace

std::error_code UdpSocket::Impl::membership(bool join, const IpAddress& group, const IpAddress* source,
                                            const Interface& itf) {
    if (!group.isMulticast()) return std::make_error_code(std::errc::invalid_argument);
    if (source && source->family() != group.family()) return std::make_error_code(std::errc::invalid_argument);
    std::error_code ec = ensureOpen(group.family());
    if (ec) return ec;

    const unsigned index = itf.index(ec);
    if (ec) return ec;
    const int level = group.isV4() ? IPPROTO_IP : IPPROTO_IPV6;

    if (source == nullptr) {
        group_req req;
        std::memset(&req, 0, sizeof req);
        req.gr_interface = index;
        copySockaddr(Endpoint(group, 0), &req.gr_group);
        return detail::setOptionRaw(fd, level, join ? MCAST_JOIN_GROUP : MCAST_LEAVE_GROUP, &req, sizeof req);
    }
    group_source_req req;
    std::memset(&req, 0, sizeof req);
    req.gsr_interface = index;
    copySockaddr(Endpoint(group, 0), &req.gsr_group);
    copySockaddr(Endpoint(*source, 0), &req.gsr_source);
    return detail::setOptionRaw(fd, level, join ? MCAST_JOIN_SOURCE_GROUP : MCAST_LEAVE_SOURCE_GROUP, &req, sizeof req);
}

// ---------------------------------------------------------------------------

UdpSocket::UdpSocket(EventManager& loop, const UdpOptions& options) : impl_(new Impl(*this, loop, options)) {}

UdpSocket::~UdpSocket() { delete impl_; }

void UdpSocket::onDatagram(DatagramCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->datagramCb = std::move(cb);
}
void UdpSocket::onError(ErrorCallback cb) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->errorCb = std::move(cb);
}

std::error_code UdpSocket::open(IpAddress::Family family) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->ensureOpen(family);
}

std::error_code UdpSocket::bind(const Endpoint& local) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    std::error_code ec = impl_->ensureOpen(local.address().family());
    if (ec) return ec;
    return detail::bindSocket(impl_->fd, local);
}

std::error_code UdpSocket::connect(const Endpoint& remote) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    std::error_code ec = impl_->ensureOpen(remote.address().family());
    if (ec) return ec;
    ec = detail::connectSocket(impl_->fd, remote);
    if (!ec) impl_->connected = true;
    return ec;
}

void UdpSocket::close() {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    impl_->closeSocket();
}

std::error_code UdpSocket::sendTo(const Endpoint& to, ByteView data) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    Impl& im = *impl_;
    std::error_code ec = im.ensureOpen(to.address().family());
    if (ec) return ec;
    if (!im.queue.empty()) return im.queueOrDrop(&to, data); // keep order behind queued datagrams
    bool blocked = false;
    ec = im.sendNow(&to, data, blocked);
    if (blocked) return im.queueOrDrop(&to, data);
    return ec;
}

std::error_code UdpSocket::send(ByteView data) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    Impl& im = *impl_;
    if (im.fd == kInvalidHandle) return make_error_code(error::not_open);
    if (!im.connected) return make_error_code(error::not_connected);
    if (!im.queue.empty()) return im.queueOrDrop(nullptr, data);
    bool blocked = false;
    std::error_code ec = im.sendNow(nullptr, data, blocked);
    if (blocked) return im.queueOrDrop(nullptr, data);
    return ec;
}

std::error_code UdpSocket::joinGroup(const IpAddress& group, const Interface& itf) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->membership(true, group, nullptr, itf);
}

std::error_code UdpSocket::leaveGroup(const IpAddress& group, const Interface& itf) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->membership(false, group, nullptr, itf);
}

std::error_code UdpSocket::joinSourceGroup(const IpAddress& group, const IpAddress& source, const Interface& itf) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->membership(true, group, &source, itf);
}

std::error_code UdpSocket::leaveSourceGroup(const IpAddress& group, const IpAddress& source, const Interface& itf) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->membership(false, group, &source, itf);
}

std::error_code UdpSocket::setMulticastInterface(const Interface& itf) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    Impl& im = *impl_;
    im.options.multicastInterface = itf;
    if (im.fd == kInvalidHandle) return std::error_code(); // applied when the socket opens
    std::error_code ec;
    if (im.family == IpAddress::Family::V6) {
        const unsigned index = itf.index(ec);
        if (ec) return ec;
        return detail::setOptionRaw(im.fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index, sizeof index);
    }
#if defined(PULSE_PLATFORM_LINUX)
    ip_mreqn req;
    std::memset(&req, 0, sizeof req);
    req.imr_ifindex = static_cast<int>(itf.index(ec));
    if (ec) return ec;
    return detail::setOptionRaw(im.fd, IPPROTO_IP, IP_MULTICAST_IF, &req, sizeof req);
#else
    const IpAddress local = itf.ipv4Address(ec);
    if (ec) return ec;
    in_addr addr;
    std::memcpy(&addr, local.bytes(), 4);
    return detail::setOptionRaw(im.fd, IPPROTO_IP, IP_MULTICAST_IF, &addr, sizeof addr);
#endif
}

std::error_code UdpSocket::setMulticastTtl(int ttl) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    Impl& im = *impl_;
    im.options.multicastTtl = ttl;
    if (im.fd == kInvalidHandle) return std::error_code();
    if (im.family == IpAddress::Family::V6) return detail::setOption(im.fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, ttl);
#if defined(PULSE_PLATFORM_MACOS) || defined(PULSE_PLATFORM_FREEBSD)
    const unsigned char v = static_cast<unsigned char>(ttl);
    return detail::setOptionRaw(im.fd, IPPROTO_IP, IP_MULTICAST_TTL, &v, sizeof v);
#else
    return detail::setOption(im.fd, IPPROTO_IP, IP_MULTICAST_TTL, ttl);
#endif
}

std::error_code UdpSocket::setMulticastLoopback(bool on) {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    Impl& im = *impl_;
    im.options.multicastLoopback = on ? 1 : 0;
    if (im.fd == kInvalidHandle) return std::error_code();
    if (im.family == IpAddress::Family::V6) {
        const unsigned v = on ? 1u : 0u;
        return detail::setOptionRaw(im.fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &v, sizeof v);
    }
#if defined(PULSE_PLATFORM_MACOS) || defined(PULSE_PLATFORM_FREEBSD)
    const unsigned char v = on ? 1 : 0;
    return detail::setOptionRaw(im.fd, IPPROTO_IP, IP_MULTICAST_LOOP, &v, sizeof v);
#else
    return detail::setOption(im.fd, IPPROTO_IP, IP_MULTICAST_LOOP, on ? 1 : 0);
#endif
}

bool UdpSocket::isOpen() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->fd != kInvalidHandle;
}

Endpoint UdpSocket::localEndpoint() const {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    if (impl_->fd == kInvalidHandle) return Endpoint();
    std::error_code ec;
    return detail::localEndpoint(impl_->fd, ec);
}

NativeHandle UdpSocket::nativeHandle() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->fd;
}
const UdpStats& UdpSocket::stats() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->stats;
}
std::size_t UdpSocket::bytesQueued() const noexcept {
    PULSE_ASSERT_OWNER_THREAD(impl_->loop);
    return impl_->queuedBytes;
}

} // namespace pulse
