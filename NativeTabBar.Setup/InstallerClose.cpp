#include <initializer_list>
#include <windows.h>
#include <tlhelp32.h>
#include <sddl.h>
#include <shellapi.h>
#include <wrl/wrappers/corewrappers.h>

namespace {
using Handle = Microsoft::WRL::Wrappers::FileHandle;

enum class Match { No, Yes, Error };

// A process can exit between the snapshot, OpenProcess and any identity query.
// Check the same handle so a reused PID cannot hide a live process's error.
Match IdentityQueryFailed(HANDLE process) {
    DWORD code = 0;
    return GetExitCodeProcess(process, &code) && code != STILL_ACTIVE ? Match::No : Match::Error;
}

Match Matches(DWORD pid, const wchar_t* target, PSID owner) {
    HANDLE opened = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!opened) return GetLastError() == ERROR_INVALID_PARAMETER ? Match::No : Match::Error;
    Handle process(opened);

    wchar_t path[32768];
    DWORD length = ARRAYSIZE(path);
    if (!QueryFullProcessImageNameW(process.Get(), 0, path, &length)) return IdentityQueryFailed(process.Get());
    if (CompareStringOrdinal(path, -1, target, -1, TRUE) != CSTR_EQUAL) return Match::No;

    HANDLE raw = nullptr;
    if (!OpenProcessToken(process.Get(), TOKEN_QUERY, &raw)) return IdentityQueryFailed(process.Get());
    Handle token(raw);
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    if (!GetTokenInformation(token.Get(), TokenUser, buffer, sizeof(buffer), &size)) return IdentityQueryFailed(process.Get());
    return EqualSid(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid, owner) ? Match::Yes : Match::No;
}

Match Running(const wchar_t* target, PSID owner) {
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot.IsValid()) return Match::Error;
    PROCESSENTRY32W entry{ sizeof(entry) };
    if (!Process32FirstW(snapshot.Get(), &entry)) return Match::Error;
    do {
        if (CompareStringOrdinal(entry.szExeFile, -1, L"NativeTabBar.exe", -1, TRUE) != CSTR_EQUAL) continue;
        const Match match = Matches(entry.th32ProcessID, target, owner);
        if (match != Match::No) return match;
    } while (Process32NextW(snapshot.Get(), &entry));
    return GetLastError() == ERROR_NO_MORE_FILES ? Match::No : Match::Error;
}

bool Close(const wchar_t* target, PSID owner) {
    const Match initial = Running(target, owner);
    if (initial != Match::Yes) return initial == Match::No;

    // Match the application's setup-close protocol, including message-only windows.
    // Never run a binary supplied by TARGETDIR or interrupt pending file operations.
    for (HWND parent : { HWND(nullptr), HWND_MESSAGE }) {
        HWND window = nullptr;
        while ((window = FindWindowExW(parent, window, L"NativeTabBar.NativeShell", nullptr)) != nullptr) {
            DWORD pid = 0;
            if (GetWindowThreadProcessId(window, &pid) && Matches(pid, target, owner) == Match::Yes)
                PostMessageW(window, WM_CLOSE, 0, 0);
        }
    }

    const ULONGLONG deadline = GetTickCount64() + 10000;
    for (;;) {
        const Match remaining = Running(target, owner);
        if (remaining != Match::Yes) return remaining == Match::No;
        if (GetTickCount64() >= deadline) return false;
        Sleep(100);
    }
}
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int count = 0;
    LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &count);
    PSID owner = nullptr;
    bool ok = false;
    if (args && count == 3 && *args[1] && ConvertStringSidToSidW(args[2], &owner)) {
        ok = Close(args[1], owner);
        LocalFree(owner);
    }
    LocalFree(args);
    return ok ? 0 : 1;
}
