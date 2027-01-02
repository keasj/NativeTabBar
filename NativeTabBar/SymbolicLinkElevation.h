#pragma once

#include <string_view>
#include <windows.h>
#include <wrl/wrappers/corewrappers.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <wincrypt.h>
#include <string>
#include <vector>
#include "DiagnosticLog.h"
#include "WideText.h"
#include "ShellShortcut.h"
#include "SharedTextBuffer.h"

namespace native_tabbar {
struct SymbolicLinkRequest { std::wstring_view target, source; bool directory = false; bool shortcut = false; };

class LinkRetries {
    struct Entry : SymbolicLinkRequest { SharedTextBuffer<wchar_t> ownedTarget; Entry* next = nullptr; };
    Entry* first_ = nullptr;
    Entry* last_ = nullptr;
    size_t count_ = 0;
public:
    LinkRetries() = default;
    LinkRetries(const LinkRetries&) = delete;
    LinkRetries& operator=(const LinkRetries&) = delete;
    ~LinkRetries() {
        while (first_) { auto entry = first_; first_ = entry->next; delete entry; }
    }
    bool Add(SharedTextBuffer<wchar_t> target, std::wstring_view source, bool directory, bool shortcut) {
        if (count_ == 4096) return false;
        auto entry = new (std::nothrow_t{}) Entry;
        if (!entry) return false;
        entry->ownedTarget = std::move(target);
        entry->target = entry->ownedTarget.View();
        entry->source = source;
        entry->directory = directory;
        entry->shortcut = shortcut;
        if (last_) last_->next = entry;
        else first_ = entry;
        last_ = entry;
        ++count_;
        return true;
    }
    struct Iterator {
        const Entry* entry;
        const SymbolicLinkRequest& operator*() const { return *entry; }
        Iterator& operator++() { entry = entry->next; return *this; }
        bool operator!=(Iterator other) const { return entry != other.entry; }
    };
    size_t size() const { return count_; }
    Iterator begin() const { return {first_}; }
    Iterator end() const { return {nullptr}; }
};
constexpr DWORD kLinkRequestLimit = 1024 * 1024;
constexpr wchar_t kLinkWorkerArgument[] = L"--native-create-symbolic-links";

inline bool AbsoluteLinkPath(std::wstring_view path) {
    WORD type = 0;
    return !path.empty() && !IsDriveRelativePath(path) && path.find(L'\0') == std::wstring::npos &&
        ((path.size() >= 3 && path[1] == L':' && GetStringTypeW(CT_CTYPE1, path.data(), 1, &type) &&
          (type & C1_ALPHA) && (path[2] == L'\\' || path[2] == L'/')) ||
         (path.size() > 2 && path[0] == L'\\' && path[1] == L'\\' && !PathIsRelativeW(path.data())));
}

_Success_(return)
inline bool LinkRequestHash(std::wstring_view payload, _Out_writes_z_(65) wchar_t (&text)[65]) {
    if (payload.empty() || payload.size() > kLinkRequestLimit / sizeof(wchar_t)) return {};
    HCRYPTPROV provider = 0; HCRYPTHASH hash = 0;
    BYTE digest[32]{}; DWORD length = sizeof(digest);
    bool ok = CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT) != FALSE &&
        CryptCreateHash(provider, CALG_SHA_256, 0, 0, &hash) != FALSE &&
        CryptHashData(hash, reinterpret_cast<const BYTE*>(payload.data()), static_cast<DWORD>(payload.size() * sizeof(wchar_t)), 0) != FALSE &&
        CryptGetHashParam(hash, HP_HASHVAL, digest, &length, 0) != FALSE && length == sizeof(digest);
    if (hash) CryptDestroyHash(hash);
    if (provider) CryptReleaseContext(provider, 0);
    if (!ok) return {};
    const wchar_t hex[] = L"0123456789abcdef";
    text[64] = 0;
    for (size_t i = 0; i < sizeof(digest); ++i) { text[i * 2] = hex[digest[i] >> 4]; text[i * 2 + 1] = hex[digest[i] & 15]; }
    return true;
}

constexpr wchar_t kLinkRequestHeader[] = L"NativeTabBar-links-v1";
template<class Links>
DWORD SerializeLinkRequests(const Links& links,
    std::unique_ptr<wchar_t[]>& payload, size_t& length) {
    if (!links.size() || links.size() > 4096) return ERROR_INVALID_DATA;
    size_t count = ARRAYSIZE(kLinkRequestHeader);
    constexpr size_t limit = kLinkRequestLimit / sizeof(wchar_t);
    for (const auto& link : links) {
        if (!AbsoluteLinkPath(link.target) || !AbsoluteLinkPath(link.source)) return ERROR_INVALID_DATA;
        for (const auto size : {link.target.size(), link.source.size(), size_t(1)}) {
            if (size >= limit - count) return ERROR_INVALID_DATA;
            count += size + 1;
        }
    }
    std::unique_ptr<wchar_t[]> data(new (std::nothrow_t{}) wchar_t[count]);
    if (!data) return ERROR_NOT_ENOUGH_MEMORY;
    memcpy(data.get(), kLinkRequestHeader, sizeof(kLinkRequestHeader));
    wchar_t* next = data.get() + ARRAYSIZE(kLinkRequestHeader);
    for (const auto& link : links) {
        for (const auto* field : {&link.target, &link.source}) {
            memcpy(next, field->data(), field->size() * sizeof(wchar_t));
            next += field->size();
            *next++ = 0;
        }
        *next++ = link.shortcut ? L'2' : link.directory ? L'1' : L'0';
        *next++ = 0;
    }
    payload = std::move(data);
    length = count;
    return ERROR_SUCCESS;
}

