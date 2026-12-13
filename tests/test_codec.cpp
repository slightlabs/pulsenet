// Framing codecs (CC-05): unit tests on Buffers, then framed() over TCP.
#include <doctest/doctest.h>

#include "pulsenet/codec.h"
#include "pulsenet/error.h"
#include "pulsenet/event_manager.h"
#include "pulsenet/tcp_client.h"
#include "pulsenet/tcp_server.h"

#include "test_util.h"

#include <string>
#include <vector>

using std::chrono::milliseconds;
using testutil::ok;
using testutil::runUntil;

namespace {

std::string str(pulse::ByteView v) { return std::string(reinterpret_cast<const char*>(v.data()), v.size()); }

std::string bytes(const pulse::Buffer& b) { return std::string(b.peek(), b.readable()); }

// Decode everything currently decodable.
template <class Codec> std::vector<std::string> drain(const Codec& codec, pulse::Buffer& in, std::error_code& ec) {
    std::vector<std::string> out;
    pulse::ByteView f;
    while (codec.next(in, f, ec)) out.push_back(str(f));
    return out;
}

// Feed `wire` one byte at a time; collect frames as they complete.
template <class Codec>
std::vector<std::string> trickle(const Codec& codec, const std::string& wire, std::error_code& ec) {
    pulse::Buffer in;
    std::vector<std::string> out;
    for (std::size_t i = 0; i < wire.size(); ++i) {
        in.append(&wire[i], 1);
        std::vector<std::string> got = drain(codec, in, ec);
        out.insert(out.end(), got.begin(), got.end());
        if (ec) break;
    }
    return out;
}

const pulse::Endpoint kLoopback("127.0.0.1", 0);

} // namespace

TEST_CASE("length prefix: header layout for every size and byte order (CC-05)") {
    const std::string payload = "hello";
    const std::string expect[4][2] = {
        {std::string("\x05", 1), std::string("\x05", 1)},
        {std::string("\x00\x05", 2), std::string("\x05\x00", 2)},
        {std::string("\x00\x00\x00\x05", 4), std::string("\x05\x00\x00\x00", 4)},
        {std::string("\x00\x00\x00\x00\x00\x00\x00\x05", 8), std::string("\x05\x00\x00\x00\x00\x00\x00\x00", 8)},
    };
    const int sizes[] = {1, 2, 4, 8};
    for (int i = 0; i < 4; ++i) {
        for (int o = 0; o < 2; ++o) {
            CAPTURE(sizes[i]);
            CAPTURE(o);
            const pulse::LengthPrefixCodec codec(sizes[i],
                                                 o == 0 ? pulse::ByteOrder::BigEndian : pulse::ByteOrder::LittleEndian);
            pulse::Buffer out;
            REQUIRE(ok(codec.encode(payload, out)));
            CHECK(bytes(out) == expect[i][o] + payload);

            std::error_code ec;
            std::vector<std::string> frames = drain(codec, out, ec);
            CHECK(ok(ec));
            REQUIRE(frames.size() == 1);
            CHECK(frames[0] == payload);
            CHECK(out.empty());
        }
    }
}

TEST_CASE("length prefix: partial frames, several per read, empty payloads") {
    const pulse::LengthPrefixCodec codec; // 4-byte big endian
    pulse::Buffer wire;
    const char* msgs[] = {"one", "", "three", "a longer fourth message"};
    for (int i = 0; i < 4; ++i) REQUIRE(ok(codec.encode(msgs[i], wire)));
    const std::string all = bytes(wire);

    std::error_code ec;
    std::vector<std::string> frames = trickle(codec, all, ec);
    CHECK(ok(ec));
    REQUIRE(frames.size() == 4);
    for (int i = 0; i < 4; ++i) CHECK(frames[i] == msgs[i]);

    // All at once; then a trailing partial frame waits.
    pulse::Buffer in;
    in.append(all.data(), all.size());
    in.append(all.data(), 6); // header + 2 bytes of "one"
    frames = drain(codec, in, ec);
    CHECK(ok(ec));
    CHECK(frames.size() == 4);
    CHECK(in.readable() == 6);
}

TEST_CASE("length prefix: frame views stay valid while the buffer is untouched") {
    const pulse::LengthPrefixCodec codec(2);
    pulse::Buffer in;
    codec.encode("first", in);
    codec.encode("second", in);
    pulse::ByteView a, b;
    std::error_code ec;
    REQUIRE(codec.next(in, a, ec));
    REQUIRE(codec.next(in, b, ec)); // the buffer is now empty, but not overwritten
    CHECK(str(a) == "first");
    CHECK(str(b) == "second");
}

