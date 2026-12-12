// TCP echo server with a heartbeat timer.
//
//   echo_server [port] [threads]   (default 9000, 0)
//   then: nc 127.0.0.1 9000
//
// With threads = 0 everything runs on one thread. Otherwise the main loop
// accepts and hands each connection to a pool of I/O threads (TS-07); the
// callbacks then run on those threads.
//
// Set PULSE_LOG to trace, debug, info, warn or error to see the library's
// log records on stderr, e.g.  PULSE_LOG=debug echo_server 9000 4
#include "pulsenet/pulsenet.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static void logFromEnvironment() {
    const char* want = std::getenv("PULSE_LOG");
    if (want == nullptr) return;
    const pulse::LogLevel levels[] = {pulse::LogLevel::Trace, pulse::LogLevel::Debug, pulse::LogLevel::Info,
                                      pulse::LogLevel::Warn, pulse::LogLevel::Error};
    for (std::size_t i = 0; i < sizeof levels / sizeof levels[0]; ++i)
        if (std::strcmp(want, pulse::logLevelName(levels[i])) == 0)
            pulse::setLogSink(pulse::stderrLogSink(), levels[i]);
}

int main(int argc, char** argv) {
    logFromEnvironment();
    const std::uint16_t port = static_cast<std::uint16_t>(argc > 1 ? std::atoi(argv[1]) : 9000);
    const int threads = argc > 2 ? std::atoi(argv[2]) : 0;

    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, static_cast<std::size_t>(threads > 0 ? threads : 0));
    pool.start();
    pulse::TcpServer server(loop, pulse::Endpoint(pulse::IpAddress::anyV4(), port));
    server.setLoopPool(pool); // a pool of 0 keeps connections on `loop`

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
    std::printf("echo server on %s (%s backend, %d I/O thread(s))\n", server.localEndpoint().toString().c_str(),
                loop.backendName(), threads > 0 ? threads : 1);

    pulse::TimerHandle heartbeat = loop.runEvery(std::chrono::seconds(10), [&server] {
        std::printf("heartbeat: %llu connection(s)\n", static_cast<unsigned long long>(server.connectionCount()));
    });
    (void)heartbeat;

    loop.run();
    return 0;
}
