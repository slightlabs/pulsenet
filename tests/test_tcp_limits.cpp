// What keeps a server healthy under stress: gather sends of any length,
// accept() failures, slow readers, memory after bursts, and corking.
#include <doctest/doctest.h>

#include "pulsenet/codec.h"
#include "pulsenet/error.h"
#include "pulsenet/event_loop_thread.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/log.h"
#include "pulsenet/tcp_client.h"
#include "pulsenet/tcp_server.h"

#include "detail/tcp_impl.h"
#include "detail/tcp_testing.h"

#include "test_util.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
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

#if defined(_WIN32)
const int kNoBuffers = 10055; // WSAENOBUFS
#else
const int kNoBuffers = ENOBUFS;
#endif

// A connected client/server pair; both sides record what they receive.
struct Link {
    explicit Link(pulse::EventManager& loop, const pulse::TcpServerOptions& options = pulse::TcpServerOptions())
        : server(loop, pulse::Endpoint("127.0.0.1", 0), options) {
        server.onAccept([this](const pulse::TcpConnectionPtr& c) {
            peer = c;
            return true;
        });
        server.onData(
            [this](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { atServer += in.retrieveAllAsString(); });
        server.onClose([this](const pulse::TcpConnectionPtr&, std::error_code ec) {
            closed = true;
            closeError = ec;
        });
        REQUIRE(ok(server.start()));
        client.reset(new pulse::TcpClient(loop, server.localEndpoint()));
        client->onData(
            [this](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { atClient += in.retrieveAllAsString(); });
        client->connect();
        REQUIRE(runUntil(loop, [&] { return client->connected() && peer; }));
        conn = client->connection();
    }
    pulse::TcpServer server;
    std::unique_ptr<pulse::TcpClient> client;
    pulse::TcpConnectionPtr peer; // server side
    pulse::TcpConnectionPtr conn; // client side
    std::string atServer;
    std::string atClient;
    bool closed = false;
    std::error_code closeError;
};

std::string pattern(std::size_t n) {
    std::string s(n, ' ');
    for (std::size_t i = 0; i < n; ++i) s[i] = static_cast<char>('a' + (i * 7 + i / 251) % 26);
    return s;
}

// Counts the library's socket writes through its trace log.
struct WriteCounter {
    WriteCounter() : writes(std::make_shared<std::atomic<int>>(0)) {
        std::shared_ptr<std::atomic<int>> w = writes;
        pulse::setLogSink(
            [w](const pulse::LogRecord& r) {
                if (std::string(r.message, r.length).find(" wrote ") != std::string::npos) ++*w;
            },
            pulse::LogLevel::Trace);
    }
    ~WriteCounter() { pulse::setLogSink(pulse::LogSink()); }
    std::shared_ptr<std::atomic<int>> writes;
};

} // namespace

TEST_CASE("a gather send of more parts than one system call takes arrives in full (TC-03)") {
    pulse::EventManager loop;
    Link link(loop);
    const std::size_t counts[] = {63, 64, 65, 128, 1000};
    for (std::size_t k = 0; k < 5; ++k) {
        const std::string text = pattern(counts[k] * 3);
        std::vector<pulse::ByteView> parts;
        for (std::size_t i = 0; i < counts[k]; ++i) {
            parts.push_back(pulse::ByteView(text.data() + 3 * i, 3));
            parts.push_back(pulse::ByteView()); // empty parts do not count
        }
        link.atClient.clear();
        REQUIRE(ok(link.peer->send(parts.data(), parts.size())));
        CHECK(link.peer->bytesQueued() == 0);
        CHECK(runUntil(loop, [&] { return link.atClient.size() == text.size(); }));
        CHECK(link.atClient == text);
    }
}

TEST_CASE("a large gather send keeps its order when the socket fills part-way (TC-03)") {
    pulse::EventManager loop;
    Link link(loop);
    const std::string text = pattern(200 * 100000);
    std::vector<pulse::ByteView> parts;
    for (std::size_t i = 0; i < 200; ++i) parts.push_back(pulse::ByteView(text.data() + i * 100000, 100000));
    REQUIRE(ok(link.peer->send(parts.data(), parts.size())));
    CHECK(link.peer->bytesQueued() > 0);
    CHECK(runUntil(loop, [&] { return link.atClient.size() >= text.size(); }, milliseconds(20000)));
    CHECK((link.atClient == text));
}

TEST_CASE("accept() errors do not strand the pending connection (TS-10)") {
    pulse::EventManager loop;
    pulse::TcpServer server(loop, pulse::Endpoint("127.0.0.1", 0));
    int accepted = 0;
    int errors = 0;
    server.onAccept([&](const pulse::TcpConnectionPtr&) {
        ++accepted;
        return true;
    });
    server.onAcceptError([&](std::error_code ec) {
        ++errors;
        CHECK(ec.value() == kNoBuffers);
    });
    REQUIRE(ok(server.start()));
    loop.runOnce(milliseconds(5));

    SUBCASE("one client, and no other event to wake the listener") {
        pulse::detail::TcpServerAccess::failAccepts(server, 3, kNoBuffers);
        pulse::TcpClient client(loop, server.localEndpoint());
        client.connect();
        CHECK(runUntil(loop, [&] { return accepted == 1; }));
        CHECK(errors == 3);
    }
    SUBCASE("stop() inside the error callback") {
        server.onAcceptError([&](std::error_code) {
            ++errors;
            server.stop();
        });
        pulse::detail::TcpServerAccess::failAccepts(server, 100, kNoBuffers);
        pulse::TcpClient client(loop, server.localEndpoint());
        client.connect();
        CHECK(runUntil(loop, [&] { return errors == 1; }));
        for (int i = 0; i < 10; ++i) loop.runOnce(milliseconds(5));
        CHECK(errors == 1);
        CHECK_FALSE(server.listening());
    }
    SUBCASE("a lasting error is retried with back-off, not in a tight loop") {
        pulse::detail::TcpServerAccess::failAccepts(server, 1000000, kNoBuffers);
        pulse::TcpClient client(loop, server.localEndpoint());
        client.connect();
        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        while (testutil::elapsedMs(start) < 300) loop.runOnce(milliseconds(5));
        CHECK(errors >= 2);
        CHECK(errors <= 12);
    }
}

#if !defined(_WIN32)
TEST_CASE("running out of descriptors under load is reported once, not per connection (TS-05)") {
    pulse::EventManager loop;
    pulse::TcpServer server(loop, pulse::Endpoint("127.0.0.1", 0));
    int errors = 0;
    server.onAcceptError([&](std::error_code) { ++errors; });
    REQUIRE(ok(server.start()));

    std::vector<std::unique_ptr<pulse::TcpClient>> clients;
    for (int i = 0; i < 100; ++i) {
        clients.push_back(std::unique_ptr<pulse::TcpClient>(new pulse::TcpClient(loop, server.localEndpoint())));
        clients.back()->connect();
    }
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
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) loop.runOnce(milliseconds(2));
    const bool quick = testutil::elapsedMs(start) < 900; // within one reporting interval
    const int seen = errors;
    for (std::size_t i = 0; i < fillers.size(); ++i) ::close(fillers[i]);
    ::setrlimit(RLIMIT_NOFILE, &old);
    CHECK(seen >= 1);
    if (quick) CHECK(seen == 1);

