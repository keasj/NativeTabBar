#pragma once

#include <sal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#ifdef _M_IX86
#include <immintrin.h>
#endif

namespace native_tabbar {

// The app uses literal formats with wide strings, pointers and integers.
// Return false on truncation and always terminate the prefix that fits.
inline bool FormatWideV(wchar_t* buffer, size_t capacity, const wchar_t* format, va_list args) {
    if (!capacity) return false;
    wchar_t* out = buffer;
    wchar_t* const end = buffer + capacity - 1;
    const auto append = [&](wchar_t c) {
        if (out == end) return false;
        *out++ = c;
        return true;
    };
    bool ok = true;
    while (ok && *format) {
        const wchar_t literal = *format++;
        if (literal != L'%') { ok = append(literal); continue; }
        if (*format == L'%') { ++format; ok = append(L'%'); continue; }
        if (*format == L's') {
            ++format;
            const wchar_t* text = va_arg(args, const wchar_t*);
            if (!text) text = L"(null)";
            while (ok && *text) ok = append(*text++);
            continue;
        }

        unsigned width = 0;
        if (*format == L'0') {
            ++format;
            while (*format >= L'0' && *format <= L'9' && width <= 32)
                width = width * 10 + static_cast<unsigned>(*format++ - L'0');
            if (width > 32) { ok = false; break; }
        }
        int longs = 0;
        while (*format == L'l' && longs < 2) { ++format; ++longs; }
        const wchar_t type = *format;
        if (!type) { ok = false; break; }
        ++format;
        uint64_t number;
        unsigned radix = 10;
        if (type == L'd') {
            const int64_t signedValue = longs == 2 ? va_arg(args, long long) :
                longs == 1 ? va_arg(args, long) : va_arg(args, int);
            number = static_cast<uint64_t>(signedValue);
            if (signedValue < 0) {
                if (!append(L'-')) { ok = false; break; }
                if (width) --width;
                number = 0 - number;
            }
        } else if (type == L'p') {
            number = reinterpret_cast<uintptr_t>(va_arg(args, void*));
            radix = 16;
            width = sizeof(void*) * 2;
        } else if (type == L'u' || type == L'x' || type == L'X') {
            number = longs == 2 ? va_arg(args, unsigned long long) :
                longs == 1 ? va_arg(args, unsigned long) : va_arg(args, unsigned int);
            if (type != L'u') radix = 16;
        } else {
            ok = false;
            break;
        }
        const wchar_t* digits = type == L'x' ? L"0123456789abcdef" : L"0123456789ABCDEF";
        wchar_t reversed[32];
        unsigned count = 0;
        do {
#ifdef _M_IX86
            // Divide one word at a time so the low quotient fits in EAX.
            const unsigned high = static_cast<unsigned>(number >> 32);
            const uint64_t low = (uint64_t(high % radix) << 32) | static_cast<unsigned>(number);
            unsigned remainder;
            number = (uint64_t(high / radix) << 32) | _udiv64(low, radix, &remainder);
            reversed[count++] = digits[remainder];
#else
            reversed[count++] = digits[number % radix];
            number /= radix;
#endif
        } while (number);
        while (count < width) reversed[count++] = L'0';
        while (ok && count > 0) {
            ok = append(reversed[count - 1]);
            --count;
        }
    }
    *out = L'\0';
    return ok;
}

template<size_t N>
bool FormatWide(_Out_writes_z_(N) wchar_t (&buffer)[N], const wchar_t* format, ...) {
    va_list args;
    va_start(args, format);
    const bool ok = FormatWideV(buffer, N, format, args);
    va_end(args);
    return ok;
}

}
