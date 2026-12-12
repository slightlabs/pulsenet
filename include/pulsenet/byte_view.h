// Non-owning view of a byte range: the C++11 stand-in for std::string_view
// and std::span<const std::byte>.
#ifndef PULSE_BYTE_VIEW_H
#define PULSE_BYTE_VIEW_H

#include "pulsenet/config.h"

#include <cstddef>
#include <cstring>
#include <string>

#if PULSE_HAS_CXX17
#  include <string_view>
#endif

namespace pulse {

class ByteView {
public:
    constexpr ByteView() noexcept : data_(nullptr), size_(0) {}

    ByteView(const void* data, std::size_t size) noexcept
        : data_(static_cast<const unsigned char*>(data)), size_(size) {}

    ByteView(const char* cstr) noexcept // NOLINT: implicit by design
        : data_(reinterpret_cast<const unsigned char*>(cstr)),
          size_(cstr ? std::strlen(cstr) : 0) {}

    ByteView(const std::string& s) noexcept // NOLINT: implicit by design
        : data_(reinterpret_cast<const unsigned char*>(s.data())), size_(s.size()) {}

#if PULSE_HAS_CXX17
    ByteView(std::string_view s) noexcept // NOLINT: implicit by design
        : data_(reinterpret_cast<const unsigned char*>(s.data())), size_(s.size()) {}
#endif

    const unsigned char* data() const noexcept { return data_; }
    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }

    const unsigned char* begin() const noexcept { return data_; }
    const unsigned char* end() const noexcept { return data_ + size_; }

    unsigned char operator[](std::size_t i) const noexcept { return data_[i]; }

    // Bytes [pos, pos + count), clamped to the view.
    ByteView substr(std::size_t pos, std::size_t count = static_cast<std::size_t>(-1)) const noexcept {
        if (pos > size_) pos = size_;
        if (count > size_ - pos) count = size_ - pos;
        return ByteView(data_ + pos, count);
    }

    std::string toString() const { return std::string(reinterpret_cast<const char*>(data_), size_); }

private:
    const unsigned char* data_;
    std::size_t size_;
};

inline bool operator==(ByteView a, ByteView b) noexcept {
    return a.size() == b.size() && (a.size() == 0 || std::memcmp(a.data(), b.data(), a.size()) == 0);
}

inline bool operator!=(ByteView a, ByteView b) noexcept { return !(a == b); }

} // namespace pulse

#endif // PULSE_BYTE_VIEW_H
