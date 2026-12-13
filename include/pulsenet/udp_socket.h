// pulse::UdpSocket: datagrams, broadcast and multicast (UD-01..UD-09, MC-01..MC-07).
//
// The socket opens on first use: bind(), connect() and sendTo() open it with
// the endpoint's address family, or call open() for an unbound sender.
// Owned by the user (RAII); closing leaves every joined group (MC-06).
#pragma once

#include "pulsenet/byte_view.h"
#include "pulsenet/config.h"
#include "pulsenet/endpoint.h"
#include "pulsenet/function.h"
#include "pulsenet/native_handle.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <system_error>

namespace pulse {

class EventManager;

namespace detail {
struct UdpAccess; // library-internal test seam
}

// One received datagram. `data` points into the socket's receive buffer and
// is valid only during the callback.
struct Datagram {
    ByteView data;
    Endpoint from;
    // Destination address of the packet (e.g. the multicast group), when
    // UdpOptions::receiveDestination is on and the platform reports it (MC-07).
    IpAddress destination;
    bool hasDestination;
    // The datagram was larger than maxDatagramSize; `data` holds its start (UD-06).
    bool truncated;
};

// What sendTo() does when the socket buffer is full (UD-03).
enum class UdpSendPolicy { Queue, Drop };

struct UdpOptions {
    UdpOptions()
        : reuseAddress(false), reusePort(false), broadcast(false), v6Only(-1), receiveBufferSize(0), sendBufferSize(0),
          tos(-1), maxDatagramSize(65507), batchSize(8), maxReadPerEvent(1024), sendPolicy(UdpSendPolicy::Queue),
          sendQueueLimit(1024 * 1024), receiveDestination(false), multicastTtl(-1), multicastLoopback(-1) {}

    bool reuseAddress;           // several sockets on one group and port (MC-04); also sets SO_REUSEPORT on BSD/macOS
    bool reusePort;              // SO_REUSEPORT; not_supported where missing
    bool broadcast;              // SO_BROADCAST
    int v6Only;                  // IPV6_V6ONLY: 1, 0, or -1 for the OS default
    int receiveBufferSize;       // SO_RCVBUF; 0 = OS default
    int sendBufferSize;          // SO_SNDBUF; 0 = OS default
    int tos;                     // IP_TOS / IPV6_TCLASS (DSCP << 2); -1 = default
    std::string bindDevice;      // SO_BINDTODEVICE (Linux only; not_supported elsewhere)
    std::size_t maxDatagramSize; // receive size per datagram (UD-09)
    std::size_t batchSize;       // datagrams per recvmmsg/sendmmsg call (UD-05, PF-07)
    std::size_t maxReadPerEvent; // datagrams per readiness event before yielding (EM-11)
    UdpSendPolicy sendPolicy;
    std::size_t sendQueueLimit;   // bytes queued under UdpSendPolicy::Queue
    bool receiveDestination;      // report Datagram::destination (MC-07)
    int multicastTtl;             // IP_MULTICAST_TTL / IPV6_MULTICAST_HOPS; -1 = default (MC-05)
    int multicastLoopback;        // 1, 0, or -1 for the OS default (MC-05)
    Interface multicastInterface; // outgoing interface for multicast (MC-03)
};

struct UdpStats {
    UdpStats() : datagramsReceived(0), bytesReceived(0), datagramsSent(0), bytesSent(0), truncated(0), sendDrops(0) {}
    std::uint64_t datagramsReceived;
    std::uint64_t bytesReceived;
    std::uint64_t datagramsSent;
    std::uint64_t bytesSent;
    std::uint64_t truncated;
    std::uint64_t sendDrops; // dropped by policy or a full queue
};

// One datagram for UdpSocket::sendBatch(). `to` may be null on a connected
// socket. The endpoint and the bytes need to stay valid only for the call.
struct UdpMessage {
    UdpMessage() noexcept : to(nullptr) {}
    UdpMessage(const Endpoint& destination, ByteView bytes) noexcept : to(&destination), data(bytes) {}
    explicit UdpMessage(ByteView bytes) noexcept : to(nullptr), data(bytes) {}
    const Endpoint* to;
    ByteView data;
};

class UdpSocket {
public:
    typedef Function<void(UdpSocket&, const Datagram&)> DatagramCallback;
    typedef Function<void(UdpSocket&, std::error_code)> ErrorCallback;

    PULSE_API explicit UdpSocket(EventManager& loop, const UdpOptions& options = UdpOptions());
    PULSE_API ~UdpSocket();

    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    PULSE_API void onDatagram(DatagramCallback cb); // one call per datagram (UD-02)
    // Receive and asynchronous send errors (e.g. ICMP port unreachable on a
    // connected socket). The socket stays open.
    PULSE_API void onError(ErrorCallback cb);

    // Open without binding: an unbound sender (UD-01).
    PULSE_API std::error_code open(IpAddress::Family family);
    // Bind to a local endpoint; port 0 picks a free port (UD-01).
    PULSE_API std::error_code bind(const Endpoint& local);
    // Set a default peer for send(); only its datagrams are received (UD-04).
    PULSE_API std::error_code connect(const Endpoint& remote);
    PULSE_API void close();

    // Never blocks. When the socket buffer is full the datagram is queued
    // (up to sendQueueLimit) or dropped, as UdpOptions::sendPolicy says, and
    // counted in stats().sendDrops if dropped (UD-03).
    PULSE_API std::error_code sendTo(const Endpoint& to, ByteView data);
    PULSE_API std::error_code send(ByteView data);
    // Send `count` datagrams with as few system calls as possible: up to 64
    // per sendmmsg() on Linux and FreeBSD, one sendto() each elsewhere (PF-07).
    // Each datagram is treated as sendTo() would treat it: what does not fit
    // in the socket buffer is queued or dropped, in order. A datagram that
    // fails is skipped and the rest are still sent; the first error is
    // returned. Fails before sending anything if a message has no `to` and
    // the socket is not connected.
    PULSE_API std::error_code sendBatch(const UdpMessage* messages, std::size_t count);

    // --- multicast (MC-01..MC-06) ---------------------------------------------
    PULSE_API std::error_code joinGroup(const IpAddress& group, const Interface& itf = Interface());
    PULSE_API std::error_code leaveGroup(const IpAddress& group, const Interface& itf = Interface());
    PULSE_API std::error_code joinSourceGroup(const IpAddress& group, const IpAddress& source,
                                              const Interface& itf = Interface());
    PULSE_API std::error_code leaveSourceGroup(const IpAddress& group, const IpAddress& source,
                                               const Interface& itf = Interface());
    PULSE_API std::error_code setMulticastInterface(const Interface& itf);
    PULSE_API std::error_code setMulticastTtl(int ttl);
    PULSE_API std::error_code setMulticastLoopback(bool on);

    PULSE_API bool isOpen() const noexcept;
    PULSE_API Endpoint localEndpoint() const;
    PULSE_API NativeHandle nativeHandle() const noexcept;
    PULSE_API const UdpStats& stats() const noexcept;
    PULSE_API std::size_t bytesQueued() const noexcept;

    struct Impl;

private:
    friend struct detail::UdpAccess;
    Impl* impl_;
};

} // namespace pulse
