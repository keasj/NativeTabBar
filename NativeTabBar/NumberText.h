#pragma once

#include <windows.h>

namespace native_tabbar {

inline bool IsNumericSpace(wchar_t c) {
    if (c <= 0x7f) return c == L' ' || (c >= L'\t' && c <= L'\r');
    WORD type = 0;
    return GetStringTypeW(CT_CTYPE1, &c, 1, &type) && (type & C1_SPACE);
}

inline int HexDigit(wchar_t c) {
    if (c <= 0x7f) {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return -1;
    }
    // Digit families accepted by the original wide-character settings parser.
    constexpr wchar_t zeroes[] = {0x0660, 0x06f0, 0x0966, 0x09e6, 0x0a66, 0x0ae6, 0x0b66,
        0x0c66, 0x0ce6, 0x0d66, 0x0e50, 0x0ed0, 0x0f20, 0x1040, 0x17e0, 0x1810, 0xff10};
    for (wchar_t zero : zeroes)
        if (c >= zero && c < zero + 10) return c - zero;
    return -1;
}

inline bool ParseHandleArgument(const wchar_t* text, ULONG_PTR& value) {
    if (!text) return false;
    while (IsNumericSpace(*text)) ++text;
    const bool negative = *text == L'-';
    if (negative || *text == L'+') ++text;
    if (HexDigit(*text) == 0 && (text[1] == L'x' || text[1] == L'X')) text += 2;
    if (!*text) return false;
    ULONG_PTR result = 0;
    bool overflow = false;
    for (; *text; ++text) {
        const int digit = HexDigit(*text);
        if (digit < 0) return false;
        if (result > MAXULONG_PTR / 16) overflow = true;
        result = (result << 4) | static_cast<ULONG_PTR>(digit);
    }
    value = overflow ? MAXULONG_PTR : negative ? ULONG_PTR(0) - result : result;
    return true;
}

}
