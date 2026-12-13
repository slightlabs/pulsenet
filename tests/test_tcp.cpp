#include <doctest/doctest.h>

#include "pulsenet/error.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/tcp_client.h"
#include "pulsenet/tcp_server.h"

#include "test_util.h"

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using std::chrono::milliseconds;
using testutil::ok;
using testutil::runUntil;

namespace {

const pulse::Endpoint kLoopback("127.0.0.1", 0);

// An echo server on an ephemeral loopback port.
struct EchoServer {
    explicit EchoServer(pulse::EventManager& loop, const pulse::TcpServerOptions& options = pulse::TcpServerOptions())
        : server(loop, kLoopback, options), accepted(0), closed(0) {
        server.onAccept([this](const pulse::TcpConnectionPtr&) {
            ++accepted;
            return true;
        });
        server.onData([](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) { c->send(in); });
        server.onClose([this](const pulse::TcpConnectionPtr&, std::error_code ec) {
            ++closed;
            lastError = ec;
        });
        REQUIRE(ok(server.start()));
        port = server.localEndpoint().port();
    }
    pulse::Endpoint endpoint() const { return pulse::Endpoint("127.0.0.1", port); }

    pulse::TcpServer server;
    std::uint16_t port;
    int accepted;
    int closed;
    std::error_code lastError;
};

std::string pattern(std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) s[i] = static_cast<char>('a' + (i * 7) % 26);
    return s;
}

} // namespace

TEST_CASE("TCP echo over loopback (TS-01, TS-03, TL-01, TC-01, TC-10)") {
    pulse::EventManager loop;
    EchoServer echo(loop);
    CHECK(echo.server.listening());
    CHECK(echo.port != 0);

    pulse::TcpClient client(loop, echo.endpoint());
    std::string received;
    pulse::TcpConnectionPtr conn;
    client.onConnect([&](const pulse::TcpConnectionPtr& c) {
        conn = c;
        CHECK(c->connected());
        CHECK(c->peerEndpoint() == echo.endpoint());
        CHECK(c->localEndpoint().address() == pulse::IpAddress::loopbackV4());
        CHECK(ok(c->send(pulse::ByteView("hello"))));
        CHECK(ok(c->send(std::string(" world"))));
        const pulse::ByteView parts[] = {pulse::ByteView(", "), pulse::ByteView("again")};
        CHECK(ok(c->send(parts, 2)));
    });
    client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { received += in.retrieveAllAsString(); });

    client.connect();
    CHECK_FALSE(client.connected()); // never connects inside connect()
    CHECK(runUntil(loop, [&] { return received == "hello world, again"; }));
    CHECK(echo.accepted == 1);
    CHECK(echo.server.connectionCount() == 1);
    REQUIRE(conn);
    CHECK(conn->bytesSent() == 18);
    CHECK(conn->bytesReceived() == 18);
    CHECK(client.connection() == conn);

    client.disconnect();
    CHECK_FALSE(conn->connected());
    CHECK((conn->send(pulse::ByteView("late")) == pulse::error::not_connected));
    CHECK(runUntil(loop, [&] { return echo.closed == 1; }));
    CHECK_FALSE(echo.lastError);
    CHECK(echo.server.connectionCount() == 0);
}

TEST_CASE("TCP over IPv6 loopback") {
    pulse::EventManager loop;
    pulse::TcpServer server(loop, pulse::Endpoint("::1", 0));
    const std::error_code ec = server.start();
    if (ec) {
        MESSAGE("IPv6 loopback unavailable: " << ec.message());
        return;
    }
    server.onData([](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) { c->send(in); });
    pulse::TcpClient client(loop, pulse::Endpoint("::1", server.localEndpoint().port()));
    std::string got;
    client.onConnect([](const pulse::TcpConnectionPtr& c) { c->send(pulse::ByteView("v6")); });
    client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { got += in.retrieveAllAsString(); });
    client.connect();
    CHECK(runUntil(loop, [&] { return got == "v6"; }));
}

