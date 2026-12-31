#pragma once

#include <stddef.h>

namespace native_tabbar {

inline bool IsValidFontSize(double size) {
    return size >= 8.0 && size <= 32.0;
}

bool ParseFontSizeNumber(const wchar_t* text, size_t length, double& value);
enum class FontSizeFormat { Display, Xml };
void FormatFontSize(double value, FontSizeFormat format, wchar_t (&text)[32]);

}
