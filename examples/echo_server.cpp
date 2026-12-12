// TCP echo server with a heartbeat timer, all on one thread.
//
//   echo_server [port]          (default 9000)
//   then: nc 127.0.0.1 9000
#include "pulsenet/pulsenet.h"

#include <cstdio>
#include <cstdlib>

int main(int argc, char** argv) {
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 1 ? std::atoi(argv[1]) : 9000);

    pulse::EventManager loop;
    pulse::TcpServer server(loop, pulse::Endpoint(pulse::IpAddress::anyV4(), port));

    server.onAccept([](const pulse::TcpConnectionPtr& conn) {
        std::printf("#%llu connected from %s\n", static_cast<unsigned long long>(conn->id()),
                    conn->peerEndpoint().toString().c_str());
        return true;
    });
    server.onData([](const pulse::TcpConnectionPtr& conn, pulse::Buffer& in) {
        conn->send(in); // echo everything back and consume it
    });
    server.onClose([](const pulse::TcpConnectionPtr& conn, std::error_code ec) {
        std::printf("#%llu closed%s%s\n", static_cast<unsigned long long>(conn->id()), ec ? ": " : "",
                    ec ? ec.message().c_str() : "");
    });

    const std::error_code ec = server.start();
    if (ec) {
        std::fprintf(stderr, "listen on port %u: %s\n", static_cast<unsigned>(port), ec.message().c_str());
        return 1;
    }
    std::printf("echo server on %s (%s backend)\n", server.localEndpoint().toString().c_str(), loop.backendName());

    pulse::TimerHandle heartbeat = loop.runEvery(std::chrono::seconds(10), [&server] {
        std::printf("heartbeat: %zu connection(s)\n", server.connectionCount());
    });
    (void)heartbeat;

    loop.run();
    return 0;
}
