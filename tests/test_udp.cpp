#include <doctest/doctest.h>

#include "pulsenet/error.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/udp_socket.h"

#include "test_util.h"

#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using std::chrono::milliseconds;
using testutil::ok;
using testutil::runUntil;

namespace {
const pulse::Endpoint kLoopback("127.0.0.1", 0);

// CI sets PULSE_REQUIRE_MULTICAST=1 so a skip there counts as a failure.
bool multicastRequired() { return std::getenv("PULSE_REQUIRE_MULTICAST") != nullptr; }

pulse::Endpoint boundTo(const pulse::UdpSocket& s) {
    return pulse::Endpoint(pulse::IpAddress::loopbackV4(), s.localEndpoint().port());
}
} // namespace

TEST_CASE("UDP datagrams between two sockets (UD-01, UD-02)") {
    pulse::EventManager loop;
    pulse::UdpSocket receiver(loop);
    REQUIRE(ok(receiver.bind(kLoopback)));
    CHECK(receiver.isOpen());

    std::vector<std::string> got;
    pulse::Endpoint from;
    receiver.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) {
        got.push_back(d.data.toString());
        from = d.from;
        CHECK_FALSE(d.truncated);
    });

    pulse::UdpSocket sender(loop); // opened by the first sendTo: an unbound sender
    CHECK_FALSE(sender.isOpen());
    REQUIRE(ok(sender.sendTo(boundTo(receiver), pulse::ByteView("one"))));
    REQUIRE(ok(sender.sendTo(boundTo(receiver), pulse::ByteView("two"))));
    CHECK(sender.isOpen());

    CHECK(runUntil(loop, [&] { return got.size() == 2; }));
    CHECK(got[0] == "one");
    CHECK(got[1] == "two");
    CHECK(from.port() == sender.localEndpoint().port());
    CHECK(receiver.stats().datagramsReceived == 2);
    CHECK(sender.stats().datagramsSent == 2);
    CHECK(sender.stats().bytesSent == 6);
}

TEST_CASE("batched receive delivers every datagram once (UD-05, PF-07)") {
    pulse::EventManager loop;
    pulse::UdpOptions options;
    options.batchSize = 8;
    options.maxDatagramSize = 1500;
    options.receiveBufferSize = 1 << 20;
    pulse::UdpSocket receiver(loop, options);
    REQUIRE(ok(receiver.bind(kLoopback)));
    std::vector<int> seen;
    receiver.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) {
        seen.push_back(std::atoi(d.data.toString().c_str()));
    });

    pulse::UdpSocket sender(loop);
    const int kCount = 200;
    for (int i = 0; i < kCount; ++i) REQUIRE(ok(sender.sendTo(boundTo(receiver), pulse::ByteView(std::to_string(i)))));
    CHECK(runUntil(loop, [&] { return static_cast<int>(seen.size()) == kCount; }));
    for (int i = 0; i < kCount && i < static_cast<int>(seen.size()); ++i) CHECK(seen[static_cast<std::size_t>(i)] == i);
}

TEST_CASE("oversized datagrams are reported as truncated (UD-06, UD-09)") {
    pulse::EventManager loop;
    pulse::UdpOptions options;
    options.maxDatagramSize = 16;
    pulse::UdpSocket receiver(loop, options);
    REQUIRE(ok(receiver.bind(kLoopback)));
    bool truncated = false;
    std::size_t size = 0;
    receiver.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) {
        truncated = d.truncated;
        size = d.data.size();
    });
    pulse::UdpSocket sender(loop);
    REQUIRE(ok(sender.sendTo(boundTo(receiver), pulse::ByteView(std::string(100, 'z')))));
    CHECK(runUntil(loop, [&] { return size != 0; }));
    CHECK(truncated);
    CHECK(size == 16);
    CHECK(receiver.stats().truncated == 1);
}

TEST_CASE("connected UDP socket: send() and ICMP errors (UD-04)") {
    pulse::EventManager loop;
    std::uint16_t deadPort;
    {
        pulse::UdpSocket probe(loop);
        REQUIRE(ok(probe.bind(kLoopback)));
        deadPort = probe.localEndpoint().port();
    }
    pulse::UdpSocket s(loop);
    CHECK((s.send(pulse::ByteView("x")) == pulse::error::not_open));
    REQUIRE(ok(s.connect(pulse::Endpoint("127.0.0.1", deadPort))));
    std::vector<std::error_code> errors;
    s.onError([&](pulse::UdpSocket&, std::error_code ec) { errors.push_back(ec); });
    REQUIRE(ok(s.send(pulse::ByteView("anyone?"))));
#if defined(__linux__)
    CHECK(runUntil(loop, [&] { return !errors.empty(); }));
    CHECK((errors[0] == pulse::errc::connection_refused));
#endif

    pulse::UdpSocket unconnected(loop);
    REQUIRE(ok(unconnected.bind(kLoopback)));
    CHECK((unconnected.send(pulse::ByteView("x")) == pulse::error::not_connected));
}

