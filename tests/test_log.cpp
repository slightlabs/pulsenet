// Logging hooks (CC-13). The sink is global: every case restores "off".
#include <doctest/doctest.h>

#include "pulsenet/codec.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/log.h"
#include "pulsenet/tcp_client.h"
#include "pulsenet/tcp_server.h"

#include "test_util.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using std::chrono::milliseconds;
using testutil::ok;
using testutil::runUntil;

namespace {

struct Captured {
    pulse::LogLevel level;
    std::string component;
    std::string message;
};

// Installs a capturing sink; turns logging off again on scope exit.
struct Capture {
    explicit Capture(pulse::LogLevel level = pulse::LogLevel::Trace) {
        pulse::setLogSink(
            [this](const pulse::LogRecord& r) {
                std::lock_guard<std::mutex> lock(mutex);
                records.push_back(Captured{r.level, r.component, std::string(r.message, r.length)});
            },
            level);
    }
    ~Capture() { pulse::setLogSink(pulse::LogSink()); }

    // Records from `component` whose message contains `text`.
    int count(const std::string& component, const std::string& text) {
        std::lock_guard<std::mutex> lock(mutex);
        int n = 0;
        for (std::size_t i = 0; i < records.size(); ++i)
            if (records[i].component == component && records[i].message.find(text) != std::string::npos) ++n;
        return n;
    }
    bool anyBelow(pulse::LogLevel level) {
        std::lock_guard<std::mutex> lock(mutex);
        for (std::size_t i = 0; i < records.size(); ++i)
            if (records[i].level < level) return true;
        return false;
    }
    std::size_t size() {
        std::lock_guard<std::mutex> lock(mutex);
        return records.size();
    }

    std::mutex mutex;
    std::vector<Captured> records;
};

const pulse::Endpoint kLoopback("127.0.0.1", 0);

} // namespace

TEST_CASE("logging is off by default (CC-13)") {
    CHECK(pulse::logLevel() == pulse::LogLevel::Off);
    CHECK_FALSE(pulse::logEnabled(pulse::LogLevel::Error));
    pulse::logf(pulse::LogLevel::Error, "test", "goes nowhere %d", 1);
    // Setting a level without a sink keeps it off.
    pulse::setLogLevel(pulse::LogLevel::Trace);
    CHECK(pulse::logLevel() == pulse::LogLevel::Off);
}

TEST_CASE("levels filter records; setLogLevel changes the threshold") {
    Capture cap(pulse::LogLevel::Info);
    CHECK(pulse::logLevel() == pulse::LogLevel::Info);
    CHECK(pulse::logEnabled(pulse::LogLevel::Warn));
    CHECK_FALSE(pulse::logEnabled(pulse::LogLevel::Debug));
    CHECK_FALSE(pulse::logEnabled(pulse::LogLevel::Off));

    pulse::logf(pulse::LogLevel::Debug, "app", "hidden");
    pulse::logf(pulse::LogLevel::Info, "app", "shown %s %d", "x", 42);
    CHECK(cap.count("app", "hidden") == 0);
    CHECK(cap.count("app", "shown x 42") == 1);

    pulse::setLogLevel(pulse::LogLevel::Trace);
    pulse::logf(pulse::LogLevel::Trace, "app", "now visible");
    CHECK(cap.count("app", "now visible") == 1);

    pulse::setLogLevel(pulse::LogLevel::Off);
    pulse::logf(pulse::LogLevel::Error, "app", "off");
    CHECK(cap.count("app", "off") == 0);
}

TEST_CASE("long messages are truncated, marked with ...") {
    Capture cap;
    const std::string big(2000, 'z');
    pulse::logf(pulse::LogLevel::Info, "app", "%s", big.c_str());
    REQUIRE(cap.size() == 1);
    const std::string& m = cap.records[0].message;
    CHECK(m.size() == 511);
    CHECK(m.compare(m.size() - 3, 3, "...") == 0);
}

TEST_CASE("an empty sink or LogLevel::Off turns logging off; logLevelName") {
    {
        Capture cap;
        CHECK(pulse::logEnabled(pulse::LogLevel::Trace));
    }
    CHECK(pulse::logLevel() == pulse::LogLevel::Off);
    pulse::setLogSink(pulse::stderrLogSink(), pulse::LogLevel::Off);
    CHECK(pulse::logLevel() == pulse::LogLevel::Off);
    pulse::setLogSink(pulse::LogSink());

    CHECK(std::string(pulse::logLevelName(pulse::LogLevel::Trace)) == "trace");
    CHECK(std::string(pulse::logLevelName(pulse::LogLevel::Debug)) == "debug");
    CHECK(std::string(pulse::logLevelName(pulse::LogLevel::Info)) == "info");
    CHECK(std::string(pulse::logLevelName(pulse::LogLevel::Warn)) == "warn");
    CHECK(std::string(pulse::logLevelName(pulse::LogLevel::Error)) == "error");
    CHECK(std::string(pulse::logLevelName(pulse::LogLevel::Off)) == "off");
}

