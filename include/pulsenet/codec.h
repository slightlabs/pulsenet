// Message framing over TCP's byte stream (CC-05).
//
// Three codecs, all small values with the same interface:
//
//   LengthPrefixCodec  a 1, 2, 4 or 8 byte length (big or little endian), then the payload
//   DelimiterCodec     frames end with a delimiter such as "\n" or "\r\n"
//   FixedSizeCodec     every frame has the same size
//
//   bool next(Buffer& in, ByteView& frame, std::error_code& ec) const;
//       Take one complete frame from the front of `in`. True: `frame` views
//       the payload, which stays valid until `in` is next written to (the
//       whole onData callback, in practice). False with `ec` clear: wait for
//       more bytes. False with `ec` set: the stream is malformed
//       (frame_too_large, invalid_frame) and cannot be resynchronised.
//   std::error_code encode(ByteView payload, Buffer& out) const;
//   std::error_code send(TcpConnection& conn, ByteView payload) const;
//       Frame a payload into a Buffer, or send it as one scatter write
//       (header and payload are not copied together).
//
// Codecs hold only their settings: one codec may serve every connection,
// on any thread. pulse::framed() turns one into an onData callback:
//
//   pulse::LengthPrefixCodec codec;                       // 4-byte big-endian length
//   server.onData(pulse::framed(codec, [codec](const pulse::TcpConnectionPtr& c, pulse::ByteView msg) {
//       codec.send(*c, msg);                              // echo the message, framed
//   }));
#pragma once

#include "pulsenet/buffer.h"
#include "pulsenet/byte_view.h"
#include "pulsenet/config.h"
#include "pulsenet/error.h"
#include "pulsenet/log.h"
#include "pulsenet/tcp_connection.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <system_error>
#include <utility>

namespace pulse {

enum class ByteOrder { BigEndian, LittleEndian };

struct LengthPrefixOptions {
    LengthPrefixOptions()
        : lengthSize(4), byteOrder(ByteOrder::BigEndian), lengthIncludesHeader(false), maxFrameSize(16u * 1024 * 1024) {
    }

    int lengthSize; // 1, 2, 4 or 8 bytes
    ByteOrder byteOrder;
    bool lengthIncludesHeader; // the length counts its own bytes too
    std::size_t maxFrameSize;  // largest payload accepted or sent (frame_too_large)
};

class LengthPrefixCodec {
public:
    PULSE_API explicit LengthPrefixCodec(const LengthPrefixOptions& options = LengthPrefixOptions());
    // Shorthand: a `lengthSize`-byte length in `order`.
    PULSE_API explicit LengthPrefixCodec(int lengthSize, ByteOrder order = ByteOrder::BigEndian,
                                         std::size_t maxFrameSize = 16u * 1024 * 1024);

    PULSE_API bool next(Buffer& in, ByteView& frame, std::error_code& ec) const;
    PULSE_API std::error_code encode(ByteView payload, Buffer& out) const;
    PULSE_API std::error_code send(TcpConnection& conn, ByteView payload) const;

    const LengthPrefixOptions& options() const noexcept { return options_; }

private:
    // Write the header for `payload` bytes into `header`; its size, or 0 if it does not fit.
    int header(std::size_t payload, unsigned char* header, std::error_code& ec) const;
    LengthPrefixOptions options_;
};

struct DelimiterOptions {
    DelimiterOptions() : delimiter("\n"), maxFrameSize(64 * 1024), stripCarriageReturn(false) {}

    std::string delimiter;    // one or more bytes; not part of the delivered frame
    std::size_t maxFrameSize; // largest frame without its delimiter (frame_too_large)
    bool stripCarriageReturn; // with "\n": also drop a '\r' before it (CRLF lines)
};

class DelimiterCodec {
public:
    PULSE_API explicit DelimiterCodec(const DelimiterOptions& options = DelimiterOptions());
    PULSE_API explicit DelimiterCodec(const std::string& delimiter, std::size_t maxFrameSize = 64 * 1024);
    // Text lines ending in "\n" or "\r\n"; sends "\r\n" when `crlf`, else "\n".
    PULSE_API static DelimiterCodec lines(std::size_t maxLineSize = 64 * 1024, bool crlf = false);

