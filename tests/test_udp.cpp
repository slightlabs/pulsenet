#include <doctest/doctest.h>

#include "pulsenet/error.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/udp_socket.h"

#include "test_util.h"
#include "detail/udp_testing.h"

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
    receiver.onDatagram(
        [&](pulse::UdpSocket&, const pulse::Datagram& d) { seen.push_back(std::atoi(d.data.toString().c_str())); });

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

TEST_CASE("UDP options are applied when the socket opens") {
    pulse::EventManager loop;
    pulse::UdpOptions o;
    o.reuseAddress = true;
    o.broadcast = true;
    o.receiveBufferSize = 256 * 1024;
    o.sendBufferSize = 256 * 1024;
    o.tos = 0x10;
    o.multicastTtl = 4;
    o.multicastLoopback = 1;
    o.multicastInterface = pulse::Interface::byAddress(pulse::IpAddress::loopbackV4());
#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__)
    o.reusePort = true;
#endif
    pulse::UdpSocket s(loop, o);
    CHECK_FALSE(s.isOpen());
    CHECK(s.nativeHandle() == pulse::kInvalidHandle);
    CHECK(s.localEndpoint() == pulse::Endpoint());
    const std::error_code ec = s.bind(kLoopback);
    if (ec) {
        // Some hosts refuse a multicast interface on loopback; the rest must work.
        o.multicastInterface = pulse::Interface();
        pulse::UdpSocket again(loop, o);
        REQUIRE(ok(again.bind(kLoopback)));
    } else {
        CHECK(s.isOpen());
        CHECK_FALSE(ok(s.bind(kLoopback))); // already bound
        // Setters on an open socket.
        CHECK(ok(s.setMulticastTtl(2)));
        CHECK(ok(s.setMulticastLoopback(false)));
        CHECK(ok(s.setMulticastInterface(pulse::Interface())));
    }
}

TEST_CASE("UDP options on IPv6") {
    pulse::EventManager loop;
    pulse::UdpOptions o;
    o.v6Only = 1;
    o.tos = 0x20;
    o.multicastTtl = 3;
    o.multicastLoopback = 0;
    o.receiveDestination = true;
    pulse::UdpSocket a(loop, o), b(loop, o);
    const std::error_code ec = a.bind(pulse::Endpoint("::1", 0));
    if (ec) {
        MESSAGE("no IPv6 here: " << ec.message());
        return;
    }
    REQUIRE(ok(b.bind(pulse::Endpoint("::1", 0))));
    CHECK(ok(a.setMulticastLoopback(true)));
    CHECK(ok(a.setMulticastTtl(1)));
    std::vector<pulse::Datagram> got;
    b.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) { got.push_back(d); });
    CHECK(ok(a.sendTo(pulse::Endpoint("::1", b.localEndpoint().port()), pulse::ByteView("six"))));
    CHECK(runUntil(loop, [&] { return got.size() == 1; }));
    CHECK(got[0].hasDestination);
    CHECK(got[0].destination == pulse::IpAddress("::1"));
}

TEST_CASE("UDP calls before the socket is open") {
    pulse::EventManager loop;
    pulse::UdpSocket s(loop);
    CHECK(s.send(pulse::ByteView("x")) == make_error_code(pulse::error::not_open));
    CHECK(ok(s.setMulticastTtl(2))); // stored, applied on open
    CHECK(ok(s.setMulticastLoopback(true)));
    CHECK(ok(s.setMulticastInterface(pulse::Interface())));
    s.close(); // closing a closed socket is harmless
    // sendTo opens the socket on demand, in the destination's family.
    pulse::UdpSocket rx(loop);
    REQUIRE(ok(rx.bind(kLoopback)));
    CHECK(ok(s.sendTo(boundTo(rx), pulse::ByteView("auto"))));
    CHECK(s.isOpen());
    int n = 0;
    rx.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram&) { ++n; });
    CHECK(runUntil(loop, [&] { return n == 1; }));
    CHECK(s.stats().datagramsSent == 1);
}

TEST_CASE("a flood of datagrams yields to the loop after maxReadPerEvent (EM-11)") {
    pulse::EventManager loop;
    pulse::UdpOptions o;
    o.maxReadPerEvent = 4;
    o.batchSize = 2;
    o.receiveBufferSize = 1 << 20;
    pulse::UdpSocket rx(loop, o), tx(loop);
    REQUIRE(ok(rx.bind(kLoopback)));
    int got = 0;
    int timerRuns = 0;
    rx.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram&) { ++got; });
    const int kCount = 64;
    for (int i = 0; i < kCount; ++i) REQUIRE(ok(tx.sendTo(boundTo(rx), pulse::ByteView("flood"))));
    pulse::TimerHandle t = loop.runEvery(milliseconds(1), [&] { ++timerRuns; });
    CHECK(runUntil(loop, [&] { return got == kCount; }));
    t.cancel();
    CHECK(rx.stats().datagramsReceived == static_cast<std::uint64_t>(kCount));
}

