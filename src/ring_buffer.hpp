#pragma once

#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace palim {

// Fixed-capacity circular buffer. Pushing past capacity overwrites the
// oldest element. Written by hand (not std::deque) so the wraparound
// indexing stays visible instead of hidden behind a container.
template <typename T>
class RingBuffer {
public:
    // Zero isn't just a degenerate "always empty" buffer: push() indexes
    // buffer_[writeIndex_] (out of bounds on a zero-size vector, since
    // there's no valid index at all) and advances writeIndex_ via
    // `% capacity_` (division by zero). FrameHistory's only real caller
    // already can't reach this (--frame-history-capacity is validated
    // >= 1 in config.cpp before ever reaching here), but a generic,
    // reusable container shouldn't depend on every current and future
    // caller independently reconstructing that same invariant to avoid
    // undefined behavior. Confirmed directly: RingBuffer<int>(0) followed
    // by one push() segfaults under AddressSanitizer (a null-pointer
    // write in push()) without this check.
    explicit RingBuffer(std::size_t capacity) : buffer_(capacity), capacity_(capacity) {
        if (capacity_ == 0) {
            throw std::invalid_argument("RingBuffer capacity must be at least 1");
        }
    }

    void push(T item) {
        buffer_[writeIndex_] = std::move(item);
        writeIndex_ = (writeIndex_ + 1) % capacity_;
        if (count_ < capacity_) {
            ++count_;
        }
    }

    // Oldest-to-newest copy of everything currently stored.
    std::vector<T> snapshot() const {
        std::vector<T> result;
        result.reserve(count_);
        const std::size_t oldestIndex = (count_ < capacity_) ? 0 : writeIndex_;
        for (std::size_t i = 0; i < count_; ++i) {
            result.push_back(buffer_[(oldestIndex + i) % capacity_]);
        }
        return result;
    }

    std::size_t size() const { return count_; }
    std::size_t capacity() const { return capacity_; }

private:
    std::vector<T> buffer_;
    std::size_t capacity_;
    std::size_t writeIndex_ = 0;
    std::size_t count_ = 0;
};

}  // namespace palim
