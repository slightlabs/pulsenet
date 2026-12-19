// pulse::Buffer: growable byte buffer with prepend space (CC-04).
//
//   +-------------+------------------+------------------+
//   | prependable |     readable     |     writable     |
//   +-------------+------------------+------------------+
//   0         readIndex          writeIndex         capacity
//
// Received TCP data is read straight into a connection's Buffer; the
// onData callback consumes what it can with retrieve() and leaves partial
// messages for the next call. Reading never moves data unless the buffer
// has to make room for more.
#pragma once

#include "pulsenet/byte_view.h"
#include "pulsenet/config.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace pulse {

class PULSE_API Buffer {
public:
    static const std::size_t kPrepend = 8;
    static const std::size_t npos = static_cast<std::size_t>(-1);

    explicit Buffer(std::size_t initialSize = 2048);
    ~Buffer();
    Buffer(const Buffer& other);
    Buffer& operator=(const Buffer& other);
    Buffer(Buffer&& other) noexcept;
    Buffer& operator=(Buffer&& other) noexcept;
    void swap(Buffer& other) noexcept;

    // --- reading -------------------------------------------------------------
    std::size_t readable() const noexcept { return write_ - read_; }
    bool empty() const noexcept { return write_ == read_; }
    const char* peek() const noexcept { return data_ + read_; }
    ByteView view() const noexcept { return ByteView(peek(), readable()); }

    // Consume bytes from the front.
    void retrieve(std::size_t n) noexcept;
    void retrieveAll() noexcept {
        read_ = write_ = data_ != nullptr ? kPrepend : 0; // a moved-from Buffer has no storage
        scanned_ = 0;
    }
    std::string retrieveAsString(std::size_t n);
    std::string retrieveAllAsString() { return retrieveAsString(readable()); }

    // Offset of `pattern` in the readable bytes at or after `from`, or npos.
    std::size_t find(ByteView pattern, std::size_t from = 0) const noexcept;
    // Like find(pattern), for a pattern that is looked for again each time
    // bytes arrive: after a miss, the next call with the same pattern skips
    // what was already searched, so a long frame arriving in small pieces
    // costs linear rather than quadratic time. Consuming bytes from the
    // front starts over. Patterns over 8 bytes are searched from the start.
    std::size_t findNext(ByteView pattern) noexcept;

    // Network-order (big-endian) integers. peek* do not consume; read* do.
    // The caller checks readable() first.
    std::uint8_t peekUInt8() const noexcept;
    std::uint16_t peekUInt16() const noexcept;
    std::uint32_t peekUInt32() const noexcept;
    std::uint64_t peekUInt64() const noexcept;
    std::uint8_t readUInt8() noexcept;
    std::uint16_t readUInt16() noexcept;
    std::uint32_t readUInt32() noexcept;
    std::uint64_t readUInt64() noexcept;

    // --- writing -------------------------------------------------------------
    std::size_t writable() const noexcept { return capacity_ - write_; }
    std::size_t prependable() const noexcept { return read_; }
    std::size_t capacity() const noexcept { return capacity_; }

    void append(ByteView data) { append(data.data(), data.size()); }
    void append(const void* data, std::size_t size);
    void appendUInt8(std::uint8_t v);
    void appendUInt16(std::uint16_t v);
    void appendUInt32(std::uint32_t v);
    void appendUInt64(std::uint64_t v);

    // Put bytes in front of the readable data, e.g. a length header written
    // after the body. Fails (returns false) if prependable() is too small.
    bool prepend(const void* data, std::size_t size) noexcept;

    // Make room for at least n writable bytes; may move or reallocate.
    void ensureWritable(std::size_t n);
    char* beginWrite() noexcept { return data_ + write_; }
    // Commit n bytes written at beginWrite().
    void hasWritten(std::size_t n) noexcept { write_ += n; }
    // Drop the last n readable bytes.
    void unwrite(std::size_t n) noexcept;

    // Release unused memory, keeping `reserve` writable bytes.
    void shrink(std::size_t reserve = 0);

private:
    void makeSpace(std::size_t n);

    char* data_;
    std::size_t capacity_;
    std::size_t read_;
    std::size_t write_;
    // findNext(): no match for the pattern starts before peek() + scanned_.
    std::size_t scanned_;
    std::uint64_t scanPattern_; // the pattern's bytes, and
    std::size_t scanLength_;    // its length (0: none yet)
};

inline void swap(Buffer& a, Buffer& b) noexcept { a.swap(b); }

} // namespace pulse
