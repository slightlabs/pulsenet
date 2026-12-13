#include <doctest/doctest.h>

#include "pulsenet/error.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/io_watcher.h"

#include "test_util.h"

#if !defined(_WIN32)

#  include <fcntl.h>
#  include <unistd.h>

#  include <memory>

using std::chrono::milliseconds;
using testutil::runUntil;

namespace {

struct Pipe {
    Pipe() {
        int fds[2];
        REQUIRE(::pipe(fds) == 0); // pipe2() is missing on macOS
        for (int i = 0; i < 2; ++i) {
            ::fcntl(fds[i], F_SETFL, ::fcntl(fds[i], F_GETFL) | O_NONBLOCK);
            ::fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        }
        reader = fds[0];
        writer = fds[1];
    }
    ~Pipe() {
        closeReader();
        closeWriter();
    }
    void write1() { REQUIRE(::write(writer, "x", 1) == 1); }
    void closeReader() {
        if (reader >= 0) ::close(reader);
        reader = -1;
    }
    void closeWriter() {
        if (writer >= 0) ::close(writer);
        writer = -1;
    }
    int reader;
    int writer;
};

} // namespace

TEST_CASE("readable, level-triggered (EM-07, EM-08)") {
    pulse::EventManager loop;
    Pipe p;
    pulse::IoWatcher w(loop);
    int calls = 0;
    unsigned seen = 0;
    REQUIRE(testutil::ok(w.start(p.reader, pulse::IoEvents::Readable, [&](unsigned ev) {
        ++calls;
        seen = ev;
    })));
    CHECK(w.active());
    CHECK(loop.activeHandles() == 1);

    loop.runOnce(milliseconds(10));
    CHECK(calls == 0);

    p.write1();
    CHECK(runUntil(loop, [&] { return calls == 1; }));
    CHECK((seen & pulse::IoEvents::Readable) != 0);
    loop.runOnce(milliseconds(10)); // still unread: fires again
    CHECK(calls == 2);

    char c;
    CHECK(::read(p.reader, &c, 1) == 1);
    loop.runOnce(milliseconds(10));
    CHECK(calls == 2);
}

TEST_CASE("writable and hang-up are reported") {
    pulse::EventManager loop;
    Pipe p;
    pulse::IoWatcher writer(loop);
    unsigned writerEvents = 0;
    REQUIRE(testutil::ok(writer.start(p.writer, pulse::IoEvents::Writable, [&](unsigned ev) {
        writerEvents |= ev;
        writer.stop();
    })));
    CHECK(runUntil(loop, [&] { return writerEvents != 0; }));
    CHECK((writerEvents & pulse::IoEvents::Writable) != 0);
    CHECK_FALSE(writer.active());

    pulse::IoWatcher reader(loop);
    unsigned readerEvents = 0;
    REQUIRE(testutil::ok(reader.start(p.reader, pulse::IoEvents::Readable, [&](unsigned ev) {
        readerEvents |= ev;
        reader.stop();
    })));
    p.closeWriter();
    CHECK(runUntil(loop, [&] { return readerEvents != 0; }));
    CHECK((readerEvents & pulse::IoEvents::Hangup) != 0);
}

TEST_CASE("a watcher may destroy itself in its own callback (EM-10)") {
    pulse::EventManager loop;
    Pipe p;
    std::unique_ptr<pulse::IoWatcher> w(new pulse::IoWatcher(loop));
    int calls = 0;
    REQUIRE(testutil::ok(w->start(p.reader, pulse::IoEvents::Readable, [&](unsigned) {
        ++calls;
        w.reset();
    })));
    p.write1();
    CHECK(runUntil(loop, [&] { return !w; }));
    loop.runOnce(milliseconds(10));
    CHECK(calls == 1);
    CHECK(loop.activeHandles() == 0);
}

TEST_CASE("destroying another watcher drops its events from the current batch (EM-10)") {
    pulse::EventManager loop;
    Pipe a, b;
    std::unique_ptr<pulse::IoWatcher> wa(new pulse::IoWatcher(loop));
    std::unique_ptr<pulse::IoWatcher> wb(new pulse::IoWatcher(loop));
    int calls = 0;
    REQUIRE(testutil::ok(wa->start(a.reader, pulse::IoEvents::Readable, [&](unsigned) {
        ++calls;
        wb.reset();
        wa.reset();
    })));
    REQUIRE(testutil::ok(wb->start(b.reader, pulse::IoEvents::Readable, [&](unsigned) {
        ++calls;
        wa.reset();
        wb.reset();
    })));
    a.write1();
    b.write1();
    loop.runOnce(milliseconds(100)); // both ready in one batch; whichever runs first destroys both
    CHECK(calls == 1);
    CHECK_FALSE(wa);
    CHECK_FALSE(wb);
}

TEST_CASE("restarting a watcher inside its callback swaps the callback afterwards") {
    pulse::EventManager loop;
    Pipe p;
    pulse::IoWatcher w(loop);
    int first = 0, second = 0;
    // Not inside REQUIRE(...): Clang 3.4 reports the nested CHECK's
    // variables as shadowing the outer macro's.
    const std::error_code started = w.start(p.reader, pulse::IoEvents::Readable, [&](unsigned) {
        ++first;
        w.stop();
        CHECK(testutil::ok(w.start(p.reader, pulse::IoEvents::Readable, [&second](unsigned) { ++second; })));
    });
    REQUIRE(testutil::ok(started));
    p.write1();
    CHECK(runUntil(loop, [&] { return second >= 1; }));
    CHECK(first == 1);
}

TEST_CASE("start() errors") {
    Pipe p;
    std::unique_ptr<pulse::IoWatcher> orphan;
    {
        pulse::EventManager loop;
        pulse::IoWatcher w(loop);
        REQUIRE(testutil::ok(w.start(p.reader, pulse::IoEvents::Readable, [](unsigned) {})));
        CHECK((w.start(p.reader, pulse::IoEvents::Readable, [](unsigned) {}) == pulse::error::already_started));
        CHECK((w.modify(pulse::IoEvents::Readable | pulse::IoEvents::Writable) == std::error_code()));
        orphan.reset(new pulse::IoWatcher(loop));
    }
    // The loop is gone: the watcher is detached and safe to use and destroy.
    CHECK((orphan->start(p.reader, pulse::IoEvents::Readable, [](unsigned) {}) == pulse::error::no_event_manager));
    CHECK_FALSE(orphan->active());
}

#endif // !_WIN32