TEST_CASE("binding to a device that does not exist fails") {
    pulse::EventManager loop;
    pulse::UdpOptions o;
    o.bindDevice = "pulse-no-such-if0";
    pulse::UdpSocket s(loop, o);
    CHECK_FALSE(ok(s.bind(kLoopback)));
    CHECK_FALSE(s.isOpen());
}

namespace {
// Payload i: its number, padded to `size` bytes.
std::string numbered(int i, std::size_t size) {
    std::string s = std::to_string(i);
    s.resize(size, '.');
    return s;
}
} // namespace

TEST_CASE("sendBatch: many datagrams per call, in order (PF-07)") {
    pulse::EventManager loop;
    pulse::UdpOptions ro;
    ro.receiveBufferSize = 1 << 20;
    ro.batchSize = 32;
    pulse::UdpSocket receiver(loop, ro);
    REQUIRE(ok(receiver.bind(kLoopback)));
    std::vector<std::string> got;
    receiver.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) { got.push_back(d.data.toString()); });

    // 150 datagrams: more than one sendmmsg() call's worth, of varying sizes.
    const int kCount = 150;
    const pulse::Endpoint to = boundTo(receiver);
    std::vector<std::string> payloads;
    for (int i = 0; i < kCount; ++i) payloads.push_back(numbered(i, 8 + static_cast<std::size_t>(i % 7) * 10));
    std::vector<pulse::UdpMessage> batch;
    for (int i = 0; i < kCount; ++i) batch.push_back(pulse::UdpMessage(to, pulse::ByteView(payloads[i])));

    pulse::UdpSocket sender(loop); // opened by sendBatch
    REQUIRE(ok(sender.sendBatch(batch.data(), batch.size())));
    CHECK(sender.isOpen());
    CHECK(runUntil(loop, [&] { return static_cast<int>(got.size()) == kCount; }));
    REQUIRE(got.size() == payloads.size());
    CHECK(got == payloads);
    CHECK(sender.stats().datagramsSent == static_cast<std::uint64_t>(kCount));
    CHECK(sender.bytesQueued() == 0);

    CHECK(ok(sender.sendBatch(batch.data(), 0))); // nothing to do
}

TEST_CASE("sendBatch on a connected socket, and its argument checks") {
    pulse::EventManager loop;
    pulse::UdpSocket receiver(loop);
    REQUIRE(ok(receiver.bind(kLoopback)));
    std::vector<std::string> got;
    receiver.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) { got.push_back(d.data.toString()); });

    pulse::UdpSocket unopened(loop);
    pulse::UdpMessage bare(pulse::ByteView("x"));
    CHECK((unopened.sendBatch(&bare, 1) == pulse::error::not_open));

    pulse::UdpSocket unconnected(loop);
    REQUIRE(ok(unconnected.bind(kLoopback)));
    const pulse::Endpoint to = boundTo(receiver);
    pulse::UdpMessage mixed[2] = {pulse::UdpMessage(to, pulse::ByteView("a")), bare};
    CHECK((unconnected.sendBatch(mixed, 2) == pulse::error::not_connected));
    CHECK(unconnected.stats().datagramsSent == 0); // nothing sent: checked first

    pulse::UdpSocket connected(loop);
    REQUIRE(ok(connected.connect(to)));
    pulse::UdpMessage three[3] = {pulse::UdpMessage(pulse::ByteView("1")), pulse::UdpMessage(pulse::ByteView("2")),
                                  pulse::UdpMessage(pulse::ByteView("3"))};
    REQUIRE(ok(connected.sendBatch(three, 3)));
    CHECK(runUntil(loop, [&] { return got.size() == 3; }));
    CHECK(got == std::vector<std::string>({"1", "2", "3"}));
}