TEST_CASE("large transfer with back-pressure (TC-02, TC-07, PF-03)") {
    pulse::EventManager loop;
    pulse::TcpServerOptions options;
    options.connection.receiveBufferSize = 16 * 1024;
    pulse::TcpServer server(loop, kLoopback, options);

    const std::string payload = pattern(8 * 1024 * 1024);
    std::string received;
    int pauses = 0;
    server.onData([&](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) {
        received += in.retrieveAllAsString();
        // Slow reader: pause now and then, resume from a timer.
        if (received.size() / (1024 * 1024) > static_cast<std::size_t>(pauses)) {
            ++pauses;
            c->pauseRead();
            pulse::TcpConnectionPtr keep = c;
            loop.runAfter(milliseconds(5), [keep] { keep->resumeRead(); });
        }
    });
    REQUIRE(ok(server.start()));

    pulse::TcpClientOptions copts;
    copts.connection.sendBufferSize = 16 * 1024;
    copts.connection.highWatermark = 1024 * 1024;
    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()), copts);
    std::size_t maxQueued = 0;
    int highWatermarks = 0;
    int writeCompletes = 0;
    client.onHighWatermark([&](const pulse::TcpConnectionPtr&, std::size_t queued) {
        ++highWatermarks;
        CHECK(queued >= 1024 * 1024);
    });
    client.onWriteComplete([&](const pulse::TcpConnectionPtr&) { ++writeCompletes; });
    client.onConnect([&](const pulse::TcpConnectionPtr& c) {
        // 64 KiB pieces, all queued at once: send() never blocks.
        for (std::size_t off = 0; off < payload.size(); off += 64 * 1024) {
            CHECK(ok(c->send(pulse::ByteView(payload.data() + off, 64 * 1024))));
        }
        maxQueued = c->bytesQueued();
    });
    client.connect();

    pulse::TcpConnectionPtr sender = client.connection();
    const bool done = runUntil(loop, [&] { return received.size() == payload.size(); }, milliseconds(20000));
    CHECK(done);
    if (!done)
        MESSAGE("received " << received.size() << " pauses " << pauses << " sender "
                            << (sender ? sender->bytesQueued() : 0) << " connected " << client.connected());
    CHECK(received.size() == payload.size());
    CHECK((received == payload)); // not printed on failure: 8 MiB
    CHECK(maxQueued > 0);
    CHECK(highWatermarks == 1);
    CHECK(writeCompletes >= 1);
    CHECK(pauses >= 4);
}

TEST_CASE("half-close: peer shutdown is reported and the reply still arrives (TC-04, TC-05)") {
    pulse::EventManager loop;
    pulse::TcpServer server(loop, kLoopback);
    std::string request;
    bool serverClosed = false;
    server.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { request += in.retrieveAllAsString(); });
    server.onPeerShutdown([&](const pulse::TcpConnectionPtr& c) {
        // The client has finished sending; answer, then close our side.
        CHECK(ok(c->send("got: " + request)));
        c->shutdown();
    });
    server.onClose([&](const pulse::TcpConnectionPtr&, std::error_code ec) {
        CHECK_FALSE(ec);
        serverClosed = true;
    });
    REQUIRE(ok(server.start()));

    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
    std::string reply;
    bool clientClosed = false;
    client.onConnect([](const pulse::TcpConnectionPtr& c) {
        c->send(pulse::ByteView("question"));
        c->shutdown();
        CHECK(c->state() == pulse::TcpState::Disconnecting);
        CHECK((c->send(pulse::ByteView("more")) == pulse::error::not_connected));
    });
    client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { reply += in.retrieveAllAsString(); });
    client.onClose([&](const pulse::TcpConnectionPtr&, std::error_code ec) {
        CHECK_FALSE(ec);
        clientClosed = true;
    });
    client.connect();
    CHECK(runUntil(loop, [&] { return serverClosed && clientClosed; }));
    CHECK(reply == "got: question");
}