TEST_CASE("length prefix: length that includes the header") {
    pulse::LengthPrefixOptions o;
    o.lengthSize = 2;
    o.lengthIncludesHeader = true;
    const pulse::LengthPrefixCodec codec(o);
    pulse::Buffer out;
    REQUIRE(ok(codec.encode("abc", out)));
    CHECK(bytes(out) == std::string("\x00\x05"
                                    "abc",
                                    5));
    std::error_code ec;
    CHECK(drain(codec, out, ec) == std::vector<std::string>(1, "abc"));

    // A length smaller than the header itself is malformed.
    pulse::Buffer bad;
    bad.append("\x00\x01", 2);
    pulse::ByteView f;
    CHECK_FALSE(codec.next(bad, f, ec));
    CHECK(ec == make_error_code(pulse::error::invalid_frame));
}

TEST_CASE("length prefix: size limits on both sides") {
    pulse::LengthPrefixOptions o;
    o.maxFrameSize = 10;
    const pulse::LengthPrefixCodec codec(o);
    pulse::Buffer out;
    CHECK(ok(codec.encode(std::string(10, 'x'), out)));
    CHECK(codec.encode(std::string(11, 'x'), out) == make_error_code(pulse::error::frame_too_large));

    // A header announcing too much fails at once, before the payload arrives.
    pulse::Buffer in;
    in.append("\x00\x00\x00\x0b", 4);
    pulse::ByteView f;
    std::error_code ec;
    CHECK_FALSE(codec.next(in, f, ec));
    CHECK(ec == make_error_code(pulse::error::frame_too_large));

    // The length field's own range: 255 bytes fit in one byte, 256 do not.
    const pulse::LengthPrefixCodec one(1);
    CHECK(ok(one.encode(std::string(255, 'y'), out)));
    CHECK(one.encode(std::string(256, 'y'), out) == make_error_code(pulse::error::frame_too_large));
    pulse::LengthPrefixOptions inc;
    inc.lengthSize = 1;
    inc.lengthIncludesHeader = true;
    CHECK(pulse::LengthPrefixCodec(inc).encode(std::string(255, 'y'), out) ==
          make_error_code(pulse::error::frame_too_large));
}

TEST_CASE("delimiter: frames, a split multi-byte delimiter, empty frames") {
    const pulse::DelimiterCodec codec("\r\n");
    std::error_code ec;
    std::vector<std::string> frames = trickle(codec, "alpha\r\n\r\nbeta\r\ngam", ec);
    CHECK(ok(ec));
    REQUIRE(frames.size() == 3);
    CHECK(frames[0] == "alpha");
    CHECK(frames[1] == "");
    CHECK(frames[2] == "beta");

    pulse::Buffer out;
    REQUIRE(ok(codec.encode("x", out)));
    CHECK(bytes(out) == "x\r\n");
    CHECK(codec.encode("no\r\nway", out) == make_error_code(pulse::error::invalid_frame));
}

TEST_CASE("delimiter: text lines with LF or CRLF") {
    const pulse::DelimiterCodec lf = pulse::DelimiterCodec::lines();
    std::error_code ec;
    std::vector<std::string> frames = trickle(lf, "unix\nwindows\r\n\r\nend\n", ec);
    REQUIRE(frames.size() == 4);
    CHECK(frames[0] == "unix");
    CHECK(frames[1] == "windows");
    CHECK(frames[2] == "");
    CHECK(frames[3] == "end");

    pulse::Buffer out;
    lf.encode("a", out);
    pulse::DelimiterCodec::lines(100, true).encode("b", out);
    CHECK(bytes(out) == "a\nb\r\n");
    CHECK(lf.encode("two\nlines", out) == make_error_code(pulse::error::invalid_frame));
}

TEST_CASE("delimiter: overlong frames are rejected as soon as they cannot fit") {
    const pulse::DelimiterCodec codec("\n", 4);
    pulse::Buffer in;
    pulse::ByteView f;
    std::error_code ec;

    in.append("abcd", 4); // could still be a 4-byte frame
    CHECK_FALSE(codec.next(in, f, ec));
    CHECK(ok(ec));
    in.append("\n", 1);
    REQUIRE(codec.next(in, f, ec));
    CHECK(str(f) == "abcd");

    in.append("abcde", 5); // 5 bytes and no delimiter: too long already
    CHECK_FALSE(codec.next(in, f, ec));
    CHECK(ec == make_error_code(pulse::error::frame_too_large));

    pulse::Buffer late;
    late.append("abcdef\n", 7); // delimiter present, but past the limit
    CHECK_FALSE(codec.next(late, f, ec));
    CHECK(ec == make_error_code(pulse::error::frame_too_large));

    pulse::Buffer out;
    CHECK(codec.encode("abcde", out) == make_error_code(pulse::error::frame_too_large));
}

