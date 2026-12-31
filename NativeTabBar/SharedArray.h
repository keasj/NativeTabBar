#pragma once

#include <windows.h>
#include <wrl/client.h>
#include <new>
#include <cstddef>
#include <type_traits>
#include <utility>

namespace native_tabbar {

// Fill a new array before sharing it. Copies keep published arrays alive across UI callbacks.
template<class T>
class SharedArray {
    static_assert(std::is_nothrow_default_constructible_v<T>);
    static_assert(alignof(T) <= alignof(std::max_align_t));
    struct Storage {
        LONG references = 1;
        T* items = nullptr;
        size_t count = 0;
        ~Storage() {
            for (size_t i = count; i; --i) items[i - 1].~T();
            ::operator delete(items);
        }
        ULONG AddRef() noexcept { return InterlockedIncrement(&references); }
        ULONG Release() noexcept {
            ULONG remaining = InterlockedDecrement(&references);
            if (!remaining) delete this;
            return remaining;
        }
    };
    Microsoft::WRL::ComPtr<Storage> data_;
public:
    bool Allocate(size_t count) {
        if (!count) { data_.Reset(); return true; }
        if (count > SIZE_MAX / sizeof(T)) return false;
        Microsoft::WRL::ComPtr<Storage> next;
        next.Attach(new (std::nothrow_t{}) Storage);
        if (!next) return false;
        next->items = static_cast<T*>(::operator new(count * sizeof(T), std::nothrow_t{}));
        if (!next->items) return false;
        for (size_t i = 0; i < count; ++i) ::new (next->items + i) T{};
        next->count = count;
        data_ = std::move(next);
        return true;
    }
    size_t size() const { return data_ ? data_->count : 0; }
    bool empty() const { return !data_; }
    const T* begin() const { return data_ ? data_->items : nullptr; }
    const T* end() const { return data_ ? begin() + size() : nullptr; }
    const T& operator[](size_t i) const { return data_->items[i]; }
    T& operator[](size_t i) { return data_->items[i]; }
    const T& back() const { return (*this)[size() - 1]; }
};

}
