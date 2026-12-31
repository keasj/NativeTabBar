#include "WideText.h"
#include "NativeSettings.h"
#include "DiagnosticLog.h"
#include "UserDataPath.h"

#include <windows.h>
#include <shlobj.h>

#include <xmllite.h>
#include <shlwapi.h>
#include <wrl/client.h>

#pragma comment(lib, "xmllite.lib")

namespace native_tabbar {
namespace {
constexpr size_t kMaximumSettingsBytes = 1024 * 1024;

class SettingsText {
public:
    bool Append(std::wstring_view text) {
        if (text.size() > kMaximumSettingsBytes - length_) { SetLastError(ERROR_FILE_TOO_LARGE); return false; }
        const size_t required = length_ + text.size();
        if (required > capacity_) {
            const size_t capacity = max(required, min(kMaximumSettingsBytes, max(size_t(64), capacity_ * 2)));
            std::unique_ptr<wchar_t[]> next(new (std::nothrow_t{}) wchar_t[capacity + 1]);
            if (!next) { SetLastError(ERROR_OUTOFMEMORY); return false; }
            if (length_) memcpy(next.get(), data_.get(), length_ * sizeof(wchar_t));
            data_ = std::move(next);
            capacity_ = capacity;
        }
        if (!text.empty()) memcpy(data_.get() + length_, text.data(), text.size() * sizeof(wchar_t));
        length_ = required;
        if (data_) data_[length_] = 0;
        return true;
    }
    void Clear() { length_ = 0; if (data_) data_[0] = 0; }
    const wchar_t* Data() const { return data_ ? data_.get() : L""; }
    size_t Size() const { return length_; }
private:
    std::unique_ptr<wchar_t[]> data_;
    size_t length_ = 0, capacity_ = 0;
};

constexpr size_t kDirectoryCapacity = MAX_PATH + 128;
constexpr size_t kSettingsPathCapacity = kDirectoryCapacity + ARRAYSIZE(UserDataNames::Settings);

bool SettingsPath(wchar_t (&path)[kSettingsPathCapacity], bool createDirectory) {
    wchar_t directory[kDirectoryCapacity];
    if (!GetUserDataDirectory(directory, L"NativeTabBar")) return false;
    if (createDirectory && !CreateDirectoryW(directory, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    return FormatWide(path, L"%s\\%s", directory, UserDataNames::Settings);
}

bool ReadSettingsBytes(const wchar_t* path, SharedTextBuffer<char>& bytes) {
    if (ReadUserDataBytes(path, kMaximumSettingsBytes, [&](DWORD size) { return bytes.Allocate(size); })) return true;
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

struct SettingsFields { SettingsText fontFamily, fontSize, bold, italic; };

bool ReadSettings(std::string_view bytes, SettingsFields& values) {
    if (bytes.empty()) return false;

    Microsoft::WRL::ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), static_cast<UINT>(bytes.size())));
    Microsoft::WRL::ComPtr<IXmlReader> reader;
    if (!stream || FAILED(CreateXmlReader(IID_PPV_ARGS(&reader), nullptr)) ||
        FAILED(reader->SetProperty(XmlReaderProperty_DtdProcessing, DtdProcessing_Prohibit)) ||
        FAILED(reader->SetInput(stream.Get()))) return false;

    struct Field { const wchar_t* name; SettingsText* text; bool seen; };
    Field fields[] = {
        {L"FontFamily", &values.fontFamily, false}, {L"FontSize", &values.fontSize, false},
        {L"IsBold", &values.bold, false}, {L"IsItalic", &values.italic, false}
    };
    SettingsText* field = nullptr;
    XmlNodeType type;
    HRESULT result;
    while ((result = reader->Read(&type)) == S_OK) {
        UINT depth = 0;
        if (FAILED(reader->GetDepth(&depth))) return false;
        if (type == XmlNodeType_Element) {
            const wchar_t* name = nullptr;
            if (FAILED(reader->GetQualifiedName(&name, nullptr))) return false;
            if (depth == 0 && !EqualWideText(name, L"Settings")) return false;
            if (depth == 1) {
                field = nullptr;
                for (auto& candidate : fields) {
                    if (!candidate.seen && EqualWideText(name, candidate.name)) {
                        candidate.seen = true;
                        field = candidate.text;
                        break;
                    }
                }
            } else if (depth == 2 && field) {
                field->Clear();
                field = nullptr;
            }
        } else if (depth == 2 && field &&
            (type == XmlNodeType_Text || type == XmlNodeType_CDATA || type == XmlNodeType_Whitespace)) {
            const wchar_t* value = nullptr;
            UINT length = 0;
            if (FAILED(reader->GetValue(&value, &length))) return false;
            if (length && (!value || !field->Append({value, length}))) return false;
        }
    }
    return result == S_FALSE;
}

bool BuildSettingsXml(const NativeSettings& settings, SharedTextBuffer<char>& bytes) {
    SettingsText xml;
    if (!xml.Append(L"<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<Settings>\r\n  <FontFamily>")) return false;
    std::wstring_view family = settings.FontFamily();
    while (!family.empty()) {
        const size_t next = family.find_first_of(L"&<>\"'");
        if (next == family.npos) { if (!xml.Append(family)) return false; break; }
        if (!xml.Append({family.data(), next})) return false;
        const wchar_t* escape = nullptr;
        switch (family[next]) {
        case L'&': escape = L"&amp;"; break;
        case L'<': escape = L"&lt;"; break;
        case L'>': escape = L"&gt;"; break;
        case L'"': escape = L"&quot;"; break;
        default: escape = L"&apos;"; break;
        }
        if (!xml.Append(escape)) return false;
        family.remove_prefix(next + 1);
    }
    wchar_t sizeText[32]{};
    FormatFontSize(settings.fontSize, FontSizeFormat::Xml, sizeText);
    if (!xml.Append(L"</FontFamily>\r\n  <FontSize>") || !xml.Append(sizeText) ||
        !xml.Append(L"</FontSize>\r\n  <IsBold>") || !xml.Append(settings.bold ? L"true" : L"false") ||
        !xml.Append(L"</IsBold>\r\n  <IsItalic>") || !xml.Append(settings.italic ? L"true" : L"false") ||
        !xml.Append(L"</IsItalic>\r\n</Settings>\r\n")) return false;
    int length = WideCharToMultiByte(CP_UTF8, 0, xml.Data(), static_cast<int>(xml.Size()), nullptr, 0, nullptr, nullptr);
    if (!length) return false;
    if (size_t(length) > kMaximumSettingsBytes) { SetLastError(ERROR_FILE_TOO_LARGE); return false; }
    char* output = bytes.Allocate(length);
    return output && WideCharToMultiByte(CP_UTF8, 0, xml.Data(), static_cast<int>(xml.Size()), output, length, nullptr, nullptr) == length;
}

} // namespace

bool NativeSettings::SetFontFamily(std::wstring_view value) {
    SharedTextBuffer<wchar_t> next;
    wchar_t* output = next.Allocate(value.size());
    if (!output) return false;
    if (!value.empty()) memcpy(output, value.data(), value.size() * sizeof(wchar_t));
    family_ = std::move(next);
    return true;
}

bool NativeSettings::Save() const {
    DiagnosticDuration duration(L"settings-save-ms");
    wchar_t path[kSettingsPathCapacity];
    if (!IsValidFontSize(fontSize) || !SettingsPath(path, true)) return false;
    SharedTextBuffer<char> xml;
    if (!BuildSettingsXml(*this, xml)) {
        DiagnosticEvent(L"settings-save-encode", GetLastError());
        return false;
    }
    UserDataWriteLock writeLock(path);
    if (!writeLock) return false;
    if (checkedFile_) {
        SharedTextBuffer<char> current;
        if (!ReadSettingsBytes(path, current)) return false;
        if (current.View() != loadedXml_.View()) { SetLastError(ERROR_REVISION_MISMATCH); return false; }
    }
    wchar_t temp[kSettingsPathCapacity + ARRAYSIZE(UserDataNames::TempSuffix) - 1];
    if (!FormatWide(temp, L"%s%s", path, UserDataNames::TempSuffix)) { SetLastError(ERROR_FILENAME_EXCED_RANGE); return false; }
    HANDLE file = CreateFileW(temp, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const auto bytes = xml.View();
    DWORD written = 0;
    bool ok = !bytes.empty() &&
        WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) != FALSE &&
        written == bytes.size() &&
        FlushFileBuffers(file) != FALSE;
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (!CloseHandle(file) && ok) { ok = false; error = GetLastError(); }
    if (ok && !MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ok = false; error = GetLastError();
    }
    if (!ok) { DeleteFileW(temp); SetLastError(error); return false; }
    loadedXml_ = std::move(xml);
    checkedFile_ = true;
    return true;
}

bool NativeSettings::ReadXml(SharedTextBuffer<char>& bytes) {
#ifdef NATIVE_TABBAR_TESTS
    wchar_t stall[2]{};
    if (GetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_STALL_SETTINGS", stall, 2) == 1 && stall[0] == L'1') Sleep(8000);
#endif
    wchar_t path[kSettingsPathCapacity];
    bytes = {};
    return SettingsPath(path, false) && ReadSettingsBytes(path, bytes);
}

bool NativeSettings::Load() {
    DiagnosticDuration duration(L"settings-load-ms");
    SharedTextBuffer<char> bytes;
    if (!ReadXml(bytes)) {
        loadedXml_ = {};
        checkedFile_ = true;
        return false;
    }
    return LoadXml(std::move(bytes));
}

bool NativeSettings::LoadXml(SharedTextBuffer<char> bytes) {
    checkedFile_ = true;
    loadedXml_ = std::move(bytes);
    if (loadedXml_.View().empty()) return true;
    SettingsFields values;
    if (!ReadSettings(loadedXml_.View(), values)) return false;
    if (values.fontFamily.Size() && !SetFontFamily({values.fontFamily.Data(), values.fontFamily.Size()})) return false;
    double parsed = 0;
    if (ParseFontSizeNumber(values.fontSize.Data(), values.fontSize.Size(), parsed)) fontSize = max(8.0, min(32.0, parsed));
    if (EqualWideTextIgnoreAsciiCase(values.bold.Data(), L"true")) bold = true;
    else if (EqualWideTextIgnoreAsciiCase(values.bold.Data(), L"false")) bold = false;
    if (EqualWideTextIgnoreAsciiCase(values.italic.Data(), L"true")) italic = true;
    else if (EqualWideTextIgnoreAsciiCase(values.italic.Data(), L"false")) italic = false;
    return true;
}

} // namespace native_tabbar
