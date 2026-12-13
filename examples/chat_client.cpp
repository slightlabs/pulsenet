// Chat client: lines typed on stdin go to the server, lines from the server
// are printed. Reconnects with back-off if the server goes away.
//
//   chat_client [host] [port]   (default 127.0.0.1 9002; end with Ctrl-D)
//
// Shows the cross-thread pattern (CC-02): stdin is read on its own thread,
// which hands each line to the loop with post(). That works on every
// platform, including Windows, where stdin cannot be watched by the loop.
#include "pulsenet/pulsenet.h"

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "127.0.0.1";
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 2 ? std::atoi(argv[2]) : 9002);

    pulse::IpAddress address;
    if (!pulse::IpAddress::parse(host, address)) {
        std::fprintf(stderr, "not an IP address: %s\n", host);
        return 1;
    }

    pulse::EventManager loop;
    pulse::TcpClientOptions options;
    options.reconnect.enabled = true;
    options.reconnect.maxDelay = std::chrono::seconds(5);
    pulse::TcpClient client(loop, pulse::Endpoint(address, port), options);
    const pulse::DelimiterCodec lines = pulse::DelimiterCodec::lines(4096);

    client.onConnect([](const pulse::TcpConnectionPtr& conn) {
        std::printf("* connected to %s\n", conn->peerEndpoint().toString().c_str());
    });
    client.onConnectError([](std::error_code ec) { std::printf("* connect failed: %s\n", ec.message().c_str()); });
    client.onClose([](const pulse::TcpConnectionPtr&, std::error_code ec) {
        std::printf("* disconnected%s%s\n", ec ? ": " : "", ec ? ec.message().c_str() : "");
    });
    client.onData(pulse::framed(lines, [](const pulse::TcpConnectionPtr&, pulse::ByteView line) {
        std::printf("%.*s\n", static_cast<int>(line.size()), reinterpret_cast<const char*>(line.data()));
        std::fflush(stdout);
    }));
    client.connect();

    // Every call on `client` happens on the loop thread, inside post().
    std::thread input([&loop, &client, lines] {
        std::string line;
        while (std::getline(std::cin, line)) {
            loop.post([&client, lines, line] {
                pulse::TcpConnectionPtr conn = client.connection();
                if (conn) (void)lines.send(*conn, line);
                else std::printf("* not connected; dropped\n");
            });
        }
        loop.post([&loop, &client] {
            client.disconnect();
            loop.stop();
        });
    });

    loop.run();
    input.join();
    return 0;
}
