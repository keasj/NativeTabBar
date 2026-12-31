#include "FontSize.h"
#include "NumberText.h"
#include <stdint.h>
#include <string.h>

namespace native_tabbar {
namespace {

// A binary64 rounding boundary has at most 768 significant decimal digits.
// With 768 retained digits and decimal point positions -323..309, both sides
// of the normalized fraction fit in 2,660 bits, including its rounding bit.
class Magnitude {
public:
    explicit Magnitude(uint32_t initial) { words_[0] = initial; }
    void MultiplyAdd(uint32_t factor, uint32_t carry = 0) {
        for (int i = 0; i < used_; ++i) {
            const uint64_t product = static_cast<uint64_t>(words_[i]) * factor + carry;
            words_[i] = static_cast<uint32_t>(product);
            carry = static_cast<uint32_t>(product >> 32);
        }
        if (carry) words_[used_++] = carry;
    }
    int Bits() const {
        int bits = (used_ - 1) * 32;
        for (uint32_t top = words_[used_ - 1]; top; top >>= 1) ++bits;
        return bits;
    }
    int Compare(const Magnitude& other) const {
        if (used_ != other.used_) return used_ - other.used_;
        for (int i = used_ - 1; i >= 0; --i)
            if (words_[i] != other.words_[i]) return words_[i] < other.words_[i] ? -1 : 1;
        return 0;
    }
    void Subtract(const Magnitude& other) {
        uint64_t borrow = 0;
        for (int i = 0; i < used_; ++i) {
            const uint64_t sub = borrow + (i < other.used_ ? other.words_[i] : 0);
            borrow = words_[i] < sub;
            words_[i] -= static_cast<uint32_t>(sub);
        }
        while (used_ > 1 && !words_[used_ - 1]) --used_;
    }
private:
    uint32_t words_[84];
    int used_ = 1;
};

bool ToDouble(Magnitude& numerator, Magnitude& denominator, int binaryScale, bool sticky, bool negative, double& value) {
    const int shift = numerator.Bits() - denominator.Bits();
    for (int i = 0; i < shift; ++i) denominator.MultiplyAdd(2);
    for (int i = shift; i < 0; ++i) numerator.MultiplyAdd(2);
    int exponent = binaryScale + shift;
    if (numerator.Compare(denominator) < 0) { numerator.MultiplyAdd(2); --exponent; }
    if (exponent < -1075 || exponent > 1023) return false;

    uint64_t significand = 0;
    const int bits = exponent < -1022 ? exponent + 1075 : 53;
    for (int i = 0; i < bits; ++i) {
        significand <<= 1;
        if (numerator.Compare(denominator) >= 0) { numerator.Subtract(denominator); ++significand; }
        numerator.MultiplyAdd(2);
    }
    const int halfway = numerator.Compare(denominator);
    if (halfway > 0 || (halfway == 0 && (sticky || (significand & 1)))) ++significand;
    uint64_t encoding = significand;
    if (exponent >= -1022) encoding += static_cast<uint64_t>(exponent + 1022) << 52;
    if (!encoding || encoding >= (0x7ffULL << 52)) return false;
    if (negative) encoding |= 1ULL << 63;
    memcpy(&value, &encoding, sizeof(value));
    return true;
}

} // namespace

bool ParseFontSizeNumber(const wchar_t* text, size_t length, double& value) {
    size_t i = 0;
    while (i < length && IsNumericSpace(text[i])) ++i;
    const bool negative = i < length && text[i] == L'-';
    if (i < length && (negative || text[i] == L'+')) ++i;
    const bool hex = length - i >= 2 && text[i] == L'0' && (text[i + 1] == L'x' || text[i + 1] == L'X');
    if (hex) i += 2;
    const int radix = hex ? 16 : 10;
    const int limit = hex ? 200 : 768;
    Magnitude numerator(0);
    int storedDigits = 0, kept = 0;
    int64_t point = 0;
    bool dot = false, sawDigit = false, sticky = false;
    for (; i < length; ++i) {
        if (text[i] == L'.' && !dot) { dot = true; continue; }
        const int digit = HexDigit(text[i]);
        if (digit < 0 || digit >= radix) break;
        sawDigit = true;
        if (!dot) ++point;
        // Existing settings keep at most 768 mantissa digits, excluding leading ASCII zeroes.
        if (!storedDigits && text[i] == L'0') { --point; continue; }
        if (storedDigits == 768) continue;
        ++storedDigits;
        if (!kept && !digit) { --point; continue; }
        if (kept < limit) { numerator.MultiplyAdd(radix, digit); ++kept; }
        else if (digit) sticky = true;
    }
    if (!sawDigit) return false;
    int64_t power = 0;
    if (i < length) {
        if (hex ? (text[i] != L'p' && text[i] != L'P') : (text[i] != L'e' && text[i] != L'E')) return false;
        ++i;
        const bool minus = i < length && text[i] == L'-';
        if (i < length && (minus || text[i] == L'+')) ++i;
        if (i == length) return false;
        for (; i < length; ++i) {
            const int digit = HexDigit(text[i]);
            if (digit < 0 || digit >= 10) return false;
            // The previous settings reader limited explicit exponents to 5200.
            // Consume all remaining digits even when the value is out of range.
            if (power <= 5200) power = power * 10 + digit;
        }
        if (minus) power = -power;
    }
    if (!kept) { value = negative ? -0.0 : 0.0; return true; }
    if (power > 5200 || power < -5200) return false;
    point = hex ? point * 4 + power : point + power;
    if (hex ? (point < -1075 || point > 1027) : (point < -323 || point > 309)) return false;
    const int scale = static_cast<int>(point) - kept * (hex ? 4 : 1);
    Magnitude denominator(1);
    if (!hex) {
        for (int j = 0; j < scale; ++j) numerator.MultiplyAdd(5);
        for (int j = scale; j < 0; ++j) denominator.MultiplyAdd(5);
    }
    return ToDouble(numerator, denominator, scale, sticky, negative, value);
}

void FormatFontSize(double value, FontSizeFormat format, wchar_t (&text)[32]) {
    text[0] = L'\0';
    if (!IsValidFontSize(value)) return;
    const bool display = format == FontSizeFormat::Display;
    const int precision = display ? (value < 10 ? 5 : 4) : 6;
    unsigned scaled = static_cast<unsigned>(value);
    double fraction = value - scaled;
    // At 8..32 the fractional part has at most 49 binary places. Each
    // decimal digit can be extracted exactly before rounding the last one.
    for (int i = 0; i < precision; ++i) {
        fraction *= 10;
        const unsigned digit = static_cast<unsigned>(fraction);
        scaled = 10 * scaled + digit;
        fraction -= digit;
    }
    if (fraction > 0.5 || (fraction == 0.5 && (scaled & 1))) ++scaled;
    wchar_t reversed[16];
    int count = 0;
    do {
        if (count == precision) reversed[count++] = L'.';
        reversed[count++] = static_cast<wchar_t>(L'0' + scaled % 10);
        scaled /= 10;
    } while (scaled);
    int length = 0;
    while (count) text[length++] = reversed[--count];
    if (display) {
        while (text[length - 1] == L'0') --length;
        if (text[length - 1] == L'.') --length;
    }
    text[length] = L'\0';
}

}
