// IP addresses, endpoints and network interfaces (CC-12).
//
// Addresses are numeric only: Pulse does no DNS resolution (asynchronous
// DNS is out of scope for v1). No platform header is included (PL-01).
#pragma once

#include "pulsenet/config.h"

#include <cstdint>
#include <string>
#include <system_error>

namespace pulse {

// An IPv4 or IPv6 address, with an IPv6 scope (zone) id.
class PULSE_API IpAddress {
public:
    enum class Family : std::uint8_t { V4 = 4, V6 = 6 };

    // 0.0.0.0
    IpAddress() noexcept;
    // Parse "192.0.2.1", "2001:db8::1" or "fe80::1%eth0". Throws
    // std::system_error(pulse::error::invalid_address) on bad input (aborts
    // when exceptions are disabled); use parse() to test input instead.
    explicit IpAddress(const char* text);
    explicit IpAddress(const std::string& text);

    // Non-throwing parse; returns false and leaves `out` alone on bad input.
    static bool parse(const char* text, IpAddress& out) noexcept;
    static bool parse(const std::string& text, IpAddress& out) noexcept;

    // From network-order bytes: 4 for IPv4, 16 for IPv6.
    static IpAddress fromV4Bytes(const unsigned char* bytes) noexcept;
    static IpAddress fromV6Bytes(const unsigned char* bytes, std::uint32_t scopeId = 0) noexcept;
    // From a host-order integer, e.g. 0x7f000001 for 127.0.0.1.
    static IpAddress fromV4(std::uint32_t hostOrder) noexcept;

    static IpAddress anyV4() noexcept;      // 0.0.0.0
    static IpAddress anyV6() noexcept;      // ::
    static IpAddress loopbackV4() noexcept; // 127.0.0.1
    static IpAddress loopbackV6() noexcept; // ::1

    Family family() const noexcept { return family_; }
    bool isV4() const noexcept { return family_ == Family::V4; }
    bool isV6() const noexcept { return family_ == Family::V6; }

    bool isAny() const noexcept;
    bool isLoopback() const noexcept;
    bool isMulticast() const noexcept;

    // Network-order bytes: 4 for IPv4, 16 for IPv6.
    const unsigned char* bytes() const noexcept { return bytes_; }
    std::size_t size() const noexcept { return isV4() ? 4u : 16u; }
    // Host-order value of an IPv4 address (0 for IPv6).
    std::uint32_t toV4() const noexcept;

    std::uint32_t scopeId() const noexcept { return scopeId_; }
    void setScopeId(std::uint32_t id) noexcept { scopeId_ = id; }

    std::string toString() const;

    friend bool operator==(const IpAddress& a, const IpAddress& b) noexcept { return a.compare(b) == 0; }
    friend bool operator!=(const IpAddress& a, const IpAddress& b) noexcept { return a.compare(b) != 0; }
    friend bool operator<(const IpAddress& a, const IpAddress& b) noexcept { return a.compare(b) < 0; }

private:
    int compare(const IpAddress& other) const noexcept;

    unsigned char bytes_[16];
    std::uint32_t scopeId_;
    Family family_;
};

// An address and a port.
class PULSE_API Endpoint {
public:
    // 0.0.0.0:0
    Endpoint() noexcept : port_(0) {}
    Endpoint(const IpAddress& ip, std::uint16_t portNumber) noexcept : address_(ip), port_(portNumber) {}
    // Numeric address and port; throws like IpAddress(const char*).
    Endpoint(const char* ip, std::uint16_t portNumber);
    Endpoint(const std::string& ip, std::uint16_t portNumber);

    // Parse "192.0.2.1:80", "[2001:db8::1]:80" or "[fe80::1%eth0]:80".
    static bool parse(const char* text, Endpoint& out) noexcept;
    static bool parse(const std::string& text, Endpoint& out) noexcept;

    const IpAddress& address() const noexcept { return address_; }
    std::uint16_t port() const noexcept { return port_; }
    void setAddress(const IpAddress& ip) noexcept { address_ = ip; }
    void setPort(std::uint16_t portNumber) noexcept { port_ = portNumber; }

    bool isV4() const noexcept { return address_.isV4(); }
    bool isV6() const noexcept { return address_.isV6(); }

    // "192.0.2.1:80" or "[2001:db8::1]:80"
    std::string toString() const;

    friend bool operator==(const Endpoint& a, const Endpoint& b) noexcept {
        return a.port_ == b.port_ && a.address_ == b.address_;
    }
    friend bool operator!=(const Endpoint& a, const Endpoint& b) noexcept { return !(a == b); }
    friend bool operator<(const Endpoint& a, const Endpoint& b) noexcept {
        return a.address_ < b.address_ || (a.address_ == b.address_ && a.port_ < b.port_);
    }

private:
    IpAddress address_;
    std::uint16_t port_;
};

// A network interface, chosen by name, index or local address (MC-03). The
// default-constructed value lets the operating system choose. Names and
// addresses are resolved when used, so errors surface where they matter.
class Interface {
public:
    Interface() : kind_(Kind::Any), index_(0) {}

    static Interface byName(const std::string& name) {
        Interface i;
        i.kind_ = Kind::Name;
        i.name_ = name;
        return i;
    }
    static Interface byIndex(unsigned index) {
        Interface i;
        i.kind_ = Kind::Index;
        i.index_ = index;
        return i;
    }
    static Interface byAddress(const IpAddress& address) {
        Interface i;
        i.kind_ = Kind::Address;
        i.address_ = address;
        return i;
    }

    bool isAny() const noexcept { return kind_ == Kind::Any; }

    // The interface index; 0 for "any". error::interface_not_found if no
    // interface has this name or address.
    PULSE_API unsigned index(std::error_code& ec) const;
    // The interface's first IPv4 address; anyV4() for "any".
    PULSE_API IpAddress ipv4Address(std::error_code& ec) const;

    PULSE_API std::string toString() const;

private:
    enum class Kind : std::uint8_t { Any, Name, Index, Address };
    Kind kind_;
    unsigned index_;
    IpAddress address_;
    std::string name_;
};

} // namespace pulse