    pulse::TcpClient later(loop, server.localEndpoint());
    later.connect();
    CHECK(runUntil(loop, [&] { return server.connectionCount() >= 1; }));
}
#endif

TEST_CASE("a peer that does not read: the queue is bounded, then the connection closes (TC-12)") {
    pulse::EventManager loop;
    pulse::TcpServerOptions options;
    options.connection.sendQueueLimit = 8u * 1024 * 1024;
    Link link(loop, options);
    link.conn->pauseRead();
    const std::string block(1024 * 1024, 'x');

    SUBCASE("send()") {
        std::error_code ec;
        std::size_t most = 0;
        for (int i = 0; i < 1000 && !ec; ++i) {
            ec = link.peer->send(pulse::ByteView(block));
            if (!ec && link.peer->bytesQueued() > most) most = link.peer->bytesQueued();
        }
        CHECK((ec == pulse::error::send_queue_full));
        CHECK(most <= options.connection.sendQueueLimit);
        CHECK(link.closed);
        CHECK((link.closeError == pulse::error::send_queue_full));
        CHECK(link.peer->state() == pulse::TcpState::Disconnected);
        CHECK(link.peer->bytesQueued() == 0); // memory released at once
    }
    SUBCASE("sendFromAnyThread()") {
        for (int i = 0; i < 64; ++i) link.peer->sendFromAnyThread(block);
        CHECK(runUntil(loop, [&] { return link.closed; }));
        CHECK((link.closeError == pulse::error::send_queue_full));
    }
    SUBCASE("a limit set at run time; zero turns it off") {
        link.peer->setSendQueueLimit(0);
        for (int i = 0; i < 32; ++i) REQUIRE(ok(link.peer->send(pulse::ByteView(block))));
        CHECK(link.peer->bytesQueued() > options.connection.sendQueueLimit);
        link.peer->setSendQueueLimit(1024);
        CHECK((link.peer->send(pulse::ByteView("x", 1)) == pulse::error::send_queue_full));
    }
    SUBCASE("one send over the limit is accepted when nothing is queued") {
        const std::string big = pattern(20u * 1024 * 1024);
        REQUIRE(ok(link.peer->send(pulse::ByteView(big))));
        link.conn->resumeRead();
        CHECK(runUntil(loop, [&] { return link.atClient.size() >= big.size(); }, milliseconds(20000)));
        CHECK((link.atClient == big));
        CHECK_FALSE(link.closed);
    }
}

