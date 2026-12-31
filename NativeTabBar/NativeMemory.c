#include <stddef.h>
#include <stdint.h>
#include <intrin.h>

// MSVC marks x64 objects containing hardware floating-point operations with this symbol.
int _fltused = 0x9875;

#pragma intrinsic(__movsb, __stosb)
#ifndef _DEBUG
#pragma function(memcpy, memmove, memset, memcmp, strlen, wcslen)
#endif

void* __cdecl memcpy(void* destination, const void* source, size_t count) {
    __movsb((unsigned char*)destination, (const unsigned char*)source, count);
    return destination;
}

void* __cdecl memset(void* destination, int value, size_t count) {
    __stosb((unsigned char*)destination, (unsigned char)value, count);
    return destination;
}

void* __cdecl memmove(void* destination, const void* source, size_t count) {
    unsigned char* out = (unsigned char*)destination;
    const unsigned char* in = (const unsigned char*)source;
    if ((uintptr_t)out <= (uintptr_t)in || (uintptr_t)out - (uintptr_t)in >= count) {
        __movsb(out, in, count);
    } else {
        while (count) {
            --count;
            out[count] = in[count];
        }
    }
    return destination;
}

int __cdecl memcmp(const void* left, const void* right, size_t count) {
    const unsigned char* a = (const unsigned char*)left;
    const unsigned char* b = (const unsigned char*)right;
    for (size_t i = 0; i < count; ++i) {
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    }
    return 0;
}

size_t __cdecl strlen(const char* text) {
    const char* end = text;
    while (*end) ++end;
    return (size_t)(end - text);
}

size_t __cdecl wcslen(const wchar_t* text) {
    const wchar_t* end = text;
    while (*end) ++end;
    return (size_t)(end - text);
}

size_t __cdecl strnlen(const char* text, size_t limit) {
    size_t length = 0;
    while (length < limit && text[length]) ++length;
    return length;
}

size_t __cdecl wcsnlen(const wchar_t* text, size_t limit) {
    size_t length = 0;
    while (length < limit && text[length]) ++length;
    return length;
}
