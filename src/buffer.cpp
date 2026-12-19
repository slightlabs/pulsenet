#include "pulsenet/buffer.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <new>
#include <utility>

namespace pulse {

const std::size_t Buffer::kPrepend;
const std::size_t Buffer::npos;

Buffer::Buffer(std::size_t initialSize)
    : data_(new char[kPrepend + initialSize]), capacity_(kPrepend + initialSize), read_(kPrepend), write_(kPrepend),
      scanned_(0), scanPattern_(0), scanLength_(0) {}

Buffer::~Buffer() { delete[] data_; }

Buffer::Buffer(const Buffer& other)
    : data_(new char[kPrepend + other.readable()]), capacity_(kPrepend + other.readable()), read_(kPrepend),
      write_(kPrepend + other.readable()), scanned_(0), scanPattern_(0), scanLength_(0) {
    if (other.readable() != 0) std::memcpy(data_ + kPrepend, other.peek(), other.readable());
}

Buffer& Buffer::operator=(const Buffer& other) {
    if (this != &other) {
        Buffer copy(other);
        swap(copy);
    }
    return *this;
}

Buffer::Buffer(Buffer&& other) noexcept
    : data_(other.data_), capacity_(other.capacity_), read_(other.read_), write_(other.write_),
      scanned_(other.scanned_), scanPattern_(other.scanPattern_), scanLength_(other.scanLength_) {
    other.data_ = nullptr;
    other.capacity_ = other.read_ = other.write_ = other.scanned_ = 0;
}

Buffer& Buffer::operator=(Buffer&& other) noexcept {
    if (this != &other) {
        delete[] data_;
        data_ = other.data_;
        capacity_ = other.capacity_;
        read_ = other.read_;
        write_ = other.write_;
        scanned_ = other.scanned_;
        scanPattern_ = other.scanPattern_;
        scanLength_ = other.scanLength_;
        other.data_ = nullptr;
        other.capacity_ = other.read_ = other.write_ = other.scanned_ = 0;
    }
    return *this;
}

void Buffer::swap(Buffer& other) noexcept {
    std::swap(data_, other.data_);
    std::swap(capacity_, other.capacity_);
    std::swap(read_, other.read_);
    std::swap(write_, other.write_);
    std::swap(scanned_, other.scanned_);
    std::swap(scanPattern_, other.scanPattern_);
    std::swap(scanLength_, other.scanLength_);
}

void Buffer::retrieve(std::size_t n) noexcept {
    if (n >= readable()) {
        retrieveAll();
    } else {
        read_ += n;
        scanned_ = 0;
    }
}

std::string Buffer::retrieveAsString(std::size_t n) {
    if (n > readable()) n = readable();
    std::string s(peek(), n);
    retrieve(n);
    return s;
}

std::size_t Buffer::find(ByteView pattern, std::size_t from) const noexcept {
    const std::size_t len = readable();
    if (pattern.empty()) return from <= len ? from : npos;
    if (from >= len || pattern.size() > len - from) return npos;
    const char* begin = peek();
    const char* p = std::search(begin + from, begin + len, reinterpret_cast<const char*>(pattern.data()),
                                reinterpret_cast<const char*>(pattern.data()) + pattern.size());
    return p == begin + len ? npos : static_cast<std::size_t>(p - begin);
}

std::size_t Buffer::findNext(ByteView pattern) noexcept {
    const std::size_t size = pattern.size();
    if (size == 0 || size > sizeof scanPattern_) return find(pattern);
    std::uint64_t key = 0;
    std::memcpy(&key, pattern.data(), size);
    if (size != scanLength_ || key != scanPattern_) {
        scanPattern_ = key;
        scanLength_ = size;
        scanned_ = 0;
    }
    const std::size_t at = find(pattern, scanned_);
    if (at != npos) {
        scanned_ = at;
    } else if (readable() >= size) {
        scanned_ = readable() - size + 1; // the pattern may still start in the last size - 1 bytes
    }
    return at;
}

namespace {
template <class T> T loadBigEndian(const char* p) noexcept {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) v = (v << 8) | static_cast<unsigned char>(p[i]);
    return static_cast<T>(v);
}
template <class T> void storeBigEndian(char* p, T value) noexcept {
    std::uint64_t v = value; // widen: shifting an 8-bit T by 8 is out of range
    for (std::size_t i = sizeof(T); i > 0; --i) {
        p[i - 1] = static_cast<char>(v & 0xff);
        v >>= 8;
    }
}
} // namespace

