// UDP ping: measure round-trip time to an echo peer.
//
//   udp_ping server [port]                     (default port 9003)
//   udp_ping client host [port] [count]        (default 9003, 10 pings)
//
// The client sends one ping a second; a reply that has not arrived when the
// next ping is due counts as lost.
#include "pulsenet/pulsenet.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

std::int64_t nowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Ping {
    std::uint32_t seq;
    std::int64_t sentUs;
};

int runServer(std::uint16_t port) {
    pulse::EventManager loop;
    pulse::UdpSocket socket(loop);
    const std::error_code ec = socket.bind(pulse::Endpoint(pulse::IpAddress::anyV4(), port));
    if (ec) {
        std::fprintf(stderr, "bind port %u: %s\n", static_cast<unsigned>(port), ec.message().c_str());
        return 1;
    }
    socket.onDatagram([](pulse::UdpSocket& s, const pulse::Datagram& d) {
        (void)s.sendTo(d.from, d.data); // echo it back
    });
    std::printf("udp echo on %s\n", socket.localEndpoint().toString().c_str());
    loop.run();
    return 0;
}

int runClient(const char* host, std::uint16_t port, int count) {
    pulse::IpAddress address;
    if (!pulse::IpAddress::parse(host, address)) {
        std::fprintf(stderr, "not an IP address: %s\n", host);
        return 1;
    }
    const pulse::Endpoint peer(address, port);

    pulse::EventManager loop;
    pulse::UdpSocket socket(loop);
    // connect(): only the peer's replies are delivered, and send() needs no address.
    std::error_code ec = socket.connect(peer);
    if (ec) {
        std::fprintf(stderr, "connect %s: %s\n", peer.toString().c_str(), ec.message().c_str());
        return 1;
    }

    std::uint32_t sent = 0, received = 0;
    std::uint32_t awaiting = 0; // sequence number of the reply we wait for; 0 = none
    std::int64_t minUs = -1, maxUs = 0, sumUs = 0;

    socket.onDatagram([&](pulse::UdpSocket&, const pulse::Datagram& d) {
        Ping p;
        if (d.data.size() != sizeof p) return;
        std::memcpy(&p, d.data.data(), sizeof p);
        if (p.seq != awaiting) return; // late or duplicate
        awaiting = 0;
        const std::int64_t rtt = nowUs() - p.sentUs;
        ++received;
        sumUs += rtt;
        if (minUs < 0 || rtt < minUs) minUs = rtt;
        if (rtt > maxUs) maxUs = rtt;
        std::printf("reply from %s: seq=%u time=%.3f ms\n", d.from.toString().c_str(), p.seq, rtt / 1000.0);
    });
    socket.onError([](pulse::UdpSocket&, std::error_code e) { std::printf("error: %s\n", e.message().c_str()); });

    auto tick = [&] {
        if (awaiting != 0) std::printf("seq=%u: no reply\n", awaiting);
        if (static_cast<int>(sent) == count) {
            loop.stop();
            return;
        }
        Ping p;
        p.seq = ++sent;
        p.sentUs = nowUs();
        awaiting = p.seq;
        const std::error_code e = socket.send(pulse::ByteView(&p, sizeof p));
        if (e) std::printf("seq=%u: send failed: %s\n", p.seq, e.message().c_str());
    };
    pulse::Timer ticker(loop);
    ticker.startEvery(std::chrono::seconds(1), tick);
    tick(); // the first ping now, not in a second
    std::printf("PING %s\n", peer.toString().c_str());
    loop.run();

    std::printf("--- %u sent, %u received, %.0f%% lost", sent, received, sent ? 100.0 * (sent - received) / sent : 0.0);
    if (received)
        std::printf(", rtt min/avg/max %.3f/%.3f/%.3f ms", minUs / 1000.0, sumUs / 1000.0 / received, maxUs / 1000.0);
    std::printf("\n");
    return received == sent ? 0 : 2;
}

void usage() {
    std::fprintf(stderr, "usage: udp_ping server [port]\n       udp_ping client host [port] [count]\n");
    std::exit(1);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) usage();
    if (std::strcmp(argv[1], "server") == 0) {
        return runServer(static_cast<std::uint16_t>(argc > 2 ? std::atoi(argv[2]) : 9003));
    }
    if (std::strcmp(argv[1], "client") == 0 && argc > 2) {
        return runClient(argv[2], static_cast<std::uint16_t>(argc > 3 ? std::atoi(argv[3]) : 9003),
                         argc > 4 ? std::atoi(argv[4]) : 10);
    }
    usage();
}
