// Memory shared by the TCP connections of one loop (PF-08). Loop thread only.
//
// A connection holds an input buffer only while unread bytes wait in it, and
// output chunks only while data is queued. In between they live here, so a
// burst on one connection does not pin memory to it for life, the steady
// state allocates nothing, and what is kept is bounded per loop rather than
// per connection.
#pragma once

#include "pulsenet/buffer.h"

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace pulse {
namespace detail {

class BufferCache {
public:
    static const std::size_t kReadSize = 64 * 1024; // room in a buffer used for reading
    static const std::size_t kSmallSize = 4096;     // room in a buffer holding a partial message

    BufferCache() : largeBytes_(0), chunkBytes_(0) {
        // Reserved up front, so giving memory back never allocates.
        large_.reserve(kMaxLarge);
        small_.reserve(kMaxSmall);
        chunks_.reserve(kMaxChunks);
    }

    BufferCache(const BufferCache&) = delete;
    BufferCache& operator=(const BufferCache&) = delete;

    Buffer takeLarge() {
        if (large_.empty()) return Buffer(static_cast<std::size_t>(kReadSize));
        Buffer b = std::move(large_.back());
        large_.pop_back();
        largeBytes_ -= b.capacity();
        return b;
    }
    Buffer takeSmall() {
        if (small_.empty()) return Buffer(static_cast<std::size_t>(kSmallSize));
        Buffer b = std::move(small_.back());
        small_.pop_back();
        return b;
    }
    // Keep the buffer if it is a useful size and there is room, else free it.
    void give(Buffer&& buffer) noexcept {
        Buffer b = std::move(buffer);
        b.retrieveAll();
        const std::size_t size = b.capacity();
        if (size >= kReadSize) {
            if (large_.size() < kMaxLarge && largeBytes_ + size <= kMaxLargeBytes) {
                largeBytes_ += size;
                large_.push_back(std::move(b));
            }
        } else if (size >= kSmallSize && size <= 2 * kSmallSize && small_.size() < kMaxSmall) {
            small_.push_back(std::move(b));
        }
    }

    // An empty string, with capacity if one is at hand.
    std::string takeChunk() {
        std::string s;
        if (!chunks_.empty()) {
            s.swap(chunks_.back());
            chunks_.pop_back();
            chunkBytes_ -= s.capacity();
        }
        return s;
    }
    void giveChunk(std::string& chunk) noexcept {
        const std::size_t size = chunk.capacity();
        if (size < 1024 || size > kMaxChunk || chunks_.size() >= kMaxChunks || chunkBytes_ + size > kMaxChunkBytes)
            return;
        chunk.clear();
        chunks_.push_back(std::string());
        chunks_.back().swap(chunk);
        chunkBytes_ += chunks_.back().capacity();
    }

    // Bytes held for reuse.
    std::size_t bytes() const {
        std::size_t total = largeBytes_ + chunkBytes_;
        for (std::size_t i = 0; i < small_.size(); ++i) total += small_[i].capacity();
        return total;
    }
    static std::size_t maxBytes() { return kMaxLargeBytes + kMaxChunkBytes + kMaxSmall * 2 * kSmallSize; }

private:
    static const std::size_t kMaxLarge = 16;
    static const std::size_t kMaxLargeBytes = 4 * 1024 * 1024;
    static const std::size_t kMaxSmall = 64;
    static const std::size_t kMaxChunks = 64;
    static const std::size_t kMaxChunk = 256 * 1024;
    static const std::size_t kMaxChunkBytes = 4 * 1024 * 1024;

    std::vector<Buffer> large_;
    std::vector<Buffer> small_;
    std::vector<std::string> chunks_;
    std::size_t largeBytes_;
    std::size_t chunkBytes_;
};

} // namespace detail
} // namespace pulse