TEST_CASE("closing or destroying the socket inside its callback (EM-10)") {
    pulse::EventManager loop;
    std::unique_ptr<pulse::UdpSocket> receiver(new pulse::UdpSocket(loop));
    REQUIRE(ok(receiver->bind(kLoopback)));
    const pulse::Endpoint target = boundTo(*receiver);
    int calls = 0;
    receiver->onDatagram([&](pulse::UdpSocket&, const pulse::Datagram&) {
        ++calls;
        receiver.reset();
    });
    pulse::UdpSocket sender(loop);
    for (int i = 0; i < 5; ++i) sender.sendTo(target, pulse::ByteView("x"));
    CHECK(runUntil(loop, [&] { return !receiver; }));
    loop.runOnce(milliseconds(10));
    CHECK(calls == 1);
}

TEST_CASE("multicast join, loopback delivery and destination address (MC-01, MC-04, MC-05, MC-07)") {
    pulse::EventManager loop;
    const pulse::IpAddress group("239.255.42.99");

    pulse::UdpOptions options;
    options.reuseAddress = true;
    options.receiveDestination = true;
    pulse::UdpSocket a(loop, options);
    pulse::UdpSocket b(loop, options);
    REQUIRE(ok(a.bind(pulse::Endpoint(pulse::IpAddress::anyV4(), 0))));
    const std::uint16_t port = a.localEndpoint().port();
    REQUIRE(ok(b.bind(pulse::Endpoint(pulse::IpAddress::anyV4(), port)))); // same group and port (MC-04)

    // Use the loopback interface so the test needs no network.
    const pulse::Interface lo = pulse::Interface::byAddress(pulse::IpAddress::loopbackV4());
    std::error_code ec = a.joinGroup(group, lo);
    if (ec) {
        MESSAGE("multicast unavailable here (" << ec.message() << "): skipping");
        CHECK_FALSE(multicastRequired());
        return;
    }
    REQUIRE(ok(b.joinGroup(group, lo)));

    int gotA = 0, gotB = 0;
    pulse::IpAddress destination;
    a.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) {
        ++gotA;
        if (d.hasDestination) destination = d.destination;
    });
    b.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram&) { ++gotB; });

    pulse::UdpOptions sendOptions;
    sendOptions.multicastLoopback = 1;
    sendOptions.multicastTtl = 0; // never leaves the host
    sendOptions.multicastInterface = lo;
    pulse::UdpSocket sender(loop, sendOptions);
    ec = sender.sendTo(pulse::Endpoint(group, port), pulse::ByteView("tick"));
    if (ec) {
        MESSAGE("multicast send failed here (" << ec.message() << "): skipping");
        CHECK_FALSE(multicastRequired());
        return;
    }
    if (!runUntil(loop, [&] { return gotA == 1 && gotB == 1; }, milliseconds(1000))) {
        MESSAGE("no multicast loopback delivery on this host: skipping");
        CHECK_FALSE(multicastRequired());
        return;
    }
    CHECK(destination == group);

    // Leaving stops delivery to that socket only (MC-01); MC-06 is the
    // kernel's job when the socket closes.
    REQUIRE(ok(a.leaveGroup(group, lo)));
    sender.sendTo(pulse::Endpoint(group, port), pulse::ByteView("tock"));
    CHECK(runUntil(loop, [&] { return gotB == 2; }));
    loop.runOnce(milliseconds(20));
    CHECK(gotA == 1);

    // Source-specific join on a socket of its own (MC-02).
    pulse::UdpSocket ssm(loop, options);
    REQUIRE(ok(ssm.bind(pulse::Endpoint(pulse::IpAddress::anyV4(), port))));
    CHECK(ok(ssm.joinSourceGroup(pulse::IpAddress("232.1.2.3"), pulse::IpAddress::loopbackV4(), lo)));
    CHECK(ok(ssm.leaveSourceGroup(pulse::IpAddress("232.1.2.3"), pulse::IpAddress::loopbackV4(), lo)));
}

TEST_CASE("multicast argument checks") {
    pulse::EventManager loop;
    pulse::UdpSocket s(loop);
    CHECK((s.joinGroup(pulse::IpAddress("10.0.0.1")) == std::errc::invalid_argument));
    CHECK((s.joinGroup(pulse::IpAddress("239.1.1.1"), pulse::Interface::byName("no-such-if0")) ==
           pulse::error::interface_not_found));
}

TEST_CASE("destroying the EventManager closes UDP sockets (CC-11)") {
    std::unique_ptr<pulse::EventManager> loop(new pulse::EventManager());
    pulse::UdpSocket s(*loop);
    REQUIRE(ok(s.bind(kLoopback)));
    loop.reset();
    CHECK_FALSE(s.isOpen());
    CHECK((s.sendTo(pulse::Endpoint("127.0.0.1", 9), pulse::ByteView("x")) == pulse::error::no_event_manager));
}
