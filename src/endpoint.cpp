#include "pulsenet/endpoint.h"
#include "pulsenet/error.h"

#include "detail/log.h"
#include "detail/sys.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(PULSE_PLATFORM_POSIX)
#  include <ifaddrs.h>
#endif

namespace pulse {

namespace {

[[noreturn]] void badAddress(const char* text) {
#if PULSE_HAS_EXCEPTIONS
    throw std::system_error(make_error_code(error::invalid_address), text ? text : "(null)");
#else
    PULSE_LOG(Error, "endpoint", "invalid address: %s", text ? text : "(null)");
    if (!detail::haveLogSink()) std::fprintf(stderr, "pulse: invalid address: %s\n", text ? text : "(null)");
    std::abort();
#endif
}

// Numeric zone ("%3") or interface name ("%eth0").
bool parseScope(const char* text, std::uint32_t& scope) {
    if (*text == '\0') return false;
    char* end = nullptr;
    const unsigned long n = std::strtoul(text, &end, 10);
    if (end && *end == '\0') {
        scope = static_cast<std::uint32_t>(n);
        return true;
    }
    if (detail::initSockets()) return false;
    const unsigned index = ::if_nametoindex(text);
    if (index == 0) return false;
    scope = index;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// IpAddress
// ---------------------------------------------------------------------------

IpAddress::IpAddress() noexcept : scopeId_(0), family_(Family::V4) { std::memset(bytes_, 0, sizeof bytes_); }

IpAddress::IpAddress(const char* text) : IpAddress() {
    if (!parse(text, *this)) badAddress(text);
}

IpAddress::IpAddress(const std::string& text) : IpAddress(text.c_str()) {}

bool IpAddress::parse(const std::string& text, IpAddress& out) noexcept { return parse(text.c_str(), out); }

bool IpAddress::parse(const char* text, IpAddress& out) noexcept {
    if (text == nullptr || *text == '\0' || std::strlen(text) >= 64) return false;
    if (detail::initSockets()) return false;

    unsigned char buf[16];
    if (std::strchr(text, ':') == nullptr) {
        if (::inet_pton(AF_INET, text, buf) != 1) return false;
        out = fromV4Bytes(buf);
        return true;
    }

    char copy[64];
    std::memcpy(copy, text, std::strlen(text) + 1); // length checked above
    std::uint32_t scope = 0;
    char* percent = std::strchr(copy, '%');
    if (percent) {
        *percent = '\0';
        if (!parseScope(percent + 1, scope)) return false;
    }
    if (::inet_pton(AF_INET6, copy, buf) != 1) return false;
    out = fromV6Bytes(buf, scope);
    return true;
}

IpAddress IpAddress::fromV4Bytes(const unsigned char* bytes) noexcept {
    IpAddress a;
    std::memcpy(a.bytes_, bytes, 4);
    return a;
}

IpAddress IpAddress::fromV6Bytes(const unsigned char* bytes, std::uint32_t scopeId) noexcept {
    IpAddress a;
    a.family_ = Family::V6;
    std::memcpy(a.bytes_, bytes, 16);
    a.scopeId_ = scopeId;
    return a;
}

IpAddress IpAddress::fromV4(std::uint32_t v) noexcept {
    const unsigned char b[4] = {static_cast<unsigned char>(v >> 24), static_cast<unsigned char>(v >> 16),
                                static_cast<unsigned char>(v >> 8), static_cast<unsigned char>(v)};
    return fromV4Bytes(b);
}

IpAddress IpAddress::anyV4() noexcept { return IpAddress(); }

IpAddress IpAddress::anyV6() noexcept {
    const unsigned char zero[16] = {0};
    return fromV6Bytes(zero);
}

IpAddress IpAddress::loopbackV4() noexcept { return fromV4(0x7f000001u); }

IpAddress IpAddress::loopbackV6() noexcept {
    unsigned char b[16] = {0};
    b[15] = 1;
    return fromV6Bytes(b);
}

bool IpAddress::isAny() const noexcept {
    for (std::size_t i = 0; i < size(); ++i)
        if (bytes_[i] != 0) return false;
    return true;
}

bool IpAddress::isLoopback() const noexcept {
    if (isV4()) return bytes_[0] == 127;
    for (int i = 0; i < 15; ++i)
        if (bytes_[i] != 0) return false;
    return bytes_[15] == 1;
}

bool IpAddress::isMulticast() const noexcept { return isV4() ? (bytes_[0] & 0xf0) == 0xe0 : bytes_[0] == 0xff; }

std::uint32_t IpAddress::toV4() const noexcept {
    if (!isV4()) return 0;
    return (static_cast<std::uint32_t>(bytes_[0]) << 24) | (static_cast<std::uint32_t>(bytes_[1]) << 16) |
           (static_cast<std::uint32_t>(bytes_[2]) << 8) | static_cast<std::uint32_t>(bytes_[3]);
}

std::string IpAddress::toString() const {
    char buf[INET6_ADDRSTRLEN + 16];
    (void)detail::initSockets(); // inet_ntop reports a failure below
    if (::inet_ntop(isV4() ? AF_INET : AF_INET6, const_cast<unsigned char*>(bytes_), buf, sizeof buf) == nullptr)
        return std::string();
    std::string s(buf);
    if (isV6() && scopeId_ != 0) {
        char ifname[IF_NAMESIZE + 1];
        if (::if_indextoname(scopeId_, ifname) != nullptr) {
            s += '%';
            s += ifname;
        } else {
            std::snprintf(buf, sizeof buf, "%%%u", static_cast<unsigned>(scopeId_));
            s += buf;
        }
    }
    return s;
}

int IpAddress::compare(const IpAddress& o) const noexcept {
    if (family_ != o.family_) return family_ < o.family_ ? -1 : 1;
    const int c = std::memcmp(bytes_, o.bytes_, size());
    if (c != 0) return c < 0 ? -1 : 1;
    if (scopeId_ != o.scopeId_) return scopeId_ < o.scopeId_ ? -1 : 1;
    return 0;
}

// ---------------------------------------------------------------------------
// Endpoint
// ---------------------------------------------------------------------------

Endpoint::Endpoint(const char* ip, std::uint16_t portNumber) : address_(ip), port_(portNumber) {}

Endpoint::Endpoint(const std::string& ip, std::uint16_t portNumber) : address_(ip), port_(portNumber) {}

bool Endpoint::parse(const std::string& text, Endpoint& out) noexcept { return parse(text.c_str(), out); }

bool Endpoint::parse(const char* text, Endpoint& out) noexcept {
    if (text == nullptr) return false;
    const std::size_t len = std::strlen(text);
    if (len == 0 || len >= 80) return false;

    char host[80];
    const char* portText = nullptr;
    if (text[0] == '[') {
        const char* close = std::strchr(text, ']');
        if (close == nullptr || close[1] != ':') return false;
        const std::size_t n = static_cast<std::size_t>(close - text - 1);
        std::memcpy(host, text + 1, n);
        host[n] = '\0';
        portText = close + 2;
    } else {
        const char* colon = std::strrchr(text, ':');
        if (colon == nullptr || std::strchr(text, ':') != colon) return false; // bare IPv6 needs brackets
        const std::size_t n = static_cast<std::size_t>(colon - text);
        std::memcpy(host, text, n);
        host[n] = '\0';
        portText = colon + 1;
    }

    if (*portText == '\0') return false;
    char* end = nullptr;
    const unsigned long port = std::strtoul(portText, &end, 10);
    if (end == nullptr || *end != '\0' || port > 65535) return false;

    IpAddress address;
    if (!IpAddress::parse(host, address)) return false;
    out = Endpoint(address, static_cast<std::uint16_t>(port));
    return true;
}

std::string Endpoint::toString() const {
    char portText[8];
    std::snprintf(portText, sizeof portText, "%u", static_cast<unsigned>(port_));
    if (isV6()) return "[" + address_.toString() + "]:" + portText;
    return address_.toString() + ":" + portText;
}

// ---------------------------------------------------------------------------
// Interface
// ---------------------------------------------------------------------------

namespace {

#if defined(PULSE_PLATFORM_POSIX)
// Walk every interface address as (interface index, address); `match`
// returns true to stop.
template <class F> bool forEachAddress(F match) {
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) return false;
    bool found = false;
    for (ifaddrs* it = list; it != nullptr && !found; it = it->ifa_next) {
        if (it->ifa_addr == nullptr) continue;
        const int family = it->ifa_addr->sa_family;
        if (family != AF_INET && family != AF_INET6) continue;
        found = match(::if_nametoindex(it->ifa_name), detail::fromSockaddr(it->ifa_addr).address());
    }
    ::freeifaddrs(list);
    return found;
}
#else
// Windows: GetAdaptersAddresses().
template <class F> bool forEachAddress(F match) {
    ULONG size = 16 * 1024;
    for (int attempt = 0; attempt < 3; ++attempt) {
        IP_ADAPTER_ADDRESSES* list = static_cast<IP_ADAPTER_ADDRESSES*>(std::malloc(size));
        if (list == nullptr) return false;
        const ULONG rc =
            ::GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST, nullptr, list, &size);
        if (rc == ERROR_BUFFER_OVERFLOW) {
            std::free(list);
            continue;
        }
        bool found = false;
        if (rc == NO_ERROR) {
            for (IP_ADAPTER_ADDRESSES* a = list; a != nullptr && !found; a = a->Next) {
                for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u != nullptr && !found; u = u->Next) {
                    found =
                        match(static_cast<unsigned>(a->IfIndex), detail::fromSockaddr(u->Address.lpSockaddr).address());
                }
            }
        }
        std::free(list);
        return found;
    }
    return false;
}
#endif

} // namespace

