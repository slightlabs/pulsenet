// Join a multicast group and print what arrives; optionally send to it.
//
//   multicast_listener [group] [port] [interface]   (default 239.1.1.1 30001, any interface)
//   multicast_listener 239.1.1.1 30001 eth0 --send   (also sends a message every second)
#include "pulsenet/pulsenet.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    const char* groupText = argc > 1 ? argv[1] : "239.1.1.1";
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 2 ? std::atoi(argv[2]) : 30001);
    const pulse::Interface itf = argc > 3 && argv[3][0] ? pulse::Interface::byName(argv[3]) : pulse::Interface();
    const bool send = argc > 4 && std::strcmp(argv[4], "--send") == 0;

    pulse::IpAddress group;
    if (!pulse::IpAddress::parse(groupText, group) || !group.isMulticast()) {
        std::fprintf(stderr, "not a multicast address: %s\n", groupText);
        return 1;
    }

    pulse::EventManager loop;
    pulse::UdpOptions options;
    options.reuseAddress = true;       // several listeners on one host
    options.receiveDestination = true; // report which group a datagram was sent to
    options.multicastLoopback = 1;
    options.multicastInterface = itf;
    pulse::UdpSocket socket(loop, options);

    const pulse::IpAddress any = group.isV4() ? pulse::IpAddress::anyV4() : pulse::IpAddress::anyV6();
    std::error_code ec = socket.bind(pulse::Endpoint(any, port));
    if (!ec) ec = socket.joinGroup(group, itf);
    if (ec) {
        std::fprintf(stderr, "join %s on %s: %s\n", groupText, itf.toString().c_str(), ec.message().c_str());
        return 1;
    }
    std::printf("listening on %s:%u (interface %s)\n", groupText, static_cast<unsigned>(port), itf.toString().c_str());

    socket.onDatagram([](pulse::UdpSocket&, const pulse::Datagram& d) {
        std::printf("%s -> %s: %.*s%s\n", d.from.toString().c_str(),
                    d.hasDestination ? d.destination.toString().c_str() : "?", static_cast<int>(d.data.size()),
                    reinterpret_cast<const char*>(d.data.data()), d.truncated ? " (truncated)" : "");
    });

    int n = 0;
    pulse::TimerHandle sender;
    if (send) {
        sender = loop.runEvery(std::chrono::seconds(1), [&socket, &n, group, port] {
            socket.sendTo(pulse::Endpoint(group, port), pulse::ByteView("tick " + std::to_string(++n)));
        });
    }

    loop.run();
    return 0;
}