TEST_CASE("fixed size: partial and repeated frames") {
    const pulse::FixedSizeCodec codec(3);
    CHECK(codec.frameSize() == 3);
    std::error_code ec;
    std::vector<std::string> frames = trickle(codec, "abcdefgh", ec);
    REQUIRE(frames.size() == 2);
    CHECK(frames[0] == "abc");
    CHECK(frames[1] == "def");

    pulse::Buffer out;
    CHECK(ok(codec.encode("xyz", out)));
    CHECK(codec.encode("xy", out) == make_error_code(pulse::error::invalid_frame));
    CHECK(bytes(out) == "xyz");
}

// ---------------------------------------------------------------------------
// Over TCP
// ---------------------------------------------------------------------------

TEST_CASE("framed(): length-prefixed echo over TCP, however the bytes are split") {
    pulse::EventManager loop;
    const pulse::LengthPrefixCodec codec;
    pulse::TcpServer server(loop, kLoopback);
    server.onData(pulse::framed(
        codec, [codec](const pulse::TcpConnectionPtr& c, pulse::ByteView msg) { CHECK(ok(codec.send(*c, msg))); }));
    REQUIRE(ok(server.start()));

    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
    std::vector<std::string> echoed;
    client.onData(
        pulse::framed(codec, [&](const pulse::TcpConnectionPtr&, pulse::ByteView msg) { echoed.push_back(str(msg)); }));
    client.connect();
    REQUIRE(runUntil(loop, [&] { return client.connected(); }));
    pulse::TcpConnectionPtr c = client.connection();

    // Many frames in one write.
    pulse::Buffer batch;
    std::vector<std::string> sent;
    for (int i = 0; i < 100; ++i) {
        sent.push_back("message " + std::to_string(i) + std::string(static_cast<std::size_t>(i * 37), '.'));
        codec.encode(sent.back(), batch);
    }
    c->send(batch);
    // One frame dribbled out a byte at a time.
    pulse::Buffer slow;
    sent.push_back("slow");
    codec.encode(sent.back(), slow);
    const std::string s = bytes(slow);
    for (std::size_t i = 0; i < s.size(); ++i) {
        c->send(pulse::ByteView(&s[i], 1));
        for (int k = 0; k < 3; ++k) loop.runOnce(milliseconds(1));
    }
    // A large frame.
    sent.push_back(std::string(3 * 1024 * 1024, 'L'));
    codec.send(*c, sent.back());

    CHECK(runUntil(loop, [&] { return echoed.size() == sent.size(); }, milliseconds(10000)));
    CHECK(echoed == sent);
}

TEST_CASE("framed(): pausing between frames, then resuming, delivers the rest") {
    pulse::EventManager loop;
    const pulse::DelimiterCodec codec = pulse::DelimiterCodec::lines();
    pulse::TcpServer server(loop, kLoopback);
    std::vector<std::string> got;
    pulse::TcpConnectionPtr serverSide;
    server.onData(pulse::framed(codec, [&](const pulse::TcpConnectionPtr& c, pulse::ByteView line) {
        got.push_back(str(line));
        serverSide = c;
        c->pauseRead(); // one line at a time
    }));
    REQUIRE(ok(server.start()));

    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
    client.onConnect([](const pulse::TcpConnectionPtr& c) { c->send(pulse::ByteView("a\nb\nc\n")); });
    client.connect();
    REQUIRE(runUntil(loop, [&] { return got.size() == 1; }));
    for (int i = 0; i < 10; ++i) loop.runOnce(milliseconds(2));
    CHECK(got.size() == 1); // paused: the other lines wait in the buffer

    // No new bytes arrive; resuming must still deliver the buffered lines.
    serverSide->resumeRead();
    CHECK(got.size() == 1); // never from inside resumeRead()
    CHECK(runUntil(loop, [&] { return got.size() == 2; }));
    serverSide->resumeRead();
    CHECK(runUntil(loop, [&] { return got.size() == 3; }));
    CHECK(got == std::vector<std::string>{"a", "b", "c"});
}

