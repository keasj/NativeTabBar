#pragma once

#include "FontSize.h"
#include "SharedTextBuffer.h"

namespace native_tabbar {

struct NativeSettings final {
    std::wstring_view FontFamily() const { return family_.HasValue() ? family_.View() : std::wstring_view(L"Segoe UI"); }
    bool SetFontFamily(std::wstring_view value);
    double fontSize = 11.5;
    bool bold = false;
    bool italic = false;

    static bool ReadXml(SharedTextBuffer<char>& bytes);
    bool LoadXml(SharedTextBuffer<char> bytes);
    bool Load();
    bool Save() const;

private:
    SharedTextBuffer<wchar_t> family_;
    mutable SharedTextBuffer<char> loadedXml_;
    mutable bool checkedFile_ = false;
};

} // namespace native_tabbar
