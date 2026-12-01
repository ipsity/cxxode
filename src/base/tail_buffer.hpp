#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace ode {

// Fixed-capacity byte buffer that keeps only the most recent bytes while counting
// everything it has ever seen. Appending never allocates: the backing storage is
// sized once. This bounds the memory of streaming tool output without losing the
// information that "N bytes were dropped".
class tail_buffer {
public:
    // capacity 0 means "count only, keep nothing".
    explicit tail_buffer(std::size_t capacity);

    void append(std::string_view data);
    void clear();

    bool empty() const { return used_ == 0; }
    std::size_t capacity() const { return capacity_; }
    std::size_t size() const { return used_; }          // retained bytes
    std::size_t total_bytes() const { return total_; }  // bytes ever appended
    bool truncated() const { return total_ > used_; }
    // Copy of the retained tail, oldest first. A single allocation.
    std::string str() const;

private:
    std::size_t capacity_;
    std::vector<char> data_;  // size == capacity_
    std::size_t head_ = 0;    // next write position
    std::size_t used_ = 0;    // retained bytes, <= capacity_
    std::size_t total_ = 0;   // bytes appended over the buffer's lifetime
};

} // namespace ode
