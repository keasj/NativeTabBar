#pragma once
#include "WideFormat.h"
#include <windows.h>
#include <memory>
#include <new>
#include <string>
#include <cwchar>
namespace native_tabbar {
// Diagnostics must not change an API caller's error observation.
class DiagnosticErrorGuard final {
public:
    DiagnosticErrorGuard() : error_(GetLastError()) {}
    ~DiagnosticErrorGuard() { SetLastError(error_); }
private:
    DWORD error_;
};
_Success_(return)
inline bool DiagnosticLogPath(const wchar_t* name, _Out_writes_z_(32768) wchar_t (&path)[32768], size_t& length) noexcept {
    path[0] = L'\0';
    DWORD count = GetEnvironmentVariableW(L"NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY", path, ARRAYSIZE(path));
    if (!count) count = GetTempPathW(ARRAYSIZE(path), path);
    if (!count || count >= ARRAYSIZE(path)) return false;
    const bool slash = path[count - 1] != L'\\' && path[count - 1] != L'/';
    const size_t nameLength = wcslen(name);
    if (nameLength >= ARRAYSIZE(path) - count - size_t(slash)) return false;
    if (slash) path[count++] = L'\\';
    memcpy(path + count, name, (nameLength + 1) * sizeof(wchar_t));
    length = count + nameLength;
    return true;
}
inline bool DiagnosticsEnabled(bool allowDefault = true) {
    wchar_t value[2]{};
    const DWORD length = GetEnvironmentVariableW(L"NATIVE_TABBAR_DIAGNOSTICS", value, 2);
#ifdef NATIVE_TABBAR_DEFAULT_DIAGNOSTICS
    if (allowDefault && !length && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return true;
#else
    (void)allowDefault;
#endif
    return length == 1 && value[0] == L'1';
}
// Paths are sensitive even when performance diagnostics are enabled.
inline const wchar_t* DiagnosticLocation(std::wstring_view location) {
    wchar_t value[2]{};
    return DiagnosticsEnabled(false) &&
        GetEnvironmentVariableW(L"NATIVE_TABBAR_DIAGNOSTIC_PATHS", value, 2) == 1 && value[0] == L'1'
        ? (location.empty() ? L"" : location.data()) : L"(redacted)";
}
#ifdef NATIVE_TABBAR_TESTS
inline thread_local DWORD diagnosticWaitResultForTest = WAIT_FAILED;
#endif
// One current file plus three archived generations, each at most 1 MiB.
// All writers (including Shell helper processes) use the same session mutex.
inline bool AppendDiagnosticLog(const wchar_t* name, const wchar_t* line) noexcept {
    DiagnosticErrorGuard errorGuard;
#ifdef NATIVE_TABBAR_TESTS
    diagnosticWaitResultForTest = WAIT_FAILED;
#endif
    if (!DiagnosticsEnabled()) return false;
    struct LogPath { wchar_t text[32768]; };
    std::unique_ptr<LogPath> storage(new (std::nothrow_t{}) LogPath);
    if (!storage) return false;
    auto& path = storage->text;
    size_t pathLength = 0;
    if (!DiagnosticLogPath(name, path, pathLength)) return false;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    constexpr DWORD limit = 1024 * 1024;
    if (bytes <= 1 || static_cast<DWORD>(bytes - 1) > limit) return false;
    std::unique_ptr<char[]> utf8(new (std::nothrow_t{}) char[bytes]);
    if (!utf8 || !WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.get(), bytes, nullptr, nullptr)) return false;
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\NativeTabBar.DiagnosticLogWriter");
    if (!mutex) return false;
    const DWORD waited = WaitForSingleObject(mutex, 50);
#ifdef NATIVE_TABBAR_TESTS
    diagnosticWaitResultForTest = waited;
#endif
    const bool acquired = waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED;
    struct Lock {
        HANDLE handle; bool acquired;
        ~Lock() { if (acquired) ReleaseMutex(handle); CloseHandle(handle); }
    } lock{mutex, acquired};
    // Logging must not hang the UI behind a stalled or inaccessible writer.
    if (!acquired) return false;
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    struct File {
        HANDLE handle;
        ~File() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
    } owned{file};
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length)) return false;
    if (length.QuadPart + bytes - 1 > limit) {
        CloseHandle(file); owned.handle = INVALID_HANDLE_VALUE;
        if (pathLength + 3 > ARRAYSIZE(path)) return false;
        std::unique_ptr<wchar_t[]> destination(new (std::nothrow_t{}) wchar_t[pathLength + 3]);
        if (!destination) return false;
        path[pathLength] = L'.';
        path[pathLength + 2] = 0;
        memcpy(destination.get(), path, (pathLength + 1) * sizeof(wchar_t));
        destination[pathLength + 2] = 0;
        for (int generation = 3; generation >= 1; --generation) {
            if (generation == 1) path[pathLength] = 0;
            else path[pathLength + 1] = static_cast<wchar_t>(L'0' + generation - 1);
            destination[pathLength + 1] = static_cast<wchar_t>(L'0' + generation);
            if (!MoveFileExW(path, destination.get(), MOVEFILE_REPLACE_EXISTING) &&
                GetLastError() != ERROR_FILE_NOT_FOUND) return false;
        }
        file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        owned.handle = file;
        if (file == INVALID_HANDLE_VALUE) return false;
    }
    DWORD written = 0;
    return WriteFile(file, utf8.get(), static_cast<DWORD>(bytes - 1), &written, nullptr) &&
        written == static_cast<DWORD>(bytes - 1);
}
// Callers pass fixed operation labels only; never user paths or input values.
inline void DiagnosticEvent(const wchar_t* operation, DWORD code) {
    DiagnosticErrorGuard errorGuard;
    if (!DiagnosticsEnabled()) return;
    wchar_t line[192]{};
    if (!FormatWide(line, L"NativeTabBar operation=%s code=%lu\r\n", operation, static_cast<unsigned long>(code))) line[0] = 0;
    OutputDebugStringW(line);
    AppendDiagnosticLog(L"NativeTabBar.operations.log", line);
}
// Timing labels contain no paths. Preserve the caller's Win32 error.
class DiagnosticDuration final {
public:
    explicit DiagnosticDuration(const wchar_t* operation) : operation_(operation) {
        const DWORD error = GetLastError();
        enabled_ = DiagnosticsEnabled();
        started_ = enabled_ ? GetTickCount64() : 0;
        SetLastError(error);
    }
    ~DiagnosticDuration() {
        if (!enabled_) return;
        const DWORD error = GetLastError();
        const ULONGLONG elapsed = GetTickCount64() - started_;
        if (elapsed >= 100) DiagnosticEvent(operation_, static_cast<DWORD>(min(elapsed, 0xffffffffULL)));
        SetLastError(error);
    }
private:
    const wchar_t* operation_;
    bool enabled_;
    ULONGLONG started_;
};
}
