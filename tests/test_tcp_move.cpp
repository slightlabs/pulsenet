// Choosing a connection's loop at accept time (TS-09) and moving a live
// connection between loops (TC-11). Run under TSan in CI.
#include <doctest/doctest.h>

#include "pulsenet/codec.h"
#include "pulsenet/error.h"
#include "pulsenet/event_loop_thread.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/tcp_client.h"
#include "pulsenet/tcp_server.h"

#include "test_util.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using std::chrono::milliseconds;
using testutil::ok;
using testutil::runUntil;

namespace {

const pulse::Endpoint kLoopback("127.0.0.1", 0);

std::thread::id threadOf(pulse::EventManager& loop) {
    std::atomic<bool> done(false);
    std::thread::id id;
    loop.post([&] {
        id = std::this_thread::get_id();
        done = true;
    });
    while (!done) std::this_thread::yield();
    return id;
}

// What the server saw, from whichever threads its callbacks ran on.
struct Log {
    void add(const std::string& what) {
        std::lock_guard<std::mutex> lock(mutex);
        entries.push_back(Entry{what, std::this_thread::get_id()});
    }
    std::size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return entries.size();
    }
    // The thread that logged `what` (the first time), or a default id.
    std::thread::id threadFor(const std::string& what) {
        std::lock_guard<std::mutex> lock(mutex);
        for (std::size_t i = 0; i < entries.size(); ++i)
            if (entries[i].what == what) return entries[i].thread;
        return std::thread::id();
    }
    std::vector<std::string> order() {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<std::string> out;
        for (std::size_t i = 0; i < entries.size(); ++i) out.push_back(entries[i].what);
        return out;
    }

    struct Entry {
        std::string what;
        std::thread::id thread;
    };
    std::mutex mutex;
    std::vector<Entry> entries;
};

std::string text(pulse::ByteView v) { return std::string(reinterpret_cast<const char*>(v.data()), v.size()); }

} // namespace

TEST_CASE("a loop selector places each accepted connection (TS-09)") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 2);
    pool.start();
    const std::thread::id second = threadOf(pool.at(1));

    pulse::TcpServer server(loop, kLoopback);
    std::atomic<int> selected(0);
    std::atomic<int> wrongPeer(0);
    Log log;
    server.setLoopSelector([&](const pulse::Endpoint& peer) -> pulse::EventManager* {
        if (peer.address().toString() != "127.0.0.1" || peer.port() == 0) ++wrongPeer;
        ++selected;
        return &pool.at(1);
    });
    server.onAccept([&](const pulse::TcpConnectionPtr&) {
        log.add("accept");
        return true;
    });
    server.onData([&](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) {
        log.add("data");
        (void)c->send(in);
    });
    REQUIRE(ok(server.start()));

    std::vector<std::unique_ptr<pulse::TcpClient>> clients;
    std::atomic<int> echoed(0);
    for (int i = 0; i < 3; ++i) {
        clients.push_back(std::unique_ptr<pulse::TcpClient>(new pulse::TcpClient(loop, server.localEndpoint())));
        clients.back()->onConnect([](const pulse::TcpConnectionPtr& c) { (void)c->send(pulse::ByteView("ping")); });
        clients.back()->onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) {
            if (in.readable() >= 4) {
                in.retrieveAll();
                ++echoed;
            }
        });
        clients.back()->connect();
    }
    REQUIRE(runUntil(loop, [&] { return echoed == 3; }));
    CHECK(selected.load() == 3);
    CHECK(wrongPeer.load() == 0);
    {
        std::lock_guard<std::mutex> lock(log.mutex);
        for (std::size_t i = 0; i < log.entries.size(); ++i) CHECK(log.entries[i].thread == second);
    }
    CHECK(server.connectionCount() == 3);
    server.closeAll();
    CHECK(runUntil(loop, [&] { return server.connectionCount() == 0; }));
}

TEST_CASE("a loop selector may defer to the default or keep connections on the server's loop") {
    pulse::EventManager loop;
    pulse::TcpServer server(loop, kLoopback);
    std::atomic<int> accepted(0);
    std::thread::id acceptThread;
    server.onAccept([&](const pulse::TcpConnectionPtr&) {
        acceptThread = std::this_thread::get_id();
        ++accepted;
        return true;
    });
    SUBCASE("null: no pool, so the server's loop") {
        server.setLoopSelector([](const pulse::Endpoint&) -> pulse::EventManager* { return nullptr; });
    }
    SUBCASE("the server's own loop") {
        pulse::EventManager* own = &loop; // a pointer: Clang 3.4 misreads `return &loop` as a local's address
        server.setLoopSelector([own](const pulse::Endpoint&) -> pulse::EventManager* { return own; });
    }
    REQUIRE(ok(server.start()));
    pulse::TcpClient client(loop, server.localEndpoint());
    client.connect();
    REQUIRE(runUntil(loop, [&] { return accepted == 1 && client.connected(); }));
    CHECK(acceptThread == std::this_thread::get_id());
}

