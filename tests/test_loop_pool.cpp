// EventLoopThread, EventLoopThreadPool (CC-03) and TcpServer hand-off to a
// pool of loops (TS-07). Run under TSan in CI.
#include <doctest/doctest.h>

#include "pulsenet/error.h"
#include "pulsenet/event_loop_thread.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/tcp_client.h"
#include "pulsenet/tcp_server.h"

#include "test_util.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using std::chrono::milliseconds;
using testutil::ok;
using testutil::runUntil;

namespace {

const pulse::Endpoint kLoopback("127.0.0.1", 0);

// Thread ids seen by callbacks on pool threads.
struct ThreadSet {
    void add() {
        std::lock_guard<std::mutex> lock(mutex);
        ids.insert(std::this_thread::get_id());
    }
    std::size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return ids.size();
    }
    bool contains(std::thread::id id) {
        std::lock_guard<std::mutex> lock(mutex);
        return ids.count(id) != 0;
    }
    std::mutex mutex;
    std::set<std::thread::id> ids;
};

// Clients on the test thread's loop, each echoing through the server.
struct Clients {
    Clients(pulse::EventManager& loop, const pulse::Endpoint& server, int n) : closed(0) {
        received.reserve(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            list.push_back(std::unique_ptr<pulse::TcpClient>(new pulse::TcpClient(loop, server)));
            received.push_back(std::string());
            std::string* got = &received.back();
            list.back()->onData(
                [got](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { *got += in.retrieveAllAsString(); });
            list.back()->onClose([this](const pulse::TcpConnectionPtr&, std::error_code) { ++closed; });
            list.back()->connect();
        }
    }
    bool allConnected() const {
        for (std::size_t i = 0; i < list.size(); ++i)
            if (!list[i]->connected()) return false;
        return true;
    }
    std::vector<std::unique_ptr<pulse::TcpClient>> list;
    std::vector<std::string> received; // reserved up front: pointers stay valid
    int closed;
};

} // namespace

TEST_CASE("EventLoopThread runs a loop on its own thread (CC-03)") {
    pulse::EventLoopThread t;
    CHECK(t.loop() == nullptr);

    std::thread::id initThread;
    pulse::EventManager& loop = t.start([&](pulse::EventManager& l) {
        initThread = std::this_thread::get_id();
        CHECK(pulse::EventManager::current() == &l);
    });
    CHECK(t.loop() == &loop);
    CHECK(initThread != std::this_thread::get_id());
    CHECK_FALSE(loop.isInLoopThread());
    CHECK(&t.start() == &loop); // already running: same loop

    std::atomic<bool> ran(false);
    std::thread::id taskThread;
    loop.post([&] {
        taskThread = std::this_thread::get_id();
        ran = true;
    });
    while (!ran) std::this_thread::yield();
    CHECK(taskThread == initThread);

    t.stop();
    CHECK(t.loop() == nullptr);
    t.stop(); // twice is harmless

    // Restart after stop: a new loop on a new thread.
    pulse::EventManager& again = t.start();
    CHECK(t.loop() == &again);
}

TEST_CASE("an EventLoopThread that is never started, or stopped at once") {
    { pulse::EventLoopThread unused; }
    pulse::EventLoopThread t;
    t.start();
    t.stop(); // stop right after start: the loop may not have entered run() yet
    CHECK(t.loop() == nullptr);
}

TEST_CASE("handles created in init are closed when the thread stops (CC-11)") {
    std::atomic<int> fired(0);
    {
        pulse::EventLoopThread t;
        t.start([&](pulse::EventManager& l) { l.runEvery(milliseconds(1), [&] { ++fired; }); });
        while (fired < 3) std::this_thread::yield();
    }
    const int after = fired;
    std::this_thread::sleep_for(milliseconds(10));
    CHECK(fired.load() == after);
}

