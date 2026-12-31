#pragma once

#include <windows.h>
#include <wrl/client.h>
#include <memory>
#include <initializer_list>
#include <new>
#include <string_view>

namespace native_tabbar {

// Copies share published text. Allocate replaces only this owner after a successful allocation.
template<class Char>
class SharedTextBuffer {
    struct Storage {
        LONG references = 1;
        size_t length = 0;
        std::unique_ptr<Char[]> data;
        ULONG AddRef() noexcept { return InterlockedIncrement(&references); }
        ULONG Release() noexcept {
            ULONG remaining = InterlockedDecrement(&references);
            if (!remaining) delete this;
            return remaining;
        }
    };
    Microsoft::WRL::ComPtr<Storage> storage_;
public:
    Char* Allocate(size_t count) {
        if (count >= SIZE_MAX / sizeof(Char)) { SetLastError(ERROR_FILE_TOO_LARGE); return nullptr; }
        Microsoft::WRL::ComPtr<Storage> next;
        next.Attach(new (std::nothrow_t{}) Storage);
        if (next) next->data.reset(new (std::nothrow_t{}) Char[count + 1]);
        if (!next || !next->data) { SetLastError(ERROR_OUTOFMEMORY); return nullptr; }
        next->data[count] = 0;
        next->length = count;
        storage_ = std::move(next);
        return storage_->data.get();
    }
    bool Assign(std::basic_string_view<Char> value) {
        SharedTextBuffer next;
        if (!value.empty()) {
            Char* buffer = next.Allocate(value.size());
            if (!buffer) return false;
            memcpy(buffer, value.data(), value.size() * sizeof(Char));
        }
        *this = std::move(next);
        return true;
    }
    bool AssignParts(std::initializer_list<std::basic_string_view<Char>> parts) {
        size_t count = 0;
        for (auto part : parts) {
            if (part.size() > SIZE_MAX - count) return false;
            count += part.size();
        }
        SharedTextBuffer next;
        auto cursor = next.Allocate(count);
        if (!cursor) return false;
        for (auto part : parts) {
            if (!part.empty()) memcpy(cursor, part.data(), part.size() * sizeof(Char));
            cursor += part.size();
        }
        *this = std::move(next);
        return true;
    }
    const Char* c_str() const {
        static constexpr Char empty[1]{};
        return storage_ ? storage_->data.get() : empty;
    }
    std::basic_string_view<Char> View() const {
        return storage_ ? std::basic_string_view<Char>(storage_->data.get(), storage_->length) : std::basic_string_view<Char>(c_str(), 0);
    }
    void clear() { storage_.Reset(); }
    bool empty() const { return View().empty(); }
    operator std::basic_string_view<Char>() const { return View(); }
    bool operator==(std::basic_string_view<Char> other) const { return View() == other; }
    bool operator!=(std::basic_string_view<Char> other) const { return View() != other; }
    bool HasValue() const { return storage_.Get() != nullptr; }
};

} // namespace native_tabbar
