// TCP client with auto-reconnect: sends a line every second and prints replies.
//
//   echo_client [host] [port]   (default 127.0.0.1 9000)
#include "pulsenet/pulsenet.h"

#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 2 ? std::atoi(argv[2]) : 9000);

    pulse::IpAddress address;
    if (!pulse::IpAddress::parse(host, address)) {
        std::fprintf(stderr, "not a numeric address: %s\n", host);
        return 1;
    }

    pulse::EventManager loop;
    pulse::TcpClientOptions options;
    options.connectTimeout = std::chrono::seconds(3);
    options.reconnect.enabled = true;
    pulse::TcpClient client(loop, pulse::Endpoint(address, port), options);

    client.onConnect([](const pulse::TcpConnectionPtr& conn) {
        std::printf("connected to %s\n", conn->peerEndpoint().toString().c_str());
    });
    client.onConnectError([](std::error_code ec) { std::printf("connect failed: %s\n", ec.message().c_str()); });
    client.onData([](const pulse::TcpConnectionPtr&, pulse::Buffer& in) {
        std::printf("reply: %s", in.retrieveAllAsString().c_str());
    });
    client.onClose([](const pulse::TcpConnectionPtr&, std::error_code ec) {
        std::printf("disconnected%s%s\n", ec ? ": " : "", ec ? ec.message().c_str() : "");
    });

    int n = 0;
    pulse::TimerHandle ticker = loop.runEvery(std::chrono::seconds(1), [&client, &n] {
        pulse::TcpConnectionPtr conn = client.connection();
        if (conn) conn->send("hello " + std::to_string(++n) + "\n");
    });
    (void)ticker;

    client.connect();
    loop.run();
    return 0;
}
