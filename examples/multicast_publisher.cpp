// Multicast publisher: send a numbered message to a group at a fixed rate.
// Receive with multicast_listener.
//
//   multicast_publisher [group] [port] [interface] [ttl] [interval-ms]
//                       (default 239.1.1.1 30001, default interface ("" also), ttl 1, 1000 ms)
#include "pulsenet/pulsenet.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    const char* groupText = argc > 1 ? argv[1] : "239.1.1.1";
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 2 ? std::atoi(argv[2]) : 30001);
    const pulse::Interface itf = argc > 3 && argv[3][0] ? pulse::Interface::byName(argv[3]) : pulse::Interface();
    const int ttl = argc > 4 ? std::atoi(argv[4]) : 1; // 1: stay on the local network
    const long intervalMs = argc > 5 ? std::atol(argv[5]) : 1000;

    pulse::IpAddress group;
    if (!pulse::IpAddress::parse(groupText, group) || !group.isMulticast()) {
        std::fprintf(stderr, "not a multicast address: %s\n", groupText);
        return 1;
    }

    pulse::EventManager loop;
    pulse::UdpOptions options;
    options.multicastTtl = ttl;       // MC-05
    options.multicastLoopback = 1;    // listeners on this host hear it too
    options.multicastInterface = itf; // the default route's interface if unset
    pulse::UdpSocket socket(loop, options);
    std::error_code ec = socket.open(group.isV4() ? pulse::IpAddress::Family::V4 : pulse::IpAddress::Family::V6);
    if (ec) {
        std::fprintf(stderr, "open: %s\n", ec.message().c_str());
        return 1;
    }

    const pulse::Endpoint to(group, port);
    std::printf("publishing to %s every %ld ms (interface %s, ttl %d)\n", to.toString().c_str(), intervalMs,
                itf.toString().c_str(), ttl);

    unsigned long n = 0;
    loop.runEvery(
        std::chrono::milliseconds(intervalMs),
        [&] {
            const std::string message = "message " + std::to_string(++n);
            const std::error_code e = socket.sendTo(to, pulse::ByteView(message));
            if (e) std::fprintf(stderr, "%s: %s\n", message.c_str(), e.message().c_str());
        },
        pulse::TimerMode::FixedRate); // keep the rate steady if the loop stalls
    loop.run();
    return 0;
}
