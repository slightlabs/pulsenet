// A tour of the timer API (TM-01 .. TM-05), with no networking.
// Runs for about three seconds and exits when nothing is left to do.
//
//   timers
#include "pulsenet/pulsenet.h"

#include <chrono>
#include <cstdio>
#include <thread>

using std::chrono::milliseconds;

namespace {

const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();

void say(const char* what) {
    const long long ms = std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::printf("%5lld ms  %s\n", ms, what);
}

} // namespace

int main() {
    pulse::EventManagerOptions options;
    options.exitWhenIdle = true; // run() returns once no timer, watcher or task is left
    pulse::EventManager loop(options);

    // 1. One-shot.
    loop.runAfter(milliseconds(100), [] { say("one-shot after 100 ms"); });

    // 2. Repeating, cancelled from inside its own callback after 5 runs.
    int ticks = 0;
    pulse::TimerHandle every;
    every = loop.runEvery(milliseconds(200), [&] {
        say("every 200 ms");
        if (++ticks == 5) {
            every.cancel(); // safe inside the callback (TM-03)
            say("  ...cancelled after 5");
        }
    });

    // 3. FixedRate keeps to the schedule after a stall; FixedDelay would
    //    restart the interval from the late run instead (TM-02).
    int rateRuns = 0;
    pulse::TimerHandle rate;
    rate = loop.runEvery(
        milliseconds(300),
        [&] {
            ++rateRuns;
            say(rateRuns == 2 ? "fixed rate (stalling the loop 500 ms now)" : "fixed rate");
            if (rateRuns == 2) std::this_thread::sleep_for(milliseconds(500)); // never do this in real code
            if (rateRuns == 6) rate.cancel();
        },
        pulse::TimerMode::FixedRate);

    // 4. pulse::Timer owns its slot and can be restarted: here a watchdog
    //    that fires only if it is not "fed" for 400 ms.
    pulse::Timer watchdog(loop);
    watchdog.startAfter(milliseconds(400), [] { say("watchdog fired: not fed for 400 ms"); });
    int feeds = 0;
    pulse::TimerHandle feeder;
    feeder = loop.runEvery(milliseconds(250), [&] {
        say("feeding the watchdog");
        watchdog.restart(); // pushes the deadline out again
        if (++feeds == 4) feeder.cancel();
    });

    // 5. reschedule() changes the interval of a running timer.
    int slowRuns = 0;
    pulse::TimerHandle slow;
    slow = loop.runEvery(milliseconds(1000), [&] {
        say(slowRuns == 0 ? "1000 ms timer, now every 500 ms" : "500 ms timer");
        if (slowRuns++ == 0) slow.reschedule(milliseconds(500));
        if (slowRuns == 3) slow.cancel();
    });

    // 6. Another thread hands work to the loop with post() (EM-04).
    std::thread worker([&loop] {
        std::this_thread::sleep_for(milliseconds(150));
        loop.post([] { say("task posted from another thread"); });
    });

    loop.run();
    worker.join();
    say("no timers left; done");
    return 0;
}
