#include <doctest/doctest.h>

#include "pulsenet/event_manager.h"
#include "pulsenet/timer.h"

#include "test_util.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

using std::chrono::milliseconds;
using testutil::runUntil;

TEST_CASE("runAfter fires once, no earlier than its delay (TM-01)") {
    pulse::EventManager loop;
    int fired = 0;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    long long firedAtMs = -1;
    pulse::TimerHandle h = loop.runAfter(milliseconds(20), [&] {
        ++fired;
        firedAtMs = testutil::elapsedMs(start);
    });
    CHECK(h.active());
    CHECK(runUntil(loop, [&] { return fired == 1; }));
    CHECK(firedAtMs >= 20);
    CHECK_FALSE(h.active());
    loop.runOnce(milliseconds(30));
    CHECK(fired == 1);
    CHECK_FALSE(h.cancel());
}

TEST_CASE("timers fire in deadline order, ties in scheduling order (TM-05)") {
    pulse::EventManager loop;
    std::vector<int> order;
    loop.runAfter(milliseconds(30), [&order] { order.push_back(3); });
    loop.runAfter(milliseconds(10), [&order] { order.push_back(1); });
    loop.runAfter(milliseconds(20), [&order] { order.push_back(2); });
    for (int i = 10; i < 15; ++i) loop.runAfter(milliseconds(0), [&order, i] { order.push_back(i); });
    CHECK(runUntil(loop, [&] { return order.size() == 8; }));
    const int expected[] = {10, 11, 12, 13, 14, 1, 2, 3};
    for (std::size_t i = 0; i < 8; ++i) CHECK(order[i] == expected[i]);
}

TEST_CASE("a cancelled timer never fires (TM-03)") {
    pulse::EventManager loop;
    int fired = 0;
    pulse::TimerHandle h = loop.runAfter(milliseconds(10), [&fired] { ++fired; });
    CHECK(h.cancel());
    CHECK_FALSE(h.cancel());
    CHECK_FALSE(h.active());
    loop.runOnce(milliseconds(40));
    CHECK(fired == 0);
    CHECK(loop.activeHandles() == 0);
}

TEST_CASE("runEvery repeats until cancelled inside its own callback (TM-02, TM-03)") {
    pulse::EventManager loop;
    int fired = 0;
    pulse::TimerHandle h;
    h = loop.runEvery(milliseconds(2), [&] {
        if (++fired == 5) CHECK(h.cancel());
    });
    CHECK(runUntil(loop, [&] { return fired == 5; }));
    loop.runOnce(milliseconds(20));
    CHECK(fired == 5);
    CHECK_FALSE(h.active());
}

TEST_CASE("fixed-rate periodic timers fire too") {
    pulse::EventManager loop;
    int fired = 0;
    pulse::TimerHandle h = loop.runEvery(milliseconds(2), [&fired] { ++fired; }, pulse::TimerMode::FixedRate);
    CHECK(runUntil(loop, [&] { return fired >= 3; }));
    CHECK(h.cancel());
}

TEST_CASE("reschedule and restart re-arm a pending timer") {
    pulse::EventManager loop;
    int fired = 0;
    pulse::TimerHandle h = loop.runAfter(std::chrono::seconds(60), [&fired] { ++fired; });
    CHECK(h.reschedule(milliseconds(5)));
    CHECK(runUntil(loop, [&] { return fired == 1; }));
    CHECK_FALSE(h.restart()); // a fired one-shot handle is gone
}

TEST_CASE("pulse::Timer: destroying it cancels; it can restart after firing") {
    pulse::EventManager loop;
    int fired = 0;
    {
        pulse::Timer t(loop);
        t.startAfter(milliseconds(5), [&fired] { ++fired; });
        CHECK(t.active());
    }
    loop.runOnce(milliseconds(30));
    CHECK(fired == 0);

    pulse::Timer t(loop);
    CHECK_FALSE(t.restart()); // never started
    t.startAfter(milliseconds(2), [&fired] { ++fired; });
    CHECK(runUntil(loop, [&] { return fired == 1; }));
    CHECK_FALSE(t.active());
    CHECK(t.restart());
    CHECK(runUntil(loop, [&] { return fired == 2; }));
}

TEST_CASE("pulse::Timer may be destroyed or re-started inside its own callback (EM-10)") {
    pulse::EventManager loop;
    int fired = 0;
    std::unique_ptr<pulse::Timer> owned(new pulse::Timer(loop));
    owned->startEvery(milliseconds(1), [&] {
        ++fired;
        owned.reset(); // destroys the Timer whose callback is running
    });
    CHECK(runUntil(loop, [&] { return !owned; }));
    loop.runOnce(milliseconds(10));
    CHECK(fired == 1);

    pulse::Timer t(loop);
    int phase = 0;
    t.startAfter(milliseconds(1), [&] {
        phase = 1;
        t.startAfter(milliseconds(1), [&phase] { phase = 2; }); // replaces the running callback
    });
    CHECK(runUntil(loop, [&] { return phase == 2; }));
}

