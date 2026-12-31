#pragma once

#include "SharedTextBuffer.h"
#include <windows.h>
#include <atomic>
#include <memory>
#include <string_view>
#include <utility>

namespace native_tabbar {
constexpr DWORD kMaximumShellBytes = 8 * 1024 * 1024;
// Owns retained helper handles until application workers have stopped.
class ShellProcessSession final {
public:
    ShellProcessSession() = default;
    ~ShellProcessSession();
    ShellProcessSession(const ShellProcessSession&) = delete;
    ShellProcessSession& operator=(const ShellProcessSession&) = delete;
};

class ShellOutput {
public:
    bool Append(const char* bytes, size_t count) {
        if (count > kMaximumShellBytes - size_) { SetLastError(ERROR_FILE_TOO_LARGE); return false; }
        const size_t needed = size_ + count;
        if (needed > capacity_) {
            const size_t capacity = max(needed, min(size_t(kMaximumShellBytes), max(size_t(4096), capacity_ * 2)));
            std::unique_ptr<char[]> next(new (std::nothrow_t{}) char[capacity]);
            if (!next) { SetLastError(ERROR_OUTOFMEMORY); return false; }
            if (size_) memcpy(next.get(), bytes_.get(), size_);
            bytes_ = std::move(next);
            capacity_ = capacity;
        }
        if (count) memcpy(bytes_.get() + size_, bytes, count);
        size_ = needed;
        return true;
    }
    size_t size() const { return size_; }
    const char* data() const { return bytes_ ? bytes_.get() : ""; }
    bool empty() const { return !size_; }
private:
    std::unique_ptr<char[]> bytes_;
    size_t size_ = 0, capacity_ = 0;
};

std::pair<bool, ShellOutput> RunShellProcess(const wchar_t* operation, HWND window, std::wstring_view input, const std::atomic<bool>* cancelled = nullptr);
struct ShellTextResult {
    bool succeeded = false;
    SharedTextBuffer<wchar_t> text;
#ifdef NATIVE_TABBAR_TESTS
    static ShellTextResult ForTest(bool success, std::wstring_view value) {
        ShellTextResult result;
        result.succeeded = success && result.text.Assign(value);
        return result;
    }
#endif
};

ShellTextResult RunShellTextOperation(const wchar_t* operation, HWND window, std::wstring_view input,
    const std::atomic<bool>* cancelled = nullptr);
void ShellNavigationTrace(const wchar_t* action, HWND window, const wchar_t* location, HRESULT result = S_OK);
} // namespace native_tabbar