TEST_CASE("EventLoopThreadPool hands out its loops round robin (CC-03)") {
    pulse::EventManager base;
    SUBCASE("no threads: everything stays on the base loop") {
        pulse::EventLoopThreadPool pool(base, 0);
        CHECK(&pool.next() == &base); // before start
        pool.start();
        CHECK(pool.started());
        CHECK(pool.size() == 0);
        CHECK(pool.loops().empty());
        CHECK(&pool.next() == &base);
        CHECK(&pool.base() == &base);
    }
    SUBCASE("three threads") {
        pulse::EventLoopThreadPool pool(base, 3);
        CHECK(&pool.next() == &base); // not started yet
        ThreadSet inits;
        pool.start([&](pulse::EventManager&) { inits.add(); });
        pool.start(); // second call does nothing
        CHECK(inits.size() == 3);
        REQUIRE(pool.loops().size() == 3);
        CHECK(&pool.at(1) == pool.loops()[1]);

        std::vector<pulse::EventManager*> order;
        for (int i = 0; i < 6; ++i) order.push_back(&pool.next());
        CHECK(order[0] != order[1]);
        CHECK(order[1] != order[2]);
        CHECK(order[0] != order[2]);
        CHECK(order[3] == order[0]);
        CHECK(order[4] == order[1]);
        CHECK(order[5] == order[2]);

        pool.stop();
        CHECK_FALSE(pool.started());
        CHECK(&pool.next() == &base);
        pool.stop();
    }
}

TEST_CASE("next() from many threads at once") {
    pulse::EventManager base;
    pulse::EventLoopThreadPool pool(base, 4);
    pool.start();
    std::atomic<int> hits[4] = {{0}, {0}, {0}, {0}};
    const std::vector<pulse::EventManager*> loops = pool.loops();
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.push_back(std::thread([&] {
            for (int i = 0; i < 1000; ++i) {
                pulse::EventManager* l = &pool.next();
                for (int k = 0; k < 4; ++k)
                    if (loops[k] == l) ++hits[k];
            }
        }));
    for (std::size_t i = 0; i < threads.size(); ++i) threads[i].join();
    for (int k = 0; k < 4; ++k) CHECK(hits[k].load() == 1000);
}

TEST_CASE("TcpServer hands accepted connections to the pool (TS-07)") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 3);
    pool.start();

    pulse::TcpServer server(loop, kLoopback);
    ThreadSet acceptThreads, dataThreads;
    std::atomic<int> serverClosed(0);
    server.onAccept([&](const pulse::TcpConnectionPtr&) {
        acceptThreads.add();
        return true;
    });
    server.onData([&](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) {
        dataThreads.add();
        c->send(in);
    });
    server.onClose([&](const pulse::TcpConnectionPtr&, std::error_code) { ++serverClosed; });
    server.setLoopPool(pool);
    REQUIRE(ok(server.start()));
    const pulse::Endpoint ep("127.0.0.1", server.localEndpoint().port());

    const int kClients = 9;
    Clients clients(loop, ep, kClients);
    REQUIRE(runUntil(loop, [&] { return clients.allConnected() && server.connectionCount() == kClients; }));
    for (int i = 0; i < kClients; ++i) clients.list[i]->connection()->send("echo " + std::to_string(i));
    CHECK(runUntil(loop, [&] {
        for (int i = 0; i < kClients; ++i)
            if (clients.received[i] != "echo " + std::to_string(i)) return false;
        return true;
    }));

    CHECK(acceptThreads.size() == 3); // round robin over every pool thread
    CHECK(dataThreads.size() == 3);
    CHECK_FALSE(acceptThreads.contains(std::this_thread::get_id()));

    // A client closing is seen by the server on the connection's thread.
    clients.list[0]->disconnect();
    CHECK(runUntil(loop, [&] { return serverClosed == 1 && server.connectionCount() == kClients - 1; }));

    // closeAll() reaches connections on every loop.
    server.closeAll();
    CHECK(runUntil(loop, [&] { return clients.closed == kClients && server.connectionCount() == 0; }));
    CHECK(serverClosed.load() == kClients);
}