TEST_CASE("datagrams that would block are queued and sent in order (UD-03, PF-01)") {
    pulse::EventManager loop;
    pulse::UdpOptions ro;
    ro.receiveBufferSize = 4 << 20;
    ro.batchSize = 64;
    pulse::UdpSocket receiver(loop, ro);
    REQUIRE(ok(receiver.bind(kLoopback)));
    std::vector<int> got;
    receiver.onDatagram(
        [&](pulse::UdpSocket&, const pulse::Datagram& d) { got.push_back(std::atoi(d.data.toString().c_str())); });

    pulse::UdpOptions so;
    so.sendQueueLimit = 8 << 20;
    pulse::UdpSocket sender(loop, so);
    const pulse::Endpoint to = boundTo(receiver);
    const int kRounds = 20, kPerRound = 100;
    std::vector<std::string> payloads;
    for (int i = 0; i < kRounds * kPerRound; ++i) payloads.push_back(numbered(i, 200));

    // Alternate batches and single sends, with the socket "full" now and
    // then, so both paths meet the queue, and the queue is drained, refilled
    // and compacted.
    std::size_t maxQueued = 0;
    for (int r = 0; r < kRounds; ++r) {
        const int base = r * kPerRound;
        REQUIRE(sender.isOpen() == (r > 0));
        if (r > 0 && r % 3 != 2) pulse::detail::UdpAccess::blockSends(sender, 1 + r % 4);
        if (r % 2 == 0) {
            std::vector<pulse::UdpMessage> batch;
            for (int i = 0; i < kPerRound; ++i)
                batch.push_back(pulse::UdpMessage(to, pulse::ByteView(payloads[static_cast<std::size_t>(base + i)])));
            REQUIRE(ok(sender.sendBatch(batch.data(), batch.size())));
        } else {
            for (int i = 0; i < kPerRound; ++i)
                REQUIRE(ok(sender.sendTo(to, pulse::ByteView(payloads[static_cast<std::size_t>(base + i)]))));
        }
        if (sender.bytesQueued() > maxQueued) maxQueued = sender.bytesQueued();
        if (r % 4 == 3) loop.runOnce(milliseconds(0)); // let some rounds pile up
    }
    CHECK(maxQueued > 0);
    CHECK(runUntil(loop, [&] { return static_cast<int>(got.size()) == kRounds * kPerRound; }));
    CHECK(sender.bytesQueued() == 0);
    CHECK(sender.stats().sendDrops == 0);
    CHECK(sender.stats().datagramsSent == static_cast<std::uint64_t>(kRounds * kPerRound));
    for (int i = 0; i < static_cast<int>(got.size()); ++i) {
        if (got[static_cast<std::size_t>(i)] != i) {
            FAIL_CHECK("datagram " << i << " arrived as " << got[static_cast<std::size_t>(i)]);
            break;
        }
    }
}

TEST_CASE("the send queue limit and the drop policy (UD-03)") {
    pulse::EventManager loop;
    pulse::UdpSocket receiver(loop);
    REQUIRE(ok(receiver.bind(kLoopback)));
    const pulse::Endpoint to = boundTo(receiver);
    const std::string big(1000, 'x');
    std::vector<pulse::UdpMessage> batch(10, pulse::UdpMessage(to, pulse::ByteView(big)));

    SUBCASE("queue: up to the limit, then send_queue_full") {
        pulse::UdpOptions so;
        so.sendQueueLimit = 4 * 1000;
        pulse::UdpSocket sender(loop, so);
        REQUIRE(ok(sender.open(pulse::IpAddress::Family::V4)));
        pulse::detail::UdpAccess::blockSends(sender, 1);
        CHECK((sender.sendBatch(batch.data(), batch.size()) == pulse::error::send_queue_full));
        CHECK(sender.bytesQueued() == 4000);
        CHECK(sender.stats().sendDrops == 6);
        CHECK((sender.sendTo(to, pulse::ByteView(big)) == pulse::error::send_queue_full));
        CHECK(runUntil(loop, [&] { return sender.bytesQueued() == 0; }));
        CHECK(sender.stats().datagramsSent == 4);
    }
    SUBCASE("drop: nothing queued, no error") {
        pulse::UdpOptions so;
        so.sendPolicy = pulse::UdpSendPolicy::Drop;
        pulse::UdpSocket sender(loop, so);
        REQUIRE(ok(sender.open(pulse::IpAddress::Family::V4)));
        pulse::detail::UdpAccess::blockSends(sender, 1);
        CHECK(ok(sender.sendBatch(batch.data(), batch.size())));
        CHECK(sender.bytesQueued() == 0);
        CHECK(sender.stats().sendDrops == 10);
        CHECK(sender.stats().datagramsSent == 0);
    }
    SUBCASE("closing the socket empties the queue") {
        pulse::UdpSocket sender(loop);
        REQUIRE(ok(sender.open(pulse::IpAddress::Family::V4)));
        pulse::detail::UdpAccess::blockSends(sender, 1);
        CHECK(ok(sender.sendBatch(batch.data(), batch.size())));
        CHECK(sender.bytesQueued() == 10000);
        sender.close();
        CHECK(sender.bytesQueued() == 0);
        loop.runOnce(milliseconds(10)); // the simulated writable event was cancelled with it
    }
}

TEST_CASE("a receive error that persists does not hold the loop, and reading resumes (EM-11)") {
    pulse::EventManager loop;
    pulse::UdpSocket receiver(loop);
    REQUIRE(ok(receiver.bind(pulse::Endpoint("127.0.0.1", 0))));
    int errors = 0;
    int datagrams = 0;
    receiver.onError([&](pulse::UdpSocket&, std::error_code) { ++errors; });
    receiver.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram&) { ++datagrams; });
    pulse::UdpSocket sender(loop);
    loop.runOnce(std::chrono::milliseconds(1));

    pulse::detail::UdpAccess::failReads(receiver, 40);
    REQUIRE(ok(sender.sendTo(receiver.localEndpoint(), pulse::ByteView("x", 1))));
    CHECK(runUntil(loop, [&] { return errors > 0; }));
    CHECK(errors == 16); // then it backed off instead of going on
    CHECK(datagrams == 0);
    CHECK(runUntil(loop, [&] { return datagrams == 1; }));
    CHECK(errors == 40);
}
