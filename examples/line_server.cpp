// Line-based TCP server using DelimiterCodec (CC-05): replies to each line
// with its length, upper-cased text, or "bye" and a close for "quit".
//
//   line_server [port]          (default 9001)
//   then: nc 127.0.0.1 9001
#include "pulsenet/pulsenet.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 1 ? std::atoi(argv[1]) : 9001);

    pulse::EventManager loop;
    pulse::TcpServer server(loop, pulse::Endpoint(pulse::IpAddress::anyV4(), port));
    const pulse::DelimiterCodec lines = pulse::DelimiterCodec::lines(1024); // "\n" or "\r\n"

    server.onData(pulse::framed(
        lines,
        [lines](const pulse::TcpConnectionPtr& conn, pulse::ByteView line) {
            std::string text(reinterpret_cast<const char*>(line.data()), line.size());
            if (text == "quit") {
                lines.send(*conn, "bye");
                conn->shutdown(); // close once "bye" is sent
                return;
            }
            for (std::size_t i = 0; i < text.size(); ++i)
                text[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(text[i])));
            lines.send(*conn, std::to_string(line.size()) + " " + text);
        },
        [lines](const pulse::TcpConnectionPtr& conn, std::error_code ec) {
            // A line over 1024 bytes: say why, then close.
            lines.send(*conn, "error: " + ec.message());
            conn->shutdown();
        }));

    const std::error_code ec = server.start();
    if (ec) {
        std::fprintf(stderr, "listen on port %u: %s\n", static_cast<unsigned>(port), ec.message().c_str());
        return 1;
    }
    std::printf("line server on %s\n", server.localEndpoint().toString().c_str());
    loop.run();
    return 0;
}