TEST_CASE("a connection moves to another loop between frames (TC-11)") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 1);
    pool.start();
    pulse::EventManager& other = pool.at(0);
    const std::thread::id here = std::this_thread::get_id();
    const std::thread::id there = threadOf(other);

    pulse::TcpServer server(loop, kLoopback); // no pool: connections start on `loop`
    Log log;
    std::atomic<int> closed(0);
    std::thread::id closeThread;
    const pulse::DelimiterCodec lines;
    server.onData(pulse::framed(lines, [&](const pulse::TcpConnectionPtr& c, pulse::ByteView frame) {
        const std::string f = text(frame);
        log.add(f);
        (void)lines.send(*c, frame); // echo
        if (f == "move") {
            CHECK(ok(c->moveTo(other, [&](const pulse::TcpConnectionPtr&) { log.add("moved"); })));
            CHECK(c->moving());
            CHECK(c->moveTo(other).value() == static_cast<int>(pulse::error::move_in_progress));
            (void)lines.send(*c,
                             pulse::ByteView("sent-before-the-move")); // still on this loop until the callback returns
        }
    }));
    server.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) {
        closeThread = std::this_thread::get_id();
        ++closed;
    });
    REQUIRE(ok(server.start()));

    std::string received;
    pulse::TcpClient client(loop, server.localEndpoint());
    client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { received += in.retrieveAllAsString(); });
    client.onConnect([](const pulse::TcpConnectionPtr& c) {
        (void)c->send(pulse::ByteView("a\nb\nmove\nc\nd\n")); // one write: c and d share the buffer with "move"
    });
    client.connect();

    REQUIRE(runUntil(loop, [&] { return log.size() == 6; })); // a b move moved c d
    const std::vector<std::string> order = log.order();
    const char* expected[] = {"a", "b", "move", "moved", "c", "d"};
    for (std::size_t i = 0; i < 6; ++i) CHECK(order[i] == expected[i]);
    CHECK(log.threadFor("a") == here);
    CHECK(log.threadFor("move") == here);
    CHECK(log.threadFor("moved") == there);
    CHECK(log.threadFor("c") == there); // left in the buffer, offered again on the new loop
    CHECK(log.threadFor("d") == there);

    // Later data, and the close, happen on the new loop.
    (void)client.connection()->send(pulse::ByteView("last\n"));
    REQUIRE(runUntil(loop, [&] { return log.size() == 7; }));
    CHECK(log.threadFor("last") == there);
    const std::string all = "a\nb\nmove\nsent-before-the-move\nc\nd\nlast\n";
    REQUIRE(runUntil(loop, [&] { return received.size() >= all.size(); }));
    CHECK(received == all);
    CHECK(server.connectionCount() == 1);

    client.disconnect();
    REQUIRE(runUntil(loop, [&] { return closed == 1 && server.connectionCount() == 0; }));
    CHECK(closeThread == there);
}

TEST_CASE("queued output and work posted meanwhile follow a moving connection (TC-11)") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 2);
    pool.start();
    pulse::EventManager& first = pool.at(0);
    pulse::EventManager& second = pool.at(1);
    const std::thread::id secondThread = threadOf(second);

    // 4 MiB of a counting pattern, then "end": the client checks every byte.
    const std::size_t kBytes = 4u * 1024 * 1024;
    std::string payload(kBytes, '\0');
    for (std::size_t i = 0; i < kBytes; ++i) payload[i] = static_cast<char>(i * 7 + 3);

    // Each move's onMoved asks for the next move, three in all. Owned here,
    // so it outlives the connection's callbacks without owning itself.
    std::function<void(const pulse::TcpConnectionPtr&)> hop;
    std::atomic<int> moves(0);
    std::atomic<bool> lastMoveOnSecond(false);
    hop = [&](const pulse::TcpConnectionPtr& m) {
        const int n = ++moves;
        if (n < 3) {
            CHECK(ok(m->moveTo(n % 2 == 1 ? first : second, [&hop](const pulse::TcpConnectionPtr& x) { hop(x); })));
            return;
        }
        lastMoveOnSecond = std::this_thread::get_id() == secondThread;
        (void)m->send(pulse::ByteView("end"));
    };

    pulse::TcpServer server(loop, kLoopback);
    pulse::TcpServer::LoopSelector toFirst = [&](const pulse::Endpoint&) -> pulse::EventManager* { return &first; };
    server.setLoopSelector(std::move(toFirst));
    server.onData([&](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) {
        in.retrieveAll();
        // A large reply that the socket cannot take at once, then a hop
        // first -> second -> first -> second with the queue still full.
        (void)c->send(pulse::ByteView(payload));
        // Usually some of it is still queued here; the test holds either way.
        c->sendFromAnyThread("|posted-before-the-move|"); // queued for this loop; must follow the connection
        CHECK(ok(c->moveTo(second, [&hop](const pulse::TcpConnectionPtr& x) { hop(x); })));
    });
    REQUIRE(ok(server.start()));

    std::string received;
    pulse::TcpClient client(loop, server.localEndpoint());
    client.onConnect([](const pulse::TcpConnectionPtr& c) { (void)c->send(pulse::ByteView("go")); });
    client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { received += in.retrieveAllAsString(); });
    client.connect();

    const std::string marker = "|posted-before-the-move|";
    REQUIRE(runUntil(loop, [&] { return received.size() >= kBytes + marker.size() + 3; }, milliseconds(20000)));
    CHECK(moves.load() == 3);
    CHECK(lastMoveOnSecond.load());
    REQUIRE(received.size() == kBytes + marker.size() + 3);
    CHECK(received.compare(0, kBytes, payload) == 0); // nothing lost or reordered across three moves
    CHECK(received.compare(kBytes, marker.size(), marker) == 0);
    CHECK(received.compare(kBytes + marker.size(), 3, "end") == 0);
    CHECK(server.connectionCount() == 1);
    server.closeAll(); // reaches the connection on its latest loop
    CHECK(runUntil(loop, [&] { return server.connectionCount() == 0 && !client.connected(); }));
}