TEST_CASE("framed(): a malformed stream aborts the connection, or goes to onError") {
    pulse::EventManager loop;
    pulse::LengthPrefixOptions o;
    o.maxFrameSize = 16;
    const pulse::LengthPrefixCodec codec(o);
    int frames = 0;

    SUBCASE("default: abort") {
        pulse::TcpServer server(loop, kLoopback);
        server.onData(pulse::framed(codec, [&](const pulse::TcpConnectionPtr&, pulse::ByteView) { ++frames; }));
        REQUIRE(ok(server.start()));
        pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
        std::error_code closedWith;
        bool closed = false;
        client.onClose([&](const pulse::TcpConnectionPtr&, std::error_code ec) {
            closed = true;
            closedWith = ec;
        });
        client.onConnect([&](const pulse::TcpConnectionPtr& c) {
            codec.send(*c, "fine");
            c->send(pulse::ByteView("\x00\x00\x10\x00", 4)); // announces 4096 bytes
        });
        client.connect();
        CHECK(runUntil(loop, [&] { return closed; }));
        CHECK(frames == 1);
        CHECK(closedWith == pulse::errc::connection_reset);
    }
    SUBCASE("onError decides") {
        pulse::TcpServer server(loop, kLoopback);
        std::error_code reported;
        server.onData(pulse::framed(
            codec, [&](const pulse::TcpConnectionPtr&, pulse::ByteView) { ++frames; },
            [&](const pulse::TcpConnectionPtr& c, std::error_code ec) {
                reported = ec;
                codec.send(*c, "bye");
                c->shutdown();
            }));
        REQUIRE(ok(server.start()));
        pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
        std::vector<std::string> replies;
        client.onData(pulse::framed(
            codec, [&](const pulse::TcpConnectionPtr&, pulse::ByteView m) { replies.push_back(str(m)); }));
        client.onConnect([](const pulse::TcpConnectionPtr& c) { c->send(pulse::ByteView("\xff\xff\xff\xff", 4)); });
        client.connect();
        CHECK(runUntil(loop, [&] { return replies.size() == 1; }));
        CHECK(replies[0] == "bye");
        CHECK(reported == make_error_code(pulse::error::frame_too_large));
        CHECK(frames == 0);
    }
}

TEST_CASE("resumeRead redelivers bytes a plain onData handler left behind") {
    pulse::EventManager loop;
    pulse::TcpServer server(loop, kLoopback);
    std::string seen;
    pulse::TcpConnectionPtr conn;
    int calls = 0;
    server.onData([&](const pulse::TcpConnectionPtr& c, pulse::Buffer& in) {
        ++calls;
        conn = c;
        seen += std::string(in.peek(), 1); // take one byte, leave the rest
        in.retrieve(1);
        c->pauseRead();
    });
    REQUIRE(ok(server.start()));
    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
    client.onConnect([](const pulse::TcpConnectionPtr& c) { c->send(pulse::ByteView("xyz")); });
    client.connect();
    REQUIRE(runUntil(loop, [&] { return calls == 1; }));
    for (int i = 0; i < 2; ++i) {
        conn->resumeRead();
        CHECK(runUntil(loop, [&] { return calls == i + 2; }));
    }
    CHECK(seen == "xyz");
    // Nothing left: resuming reads the socket as usual and calls nothing.
    conn->resumeRead();
    for (int i = 0; i < 5; ++i) loop.runOnce(milliseconds(2));
    CHECK(calls == 3);
}

TEST_CASE("framed(): fixed-size requests, line replies") {
    pulse::EventManager loop;
    const pulse::FixedSizeCodec request(4);
    const pulse::DelimiterCodec reply = pulse::DelimiterCodec::lines(64, true);
    pulse::TcpServer server(loop, kLoopback);
    server.onData(pulse::framed(request, [reply](const pulse::TcpConnectionPtr& c, pulse::ByteView r) {
        CHECK(ok(reply.send(*c, "got " + str(r))));
        CHECK(reply.send(*c, "bad\r\nreply") == make_error_code(pulse::error::invalid_frame));
    }));
    REQUIRE(ok(server.start()));

    pulse::TcpClient client(loop, pulse::Endpoint("127.0.0.1", server.localEndpoint().port()));
    std::vector<std::string> lines;
    client.onData(
        pulse::framed(reply, [&](const pulse::TcpConnectionPtr&, pulse::ByteView l) { lines.push_back(str(l)); }));
    client.onConnect([request](const pulse::TcpConnectionPtr& c) {
        CHECK(ok(request.send(*c, "abcd")));
        CHECK(ok(request.send(*c, "wxyz")));
        CHECK(request.send(*c, "toolong") == make_error_code(pulse::error::invalid_frame));
    });
    client.connect();
    CHECK(runUntil(loop, [&] { return lines.size() == 2; }));
    CHECK(lines == std::vector<std::string>{"got abcd", "got wxyz"});
}
