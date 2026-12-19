// Test seam for UdpSocket. Not installed; used by tests/test_udp.cpp.
#pragma once

namespace pulse {
class UdpSocket;
namespace detail {

struct UdpAccess {
    // The next `count` send system calls on `socket` report would-block, and
    // the socket then reports writable on the next loop iteration. Linux
    // loopback never blocks a UDP send, so tests need this to reach the
    // send queue.
    static void blockSends(UdpSocket& socket, int count);
    // The next `count` receive calls on `socket` fail.
    static void failReads(UdpSocket& socket, int count);
};

} // namespace detail
} // namespace pulse