TEST_CASE("without onPeerShutdown the queue is flushed, then the connection closes") {
    pulse::EventManager loop;
    EchoServer echo(loop);
    pulse::TcpClient client(loop, echo.endpoint());
    std::string reply;
    bool closed = false;
    client.onConnect([](const pulse::TcpConnectionPtr& c) {
        c->send(pulse::ByteView("ping"));
        c->shutdown();
    });
    client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { reply += in.retrieveAllAsString(); });
    client.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { closed = true; });
    client.connect();
    CHECK(runUntil(loop, [&] { return closed && echo.closed == 1; }));
    CHECK(reply == "ping");
}

TEST_CASE("abort() resets the connection (TC-04)") {
    pulse::EventManager loop;
    EchoServer echo(loop);
    pulse::TcpClient client(loop, echo.endpoint());
    client.connect();
    // Wait until the server holds the connection: some systems (macOS)
    // drop a connection reset before accept() without reporting it.
    REQUIRE(runUntil(loop, [&] { return client.connected() && echo.accepted == 1; }));
    client.connection()->abort();
    CHECK(runUntil(loop, [&] { return echo.closed == 1; }));
    CHECK((echo.lastError == pulse::errc::connection_reset));
}

TEST_CASE("connection refused is reported, never from inside connect() (TL-01)") {
    pulse::EventManager loop;
    std::uint16_t port;
    {
        pulse::TcpServer probe(loop, kLoopback);
        REQUIRE(ok(probe.start()));
        port = probe.localEndpoint().port();
    } // closed: nothing listens there now

    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", port));
    std::error_code error;
    int errors = 0;
    client.onConnectError([&](std::error_code ec) {
        ++errors;
        error = ec;
    });
    client.connect();
    CHECK(errors == 0);
    CHECK(runUntil(loop, [&] { return errors == 1; }));
    CHECK((error == pulse::errc::connection_refused));
    loop.runOnce(milliseconds(20));
    CHECK(errors == 1); // no reconnect by default
}

TEST_CASE("connect timeout (TL-02)") {
    pulse::EventManager loop;
    pulse::TcpClientOptions options;
    options.connectTimeout = milliseconds(50);
    // TEST-NET-1 is never routed; depending on the host this times out or
    // fails at once as unreachable.
    pulse::TcpClient client(loop, pulse::Endpoint("192.0.2.1", 9), options);
    std::error_code error;
    bool failed = false;
    client.onConnectError([&](std::error_code ec) {
        failed = true;
        error = ec;
    });
    client.connect();
    CHECK(runUntil(loop, [&] { return failed; }));
    CHECK(static_cast<bool>(error));
    if (error != pulse::error::connect_timeout) MESSAGE("connect failed without timing out: " << error.message());
}

TEST_CASE("auto-reconnect with back-off and fail-over (TL-04, TL-05)") {
    pulse::EventManager loop;
    std::uint16_t deadPort;
    {
        pulse::TcpServer probe(loop, kLoopback);
        REQUIRE(ok(probe.start()));
        deadPort = probe.localEndpoint().port();
    }
    EchoServer echo(loop);

    pulse::TcpClientOptions options;
    options.reconnect.enabled = true;
    options.reconnect.initialDelay = milliseconds(5);
    options.reconnect.maxDelay = milliseconds(20);
    std::vector<pulse::Endpoint> endpoints;
    endpoints.push_back(pulse::Endpoint("127.0.0.1", deadPort)); // refused, so fail over
    endpoints.push_back(echo.endpoint());
    pulse::TcpClient client(loop, endpoints, options);

    int connects = 0, errors = 0, closes = 0;
    client.onConnect([&](const pulse::TcpConnectionPtr& c) {
        ++connects;
        CHECK(c->peerEndpoint() == echo.endpoint());
    });
    client.onConnectError([&](std::error_code) { ++errors; });
    client.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { ++closes; });
    client.connect();
    CHECK(runUntil(loop, [&] { return connects == 1; }));
    CHECK(errors >= 1);
    // The client counts as connected once the handshake completes; wait
    // until the server has accepted too, or closeAll() finds nothing.
    REQUIRE(runUntil(loop, [&] { return echo.accepted == 1; }));

    // The server drops the connection: the client reconnects.
    echo.server.closeAll();
    CHECK(runUntil(loop, [&] { return connects == 2; }));
    CHECK(closes == 1);

    client.disconnect(); // TL-06: no more attempts
    CHECK(closes == 2);
    loop.runOnce(milliseconds(60));
    CHECK(connects == 2);
    CHECK_FALSE(client.connected());
}

