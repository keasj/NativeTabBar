#include "TabState.h"
#include <algorithm>

namespace native_tabbar {
TabState::PathSnapshot::PathSnapshot() noexcept = default;
TabState::PathSnapshot::~PathSnapshot() = default;
TabState::PathSnapshot::PathSnapshot(const PathSnapshot&) noexcept = default;
TabState::PathSnapshot& TabState::PathSnapshot::operator=(const PathSnapshot&) noexcept = default;
TabState::PathSnapshot::PathSnapshot(PathSnapshot&& other) noexcept : paths_(std::move(other.paths_)), count_(std::exchange(other.count_, 0)) {}
TabState::PathSnapshot& TabState::PathSnapshot::operator=(PathSnapshot&& other) noexcept {
    if (this != &other) {
        paths_ = std::move(other.paths_);
        count_ = std::exchange(other.count_, 0);
    }
    return *this;
}

bool TabState::PathSnapshot::Append(std::wstring_view path) {
    if (count_ == paths_.size()) return false;
    wchar_t* stored = paths_[count_].Allocate(path.size());
    if (!stored) return false;
    if (!path.empty()) memcpy(stored, path.data(), path.size() * sizeof(wchar_t));
    ++count_;
    return true;
}

void TabState::PathSnapshot::Insert(size_t index, SharedTextBuffer<wchar_t> path) {
    std::move_backward(paths_.begin() + index, paths_.begin() + count_, paths_.begin() + count_ + 1);
    paths_[index] = std::move(path);
    ++count_;
}

void TabState::PathSnapshot::Erase(size_t first, size_t last) {
    if (first == last) return;
    std::move(paths_.begin() + last, paths_.begin() + count_, paths_.begin() + first);
    const size_t retained = count_ - (last - first);
    while (count_ > retained) paths_[--count_] = {};
}

} // namespace native_tabbar