inline bool NextLinkField(std::wstring_view& input, std::wstring_view& field) {
    const size_t end = input.find(L'\0');
    if (end == std::wstring_view::npos) return false;
    field = {input.data(), end};
    input.remove_prefix(end + 1);
    return true;
}

template<class Visitor>
bool VisitLinkRequests(std::wstring_view payload, Visitor visit) {
    std::wstring_view header;
    if (payload.size() > kLinkRequestLimit / sizeof(wchar_t) || !NextLinkField(payload, header) ||
        header != kLinkRequestHeader || payload.empty()) return false;
    unsigned count = 0;
    while (!payload.empty()) {
        std::wstring_view target, source, flag;
        if (++count > 4096 || !NextLinkField(payload, target) || !NextLinkField(payload, source) ||
            !NextLinkField(payload, flag) || flag.size() != 1 || flag[0] < L'0' || flag[0] > L'2' ||
            !AbsoluteLinkPath(target) || !AbsoluteLinkPath(source)) return false;
        visit(target.data(), source.data(), flag[0]);
    }
    return true;
}

struct LinkRequestFile {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~LinkRequestFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};

using LinkEvent = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::EventTraits>;

inline void CALLBACK StopLinkHelper(void*, BOOLEAN) {
    // Only the dedicated helper owns this callback. Its filesystem call may never return.
    TerminateProcess(GetCurrentProcess(), ERROR_CANCELLED);
}

inline DWORD RunSymbolicLinkWorker(const wchar_t* path, const wchar_t* expectedHash, const wchar_t* cancelName = nullptr) {
    LinkEvent cancel;
    struct Registration {
        HANDLE wait = nullptr;
        ~Registration() {
            if (wait && !UnregisterWaitEx(wait, INVALID_HANDLE_VALUE))
                DiagnosticEvent(L"link-unregister-wait", GetLastError());
        }
    } registration;
    if (cancelName) {
        cancel.Attach(OpenEventW(SYNCHRONIZE, FALSE, cancelName));
        if (!cancel.Get()) return GetLastError();
        if (WaitForSingleObject(cancel.Get(), 0) == WAIT_OBJECT_0) return ERROR_CANCELLED;
        if (!RegisterWaitForSingleObject(&registration.wait, cancel.Get(), StopLinkHelper, nullptr, INFINITE, WT_EXECUTEONLYONCE))
            return GetLastError();
    }
    if (!path || !expectedHash || wcslen(expectedHash) != 64) return ERROR_INVALID_DATA;
    LinkRequestFile file;
    file.handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file.handle == INVALID_HANDLE_VALUE) return GetLastError();
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.handle, &size) || size.QuadPart <= 0 || size.QuadPart > kLinkRequestLimit ||
        static_cast<size_t>(size.QuadPart) % sizeof(wchar_t)) return ERROR_INVALID_DATA;
    const size_t count = static_cast<size_t>(size.QuadPart) / sizeof(wchar_t);
    std::unique_ptr<wchar_t[]> data(new (std::nothrow_t{}) wchar_t[count]);
    if (!data) return ERROR_NOT_ENOUGH_MEMORY;
    DWORD read = 0;
    if (!ReadFile(file.handle, data.get(), static_cast<DWORD>(size.QuadPart), &read, nullptr) || read != size.QuadPart)
        return ERROR_INVALID_DATA;
    std::wstring_view payload(data.get(), count);
    wchar_t hash[65];
    if (!LinkRequestHash(payload, hash) || std::wstring_view(hash) != expectedHash) return ERROR_INVALID_DATA;
    // Validate every record before creating the first link.
    if (!VisitLinkRequests(payload, [](const wchar_t*, const wchar_t*, wchar_t) {})) return ERROR_INVALID_DATA;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return static_cast<DWORD>(initialized);
    DWORD result = ERROR_SUCCESS;
    VisitLinkRequests(payload, [&](const wchar_t* target, const wchar_t* source, wchar_t flag) {
        if (flag == L'2') {
            const DWORD error = SaveShellShortcut(source, target);
            if (error != ERROR_SUCCESS) result = error;
        } else if (!CreateSymbolicLinkW(target, source, flag == L'1' ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0)) result = GetLastError();
    });
    CoUninitialize();
    return result;
}

