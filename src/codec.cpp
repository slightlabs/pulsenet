#include "pulsenet/codec.h"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace pulse {

namespace {

std::error_code frameError(error e) { return make_error_code(e); }

bool validLengthSize(int n) { return n == 1 || n == 2 || n == 4 || n == 8; }

std::uint64_t maxForSize(int n) { return n == 8 ? ~std::uint64_t(0) : (std::uint64_t(1) << (8 * n)) - 1; }

std::uint64_t readLength(const unsigned char* p, int n, ByteOrder order) {
    std::uint64_t v = 0;
    if (order == ByteOrder::BigEndian) {
        for (int i = 0; i < n; ++i) v = (v << 8) | p[i];
    } else {
        for (int i = n - 1; i >= 0; --i) v = (v << 8) | p[i];
    }
    return v;
}

void writeLength(unsigned char* p, int n, ByteOrder order, std::uint64_t v) {
    for (int i = 0; i < n; ++i) {
        const int at = order == ByteOrder::BigEndian ? n - 1 - i : i;
        p[at] = static_cast<unsigned char>(v & 0xff);
        v >>= 8;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// LengthPrefixCodec
// ---------------------------------------------------------------------------

LengthPrefixCodec::LengthPrefixCodec(const LengthPrefixOptions& settings) : options_(settings) {
    assert(validLengthSize(options_.lengthSize) && "LengthPrefixCodec: lengthSize must be 1, 2, 4 or 8");
    if (!validLengthSize(options_.lengthSize)) options_.lengthSize = 4;
}

LengthPrefixCodec::LengthPrefixCodec(int lengthSize, ByteOrder order, std::size_t maxFrameSize) {
    LengthPrefixOptions o;
    o.lengthSize = lengthSize;
    o.byteOrder = order;
    o.maxFrameSize = maxFrameSize;
    *this = LengthPrefixCodec(o);
}

bool LengthPrefixCodec::next(Buffer& in, ByteView& frame, std::error_code& ec) const {
    ec.clear();
    const std::size_t hsize = static_cast<std::size_t>(options_.lengthSize);
    if (in.readable() < hsize) return false;
    std::uint64_t length =
        readLength(reinterpret_cast<const unsigned char*>(in.peek()), options_.lengthSize, options_.byteOrder);
    if (options_.lengthIncludesHeader) {
        if (length < hsize) {
            ec = frameError(error::invalid_frame);
            return false;
        }
        length -= hsize;
    }
    if (length > options_.maxFrameSize) {
        ec = frameError(error::frame_too_large);
        return false;
    }
    const std::size_t payload = static_cast<std::size_t>(length);
    if (in.readable() - hsize < payload) return false;
    frame = ByteView(in.peek() + hsize, payload);
    in.retrieve(hsize + payload); // the bytes stay in place until `in` is written again
    return true;
}

int LengthPrefixCodec::header(std::size_t payload, unsigned char* out, std::error_code& ec) const {
    const int n = options_.lengthSize;
    std::uint64_t value = payload;
    if (options_.lengthIncludesHeader) value += static_cast<std::uint64_t>(n);
    if (payload > options_.maxFrameSize || value > maxForSize(n) || value < payload) {
        ec = frameError(error::frame_too_large);
        return 0;
    }
    writeLength(out, n, options_.byteOrder, value);
    return n;
}

std::error_code LengthPrefixCodec::encode(ByteView payload, Buffer& out) const {
    unsigned char h[8];
    std::error_code ec;
    const int n = header(payload.size(), h, ec);
    if (ec) return ec;
    out.ensureWritable(static_cast<std::size_t>(n) + payload.size());
    out.append(h, static_cast<std::size_t>(n));
    out.append(payload);
    return std::error_code();
}

std::error_code LengthPrefixCodec::send(TcpConnection& conn, ByteView payload) const {
    unsigned char h[8];
    std::error_code ec;
    const int n = header(payload.size(), h, ec);
    if (ec) return ec;
    const ByteView parts[] = {ByteView(h, static_cast<std::size_t>(n)), payload};
    return conn.send(parts, 2);
}

// ---------------------------------------------------------------------------
// DelimiterCodec
// ---------------------------------------------------------------------------

DelimiterCodec::DelimiterCodec(const DelimiterOptions& settings)
    : options_(settings), sendDelimiter_(settings.delimiter) {
    assert(!options_.delimiter.empty() && "DelimiterCodec: empty delimiter");
    if (options_.delimiter.empty()) options_.delimiter = sendDelimiter_ = "\n";
}

DelimiterCodec::DelimiterCodec(const std::string& delimiter, std::size_t maxFrameSize) {
    DelimiterOptions o;
    o.delimiter = delimiter;
    o.maxFrameSize = maxFrameSize;
    *this = DelimiterCodec(o);
}

DelimiterCodec DelimiterCodec::lines(std::size_t maxLineSize, bool crlf) {
    DelimiterOptions o;
    o.delimiter = "\n";
    o.maxFrameSize = maxLineSize + 1; // room for a '\r' that is stripped
    o.stripCarriageReturn = true;
    DelimiterCodec c(o);
    if (crlf) c.sendDelimiter_ = "\r\n";
    return c;
}

bool DelimiterCodec::next(Buffer& in, ByteView& frame, std::error_code& ec) const {
    ec.clear();
    const std::string& d = options_.delimiter;
    const std::size_t at = in.findNext(ByteView(d)); // does not rescan what an earlier call searched
    if (at == Buffer::npos) {
        // No delimiter yet: fail once the frame can no longer fit.
        if (in.readable() > options_.maxFrameSize + d.size() - 1) ec = frameError(error::frame_too_large);
        return false;
    }
    if (at > options_.maxFrameSize) {
        ec = frameError(error::frame_too_large);
        return false;
    }
    std::size_t size = at;
    if (options_.stripCarriageReturn && size > 0 && in.peek()[size - 1] == '\r') --size;
    frame = ByteView(in.peek(), size);
    in.retrieve(at + d.size());
    return true;
}

std::error_code DelimiterCodec::check(ByteView payload) const {
    if (payload.size() > options_.maxFrameSize) return frameError(error::frame_too_large);
    const char* b = reinterpret_cast<const char*>(payload.data());
    const char* e = b + payload.size();
    const std::string& d = options_.delimiter;
    if (std::search(b, e, d.begin(), d.end()) != e) return frameError(error::invalid_frame);
    return std::error_code();
}

std::error_code DelimiterCodec::encode(ByteView payload, Buffer& out) const {
    const std::error_code ec = check(payload);
    if (ec) return ec;
    out.ensureWritable(payload.size() + sendDelimiter_.size());
    out.append(payload);
    out.append(ByteView(sendDelimiter_));
    return std::error_code();
}

std::error_code DelimiterCodec::send(TcpConnection& conn, ByteView payload) const {
    const std::error_code ec = check(payload);
    if (ec) return ec;
    const ByteView parts[] = {payload, ByteView(sendDelimiter_)};
    return conn.send(parts, 2);
}

// ---------------------------------------------------------------------------
// FixedSizeCodec
// ---------------------------------------------------------------------------

FixedSizeCodec::FixedSizeCodec(std::size_t bytesPerFrame) : size_(bytesPerFrame) {
    assert(bytesPerFrame > 0 && "FixedSizeCodec: frame size must be positive");
    if (size_ == 0) size_ = 1;
}

bool FixedSizeCodec::next(Buffer& in, ByteView& frame, std::error_code& ec) const {
    ec.clear();
    if (in.readable() < size_) return false;
    frame = ByteView(in.peek(), size_);
    in.retrieve(size_);
    return true;
}

std::error_code FixedSizeCodec::encode(ByteView payload, Buffer& out) const {
    if (payload.size() != size_) return frameError(error::invalid_frame);
    out.append(payload);
    return std::error_code();
}

std::error_code FixedSizeCodec::send(TcpConnection& conn, ByteView payload) const {
    if (payload.size() != size_) return frameError(error::invalid_frame);
    return conn.send(payload);
}

} // namespace pulse