TEST_CASE("the stderr sink writes a line") {
    pulse::LogSink sink = pulse::stderrLogSink();
    pulse::LogRecord r;
    r.level = pulse::LogLevel::Warn;
    r.component = "test";
    r.message = "stderr sink check (expected output)";
    r.length = 35;
    sink(r);
}

// The library's own records are compiled out with PULSE_NO_LOGGING.
#if !defined(PULSE_NO_LOGGING)
TEST_CASE("TCP lifecycle records: listen, accept, close, stop") {
    Capture cap(pulse::LogLevel::Trace);
    pulse::EventManager loop;
    {
        pulse::TcpServer server(loop, kLoopback);
        server.onData([](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) { c->send(in); });
        REQUIRE(ok(server.start()));
        pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
        std::string echoed;
        client.onData([&](const pulse::TcpConnectionPtr&, pulse::Buffer& in) { echoed += in.retrieveAllAsString(); });
        client.onConnect([](const pulse::TcpConnectionPtr& c) { c->send(pulse::ByteView("ping")); });
        client.connect();
        REQUIRE(runUntil(loop, [&] { return echoed == "ping"; }));
        client.disconnect();
        REQUIRE(runUntil(loop, [&] { return server.connectionCount() == 0; }));
    }
    CHECK(cap.count("server", "listening on 127.0.0.1:") == 2);          // started, then stopped
    CHECK(cap.count("server", "stopped listening on 127.0.0.1:0") == 0); // the real port, not 0
    CHECK(cap.count("server", "accepted from 127.0.0.1:") == 1);
    CHECK(cap.count("tcp", "closed") == 2); // both ends
    CHECK(cap.count("tcp", "read 4 bytes") >= 2);
    CHECK(cap.count("tcp", "wrote 4 of 4 bytes") >= 2);
    CHECK(cap.count("server", "stopped listening") == 1);
}

TEST_CASE("connect failures and reconnect back-off are logged at Info") {
    Capture cap(pulse::LogLevel::Info);
    pulse::EventManager loop;
    std::uint16_t deadPort;
    {
        pulse::TcpServer probe(loop, kLoopback);
        REQUIRE(ok(probe.start()));
        deadPort = probe.localEndpoint().port();
    }
    pulse::TcpClientOptions o;
    o.reconnect.enabled = true;
    o.reconnect.initialDelay = milliseconds(5);
    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", deadPort), o);
    client.connect();
    // One refused attempt is enough: Windows takes about 2 s to report each.
    CHECK(runUntil(loop, [&] { return cap.count("client", "reconnecting in") >= 1; }, milliseconds(10000)));
    CHECK(cap.count("client", "failed") >= 1);
    CHECK_FALSE(cap.anyBelow(pulse::LogLevel::Info));
    client.disconnect();
}

TEST_CASE("accept errors and malformed frames are logged at Warn") {
    Capture cap(pulse::LogLevel::Warn);
    pulse::EventManager loop;
    pulse::TcpServerOptions so;
    so.maxConnections = 1;
    pulse::TcpServer server(loop, kLoopback, so);
    const pulse::LengthPrefixCodec codec(1);
    server.onData(pulse::framed(codec, [](const pulse::TcpConnectionPtr&, pulse::ByteView) {}));
    REQUIRE(ok(server.start()));
    const pulse::Endpoint ep("127.0.0.1", server.localEndpoint().port());

    pulse::TcpClient first(loop, ep), second(loop, ep);
    first.connect();
    REQUIRE(runUntil(loop, [&] { return server.connectionCount() == 1; }));
    second.connect();
    CHECK(runUntil(loop, [&] { return cap.count("server", "too many connections") == 1; }));

    // 1-byte length codec with the default 16 MiB limit cannot be malformed by
    // size; use the connection limit's survivor to send a header that
    // announces more than a custom limit instead.
    pulse::LengthPrefixOptions small;
    small.lengthSize = 1;
    small.maxFrameSize = 4;
    pulse::TcpServer strict(loop, kLoopback);
    strict.onData(
        pulse::framed(pulse::LengthPrefixCodec(small), [](const pulse::TcpConnectionPtr&, pulse::ByteView) {}));
    REQUIRE(ok(strict.start()));
    pulse::TcpClient bad(loop, pulse::Endpoint("127.0.0.1", strict.localEndpoint().port()));
    bad.onConnect([](const pulse::TcpConnectionPtr& c) { c->send(pulse::ByteView("\x09", 1)); });
    bad.connect();
    CHECK(runUntil(loop, [&] { return cap.count("codec", "frame too large") == 1; }));
    CHECK_FALSE(cap.anyBelow(pulse::LogLevel::Warn));
}