    PULSE_API bool next(Buffer& in, ByteView& frame, std::error_code& ec) const;
    // invalid_frame if the payload contains the delimiter.
    PULSE_API std::error_code encode(ByteView payload, Buffer& out) const;
    PULSE_API std::error_code send(TcpConnection& conn, ByteView payload) const;

    const DelimiterOptions& options() const noexcept { return options_; }

private:
    std::error_code check(ByteView payload) const;
    DelimiterOptions options_;
    std::string sendDelimiter_; // what encode() appends
};

class FixedSizeCodec {
public:
    PULSE_API explicit FixedSizeCodec(std::size_t frameSize);

    PULSE_API bool next(Buffer& in, ByteView& frame, std::error_code& ec) const;
    // invalid_frame unless the payload is exactly frameSize() bytes.
    PULSE_API std::error_code encode(ByteView payload, Buffer& out) const;
    PULSE_API std::error_code send(TcpConnection& conn, ByteView payload) const;

    std::size_t frameSize() const noexcept { return size_; }

private:
    std::size_t size_;
};

// An onData callback that decodes every complete frame in the input and
// calls onFrame(conn, ByteView) for each. Decoding stops when the handler
// closes the connection or pauses reading; after resumeRead() the frames
// still buffered are delivered. Replies sent while several frames are
// delivered at once go out together (TcpConnection::cork()). A malformed stream aborts the connection
// (onClose sees the reset) unless onError(conn, ec) is given, which is
// then responsible for closing it.
template <class Codec, class OnFrame> TcpDataCallback framed(const Codec& codec, OnFrame onFrame);

template <class Codec, class OnFrame, class OnError>
TcpDataCallback framed(const Codec& codec, OnFrame onFrame, OnError onError);

// ---------------------------------------------------------------------------

namespace detail {

// Undoes its cork() on every way out of FramedHandler.
class CorkScope {
public:
    explicit CorkScope(TcpConnection& conn) : conn_(conn), corked_(false) {}
    // uncork() may run callbacks, and those may throw.
    ~CorkScope() noexcept(false) {
        if (corked_) conn_.uncork();
    }
    CorkScope(const CorkScope&) = delete;
    CorkScope& operator=(const CorkScope&) = delete;
    void cork() {
        if (corked_) return;
        corked_ = true;
        conn_.cork();
    }

private:
    TcpConnection& conn_;
    bool corked_;
};

template <class Codec, class OnFrame, class OnError> struct FramedHandler {
    Codec codec;
    OnFrame onFrame;
    OnError onError;
    bool hasErrorHandler;

    void operator()(const TcpConnectionPtr& conn, Buffer& in) {
        ByteView frame;
        std::error_code ec;
        CorkScope scope(*conn);
        while (codec.next(in, frame, ec)) {
            // More bytes follow: send the replies together (PF-14). A frame
            // that arrives alone is answered without delay.
            if (!in.empty()) scope.cork();
            onFrame(conn, frame);
            // Stop between frames when the handler paused, closed or moved the
            // connection: the rest is offered again later (on the new loop, if moved).
            if (conn->state() == TcpState::Disconnected || conn->readPaused() || conn->moving()) return;
        }
        if (ec) {
            if (logEnabled(LogLevel::Warn))
                logf(LogLevel::Warn, "codec", "#%llu %s: %s", static_cast<unsigned long long>(conn->id()),
                     conn->peerEndpoint().toString().c_str(), ec.message().c_str());
            in.retrieveAll(); // the rest cannot be framed
            if (hasErrorHandler) {
                onError(conn, ec);
            } else {
                conn->abort();
            }
        }
    }
};

struct NoFrameError {
    void operator()(const TcpConnectionPtr&, std::error_code) const {}
};

} // namespace detail

template <class Codec, class OnFrame> TcpDataCallback framed(const Codec& codec, OnFrame onFrame) {
    detail::FramedHandler<Codec, OnFrame, detail::NoFrameError> h = {codec, std::move(onFrame), detail::NoFrameError(),
                                                                     false};
    return TcpDataCallback(std::move(h));
}

template <class Codec, class OnFrame, class OnError>
TcpDataCallback framed(const Codec& codec, OnFrame onFrame, OnError onError) {
    detail::FramedHandler<Codec, OnFrame, OnError> h = {codec, std::move(onFrame), std::move(onError), true};
    return TcpDataCallback(std::move(h));
}

} // namespace pulse