TEST_CASE("a burst does not leave its memory with the connection (PF-08)") {
    pulse::EventManager loop;
    Link link(loop);
    pulse::detail::TcpConnectionImpl& peer = pulse::detail::impl(*link.peer);
    pulse::detail::BufferCache& cache = pulse::detail::LoopAccess::impl(loop).buffers;

    // Inbound: all consumed, so the buffer goes back to the loop.
    const std::string burst = pattern(3u * 1024 * 1024);
    REQUIRE(ok(link.conn->send(pulse::ByteView(burst))));
    CHECK(runUntil(loop, [&] { return link.atServer.size() == burst.size(); }));
    CHECK((link.atServer == burst));
    CHECK(peer.input_.capacity() == 0);

    // Outbound: the queue is given up once it is sent.
    const std::string block = pattern(200 * 1024);
    for (int i = 0; i < 40; ++i) REQUIRE(ok(link.peer->send(pulse::ByteView(block))));
    CHECK(link.peer->bytesQueued() > 0);
    CHECK(runUntil(loop, [&] { return link.atClient.size() == 40 * block.size(); }));
    CHECK(link.peer->bytesQueued() == 0);
    CHECK(peer.output_.empty());

    CHECK(cache.bytes() > 0);
    CHECK(cache.bytes() <= pulse::detail::BufferCache::maxBytes());
}

TEST_CASE("a partial message waits in a small buffer, and is completed correctly (PF-08)") {
    pulse::EventManager loop;
    Link link(loop);
    pulse::detail::TcpConnectionImpl& peer = pulse::detail::impl(*link.peer);
    const pulse::LengthPrefixCodec codec;
    std::vector<std::string> frames;
    link.peer->onData(pulse::framed(codec, [&](const pulse::TcpConnectionPtr&, pulse::ByteView f) {
        frames.push_back(std::string(reinterpret_cast<const char*>(f.data()), f.size()));
    }));

    const std::size_t sizes[] = {10, 5000, 70000, 2u * 1024 * 1024};
    for (std::size_t k = 0; k < 4; ++k) {
        const std::string payload = pattern(sizes[k]);
        pulse::Buffer wire;
        REQUIRE(ok(codec.encode(pulse::ByteView(payload), wire)));
        const std::uint64_t before = link.peer->bytesReceived();
        REQUIRE(ok(link.conn->send(pulse::ByteView(wire.peek(), 7))));
        CHECK(runUntil(loop, [&] { return link.peer->bytesReceived() == before + 7; }));
        CHECK(peer.input_.readable() == 7);
        CHECK(peer.input_.capacity() < 10000);
        REQUIRE(ok(link.conn->send(pulse::ByteView(wire.peek() + 7, wire.readable() - 7))));
        CHECK(runUntil(loop, [&] { return frames.size() == k + 1; }));
        CHECK((frames.back() == payload));
        CHECK(peer.input_.capacity() == 0);
    }
}

