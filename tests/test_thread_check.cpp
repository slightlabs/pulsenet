// CC-01: calling a handle's method from a thread other than its loop's
// asserts in debug builds. Checked in a forked child, which must abort.
#include "pulsenet/pulsenet.h"

#include "doctest/doctest.h"
#include "test_util.h"

#if !defined(NDEBUG) && !defined(_WIN32)

#  if defined(__SANITIZE_THREAD__)
#    define PULSE_TEST_TSAN 1
#  elif defined(__has_feature)
#    if __has_feature(thread_sanitizer)
#      define PULSE_TEST_TSAN 1
#    endif
#  endif

#  if !defined(PULSE_TEST_TSAN) // TSan does not support fork() after threads

#    include <fcntl.h>
#    include <signal.h>
#    include <sys/wait.h>
#    include <unistd.h>

#    include <cstdio>
#    include <functional>
#    include <thread>

using testutil::ok;

namespace {

// Runs `call` on a new thread in a forked child; true if the child aborted.
bool abortsOnOtherThread(const std::function<void()>& call) {
    std::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::signal(SIGABRT, SIG_DFL); // doctest's crash handler would report it
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) { // hide the assert message
            ::dup2(devnull, 1);
            ::dup2(devnull, 2);
        }
        std::thread t(call);
        t.join();
        ::_exit(0);
    }
    int status = 0;
    if (pid < 0 || ::waitpid(pid, &status, 0) != pid) return false;
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

} // namespace

TEST_CASE("handles assert when used from another thread (CC-01)") {
    pulse::EventManager loop;

    pulse::UdpSocket udp(loop);
    REQUIRE(ok(udp.bind(pulse::Endpoint("127.0.0.1", 0))));
    CHECK(abortsOnOtherThread([&] { udp.close(); }));

    pulse::TcpServer server(loop, pulse::Endpoint("127.0.0.1", 0));
    REQUIRE(ok(server.start()));
    CHECK(abortsOnOtherThread([&] { server.stop(); }));

    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
    CHECK(abortsOnOtherThread([&] { client.connect(); }));

    pulse::TcpConnectionPtr accepted;
    server.onAccept([&](const pulse::TcpConnectionPtr& c) {
        accepted = c;
        return true;
    });
    client.connect();
    REQUIRE(testutil::runUntil(loop, [&] { return accepted && client.connected(); }));
    CHECK(abortsOnOtherThread([&] { accepted->send(pulse::ByteView("x", 1)); }));
    // sendFromAnyThread() is the exception.
    CHECK_FALSE(abortsOnOtherThread([&] { accepted->sendFromAnyThread("x"); }));

    // The same calls on the loop thread are fine.
    CHECK(ok(accepted->send(pulse::ByteView("x", 1))));
    client.disconnect();
    server.stop();
    udp.close();
}

#  endif
#endif