TEST_CASE("idle timeout closes a silent connection (TC-08)") {
    pulse::EventManager loop;
    pulse::TcpServerOptions options;
    options.connection.idleTimeout = milliseconds(40);
    EchoServer echo(loop, options);
    pulse::TcpClient client(loop, echo.endpoint());
    bool clientClosed = false;
    client.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { clientClosed = true; });
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    client.connect();
    CHECK(runUntil(loop, [&] { return echo.closed == 1 && clientClosed; }));
    CHECK((echo.lastError == pulse::error::idle_timeout));
    CHECK((echo.lastError == pulse::errc::timed_out));
    CHECK(testutil::elapsedMs(start) >= 35);
}

TEST_CASE("connection limit and rejection in onAccept (TS-03, TS-06)") {
    pulse::EventManager loop;
    pulse::TcpServerOptions options;
    options.maxConnections = 1;
    pulse::TcpServer server(loop, kLoopback, options);
    int accepts = 0;
    std::vector<std::error_code> acceptErrors;
    server.onAccept([&](const pulse::TcpConnectionPtr&) { return ++accepts != 2; });
    server.onAcceptError([&](std::error_code ec) { acceptErrors.push_back(ec); });
    REQUIRE(ok(server.start()));
    const pulse::Endpoint ep("127.0.0.1", server.localEndpoint().port());

    pulse::TcpClient first(loop, ep);
    pulse::TcpClient second(loop, ep);
    int closedSecond = 0;
    second.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { ++closedSecond; });
    first.connect();
    CHECK(runUntil(loop, [&] { return server.connectionCount() == 1; }));
    second.connect();
    CHECK(runUntil(loop, [&] { return closedSecond == 1; }));
    REQUIRE(acceptErrors.size() == 1);
    CHECK((acceptErrors[0] == pulse::error::too_many_connections));
    CHECK(server.connectionCount() == 1);
    CHECK(accepts == 1);

    // Free the slot; the next connection is rejected by onAccept instead.
    first.disconnect();
    CHECK(runUntil(loop, [&] { return server.connectionCount() == 0; }));
    pulse::TcpClient third(loop, ep);
    bool thirdClosed = false;
    third.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { thirdClosed = true; });
    // The rejection can close the socket before the client has seen its
    // connect complete; it then reports a failed connect instead.
    third.onConnectError([&](std::error_code) { thirdClosed = true; });
    third.connect();
    CHECK(runUntil(loop, [&] { return thirdClosed && accepts == 2; }));
    CHECK(accepts == 2);
    CHECK(server.connectionCount() == 0);
}

TEST_CASE("stop() keeps existing connections (TS-08)") {
    pulse::EventManager loop;
    EchoServer echo(loop);
    pulse::TcpClient client(loop, echo.endpoint());
    std::string got;
    client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { got += in.retrieveAllAsString(); });
    client.connect();
    CHECK(runUntil(loop, [&] { return client.connected() && echo.accepted == 1; }));
    echo.server.stop();
    CHECK_FALSE(echo.server.listening());
    client.connection()->send(pulse::ByteView("still here"));
    CHECK(runUntil(loop, [&] { return got == "still here"; }));
}