#  if PULSE_HAS_EXCEPTIONS
TEST_CASE("an exception escaping a callback is logged at Error, then handled (CC-08)") {
    Capture cap(pulse::LogLevel::Error);
    pulse::EventManager loop;
    int handled = 0;
    loop.setUnhandledExceptionHandler([&](std::exception_ptr) { ++handled; });
    loop.post([] { throw std::runtime_error("boom in a task"); });
    loop.post([] { throw 42; });
    loop.runOnce();
    CHECK(handled == 2);
    CHECK(cap.count("loop", "exception escaped a callback: boom in a task") == 1);
    CHECK(cap.count("loop", "non-standard exception") == 1);
}
#  endif
#endif // !PULSE_NO_LOGGING

#if PULSE_HAS_EXCEPTIONS
TEST_CASE("a sink that throws does not break logging") {
    pulse::setLogSink([](const pulse::LogRecord&) { throw std::runtime_error("sink failed"); }, pulse::LogLevel::Trace);
    pulse::logf(pulse::LogLevel::Error, "app", "survives");
    pulse::setLogSink(pulse::LogSink());
}
#endif

TEST_CASE("replacing the sink while other threads log") {
    std::atomic<bool> stop(false);
    std::atomic<long> delivered(0);
    std::vector<std::thread> loggers;
    for (int t = 0; t < 3; ++t)
        loggers.push_back(std::thread([&] {
            while (!stop) pulse::logf(pulse::LogLevel::Info, "app", "from a thread");
        }));
    for (int i = 0; i < 200; ++i) {
        pulse::setLogSink([&](const pulse::LogRecord&) { ++delivered; }, pulse::LogLevel::Info);
        pulse::setLogLevel(i % 2 ? pulse::LogLevel::Info : pulse::LogLevel::Error);
        pulse::setLogSink(pulse::LogSink());
    }
    pulse::setLogSink([&](const pulse::LogRecord&) { ++delivered; }, pulse::LogLevel::Info);
    while (delivered < 10) std::this_thread::yield();
    stop = true;
    for (std::size_t i = 0; i < loggers.size(); ++i) loggers[i].join();
    pulse::setLogSink(pulse::LogSink());
}

TEST_CASE("asyncLogSink: a blocked sink holds up its own thread only") {
    struct Shared {
        std::mutex gate;
        std::mutex mutex;
        std::vector<std::string> lines;
        std::atomic<int> entered{0};
    };
    std::shared_ptr<Shared> shared = std::make_shared<Shared>();
    pulse::LogSink inner = [shared](const pulse::LogRecord& r) {
        ++shared->entered;
        std::lock_guard<std::mutex> blocked(shared->gate);
        std::lock_guard<std::mutex> lock(shared->mutex);
        shared->lines.push_back(std::string(r.component) + ": " + std::string(r.message, r.length));
    };
    shared->gate.lock(); // the sink cannot finish a record
    pulse::setLogSink(pulse::asyncLogSink(std::move(inner), 10), pulse::LogLevel::Info);
    pulse::logf(pulse::LogLevel::Info, "test", "first");
    while (shared->entered.load() == 0) std::this_thread::yield(); // the thread is now stuck in the sink
    for (int i = 0; i < 100; ++i) pulse::logf(pulse::LogLevel::Info, "test", "line %d", i); // returns all the same
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        CHECK(shared->lines.empty());
    }
    shared->gate.unlock();
    pulse::setLogSink(pulse::LogSink()); // waits for what is queued

    // The first, the 10 that fitted, and a note in place of the other 90.
    REQUIRE(shared->lines.size() == 12);
    CHECK(shared->lines[0] == "test: first");
    CHECK(shared->lines[1] == "test: line 0");
    CHECK(shared->lines[10] == "test: line 9");
    CHECK(shared->lines[11].find("90 records dropped") != std::string::npos);
}

TEST_CASE("asyncLogSink: the wrapped sink may replace the sink") {
    std::shared_ptr<std::atomic<int>> calls = std::make_shared<std::atomic<int>>(0);
    pulse::setLogSink(pulse::asyncLogSink([calls](const pulse::LogRecord&) {
                          pulse::setLogSink(pulse::LogSink());
                          ++*calls;
                      }),
                      pulse::LogLevel::Info);
    pulse::logf(pulse::LogLevel::Info, "test", "once");
    for (int i = 0; i < 500 && calls->load() == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(calls->load() == 1);
    CHECK_FALSE(pulse::asyncLogSink(pulse::LogSink()));
}