std::uint8_t Buffer::peekUInt8() const noexcept { return loadBigEndian<std::uint8_t>(peek()); }
std::uint16_t Buffer::peekUInt16() const noexcept { return loadBigEndian<std::uint16_t>(peek()); }
std::uint32_t Buffer::peekUInt32() const noexcept { return loadBigEndian<std::uint32_t>(peek()); }
std::uint64_t Buffer::peekUInt64() const noexcept { return loadBigEndian<std::uint64_t>(peek()); }

std::uint8_t Buffer::readUInt8() noexcept {
    const std::uint8_t v = peekUInt8();
    retrieve(1);
    return v;
}
std::uint16_t Buffer::readUInt16() noexcept {
    const std::uint16_t v = peekUInt16();
    retrieve(2);
    return v;
}
std::uint32_t Buffer::readUInt32() noexcept {
    const std::uint32_t v = peekUInt32();
    retrieve(4);
    return v;
}
std::uint64_t Buffer::readUInt64() noexcept {
    const std::uint64_t v = peekUInt64();
    retrieve(8);
    return v;
}

void Buffer::append(const void* data, std::size_t size) {
    if (size == 0) return;
    ensureWritable(size);
    std::memcpy(beginWrite(), data, size);
    hasWritten(size);
}

void Buffer::appendUInt8(std::uint8_t v) {
    ensureWritable(1);
    storeBigEndian(beginWrite(), v);
    hasWritten(1);
}
void Buffer::appendUInt16(std::uint16_t v) {
    ensureWritable(2);
    storeBigEndian(beginWrite(), v);
    hasWritten(2);
}
void Buffer::appendUInt32(std::uint32_t v) {
    ensureWritable(4);
    storeBigEndian(beginWrite(), v);
    hasWritten(4);
}
void Buffer::appendUInt64(std::uint64_t v) {
    ensureWritable(8);
    storeBigEndian(beginWrite(), v);
    hasWritten(8);
}

bool Buffer::prepend(const void* data, std::size_t size) noexcept {
    if (size > prependable()) return false;
    read_ -= size;
    scanned_ = 0;
    std::memcpy(data_ + read_, data, size);
    return true;
}

void Buffer::ensureWritable(std::size_t n) {
    if (writable() < n) makeSpace(n);
    assert(writable() >= n);
}

void Buffer::unwrite(std::size_t n) noexcept {
    scanned_ = 0;
    if (n >= readable()) {
        write_ = read_;
    } else {
        write_ -= n;
    }
}

void Buffer::makeSpace(std::size_t n) {
    const std::size_t used = readable();
    if (data_ != nullptr && writable() + prependable() >= n + kPrepend) {
        // Enough room overall: slide the readable bytes to the front.
        std::memmove(data_ + kPrepend, data_ + read_, used);
    } else {
        // Grow by at least half again, so appends stay amortised O(1).
        std::size_t newCapacity = capacity_ + capacity_ / 2;
        if (newCapacity < kPrepend + used + n) newCapacity = kPrepend + used + n;
        char* fresh = new char[newCapacity];
        // used != 0 implies data_ != nullptr.
        // NOLINTNEXTLINE(clang-analyzer-core.NonNullParamChecker)
        if (used != 0) std::memcpy(fresh + kPrepend, data_ + read_, used);
        delete[] data_;
        data_ = fresh;
        capacity_ = newCapacity;
    }
    read_ = kPrepend;
    write_ = kPrepend + used;
}

void Buffer::shrink(std::size_t reserve) {
    Buffer fresh(readable() + reserve);
    fresh.append(peek(), readable());
    swap(fresh);
}

} // namespace pulse
