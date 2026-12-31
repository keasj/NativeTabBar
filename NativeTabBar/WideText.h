#pragma once

#include <stddef.h>
#include <string_view>

namespace native_tabbar {

inline bool EqualWideText(const wchar_t* left, const wchar_t* right, size_t limit = static_cast<size_t>(-1)) {
    for (size_t i = 0; i < limit; ++i) {
        if (left[i] != right[i]) return false;
        if (!left[i]) break;
    }
    return true;
}

// Match the application's C-locale comparisons, including for non-ASCII path components.
inline wchar_t FoldAsciiCase(wchar_t c) {
    return c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

// C: and C:folder depend on the process's working directory for that drive.
inline bool IsDriveRelativePath(std::wstring_view path) {
    if (path.rfind(L"\\\\?\\", 0) == 0 || path.rfind(L"\\\\.\\", 0) == 0) path.remove_prefix(4);
    if (path.size() < 2 || path[1] != L':') return false;
    const wchar_t drive = FoldAsciiCase(path[0]);
    return drive >= L'a' && drive <= L'z' && (path.size() == 2 || (path[2] != L'\\' && path[2] != L'/'));
}

inline bool EqualWideTextIgnoreAsciiCase(const wchar_t* left, const wchar_t* right,
    size_t limit = static_cast<size_t>(-1)) {
    for (size_t i = 0; i < limit; ++i) {
        if (FoldAsciiCase(left[i]) != FoldAsciiCase(right[i])) return false;
        if (!left[i]) break;
    }
    return true;
}

}
