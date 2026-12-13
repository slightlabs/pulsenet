// Chat server: every line a client sends goes to every other client.
// Pair it with chat_client, or with `nc`.
//
//   chat_server [port]          (default 9002)
#include "pulsenet/pulsenet.h"

#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>

int main(int argc, char** argv) {
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 1 ? std::atoi(argv[1]) : 9002);

    pulse::EventManager loop;
    pulse::TcpServer server(loop, pulse::Endpoint(pulse::IpAddress::anyV4(), port));
    const pulse::DelimiterCodec lines = pulse::DelimiterCodec::lines(4096);
    std::set<pulse::TcpConnectionPtr> members; // touched only on the loop thread

    // Send `text` to everyone except `from` (null: to everyone).
    auto broadcast = [&members, lines](const pulse::TcpConnection* from, const std::string& text) {
        for (const pulse::TcpConnectionPtr& m : members)
            if (m.get() != from) (void)lines.send(*m, text);
    };

    server.onAccept([&](const pulse::TcpConnectionPtr& conn) {
        const std::string who = conn->peerEndpoint().toString();
        broadcast(nullptr, "* " + who + " joined");
        members.insert(conn);
        (void)lines.send(*conn, "* welcome, " + who + " (" + std::to_string(members.size()) + " here)");
        return true;
    });
    server.onData(pulse::framed(
        lines,
        [&](const pulse::TcpConnectionPtr& conn, pulse::ByteView line) {
            const std::string text(reinterpret_cast<const char*>(line.data()), line.size());
            broadcast(conn.get(), conn->peerEndpoint().toString() + ": " + text);
        },
        [](const pulse::TcpConnectionPtr& conn, std::error_code) {
            conn->close(); // a line over 4 KiB
        }));
    server.onClose([&](const pulse::TcpConnectionPtr& conn, std::error_code) {
        if (members.erase(conn) != 0) broadcast(nullptr, "* " + conn->peerEndpoint().toString() + " left");
    });

    const std::error_code ec = server.start();
    if (ec) {
        std::fprintf(stderr, "listen on port %u: %s\n", static_cast<unsigned>(port), ec.message().c_str());
        return 1;
    }
    std::printf("chat server on %s\n", server.localEndpoint().toString().c_str());
    loop.run();
    return 0;
}
