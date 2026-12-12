#include <doctest/doctest.h>

#include "pulsenet/endpoint.h"
#include "pulsenet/error.h"

#include <set>
#include <stdexcept>
#include <system_error>

using pulse::Endpoint;
using pulse::IpAddress;

TEST_CASE("IpAddress parses and formats IPv4 and IPv6 (CC-12)") {
    IpAddress a;
    CHECK(a.isV4());
    CHECK(a.isAny());
    CHECK(a.toString() == "0.0.0.0");

    REQUIRE(IpAddress::parse("192.0.2.10", a));
    CHECK(a.isV4());
    CHECK(a.toV4() == 0xc000020au);
    CHECK(a.toString() == "192.0.2.10");
    CHECK_FALSE(a.isMulticast());

    REQUIRE(IpAddress::parse("2001:db8::1", a));
    CHECK(a.isV6());
    CHECK(a.toString() == "2001:db8::1");

    REQUIRE(IpAddress::parse("fe80::1%7", a));
    CHECK(a.scopeId() == 7);

    CHECK(IpAddress("239.1.1.1").isMulticast());
    CHECK(IpAddress("ff02::1").isMulticast());
    CHECK(IpAddress::loopbackV4().isLoopback());
    CHECK(IpAddress::loopbackV6().isLoopback());
    CHECK(IpAddress::loopbackV6().toString() == "::1");
    CHECK(IpAddress::anyV6().isAny());
    CHECK(IpAddress::fromV4(0x7f000001u) == IpAddress::loopbackV4());
}

TEST_CASE("bad addresses are rejected") {
    IpAddress a = IpAddress::loopbackV4();
    const char* bad[] = {"", "1.2.3", "1.2.3.4.5", "256.1.1.1", "host.example", "::g", "fe80::1%no-such-if-x"};
    for (std::size_t i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        CHECK_FALSE(IpAddress::parse(bad[i], a));
    }
    CHECK(a == IpAddress::loopbackV4()); // untouched on failure

    bool threw = false;
    try {
        IpAddress x("not an address");
    } catch (const std::system_error& e) {
        threw = true;
        CHECK((e.code() == pulse::error::invalid_address));
    }
    CHECK(threw);
}

TEST_CASE("Endpoint parses host:port with IPv6 brackets") {
    Endpoint e;
    REQUIRE(Endpoint::parse("127.0.0.1:8080", e));
    CHECK(e.address() == IpAddress::loopbackV4());
    CHECK(e.port() == 8080);
    CHECK(e.toString() == "127.0.0.1:8080");

    REQUIRE(Endpoint::parse("[::1]:443", e));
    CHECK(e.isV6());
    CHECK(e.port() == 443);
    CHECK(e.toString() == "[::1]:443");

    CHECK_FALSE(Endpoint::parse("::1:443", e));
    CHECK_FALSE(Endpoint::parse("1.2.3.4", e));
    CHECK_FALSE(Endpoint::parse("1.2.3.4:", e));
    CHECK_FALSE(Endpoint::parse("1.2.3.4:65536", e));
    CHECK_FALSE(Endpoint::parse("[::1]443", e));

    CHECK(Endpoint("10.0.0.1", 1) < Endpoint("10.0.0.1", 2));
    CHECK(Endpoint("10.0.0.1", 9) < Endpoint("10.0.0.2", 1));
    std::set<Endpoint> set;
    set.insert(Endpoint("10.0.0.1", 1));
    set.insert(Endpoint("10.0.0.1", 1));
    CHECK(set.size() == 1);
}

#if defined(__linux__)
TEST_CASE("Interface lookup by name, index and address (MC-03)") {
    std::error_code ec;
    CHECK(pulse::Interface().index(ec) == 0);
    CHECK_FALSE(ec);

    const unsigned lo = pulse::Interface::byName("lo").index(ec);
    CHECK_FALSE(ec);
    CHECK(lo > 0);
    CHECK(pulse::Interface::byIndex(lo).index(ec) == lo);
    CHECK(pulse::Interface::byAddress(IpAddress::loopbackV4()).index(ec) == lo);
    CHECK_FALSE(ec);
    CHECK(pulse::Interface::byName("lo").ipv4Address(ec) == IpAddress::loopbackV4());

    pulse::Interface::byName("no-such-interface0").index(ec);
    CHECK((ec == pulse::error::interface_not_found));
}
#endif

TEST_CASE("IPv6 scope ids: by name, by number, and formatting") {
    pulse::IpAddress a;
#if defined(__linux__)
    REQUIRE(pulse::IpAddress::parse("fe80::1%lo", a));
    CHECK(a.scopeId() != 0);
    CHECK(a.toString() == "fe80::1%lo");
#endif
    REQUIRE(pulse::IpAddress::parse("fe80::1%4000", a));
    CHECK(a.scopeId() == 4000u);
    CHECK(a.toString() == "fe80::1%4000"); // no such interface: the number
    CHECK_FALSE(pulse::IpAddress::parse("fe80::1%no-such-if0", a));
    CHECK(pulse::IpAddress("fe80::1%4000") != pulse::IpAddress("fe80::1%4001"));
    CHECK(pulse::IpAddress("fe80::1%4000") < pulse::IpAddress("fe80::1%4001"));
}

TEST_CASE("Interface toString") {
    CHECK(pulse::Interface().toString() == "any");
    CHECK(pulse::Interface::byName("eth9").toString() == "eth9");
    CHECK(pulse::Interface::byIndex(7).toString() == "#7");
    CHECK(pulse::Interface::byAddress(pulse::IpAddress("10.1.2.3")).toString() == "10.1.2.3");
}
