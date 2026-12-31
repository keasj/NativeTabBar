#pragma once
#include <windows.h>
#include <shlobj.h>
#include <string>
#include <string_view>
#include "WideFormat.h"
#include "SharedTextBuffer.h"

namespace native_tabbar {
namespace UserDataNames {
inline constexpr wchar_t Tabs[] = L"tabs.txt";
inline constexpr wchar_t Active[] = L"tabs.active.txt";
inline constexpr wchar_t Snapshot[] = L"tabs.snapshot.txt";
inline constexpr wchar_t Settings[] = L"settings.xml";
inline constexpr wchar_t TempSuffix[] = L".tmp";
inline constexpr wchar_t LockSuffix[] = L".lock";

inline bool IsReserved(std::wstring_view name) {
    const auto matches = [&](std::wstring_view value) {
        return name.size() == value.size() &&
            CompareStringOrdinal(name.data(), static_cast<int>(name.size()), value.data(), static_cast<int>(value.size()), TRUE) == CSTR_EQUAL;
    };
    const auto strip = [&](std::wstring_view suffix) {
        if (name.size() <= suffix.size() || CompareStringOrdinal(name.data() + name.size() - suffix.size(),
            static_cast<int>(suffix.size()), suffix.data(), static_cast<int>(suffix.size()), TRUE) != CSTR_EQUAL) return false;
        name.remove_suffix(suffix.size());
        return true;
    };
    // Tabs and settings each own one lock. All four files have a temporary copy.
    if (strip(LockSuffix)) return matches(Tabs) || matches(Settings);
    strip(TempSuffix);
    return matches(Tabs) || matches(Active) || matches(Snapshot) || matches(Settings);
}
} // namespace UserDataNames

template<class Allocate>
bool ReadUserDataBytes(const wchar_t* path, DWORD maximum, Allocate allocate) {
    struct File {
        HANDLE handle;
        ~File() {
            const DWORD error = GetLastError();
            if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
            SetLastError(error);
        }
    } file{CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (file.handle == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size)) return false;
    if (size.QuadPart < 0 || size.QuadPart > maximum) {
        SetLastError(ERROR_FILE_TOO_LARGE);
        return false;
    }
    const DWORD length = static_cast<DWORD>(size.QuadPart);
    char* contents = allocate(length);
    if (!contents) return false;
    DWORD read = 0;
    if (!::ReadFile(file.handle, contents, length, &read, nullptr)) return false;
    if (read != length) { SetLastError(ERROR_HANDLE_EOF); return false; }
    char extra;
    if (!::ReadFile(file.handle, &extra, 1, &read, nullptr)) return false;
    if (read != 0) { SetLastError(ERROR_FILE_INVALID); return false; }
    return true;
}
inline bool ReadUserDataBytes(const std::wstring& path, DWORD maximum, std::string& bytes) {
    std::string contents;
    if (!ReadUserDataBytes(path.c_str(), maximum, [&](DWORD length) {
        contents.resize(length);
        return contents.data();
    })) return false;
    contents.swap(bytes);
    return true;
}

// Serialize publishers across processes/sessions without waiting on the UI.
// The temporary lock disappears when the owner exits, including a crash.
class UserDataWriteLock final {
public:
    explicit UserDataWriteLock(const wchar_t* path) {
        if (!path) { SetLastError(ERROR_INVALID_PARAMETER); return; }
        if (wcslen(path) > 32768 - ARRAYSIZE(UserDataNames::LockSuffix)) { SetLastError(ERROR_FILENAME_EXCED_RANGE); return; }
        SharedTextBuffer<wchar_t> lockPath;
        if (!lockPath.AssignParts({path, UserDataNames::LockSuffix})) { SetLastError(ERROR_OUTOFMEMORY); return; }
        handle_ = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    }
    explicit UserDataWriteLock(const std::wstring& path) : UserDataWriteLock(path.c_str()) {}
    ~UserDataWriteLock() {
        const DWORD error = GetLastError();
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        SetLastError(error);
    }
    explicit operator bool() const { return handle_ != INVALID_HANDLE_VALUE; }
    UserDataWriteLock(const UserDataWriteLock&) = delete;
    UserDataWriteLock& operator=(const UserDataWriteLock&) = delete;
private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

template<size_t N>
_Success_(return)
bool GetUserDataDirectory(_Out_writes_z_(N) wchar_t (&directory)[N], const wchar_t* application) {
#ifdef NATIVE_TABBAR_TESTS
    // Compiled into tests only: never read or write the user's live profile.
    wchar_t temporary[MAX_PATH]{};
    DWORD length = GetTempPathW(MAX_PATH, temporary);
    if (!length || length >= MAX_PATH) return {};
    // The parent creates a fresh run id; helper processes inherit it. Never use
    // a PID as the storage identity: PIDs are reused and differ in each helper.
    struct RunId {
        wchar_t text[40]{};
        RunId() {
            GUID id{};
            if (GetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_RUN_ID", text, ARRAYSIZE(text)) == 38 &&
                text[0] == L'{' && text[37] == L'}' && SUCCEEDED(CLSIDFromString(text, &id))) return;
            if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, text, ARRAYSIZE(text)) ||
                !SetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_RUN_ID", text)) text[0] = 0;
        }
    };
    static const RunId runId;
    wchar_t root[MAX_PATH + 64];
    if (!*runId.text || !FormatWide(root, L"%sNativeTabBar-tests-%s", temporary, runId.text)) return false;
    if (!CreateDirectoryW(root, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    return FormatWide(directory, L"%s\\%s", root, application);
#else
    wchar_t appData[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, appData))) return {};
    return FormatWide(directory, L"%s\\%s", appData, application);
#endif
}
inline std::wstring UserDataDirectory(const wchar_t* application = L"NativeTabBar") {
    struct Directory { wchar_t text[32768]; };
    std::unique_ptr<Directory> directory(new (std::nothrow_t{}) Directory);
    return directory && GetUserDataDirectory(directory->text, application) ? directory->text : L"";
}
inline std::wstring UserDataFile(const wchar_t* name, const wchar_t* application = L"NativeTabBar") {
    std::wstring directory = UserDataDirectory(application);
    return directory.empty() ? std::wstring() : directory + L"\\" + name;
}
}