TEST_CASE("closing and destroying from inside callbacks (EM-10, CC-10)") {
    pulse::EventManager loop;
    std::unique_ptr<pulse::TcpServer> server(new pulse::TcpServer(loop, kLoopback));
    bool serverGone = false;
    server->onData([](const pulse::TcpConnectionPtr& c, pulse::Buffer&) { c->close(); });
    server->onClose([&](const pulse::TcpConnectionPtr& c, std::error_code) {
        CHECK_FALSE(c->connected());
        server.reset(); // destroy the server inside its own connection's callback
        serverGone = true;
    });
    REQUIRE(ok(server->start()));
    const pulse::Endpoint ep("127.0.0.1", server->localEndpoint().port());

    std::unique_ptr<pulse::TcpClient> client(new pulse::TcpClient(loop, ep));
    pulse::TcpConnectionPtr kept;
    client->onConnect([&](const pulse::TcpConnectionPtr& c) {
        kept = c;
        c->send(pulse::ByteView("bye"));
    });
    client->onClose([&](const pulse::TcpConnectionPtr&, std::error_code) {
        client.reset(); // and the client inside its own
    });
    client->connect();
    CHECK(runUntil(loop, [&] { return serverGone && !client; }));
    REQUIRE(kept);
    CHECK(kept->state() == pulse::TcpState::Disconnected); // outlives its client safely
}

TEST_CASE("sendFromAnyThread and per-connection callbacks (CC-02, TC-09)") {
    pulse::EventManager loop;
    EchoServer echo(loop);
    pulse::TcpClient client(loop, echo.endpoint());
    std::string got;
    pulse::TcpConnectionPtr conn;
    client.onConnect([&](const pulse::TcpConnectionPtr& c) {
        conn = c;
        c->setContext(std::make_shared<std::string>("ctx"));
        c->onData([&got](const pulse::TcpConnectionPtr& self, pulse::Buffer& in) {
            got += *self->contextAs<std::string>() + ":" + in.retrieveAllAsString();
        });
    });
    client.connect();
    REQUIRE(runUntil(loop, [&] { return conn != nullptr; }));

    std::thread other([conn] { conn->sendFromAnyThread("remote"); });
    other.join();
    CHECK(runUntil(loop, [&] { return got == "ctx:remote"; }));
}

TEST_CASE("destroying the EventManager closes live connections once (CC-11)") {
    std::unique_ptr<pulse::EventManager> loop(new pulse::EventManager());
    std::unique_ptr<EchoServer> echo(new EchoServer(*loop));
    std::unique_ptr<pulse::TcpClient> client(new pulse::TcpClient(*loop, echo->endpoint()));
    std::vector<std::error_code> clientCloses;
    client->onClose([&](const pulse::TcpConnectionPtr&, std::error_code ec) { clientCloses.push_back(ec); });
    client->connect();
    REQUIRE(runUntil(*loop, [&] { return client->connected() && echo->accepted == 1; }));

    loop.reset();
    REQUIRE(clientCloses.size() == 1);
    CHECK((clientCloses[0] == pulse::error::loop_destroyed));
    CHECK(echo->closed == 1);
    CHECK((echo->lastError == pulse::error::loop_destroyed));

    // The orphaned objects are inert and safe to use and destroy.
    CHECK_FALSE(client->connected());
    client->connect();
    CHECK((echo->server.start() == pulse::error::no_event_manager));
    client.reset();
    echo.reset();
}

TEST_CASE("many clients at once (TS-04)") {
    pulse::EventManager loop;
    pulse::TcpServerOptions options;
    options.maxAcceptsPerEvent = 4; // force the accept loop to yield and resume
    EchoServer echo(loop, options);
    const int kClients = 50;
    std::vector<std::unique_ptr<pulse::TcpClient>> clients;
    int replies = 0;
    for (int i = 0; i < kClients; ++i) {
        clients.push_back(std::unique_ptr<pulse::TcpClient>(new pulse::TcpClient(loop, echo.endpoint())));
        clients.back()->onConnect([](const pulse::TcpConnectionPtr& c) { c->send(pulse::ByteView("x")); });
        clients.back()->onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) {
            replies += static_cast<int>(in.readable());
            in.retrieveAll();
        });
        clients.back()->connect();
    }
    CHECK(runUntil(loop, [&] { return replies == kClients; }));
    CHECK(echo.accepted == kClients);
    CHECK(echo.server.connectionCount() == static_cast<std::size_t>(kClients));
}