TEST_CASE("moveTo() errors and a close before the move happens (TC-11)") {
    pulse::EventManager loop;
    pulse::EventLoopThread thread;
    pulse::EventManager& other = thread.start();

    pulse::TcpServer server(loop, kLoopback);
    std::atomic<int> moved(0);
    std::atomic<int> closed(0);
    server.onAccept([&](const pulse::TcpConnectionPtr& c) {
        // Asked for, then closed in the same callback: onClose, never onMoved.
        CHECK(ok(c->moveTo(other, [&](const pulse::TcpConnectionPtr&) { ++moved; })));
        c->close();
        CHECK(c->moveTo(other).value() == static_cast<int>(pulse::error::not_connected));
        return true;
    });
    server.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { ++closed; });
    REQUIRE(ok(server.start()));

    pulse::TcpClient client(loop, server.localEndpoint());
    client.connect();
    REQUIRE(runUntil(loop, [&] { return closed == 1 && server.connectionCount() == 0; }));
    loop.runOnce(milliseconds(50));
    CHECK(moved.load() == 0);
}

TEST_CASE("a TcpClient's connection stays on the client's loop (TC-11)") {
    pulse::EventManager loop;
    pulse::EventLoopThread thread;
    pulse::EventManager& other = thread.start();
    pulse::TcpServer server(loop, kLoopback);
    REQUIRE(ok(server.start()));
    pulse::TcpClient client(loop, server.localEndpoint());
    client.connect();
    REQUIRE(runUntil(loop, [&] { return client.connected(); }));
    CHECK(client.connection()->moveTo(other).value() == static_cast<int>(pulse::error::not_supported));
    CHECK_FALSE(client.connection()->moving());
}

TEST_CASE("the idle timeout keeps running across a move (TC-08, TC-11)") {
    pulse::EventManager loop;
    pulse::EventLoopThread thread;
    pulse::EventManager& other = thread.start();
    const std::thread::id there = threadOf(other);

    pulse::TcpServerOptions options;
    options.connection.idleTimeout = milliseconds(300);
    pulse::TcpServer server(loop, kLoopback, options);
    std::atomic<int> closed(0);
    std::error_code closedWith;
    std::thread::id closeThread;
    server.onAccept([&](const pulse::TcpConnectionPtr& c) {
        CHECK(ok(c->moveTo(other)));
        return true;
    });
    server.onClose([&](const pulse::TcpConnectionPtr&, std::error_code ec) {
        closedWith = ec;
        closeThread = std::this_thread::get_id();
        ++closed;
    });
    REQUIRE(ok(server.start()));
    pulse::TcpClient client(loop, server.localEndpoint());
    client.connect();
    REQUIRE(runUntil(loop, [&] { return closed == 1; }));
    CHECK(closedWith == make_error_code(pulse::error::idle_timeout));
    CHECK(closeThread == there);
}

TEST_CASE("destroying the server closes connections that moved (TC-11)") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 1);
    pool.start();
    std::atomic<int> moved(0);
    std::unique_ptr<pulse::TcpServer> server(new pulse::TcpServer(loop, kLoopback));
    server->onAccept([&](const pulse::TcpConnectionPtr& c) {
        CHECK(ok(c->moveTo(pool.at(0), [&](const pulse::TcpConnectionPtr&) { ++moved; })));
        return true;
    });
    REQUIRE(ok(server->start()));
    pulse::TcpClient client(loop, server->localEndpoint());
    std::atomic<int> clientClosed(0);
    client.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { ++clientClosed; });
    client.connect();
    REQUIRE(runUntil(loop, [&] { return moved == 1; }));
    server.reset(); // the moved connection is closed on its new loop
    CHECK(runUntil(loop, [&] { return clientClosed == 1; }));
}
