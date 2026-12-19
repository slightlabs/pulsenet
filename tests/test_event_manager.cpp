#include <doctest/doctest.h>

#include "pulsenet/error.h"
#include "pulsenet/event_manager.h"

#include "test_util.h"

#include <atomic>
#include <chrono>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

using testutil::runUntil;

TEST_CASE("one EventManager per thread (EM-01)") {
    CHECK(pulse::EventManager::current() == nullptr);
    {
        pulse::EventManager loop;
        CHECK(pulse::EventManager::current() == &loop);
        CHECK(loop.isInLoopThread());
#if defined(PULSE_TEST_BACKEND_poll)
        CHECK(std::string(loop.backendName()) == "poll");
#elif defined(__linux__)
        CHECK(std::string(loop.backendName()) == "epoll");
#elif defined(_WIN32)
        CHECK(std::string(loop.backendName()) == "afd");
#else
        CHECK(std::string(loop.backendName()) == "kqueue");
#endif

        bool threw = false;
        try {
            pulse::EventManager second;
        } catch (const std::system_error& e) {
            threw = true;
            CHECK((e.code() == pulse::error::loop_already_exists));
        }
        CHECK(threw);

        // Another thread can have its own loop.
        bool otherOk = false;
        std::thread t([&otherOk] {
            pulse::EventManager other;
            otherOk = pulse::EventManager::current() == &other;
        });
        t.join();
        CHECK(otherOk);
    }
    CHECK(pulse::EventManager::current() == nullptr);
}

TEST_CASE("posted tasks run in FIFO order on the loop thread (EM-05)") {
    pulse::EventManager loop;
    std::vector<int> order;
    for (int i = 0; i < 5; ++i) loop.post([&order, i] { order.push_back(i); });
    CHECK(loop.activeHandles() == 5);
    CHECK(loop.runOnce());
    REQUIRE(order.size() == 5);
    for (int i = 0; i < 5; ++i) CHECK(order[static_cast<std::size_t>(i)] == i);
    CHECK(loop.activeHandles() == 0);
}

TEST_CASE("tasks posted by a task run in the next iteration") {
    pulse::EventManager loop;
    int a = 0, b = 0;
    loop.post([&] {
        ++a;
        loop.post([&b] { ++b; });
    });
    loop.runOnce();
    CHECK(a == 1);
    CHECK(b == 0);
    loop.runOnce();
    CHECK(b == 1);
}

TEST_CASE("post() from another thread wakes a blocked run() (EM-04, EM-05)") {
    pulse::EventManager loop;
    std::thread::id ranOn;
    std::thread producer([&loop, &ranOn] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        loop.post([&loop, &ranOn] {
            ranOn = std::this_thread::get_id();
            loop.stop();
        });
    });
    loop.run(); // blocks until the posted task stops it
    producer.join();
    CHECK(ranOn == std::this_thread::get_id());
}

TEST_CASE("stop() from another thread ends run()") {
    pulse::EventManager loop;
    std::thread stopper([&loop] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        loop.stop();
    });
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    loop.run();
    stopper.join();
    CHECK(testutil::elapsedMs(start) < 2000);
}

TEST_CASE("dispatch() runs inline on the loop thread and posts from others (EM-06)") {
    pulse::EventManager loop;
    int inlineRuns = 0;
    loop.dispatch([&inlineRuns] { ++inlineRuns; });
    CHECK(inlineRuns == 1);

    std::atomic<int> remote(0);
    std::thread t([&] { loop.dispatch([&remote] { ++remote; }); });
    t.join();
    CHECK(remote.load() == 0);
    CHECK(runUntil(loop, [&] { return remote.load() == 1; }));
}

TEST_CASE("runOnce() waits at most its timeout when idle (EM-03)") {
    pulse::EventManager loop;
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    CHECK_FALSE(loop.runOnce(std::chrono::milliseconds(30)));
    const long long ms = testutil::elapsedMs(start);
    CHECK(ms >= 25);
    CHECK(ms < 1000);
}

TEST_CASE("exitWhenIdle: run() returns once nothing is left (EM-02)") {
    pulse::EventManagerOptions options;
    options.exitWhenIdle = true;
    pulse::EventManager loop(options);
    int fired = 0;
    loop.runAfter(std::chrono::milliseconds(10), [&fired] { ++fired; });
    loop.post([&fired] { ++fired; });
    loop.run();
    CHECK(fired == 2);
}

TEST_CASE("exceptions from callbacks reach the handler and the loop continues (CC-08)") {
    pulse::EventManager loop;
    std::string caught;
    loop.setUnhandledExceptionHandler([&caught](std::exception_ptr ep) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            caught = e.what();
        }
    });
    int after = 0;
    loop.post([] { throw std::runtime_error("boom"); });
    loop.post([&after] { ++after; });
    loop.runOnce();
    CHECK(caught == "boom");
    CHECK(after == 1);
}

TEST_CASE("many producers: every post() runs exactly once (PF-04)") {
    pulse::EventManager loop;
    // static: MSVC 2015 would need a const local captured explicitly, and
    // Clang warns about that capture as unneeded.
    static const int kThreads = 4;
    static const int kPerThread = 20000;
    long long sum = 0;
    int count = 0;

    std::vector<std::thread> producers;
    for (int t = 0; t < kThreads; ++t) {
        producers.push_back(std::thread([&loop, &sum, &count, t] {
            for (int i = 0; i < kPerThread; ++i) {
                const int value = t * kPerThread + i;
                loop.post([&sum, &count, value] {
                    sum += value;
                    ++count;
                });
            }
        }));
    }
    const bool done = runUntil(loop, [&] { return count == kThreads * kPerThread; }, std::chrono::milliseconds(20000));
    for (std::size_t i = 0; i < producers.size(); ++i) producers[i].join();

    CHECK(done);
    const long long n = static_cast<long long>(kThreads) * kPerThread;
    CHECK(count == kThreads * kPerThread);
    CHECK(sum == n * (n - 1) / 2);
}

TEST_CASE("tasks posted by the loop and by other threads keep their order (EM-05)") {
    pulse::EventManager loop;
    std::vector<int> local;
    std::vector<int> remote;
    int next = 0;
    // Enough rounds to reuse queue nodes freed by both kinds of push.
    std::thread other([&] {
        for (int i = 0; i < 5000; ++i) loop.post([&remote, i] { remote.push_back(i); });
    });
    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    while ((local.size() < 5000 || remote.size() < 5000) &&
           std::chrono::steady_clock::now() - start < std::chrono::seconds(10)) {
        for (int i = 0; i < 7 && next < 5000; ++i, ++next) {
            const int n = next;
            loop.post([&local, n] { local.push_back(n); });
        }
        loop.runOnce(std::chrono::milliseconds(1));
    }
    other.join();
    REQUIRE(local.size() == 5000);
    REQUIRE(remote.size() == 5000);
    bool ordered = true;
    for (int i = 0; i < 5000; ++i)
        ordered = ordered && local[static_cast<std::size_t>(i)] == i && remote[static_cast<std::size_t>(i)] == i;
    CHECK(ordered);
}
