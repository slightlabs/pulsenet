// TCP behaviour beyond the basic flows in test_tcp.cpp: runtime options,
// flow control, write-complete delivery, server options and error paths.
#include <doctest/doctest.h>

#include "pulsenet/error.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/tcp_client.h"
#include "pulsenet/tcp_server.h"

#include "test_util.h"

#include <memory>
#include <string>
#include <vector>

#if !defined(_WIN32)
#  include <fcntl.h>
#  include <sys/resource.h>
#  include <unistd.h>
#endif

using std::chrono::milliseconds;
using testutil::ok;
using testutil::runUntil;

namespace {

const pulse::Endpoint kLoopback("127.0.0.1", 0);

// A server that keeps its connections and records what arrives.
struct Server {
    explicit Server(pulse::EventManager& loop, const pulse::TcpServerOptions& options = pulse::TcpServerOptions())
        : server(loop, kLoopback, options), closed(0) {
        server.onAccept([this](const pulse::TcpConnectionPtr& c) {
            conns.push_back(c);
            return true;
        });
        server.onData([this](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { data += in.retrieveAllAsString(); });
        server.onClose([this](const pulse::TcpConnectionPtr&, std::error_code ec) {
            ++closed;
            lastError = ec;
        });
        REQUIRE(ok(server.start()));
    }
    pulse::Endpoint endpoint() const { return pulse::Endpoint("127.0.0.1", server.localEndpoint().port()); }

    pulse::TcpServer server;
    std::vector<pulse::TcpConnectionPtr> conns;
    std::string data;
    int closed;
    std::error_code lastError;
};

// A connected client/server pair.
struct Pair {
    explicit Pair(pulse::EventManager& loop) : server(loop), client(loop, server.endpoint()) {
        client.onData([this](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { data += in.retrieveAllAsString(); });
        client.connect();
        REQUIRE(runUntil(loop, [&] { return client.connected() && server.conns.size() == 1; }));
        conn = client.connection();
        peer = server.conns[0];
    }
    Server server;
    pulse::TcpClient client;
    pulse::TcpConnectionPtr conn; // client side
    pulse::TcpConnectionPtr peer; // server side
    std::string data;             // received by the client
};

} // namespace

TEST_CASE("socket options on a live connection, and on a closed one (TC-06)") {
    pulse::EventManager loop;
    Pair p(loop);
    CHECK(ok(p.conn->setNoDelay(false)));
    CHECK(ok(p.conn->setNoDelay(true)));
    CHECK(ok(p.conn->setSendBufferSize(256 * 1024)));
    CHECK(ok(p.conn->setReceiveBufferSize(256 * 1024)));

    pulse::TcpKeepAlive ka;
    ka.enabled = true;
    ka.idle = std::chrono::seconds(30);
    ka.interval = std::chrono::seconds(5);
    ka.count = 3;
    CHECK(ok(p.conn->setKeepAlive(ka)));
    ka.enabled = false;
    CHECK(ok(p.conn->setKeepAlive(ka)));
    CHECK(p.conn->nativeHandle() != pulse::kInvalidHandle);

    p.conn->close();
    CHECK(p.conn->state() == pulse::TcpState::Disconnected);
    CHECK(p.conn->nativeHandle() == pulse::kInvalidHandle);
    const std::error_code notConnected = make_error_code(pulse::error::not_connected);
    CHECK(p.conn->setNoDelay(true) == notConnected);
    CHECK(p.conn->setKeepAlive(ka) == notConnected);
    CHECK(p.conn->setSendBufferSize(1024) == notConnected);
    CHECK(p.conn->setReceiveBufferSize(1024) == notConnected);
    CHECK(p.conn->send(pulse::ByteView("late")) == notConnected);
}

TEST_CASE("keep-alive and buffer sizes from the options (TC-06)") {
    pulse::EventManager loop;
    pulse::TcpServerOptions so;
    so.connection.keepAlive.enabled = true;
    so.connection.keepAlive.idle = std::chrono::seconds(60);
    so.connection.keepAlive.interval = std::chrono::seconds(10);
    so.connection.keepAlive.count = 4;
    so.connection.receiveBufferSize = 128 * 1024;
    so.connection.sendBufferSize = 128 * 1024;
    so.connection.noDelay = false;
    Server server(loop, so);

    pulse::TcpClientOptions co;
    co.connection = so.connection;
    pulse::TcpClient client(loop, server.endpoint(), co);
    client.connect();
    CHECK(runUntil(loop, [&] { return client.connected() && server.conns.size() == 1; }));
    client.connection()->send(pulse::ByteView("ping"));
    CHECK(runUntil(loop, [&] { return server.data == "ping"; }));
}

TEST_CASE("pauseRead holds data back until resumeRead (TC-07)") {
    pulse::EventManager loop;
    Pair p(loop);
    p.conn->pauseRead();
    p.conn->pauseRead(); // twice is harmless
    CHECK(p.conn->readPaused());
    p.peer->send(pulse::ByteView("held"));
    for (int i = 0; i < 10; ++i) loop.runOnce(milliseconds(5));
    CHECK(p.data.empty());

    p.conn->resumeRead();
    CHECK_FALSE(p.conn->readPaused());
    CHECK(runUntil(loop, [&] { return p.data == "held"; }));
    p.conn->resumeRead(); // not paused: no-op
}

TEST_CASE("onWriteComplete never runs inside send() and fires once the queue empties") {
    pulse::EventManager loop;
    Pair p(loop);
    int completions = 0;
    bool insideSend = false;
    p.conn->onWriteComplete([&](const pulse::TcpConnectionPtr&) {
        CHECK_FALSE(insideSend);
        ++completions;
    });

    insideSend = true;
    CHECK(ok(p.conn->send(pulse::ByteView("small")))); // written at once
    CHECK(ok(p.conn->send(pulse::ByteView("again"))));
    insideSend = false;
    CHECK(completions == 0);
    CHECK(runUntil(loop, [&] { return completions == 1; })); // one notification for both
    CHECK(runUntil(loop, [&] { return p.server.data == "smallagain"; }));

    // A write that has to wait for the socket reports once, when drained.
    // Keep sending until data queues: some systems (Windows) buffer a lot.
    completions = 0;
    p.peer->pauseRead();
    const std::string big(4 * 1024 * 1024, 'x');
    std::size_t total = 0;
    for (int i = 0; i < 64 && p.conn->bytesQueued() == 0; ++i) {
        CHECK(ok(p.conn->send(pulse::ByteView(big))));
        total += big.size();
    }
    REQUIRE(p.conn->bytesQueued() > 0);
    for (int i = 0; i < 5; ++i) loop.runOnce(milliseconds(2));
    CHECK(completions == 0); // notifications posted earlier see a queue and stay quiet
    p.peer->resumeRead();
    CHECK(runUntil(loop, [&] { return completions == 1 && p.conn->bytesQueued() == 0; }, milliseconds(10000)));
    CHECK(runUntil(loop, [&] { return p.server.data.size() == 10 + total; }, milliseconds(10000)));
}

TEST_CASE("a lower high watermark at runtime is reported (TC-07)") {
    pulse::EventManager loop;
    Pair p(loop);
    std::size_t reported = 0;
    p.conn->onHighWatermark([&](const pulse::TcpConnectionPtr&, std::size_t queued) { reported = queued; });
    p.conn->setHighWatermark(1024);
    p.peer->pauseRead();
    const std::string chunk(1024 * 1024, 'y');
    for (int i = 0; i < 16 && reported == 0; ++i) {
        p.conn->send(pulse::ByteView(chunk));
        loop.runOnce(milliseconds(1));
    }
    CHECK(reported >= 1024);
}

TEST_CASE("idle timeout set and cleared at runtime (TC-08)") {
    pulse::EventManager loop;
    Pair p(loop);
    std::error_code closedWith;
    p.conn->onClose([&](const pulse::TcpConnectionPtr&, std::error_code ec) { closedWith = ec; });

    p.conn->setIdleTimeout(milliseconds(500));
    p.conn->setIdleTimeout(milliseconds(0)); // cleared again: stays open
    for (int i = 0; i < 70; ++i) loop.runOnce(milliseconds(10));
    CHECK(p.conn->connected());

    p.conn->setIdleTimeout(milliseconds(300));
    // Activity pushes the deadline out: five ticks span more than one
    // timeout, each well inside it (slow sanitizer runners need the margin).
    for (int i = 0; i < 5; ++i) {
        p.peer->send(pulse::ByteView("tick"));
        const auto until = std::chrono::steady_clock::now() + milliseconds(75);
        while (std::chrono::steady_clock::now() < until) loop.runOnce(milliseconds(5));
        CHECK(p.conn->connected());
    }
    CHECK(runUntil(loop, [&] { return !p.conn->connected(); }));
    CHECK(closedWith == make_error_code(pulse::error::idle_timeout));
}

TEST_CASE("connection context and counters") {
    pulse::EventManager loop;
    Pair p(loop);
    p.conn->setContext(std::make_shared<int>(42));
    CHECK(*p.conn->contextAs<int>() == 42);
    p.conn->send(pulse::ByteView("12345"));
    CHECK(runUntil(loop, [&] { return p.server.data.size() == 5; }));
    CHECK(p.conn->bytesSent() == 5);
    CHECK(p.peer->bytesReceived() == 5);
}

TEST_CASE("server options: reusePort, v6Only, backlog, closeAll and double start (TS-02, TS-07)") {
    pulse::EventManager loop;
    pulse::TcpServerOptions so;
    so.reusePort = true;
    so.backlog = 16;
    pulse::TcpServer a(loop, kLoopback, so);
#if defined(SO_REUSEPORT) || defined(__linux__) || defined(__APPLE__)
    REQUIRE(ok(a.start()));
    CHECK(a.start() == make_error_code(pulse::error::already_started));
    pulse::TcpServer b(loop, pulse::Endpoint("127.0.0.1", a.localEndpoint().port()), so);
    CHECK(ok(b.start())); // shares the port
#else
    CHECK(a.start() == make_error_code(pulse::error::not_supported));
#endif

    pulse::TcpServerOptions v6;
    v6.v6Only = 1;
    pulse::TcpServer s6(loop, pulse::Endpoint("::1", 0), v6);
    const std::error_code ec6 = s6.start();
    if (ec6) {
        MESSAGE("no IPv6 here: " << ec6.message());
    } else {
        CHECK(s6.localEndpoint().isV6());
    }

    Server server(loop);
    pulse::TcpClient c1(loop, server.endpoint()), c2(loop, server.endpoint());
    c1.connect();
    c2.connect();
    REQUIRE(runUntil(loop, [&] { return server.conns.size() == 2; }));
    CHECK(server.server.connectionCount() == 2);
    server.server.closeAll();
    CHECK(runUntil(loop, [&] { return server.server.connectionCount() == 0 && !c1.connected() && !c2.connected(); }));
}

TEST_CASE("listening on a port in use fails with address_in_use") {
    pulse::EventManager loop;
    Server first(loop);
    pulse::TcpServerOptions so;
    so.reuseAddress = false;
    pulse::TcpServer second(loop, first.endpoint(), so);
    const std::error_code ec = second.start();
    CHECK(ec == pulse::errc::address_in_use);
    CHECK_FALSE(second.listening());
}

TEST_CASE("client binds a local endpoint and disconnects while connecting (TL-03)") {
    pulse::EventManager loop;
    Server server(loop);
    pulse::TcpClientOptions co;
    co.bindLocal = true;
    co.localEndpoint = pulse::Endpoint("127.0.0.1", 0);
    pulse::TcpClient client(loop, server.endpoint(), co);
    client.connect();
    client.connect(); // already connecting: ignored
    CHECK(runUntil(loop, [&] { return client.connected(); }));
    CHECK(client.connection()->localEndpoint().address() == pulse::IpAddress::loopbackV4());
    CHECK(client.remoteEndpoint() == server.endpoint());
    client.disconnect();
    CHECK_FALSE(client.connected());
    CHECK_FALSE(client.connection());

    // disconnect() before the connection completes drops it quietly.
    pulse::TcpClient early(loop, server.endpoint());
    int connects = 0;
    early.onConnect([&](const pulse::TcpConnectionPtr&) { ++connects; });
    early.connect();
    early.disconnect();
    for (int i = 0; i < 20; ++i) loop.runOnce(milliseconds(5));
    CHECK(connects == 0);
    CHECK_FALSE(early.connected());
}

TEST_CASE("binding the client to a busy local port reports the error on the loop") {
    pulse::EventManager loop;
    Server server(loop);
    pulse::TcpClientOptions co;
    co.bindLocal = true;
    co.localEndpoint = server.endpoint(); // the listener holds it
    pulse::TcpClient client(loop, server.endpoint(), co);
    std::error_code failed;
    client.onConnectError([&](std::error_code ec) { failed = ec; });
    client.connect();
    CHECK_FALSE(failed); // never from inside connect()
    CHECK(runUntil(loop, [&] { return bool(failed); }));
    CHECK(failed == pulse::errc::address_in_use);
}

#if !defined(_WIN32)
TEST_CASE("running out of descriptors: the pending connection is reset, the server keeps going (TS-05)") {
    pulse::EventManager loop;
    Server server(loop);
    std::vector<std::error_code> acceptErrors;
    server.server.onAcceptError([&](std::error_code ec) { acceptErrors.push_back(ec); });

    pulse::TcpClient client(loop, server.endpoint());
    client.connect(); // the handshake completes in the kernel, before accept()

    // Use up every descriptor, so accept() fails with EMFILE.
    rlimit old;
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &old) == 0);
    rlimit low = old;
    low.rlim_cur = 256;
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &low) == 0);
    std::vector<int> fillers;
    for (;;) {
        const int fd = ::open("/dev/null", O_RDONLY);
        if (fd < 0) break;
        fillers.push_back(fd);
    }
    for (int i = 0; i < 20; ++i) loop.runOnce(milliseconds(5));
    for (std::size_t i = 0; i < fillers.size(); ++i) ::close(fillers[i]);
    ::setrlimit(RLIMIT_NOFILE, &old);

    REQUIRE_FALSE(acceptErrors.empty());
    CHECK((acceptErrors[0].value() == EMFILE || acceptErrors[0].value() == ENFILE));
    CHECK(server.conns.empty());

    // The server still accepts afterwards.
    pulse::TcpClient later(loop, server.endpoint());
    later.connect();
    CHECK(runUntil(loop, [&] { return server.conns.size() == 1; }));
}
#endif