inline DWORD LaunchSymbolicLinkWorker(const wchar_t* path, const wchar_t* hash, HANDLE closing = nullptr, const wchar_t* suffix = nullptr) {
    struct LaunchBuffers { wchar_t module[32768], arguments[32768]; };
    std::unique_ptr<LaunchBuffers> buffers(new (std::nothrow_t{}) LaunchBuffers);
    if (!buffers) return ERROR_NOT_ENOUGH_MEMORY;
    auto& module = buffers->module;
    DWORD length = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
    if (!length || length >= ARRAYSIZE(module)) return ERROR_BAD_PATHNAME;
    auto& arguments = buffers->arguments;
    LinkEvent cancel;
    wchar_t name[96]{};
    if (closing) {
        if (WaitForSingleObject(closing, 0) == WAIT_OBJECT_0) return ERROR_CANCELLED;
        if (!suffix || !FormatWide(name, L"Local\\NativeTabBar.LinkCancel.%s", suffix)) return ERROR_INVALID_PARAMETER;
        cancel.Attach(CreateEventW(nullptr, TRUE, FALSE, name));
        const DWORD error = GetLastError();
        if (!cancel.Get() || error == ERROR_ALREADY_EXISTS) return error;
    }
    if (!FormatWide(arguments, L"%s \"%s\" %s%s%s", kLinkWorkerArgument, path, hash, closing ? L" " : L"", name))
        return ERROR_BAD_PATHNAME;
    SHELLEXECUTEINFOW launch{sizeof(launch)};
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"runas"; launch.lpFile = module; launch.lpParameters = arguments; launch.nShow = SW_HIDE;
    if (!ShellExecuteExW(&launch)) return GetLastError();
    buffers.reset();
    if (!launch.hProcess) return ERROR_PROCESS_ABORTED;
    DWORD result = ERROR_PROCESS_ABORTED;
    HANDLE handles[] = {launch.hProcess, closing};
    DWORD waited = WaitForMultipleObjects(closing ? 2 : 1, handles, FALSE, INFINITE);
    if (waited == WAIT_OBJECT_0 + 1) {
        waited = WaitForSingleObject(launch.hProcess, 5000);
        if (waited == WAIT_TIMEOUT) {
            SetEvent(cancel.Get());
            waited = WaitForSingleObject(launch.hProcess, 2000);
            result = ERROR_CANCELLED;
        }
    }
    if (waited == WAIT_OBJECT_0) GetExitCodeProcess(launch.hProcess, &result);
    CloseHandle(launch.hProcess);
    return result;
}

using LinkWorkerLauncher = DWORD (*)(const wchar_t*, const wchar_t*);
#ifdef NATIVE_TABBAR_TESTS
inline LinkWorkerLauncher testLinkWorkerLauncher = nullptr;
#endif
inline DWORD ElevateSymbolicLinks(const LinkRetries& links, HANDLE closing = nullptr) {
    std::unique_ptr<wchar_t[]> payload;
    size_t count = 0;
    const DWORD error = SerializeLinkRequests(links, payload, count);
    if (error != ERROR_SUCCESS) return error;
    wchar_t hash[65];
    if (!LinkRequestHash({payload.get(), count}, hash)) return ERROR_INVALID_DATA;
    struct RequestBuffers { wchar_t directory[32768], path[32768]; };
    std::unique_ptr<RequestBuffers> buffers(new (std::nothrow_t{}) RequestBuffers);
    if (!buffers) return ERROR_NOT_ENOUGH_MEMORY;
    auto& directory = buffers->directory;
    wchar_t suffix[40]{}; GUID id{};
    DWORD length = GetTempPathW(ARRAYSIZE(directory), directory);
    if (!length || length >= ARRAYSIZE(directory) || FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, ARRAYSIZE(suffix))) return ERROR_BAD_PATHNAME;
    auto& path = buffers->path;
    if (!FormatWide(path, L"%sNativeTabBar-links-%s.bin", directory, suffix)) return ERROR_BAD_PATHNAME;
    LinkRequestFile file;
    file.handle = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file.handle == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD written = 0, bytes = static_cast<DWORD>(count * sizeof(wchar_t));
    if (!WriteFile(file.handle, payload.get(), bytes, &written, nullptr) || written != bytes || !FlushFileBuffers(file.handle)) return ERROR_WRITE_FAULT;
    // Keep the write handle open without FILE_SHARE_WRITE/DELETE through UAC
    // and worker completion. SHA-256 also binds the helper to these exact bytes.
#ifdef NATIVE_TABBAR_TESTS
    if (testLinkWorkerLauncher) return testLinkWorkerLauncher(path, hash);
#endif
    return LaunchSymbolicLinkWorker(path, hash, closing, suffix);
}
}