unsigned Interface::index(std::error_code& ec) const {
    ec.clear();
    switch (kind_) {
    case Kind::Any: return 0;
    case Kind::Index: return index_;
    case Kind::Name: {
        if ((ec = detail::initSockets())) return 0;
        const unsigned i = ::if_nametoindex(name_.c_str());
        if (i == 0) ec = make_error_code(error::interface_not_found);
        return i;
    }
    case Kind::Address: {
        unsigned found = 0;
        const IpAddress wanted = address_;
        forEachAddress([&found, &wanted](unsigned index, const IpAddress& a) {
            if (a.family() != wanted.family() || std::memcmp(a.bytes(), wanted.bytes(), a.size()) != 0) return false;
            found = index;
            return found != 0;
        });
        if (found == 0) ec = make_error_code(error::interface_not_found);
        return found;
    }
    }
    return 0;
}

IpAddress Interface::ipv4Address(std::error_code& ec) const {
    ec.clear();
    if (kind_ == Kind::Any) return IpAddress::anyV4();
    if (kind_ == Kind::Address && address_.isV4()) return address_;
    const unsigned wantedIndex = index(ec);
    if (ec) return IpAddress();
    IpAddress result;
    const bool found = forEachAddress([&result, wantedIndex](unsigned index, const IpAddress& a) {
        if (!a.isV4() || index != wantedIndex) return false;
        result = a;
        return true;
    });
    if (!found) ec = make_error_code(error::interface_not_found);
    return result;
}

std::string Interface::toString() const {
    char buf[32];
    switch (kind_) {
    case Kind::Any: return "any";
    case Kind::Name: return name_;
    case Kind::Index: std::snprintf(buf, sizeof buf, "#%u", index_); return buf;
    case Kind::Address: return address_.toString();
    }
    return std::string();
}

} // namespace pulse
