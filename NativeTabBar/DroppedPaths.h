#pragma once

#include <windows.h>
#include <wrl/client.h>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>
#ifdef NATIVE_TABBAR_TESTS
#include <initializer_list>
#include <string>
#include <vector>
#endif

namespace native_tabbar {

// Per batch, including the view array and all UTF-16 terminators.
inline constexpr size_t kMaximumDropBytes = 8 * 1024 * 1024;

// Only the data reader fills a batch. Copies handed to workers share immutable paths.
class DroppedPaths {
    struct Storage {
        LONG refs = 1;
        std::unique_ptr<std::wstring_view[]> paths;
        size_t count = 0;
        size_t capacity = 0;
        size_t remainingChars = 0;
        ~Storage() {
            for (size_t i = 0; i < count; ++i) delete[] paths[i].data();
        }
        ULONG AddRef() noexcept { return InterlockedIncrement(&refs); }
        ULONG Release() noexcept {
            ULONG remaining = InterlockedDecrement(&refs);
            if (!remaining) delete this;
            return remaining;
        }
    };
    Microsoft::WRL::ComPtr<Storage> storage_;
public:
    HRESULT status = S_OK;
    DroppedPaths() = default;
    explicit DroppedPaths(HRESULT error) : status(error) {}
    bool Prepare(size_t capacity) {
        clear();
        if (!capacity) return true;
        if (capacity > kMaximumDropBytes / sizeof(std::wstring_view)) return false;
        storage_.Attach(new (std::nothrow_t{}) Storage);
        if (!storage_) return false;
        storage_->paths.reset(new (std::nothrow_t{}) std::wstring_view[capacity]);
        if (!storage_->paths) return false;
        storage_->capacity = capacity;
        storage_->remainingChars = (kMaximumDropBytes - capacity * sizeof(std::wstring_view)) / sizeof(wchar_t);
        return true;
    }
    wchar_t* AllocateNext(size_t length) {
        if (!storage_ || storage_->count >= storage_->capacity || length >= storage_->remainingChars) return nullptr;
        auto buffer = new (std::nothrow_t{}) wchar_t[length + 1];
        if (buffer) {
            storage_->remainingChars -= length + 1;
            buffer[length] = 0;
            storage_->paths[storage_->count++] = {buffer, length};
        }
        return buffer;
    }
    bool Append(std::wstring_view value) {
        auto buffer = AllocateNext(value.size());
        if (!buffer) return false;
        if (!value.empty()) memcpy(buffer, value.data(), value.size() * sizeof(wchar_t));
        return true;
    }
    size_t size() const { return storage_ ? storage_->count : 0; }
    bool empty() const { return size() == 0; }
    void clear() { storage_.Reset(); status = S_OK; }
    const std::wstring_view* begin() const { return storage_ ? storage_->paths.get() : nullptr; }
    const std::wstring_view* end() const { return empty() ? begin() : begin() + size(); }
#ifdef NATIVE_TABBAR_TESTS
    template<class Range> void FromTestRange(const Range& paths) {
        if (Prepare(paths.size())) {
            for (auto& path : paths) if (!Append(path)) { clear(); status = E_OUTOFMEMORY; break; }
        } else status = E_OUTOFMEMORY;
    }
    DroppedPaths(std::initializer_list<std::wstring_view> paths) { FromTestRange(paths); }
    DroppedPaths(const std::vector<std::wstring>& paths) { FromTestRange(paths); }
#endif
};

} // namespace native_tabbar
