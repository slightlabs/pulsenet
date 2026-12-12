#include <doctest/doctest.h>

#include "pulsenet/buffer.h"

#include <string>
#include <utility>

using pulse::Buffer;

TEST_CASE("Buffer append, retrieve and growth (CC-04)") {
    Buffer b(16);
    CHECK(b.empty());
    CHECK(b.prependable() == Buffer::kPrepend);

    b.append("hello ");
    b.append(std::string("world"));
    CHECK(b.readable() == 11);
    CHECK(b.view() == pulse::ByteView("hello world"));

    b.retrieve(6);
    CHECK(b.view() == pulse::ByteView("world"));

    std::string big(10000, 'x');
    b.append(big);
    CHECK(b.readable() == 10005);
    CHECK(b.retrieveAsString(5) == "world");
    CHECK(b.retrieveAllAsString() == big);
    CHECK(b.empty());

    b.retrieve(100); // more than readable: empties, no crash
    CHECK(b.empty());
}

TEST_CASE("Buffer reuses space before growing") {
    Buffer b(64);
    const std::size_t cap = b.capacity();
    for (int i = 0; i < 100; ++i) {
        b.append(std::string(40, 'a'));
        b.retrieve(40);
    }
    CHECK(b.capacity() == cap);
}

TEST_CASE("Buffer network-order integers, prepend and find") {
    Buffer b;
    b.appendUInt8(0x01);
    b.appendUInt16(0x0203);
    b.appendUInt32(0x04050607u);
    b.appendUInt64(0x08090a0b0c0d0e0fULL);
    CHECK(b.readable() == 15);
    CHECK(static_cast<unsigned char>(b.peek()[1]) == 0x02); // big-endian
    CHECK(b.readUInt8() == 0x01);
    CHECK(b.readUInt16() == 0x0203);
    CHECK(b.peekUInt32() == 0x04050607u);
    CHECK(b.readUInt32() == 0x04050607u);
    CHECK(b.readUInt64() == 0x08090a0b0c0d0e0fULL);
    CHECK(b.empty());

    b.append("body");
    const unsigned char header[4] = {0, 0, 0, 4};
    CHECK(b.prepend(header, 4));
    CHECK(b.readUInt32() == 4);
    CHECK(b.view() == pulse::ByteView("body"));
    char tooBig[64] = {0};
    CHECK_FALSE(b.prepend(tooBig, sizeof tooBig));

    b.retrieveAll();
    b.append("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    CHECK(b.find("\r\n") == 14);
    CHECK(b.find("\r\n", 15) == 23);
    CHECK(b.find("\r\n\r\n") == 23);
    CHECK(b.find("nope") == Buffer::npos);
}

TEST_CASE("Buffer copy, move, unwrite and shrink") {
    Buffer a;
    a.append("abcdef");
    Buffer copy(a);
    CHECK(copy.view() == pulse::ByteView("abcdef"));

    Buffer moved(std::move(a));
    CHECK(moved.view() == pulse::ByteView("abcdef"));
    CHECK(a.empty());
    a.append("reuse after move");
    CHECK(a.view() == pulse::ByteView("reuse after move"));

    moved.unwrite(2);
    CHECK(moved.view() == pulse::ByteView("abcd"));

    Buffer big(1 << 16);
    big.append("xy");
    big.shrink();
    CHECK(big.capacity() < 64);
    CHECK(big.view() == pulse::ByteView("xy"));

    Buffer direct;
    direct.ensureWritable(3);
    direct.beginWrite()[0] = 'a';
    direct.beginWrite()[1] = 'b';
    direct.hasWritten(2);
    CHECK(direct.view() == pulse::ByteView("ab"));
}

TEST_CASE("Buffer self-assignment and assignment over existing data") {
    pulse::Buffer a, b;
    a.append(pulse::ByteView("alpha"));
    b.append(pulse::ByteView("beta"));
    pulse::Buffer& ra = a;
    a = ra; // copy self-assignment
    CHECK(a.retrieveAllAsString() == "alpha");
    a.append(pulse::ByteView("gamma"));
    b = a;  // copy over data
    CHECK(b.retrieveAllAsString() == "gamma");
    a = std::move(ra); // move self-assignment keeps the data
    CHECK(a.readable() == 5);
    b.append(pulse::ByteView("delta"));
    b = std::move(a); // move over data
    CHECK(b.retrieveAllAsString() == "gamma");
    CHECK(a.readable() == 0);
}
