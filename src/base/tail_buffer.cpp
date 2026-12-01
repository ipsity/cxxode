#include "base/tail_buffer.hpp"

#include <algorithm>
#include <cstring>

namespace ode {

tail_buffer::tail_buffer(std::size_t capacity) : capacity_(capacity), data_(capacity) {}

void tail_buffer::append(std::string_view data) {
    total_ += data.size();
    if (capacity_ == 0 || data.empty()) return;
    if (data.size() >= capacity_) {
        // Only the last capacity_ bytes survive; the rest was dropped.
        data.remove_prefix(data.size() - capacity_);
        std::memcpy(data_.data(), data.data(), data.size());
        head_ = 0;
        used_ = capacity_;
        return;
    }
    const std::size_t first = std::min(data.size(), capacity_ - head_);
    std::memcpy(data_.data() + head_, data.data(), first);
    const std::size_t second = data.size() - first;
    if (second != 0) std::memcpy(data_.data(), data.data() + first, second);
    head_ = (head_ + data.size()) % capacity_;
    used_ = std::min(used_ + data.size(), capacity_);
}

void tail_buffer::clear() {
    head_ = 0;
    used_ = 0;
    total_ = 0;
}

std::string tail_buffer::str() const {
    std::string out;
    if (used_ == 0) return out;
    out.resize(used_);
    const std::size_t start = (head_ + capacity_ - used_) % capacity_;
    const std::size_t first = std::min(used_, capacity_ - start);
    std::memcpy(out.data(), data_.data() + start, first);
    std::memcpy(out.data() + first, data_.data(), used_ - first);
    return out;
}

} // namespace ode