TEST_CASE("cork() collects sends and uncork() writes them in order (PF-14)") {
    pulse::EventManager loop;
    Link link(loop);

    SUBCASE("small sends, nested corks, one write") {
        WriteCounter counter;
        link.peer->cork();
        link.peer->cork();
        for (int i = 0; i < 100; ++i) REQUIRE(ok(link.peer->send(pulse::ByteView("0123456789", 10))));
        link.peer->uncork();
        CHECK(link.peer->bytesQueued() == 1000);
        CHECK(counter.writes->load() == 0);
        link.peer->uncork();
        CHECK(link.peer->bytesQueued() == 0);
        CHECK(counter.writes->load() == 1);
        link.peer->uncork(); // one too many: ignored
        CHECK(runUntil(loop, [&] { return link.atClient.size() == 1000; }));
    }
    SUBCASE("mixed with sends too large to collect") {
        std::string expected;
        link.peer->cork();
        for (int i = 0; i < 40; ++i) {
            const std::string part = pattern(i % 4 == 3 ? 100000 : 20 + static_cast<std::size_t>(i));
            expected += part;
            REQUIRE(ok(link.peer->send(pulse::ByteView(part))));
        }
        link.peer->uncork();
        CHECK(runUntil(loop, [&] { return link.atClient.size() >= expected.size(); }));
        CHECK((link.atClient == expected));
    }
    SUBCASE("onWriteComplete fires once, from the loop") {
        int completes = 0;
        link.peer->onWriteComplete([&](const pulse::TcpConnectionPtr&) { ++completes; });
        link.peer->cork();
        REQUIRE(ok(link.peer->send(pulse::ByteView("a", 1))));
        REQUIRE(ok(link.peer->send(pulse::ByteView("b", 1))));
        link.peer->uncork();
        CHECK(completes == 0);
        CHECK(runUntil(loop, [&] { return completes == 1; }));
        for (int i = 0; i < 5; ++i) loop.runOnce(milliseconds(2));
        CHECK(completes == 1);
    }
    SUBCASE("close() while corked still sends what send() accepted") {
        link.peer->cork();
        REQUIRE(ok(link.peer->send(pulse::ByteView("bye", 3))));
        link.peer->close();
        link.peer->uncork();
        CHECK(runUntil(loop, [&] { return link.atClient == "bye"; }));
    }
    SUBCASE("shutdown() while corked") {
        link.peer->cork();
        REQUIRE(ok(link.peer->send(pulse::ByteView("bye", 3))));
        link.peer->shutdown();
        CHECK(runUntil(loop, [&] { return link.atClient == "bye" && link.closed; }));
        link.peer->uncork();
    }
    SUBCASE("the peer half-closes while corked") {
        link.peer->cork();
        REQUIRE(ok(link.peer->send(pulse::ByteView("late", 4))));
        link.conn->shutdown();
        CHECK(runUntil(loop, [&] { return link.closed; }));
        CHECK(runUntil(loop, [&] { return link.atClient == "late"; }));
    }
}

TEST_CASE("framed() answers a pipelined batch with few writes, a single frame at once (PF-14)") {
    pulse::EventManager loop;
    Link link(loop);
    const pulse::LengthPrefixCodec codec;
    int queuedOnSingle = -1;
    link.peer->onData(pulse::framed(codec, [&](const pulse::TcpConnectionPtr& c, pulse::ByteView f) {
        REQUIRE(ok(codec.send(*c, f)));
        if (f.size() == 1) queuedOnSingle = static_cast<int>(c->bytesQueued());
    }));

    pulse::Buffer wire;
    for (int i = 0; i < 1000; ++i) REQUIRE(ok(codec.encode(pulse::ByteView(pattern(64)), wire)));
    const std::string expected(wire.peek(), wire.readable());
    {
        WriteCounter counter;
        REQUIRE(ok(link.conn->send(pulse::ByteView(expected))));
        CHECK(runUntil(loop, [&] { return link.atClient.size() >= expected.size(); }));
        CHECK((link.atClient == expected));
        CHECK(counter.writes->load() < 100); // 1001 without corking
    }
    REQUIRE(ok(codec.send(*link.conn, pulse::ByteView("x", 1))));
    CHECK(runUntil(loop, [&] { return queuedOnSingle >= 0; }));
    CHECK(queuedOnSingle == 0); // written inside send()
}

TEST_CASE("framed(): replies before a close inside the batch are sent (PF-14)") {
    pulse::EventManager loop;
    Link link(loop);
    const pulse::LengthPrefixCodec codec;
    int seen = 0;
    link.peer->onData(pulse::framed(codec, [&](const pulse::TcpConnectionPtr& c, pulse::ByteView f) {
        REQUIRE(ok(codec.send(*c, f)));
        if (++seen == 3) c->close();
    }));
    pulse::Buffer wire;
    for (int i = 0; i < 4; ++i) REQUIRE(ok(codec.encode(pulse::ByteView("abcd", 4), wire)));
    REQUIRE(ok(link.conn->send(wire)));
    CHECK(runUntil(loop, [&] { return link.closed && link.atClient.size() >= 24; }));
    CHECK(link.atClient.size() == 24);
    CHECK(seen == 3);
}

TEST_CASE("sendFromAnyThread keeps order from another thread (CC-02)") {
    pulse::EventManager loop;
    Link link(loop);
    const pulse::TcpConnectionPtr peer = link.peer;
    std::string expected;
    for (int i = 0; i < 2000; ++i) expected += std::to_string(i) + ",";
    std::thread sender([peer] {
        for (int i = 0; i < 2000; ++i) peer->sendFromAnyThread(std::to_string(i) + ",");
    });
    CHECK(runUntil(loop, [&] { return link.atClient.size() >= expected.size(); }));
    sender.join();
    CHECK((link.atClient == expected));
}