TEST_CASE("1000 timers with cancellations fire in deadline order (TM-06)") {
    pulse::EventManager loop;
    std::srand(12345);
    const int kTimers = 1000;
    typedef std::chrono::steady_clock Clock;
    std::vector<int> delays(kTimers);
    std::vector<Clock::time_point> before(kTimers + 1); // clock read around each runAfter()
    std::vector<pulse::TimerHandle> handles(kTimers);
    std::vector<int> firedOrder;
    std::vector<bool> cancelled(kTimers, false);

    for (std::size_t i = 0; i < static_cast<std::size_t>(kTimers); ++i) {
        delays[i] = std::rand() % 40;
        const int id = static_cast<int>(i);
        before[i] = Clock::now();
        handles[i] = loop.runAfter(milliseconds(delays[i]), [&firedOrder, id] { firedOrder.push_back(id); });
    }
    before[kTimers] = Clock::now();

    int expectedFires = 0;
    for (std::size_t i = 0; i < static_cast<std::size_t>(kTimers); ++i) {
        if (i % 3 == 0) {
            CHECK(handles[i].cancel());
            cancelled[i] = true;
        } else {
            ++expectedFires;
        }
    }
    CHECK(loop.activeHandles() == static_cast<std::size_t>(expectedFires));
    CHECK(runUntil(loop, [&] { return static_cast<int>(firedOrder.size()) == expectedFires; }));

    // Timer i's deadline lies in [before[i] + delay, before[i+1] + delay].
    // If p fired before i, p's earliest possible deadline cannot be later
    // than i's latest possible one (ties fire in scheduling order).
    int outOfOrder = 0;
    for (std::size_t k = 0; k < firedOrder.size(); ++k) {
        const std::size_t i = static_cast<std::size_t>(firedOrder[k]);
        CHECK_FALSE(cancelled[i]);
        if (k == 0) continue;
        const std::size_t p = static_cast<std::size_t>(firedOrder[k - 1]);
        const Clock::time_point pEarliest = before[p] + milliseconds(delays[p]);
        const Clock::time_point iLatest = before[i + 1] + milliseconds(delays[i]);
        if (pEarliest > iLatest) ++outOfOrder;
    }
    CHECK(outOfOrder == 0);
}

TEST_CASE("pulse::Timer reschedule changes the interval; not before start") {
    pulse::EventManager loop;
    pulse::Timer t(loop);
    CHECK_FALSE(t.reschedule(std::chrono::milliseconds(5)));
    CHECK_FALSE(t.restart());
    int fired = 0;
    t.startAfter(std::chrono::seconds(10), [&] { ++fired; });
    CHECK(t.reschedule(std::chrono::milliseconds(5)));
    CHECK(testutil::runUntil(loop, [&] { return fired == 1; }, std::chrono::milliseconds(1000)));
}

TEST_CASE("a deadline that moves later, then earlier, is kept (PF-06)") {
    using std::chrono::milliseconds;
    pulse::EventManager loop;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    long long firedAt = -1;
    pulse::Timer timer(loop);
    timer.startAfter(milliseconds(20), [&] {
        firedAt = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - start).count();
    });
    loop.runOnce(milliseconds(1)); // the backend now waits for a deadline of 20 ms or less

    // With epoll one runOnce() lasts until the deadline in force. Elsewhere the
    // system's wait may end a little early, and the loop just waits again.
    const bool exact = std::string(loop.backendName()) == "epoll";

    SUBCASE("later: one runOnce() waits for the new deadline, not the old one") {
        timer.reschedule(milliseconds(80));
        const bool ran = loop.runOnce(milliseconds(2000));
        if (exact) CHECK(ran);
        CHECK(runUntil(loop, [&] { return firedAt >= 0; }));
        CHECK(firedAt >= 80);
        CHECK(firedAt < 1000);
    }
    SUBCASE("cancelled: runOnce() waits out its own timeout") {
        timer.cancel();
        CHECK_FALSE(loop.runOnce(milliseconds(60)));
        if (exact) CHECK(std::chrono::steady_clock::now() - start >= milliseconds(60));
        CHECK(firedAt == -1);
    }
    SUBCASE("later, then an earlier timer") {
        timer.reschedule(milliseconds(500));
        bool early = false;
        loop.runAfter(milliseconds(40), [&] { early = true; });
        const bool ran = loop.runOnce(milliseconds(2000));
        if (exact) CHECK(ran);
        CHECK(runUntil(loop, [&] { return early; }));
        CHECK(firedAt == -1);
    }
}