TEST_CASE("hand-off: rejection in onAccept and the connection limit (TS-03, TS-06, TS-07)") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 2);
    pool.start();

    pulse::TcpServerOptions so;
    so.maxConnections = 3;
    pulse::TcpServer server(loop, kLoopback, so);
    std::atomic<int> accepted(0);
    std::atomic<bool> rejectNext(true);
    std::atomic<int> limitErrors(0);
    server.onAccept([&](const pulse::TcpConnectionPtr&) {
        ++accepted;
        return !rejectNext.exchange(false);
    });
    server.onAcceptError([&](std::error_code ec) {
        CHECK(loop.isInLoopThread());
        if (ec == make_error_code(pulse::error::too_many_connections)) ++limitErrors;
    });
    server.setLoopPool(pool);
    REQUIRE(ok(server.start()));
    const pulse::Endpoint ep("127.0.0.1", server.localEndpoint().port());

    // The first connection is rejected on its pool loop.
    Clients first(loop, ep, 1);
    CHECK(runUntil(loop, [&] { return first.closed == 1; }));
    // The pool thread updates the count after closing, so the client may see
    // the close first.
    CHECK(runUntil(loop, [&] { return server.connectionCount() == 0; }));

    // Three fit; the fourth is over the limit.
    Clients three(loop, ep, 3);
    // connectionCount() includes sockets still being handed off, so also wait
    // for onAccept to have run for all three on their pool loops.
    REQUIRE(runUntil(loop, [&] { return three.allConnected() && server.connectionCount() == 3 && accepted == 4; }));
    Clients fourth(loop, ep, 1);
    CHECK(runUntil(loop, [&] { return limitErrors == 1 && fourth.closed == 1; }));
    CHECK(server.connectionCount() == 3);
    CHECK(accepted.load() == 4);
}

TEST_CASE("destroying the server closes handed-off connections on their loops") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 2);
    pool.start();
    std::unique_ptr<pulse::TcpServer> server(new pulse::TcpServer(loop, kLoopback));
    server->setLoopPool(pool);
    REQUIRE(ok(server->start()));
    const pulse::Endpoint ep("127.0.0.1", server->localEndpoint().port());

    Clients clients(loop, ep, 4);
    REQUIRE(runUntil(loop, [&] { return clients.allConnected() && server->connectionCount() == 4; }));
    server.reset();
    CHECK(runUntil(loop, [&] { return clients.closed == 4; }));
}

TEST_CASE("stopping the pool closes its connections; the server keeps counting right (CC-11, TS-07)") {
    pulse::EventManager loop;
    std::unique_ptr<pulse::EventLoopThreadPool> pool(new pulse::EventLoopThreadPool(loop, 2));
    pool->start();
    pulse::TcpServer server(loop, kLoopback);
    std::mutex mutex;
    std::vector<std::error_code> closeErrors;
    server.onClose([&](const pulse::TcpConnectionPtr&, std::error_code ec) {
        std::lock_guard<std::mutex> lock(mutex);
        closeErrors.push_back(ec);
    });
    std::atomic<int> accepted(0);
    server.onAccept([&](const pulse::TcpConnectionPtr&) {
        ++accepted;
        return true;
    });
    server.setLoopPool(*pool);
    REQUIRE(ok(server.start()));
    const pulse::Endpoint ep("127.0.0.1", server.localEndpoint().port());

    Clients clients(loop, ep, 4);
    // connectionCount() includes sockets still on their way to a pool loop;
    // wait until every one has been accepted there.
    REQUIRE(runUntil(loop, [&] { return clients.allConnected() && accepted == 4; }));
    CHECK(server.connectionCount() == 4);
    pool.reset(); // each loop's destructor closes its connections with loop_destroyed
    CHECK(server.connectionCount() == 0);
    {
        std::lock_guard<std::mutex> lock(mutex);
        REQUIRE(closeErrors.size() == 4);
        for (std::size_t i = 0; i < closeErrors.size(); ++i)
            CHECK(closeErrors[i] == make_error_code(pulse::error::loop_destroyed));
    }
    CHECK(runUntil(loop, [&] { return clients.closed == 4; }));
}

TEST_CASE("a pool of 0 threads keeps connections on the server's loop") {
    pulse::EventManager loop;
    pulse::EventLoopThreadPool pool(loop, 0);
    pool.start();
    pulse::TcpServer server(loop, kLoopback);
    bool onLoopThread = false;
    server.onAccept([&](const pulse::TcpConnectionPtr&) {
        onLoopThread = loop.isInLoopThread();
        return true;
    });
    server.setLoopPool(pool);
    REQUIRE(ok(server.start()));
    Clients clients(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()), 1);
    CHECK(runUntil(loop, [&] { return clients.allConnected() && server.connectionCount() == 1; }));
    CHECK(onLoopThread);
}
