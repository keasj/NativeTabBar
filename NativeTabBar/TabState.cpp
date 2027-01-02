#include "WideText.h"
#include "TabState.h"
#include "DiagnosticLog.h"
#include "UserDataPath.h"
#include "ShellExplorer.h"

#include <windows.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <shlwapi.h>

#include <algorithm>
#include <string_view>
#include <limits>
#include <memory>

namespace native_tabbar {
namespace {
constexpr wchar_t kProtectedPrefix[] = L"nativetabbar-dpapi-v1:";
constexpr char kEntropy[] = "NativeTabBar.TabState";
// Earlier NativeTabBar versions used these identifiers in their own data directory.
constexpr wchar_t kPreviousProtectedPrefix[] = L"kjtb-dpapi-v1:";
constexpr char kPreviousEntropy[] = "KjTabBar.TabState";
constexpr size_t kMaximumPersistedBytes = 8 * 1024 * 1024;
constexpr size_t kMaximumSnapshotChars = kMaximumPersistedBytes / sizeof(wchar_t) - 6; // Reserve the ready header.

bool ParseIndex(std::wstring_view digits, size_t maximum, size_t& result) {
    if (digits.empty()) return false;
    size_t value = 0;
    for (wchar_t character : digits) {
        if (character < L'0' || character > L'9') return false;
        const size_t digit = static_cast<size_t>(character - L'0');
        if (value > maximum / 10 || (value == maximum / 10 && digit > maximum % 10)) return false;
        value = value * 10 + digit;
    }
    result = value;
    return true;
}

using WideBuffer = SharedTextBuffer<wchar_t>;

class TextWriter {
public:
    explicit TextWriter(wchar_t* out = nullptr) : out_(out) {}
    bool Append(std::wstring_view text) {
        if (text.size() > SIZE_MAX / sizeof(wchar_t) - 1 - size_) {
            SetLastError(ERROR_FILE_TOO_LARGE);
            return false;
        }
        if (out_ && !text.empty()) memcpy(out_ + size_, text.data(), text.size() * sizeof(wchar_t));
        size_ += text.size();
        return true;
    }
    bool Index(size_t index) {
        wchar_t digits[24];
        return FormatWide(digits, L"%llu", static_cast<unsigned long long>(index)) && Append(digits);
    }
    size_t size() const { return size_; }
private:
    wchar_t* out_;
    size_t size_ = 0;
};

// The same emitter calculates the exact allocation and then fills it.
template<class Emit>
bool BuildText(WideBuffer& output, Emit emit) {
    TextWriter measure;
    if (!emit(measure)) return false;
    WideBuffer staged;
    wchar_t* text = staged.Allocate(measure.size());
    if (!text) return false;
    TextWriter writer(text);
    if (!emit(writer)) return false;
    output = std::move(staged);
    return true;
}

bool DecodeUtf8(std::string_view bytes, WideBuffer& text) {
    if (bytes.empty()) { text = {}; return true; }
    if (bytes.size() > INT_MAX) { SetLastError(ERROR_FILE_TOO_LARGE); return false; }
    const int size = static_cast<int>(bytes.size());
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), size, nullptr, 0);
    if (!length) return false;
    wchar_t* buffer = text.Allocate(length);
    return buffer && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), size, buffer, length) == length;
}

bool ReadStateFile(const wchar_t* path, WideBuffer& text) {
    SharedTextBuffer<char> bytes;
    return ReadUserDataBytes(path, kMaximumPersistedBytes, [&](DWORD count) { return bytes.Allocate(count); }) &&
        DecodeUtf8(bytes.View(), text);
}

struct StateFiles {
    wchar_t directory[MAX_PATH + 128], tabs[MAX_PATH + 160], active[MAX_PATH + 160], snapshot[MAX_PATH + 160];
    bool Backup() const {
        GUID id{};
        wchar_t suffix[40], folder[MAX_PATH + 180], target[MAX_PATH + 220];
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, ARRAYSIZE(suffix)) ||
            !FormatWide(folder, L"%s\\backup-%s", directory, suffix) || !CreateDirectoryW(folder, nullptr)) return false;
        for (const wchar_t* source : {snapshot, tabs, active}) {
            const DWORD attributes = GetFileAttributesW(source);
            if (attributes == INVALID_FILE_ATTRIBUTES) {
                if (GetLastError() == ERROR_FILE_NOT_FOUND) continue;
                return false;
            }
            if (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
                SetLastError(ERROR_INVALID_DATA);
                return false;
            }
            if (!FormatWide(target, L"%s\\%s", folder, PathFindFileNameW(source)) ||
                !CopyFileW(source, target, TRUE)) return false;
        }
        return true;
    }
    bool Resolve() {
        return GetUserDataDirectory(directory, L"NativeTabBar") &&
            FormatWide(tabs, L"%s\\%s", directory, UserDataNames::Tabs) &&
            FormatWide(active, L"%s\\%s", directory, UserDataNames::Active) &&
            FormatWide(snapshot, L"%s\\%s", directory, UserDataNames::Snapshot);
    }
};

#ifdef NATIVE_TABBAR_TESTS
TabState::TestReplaceFile testReplaceFile = nullptr;
#endif
bool ReplaceStateFile(const wchar_t* source, const wchar_t* destination) {
    const auto replace = [&]() {
        constexpr DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH;
#ifdef NATIVE_TABBAR_TESTS
        if (testReplaceFile) return testReplaceFile(source, destination, flags);
#endif
        return MoveFileExW(source, destination, flags) != FALSE;
    };
    if (replace()) return true;
    const DWORD error = GetLastError();
    // An observed transient sharing/access denial can clear immediately. Retry
    // only this atomic replacement once, without sleeping on the UI thread.
    if (error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION) return replace();
    SetLastError(error);
    return false;
}

bool EncodeUtf8(std::wstring_view text, SharedTextBuffer<char>& bytes) {
    if (text.empty()) { bytes = {}; return true; }
    if (text.size() > INT_MAX) { SetLastError(ERROR_FILE_TOO_LARGE); return false; }
    const int chars = static_cast<int>(text.size());
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), chars, nullptr, 0, nullptr, nullptr);
    if (!size) return false;
    char* buffer = bytes.Allocate(size);
    return buffer && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), chars, buffer, size, nullptr, nullptr) == size;
}

bool WriteBytes(const wchar_t* path, std::string_view bytes, DWORD disposition) {
    DiagnosticDuration duration(L"state-write-ms");
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        DiagnosticEvent(L"state-file-create", error); SetLastError(error); return false;
    }
    DWORD written = 0;
    bool ok = ::WriteFile(file, bytes.empty() ? "" : bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
        written == bytes.size() && FlushFileBuffers(file);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    if (!CloseHandle(file)) { if (ok) error = GetLastError(); ok = false; }
    if (!ok) {
        if (disposition == CREATE_NEW) DeleteFileW(path);
        DiagnosticEvent(L"state-file-write-flush-close", error); SetLastError(error);
    }
    return ok;
}

bool WriteFile(const wchar_t* path, std::wstring_view value) {
    SharedTextBuffer<char> bytes;
    return EncodeUtf8(value, bytes) && WriteBytes(path, bytes.View(), CREATE_ALWAYS);
}

struct FreeLocalBytes {
    void operator()(BYTE* data) const noexcept { LocalFree(data); }
};
using LocalBytes = std::unique_ptr<BYTE, FreeLocalBytes>;

bool Protect(std::wstring_view plainText, WideBuffer& result) {
    DiagnosticDuration duration(L"state-protect-ms");
    DATA_BLOB input{};
    DATA_BLOB entropy{};
    DATA_BLOB output{};
    SharedTextBuffer<char> plain;
    if (!EncodeUtf8(plainText, plain)) return false;
    BYTE empty = 0; // DPAPI requires a valid address even for an empty open-tab list.
    input.pbData = plain.View().empty() ? &empty : reinterpret_cast<BYTE*>(const_cast<char*>(plain.View().data()));
    input.cbData = static_cast<DWORD>(plain.View().size());
    entropy.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kEntropy));
    entropy.cbData = static_cast<DWORD>(sizeof(kEntropy) - 1);
    if (!CryptProtectData(&input, L"NativeTabBar tabs", &entropy, nullptr, nullptr, 0, &output)) {
        const DWORD error = GetLastError();
        DiagnosticEvent(L"state-protect", error); SetLastError(error); return false;
    }
    LocalBytes protectedBytes(output.pbData);
    DWORD encodedLength = 0;
    const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    if (!CryptBinaryToStringW(protectedBytes.get(), output.cbData, flags, nullptr, &encodedLength) || !encodedLength) return false;
    constexpr size_t prefix = ARRAYSIZE(kProtectedPrefix) - 1;
    wchar_t* encoded = result.Allocate(prefix + encodedLength - 1);
    if (!encoded) return false;
    memcpy(encoded, kProtectedPrefix, prefix * sizeof(wchar_t));
    return CryptBinaryToStringW(protectedBytes.get(), output.cbData, flags, encoded + prefix, &encodedLength) != FALSE;
}

// Hash the protected representation so filtering unavailable folders during load
// cannot make an unchanged snapshot look like a competing save.
bool ProtectedGeneration(std::wstring_view text, WideBuffer& result) {
    if (text.empty()) return false;
    BYTE digest[32]{};
    DWORD size = sizeof(digest);
    if (!CryptHashCertificate2(L"SHA256", 0, nullptr, reinterpret_cast<const BYTE*>(text.data()),
        static_cast<DWORD>(text.size() * sizeof(wchar_t)), digest, &size)) return false;
    constexpr wchar_t hex[] = L"0123456789abcdef";
    wchar_t* generation = result.Allocate(sizeof(digest) * 2);
    if (!generation) return false;
    for (BYTE byte : digest) {
        *generation++ = hex[byte >> 4];
        *generation++ = hex[byte & 15];
    }
    return true;
}

bool FitsProtectedFile(std::wstring_view protectedText) {
    return !protectedText.empty() && protectedText.size() <= kMaximumPersistedBytes;
}

bool IsProtected(std::wstring_view persisted) {
    return persisted.rfind(kProtectedPrefix, 0) == 0 || persisted.rfind(kPreviousProtectedPrefix, 0) == 0;
}

bool Unprotect(std::wstring_view persisted, WideBuffer& result) {
    if (!IsProtected(persisted)) return false;
    const bool previous = persisted.rfind(kPreviousProtectedPrefix, 0) == 0;
    const wchar_t* prefix = previous ? kPreviousProtectedPrefix : kProtectedPrefix;
    const char* entropyText = previous ? kPreviousEntropy : kEntropy;
    const DWORD entropySize = static_cast<DWORD>(previous ? sizeof(kPreviousEntropy) - 1 : sizeof(kEntropy) - 1);
    // The decoder can stop at a NUL or padding and ignore a damaged suffix.
    persisted.remove_prefix(wcslen(prefix));
    size_t padding = 0, symbols = 0;
    for (wchar_t ch : persisted) {
        if (ch == L'\r' || ch == L'\n' || ch == L' ' || ch == L'\t') continue;
        if (ch == L'=') {
            if (++padding > 2) return false;
        } else if (padding || !((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') ||
            (ch >= L'0' && ch <= L'9') || ch == L'+' || ch == L'/')) return false;
        ++symbols;
    }
    if (!symbols || symbols % 4) return false;
    const wchar_t* encoded = persisted.data();
    DWORD decodedLength = 0;
    if (!CryptStringToBinaryW(encoded, 0, CRYPT_STRING_BASE64, nullptr, &decodedLength, nullptr, nullptr)) return false;
    LocalBytes decoded(static_cast<BYTE*>(LocalAlloc(LMEM_FIXED, decodedLength)));
    if (!decoded) return false;
    if (!CryptStringToBinaryW(encoded, 0, CRYPT_STRING_BASE64, decoded.get(), &decodedLength, nullptr, nullptr)) return false;
    DATA_BLOB input{ decodedLength, decoded.get() };
    DATA_BLOB entropy{ entropySize, reinterpret_cast<BYTE*>(const_cast<char*>(entropyText)) };
    DATA_BLOB output{};
    if (!CryptUnprotectData(&input, nullptr, &entropy, nullptr, nullptr, 0, &output)) {
        const DWORD error = GetLastError();
        DiagnosticEvent(L"state-unprotect", error);
        SetLastError(error);
        return false;
    }
    LocalBytes unprotectedBytes(output.pbData);
    return DecodeUtf8({reinterpret_cast<const char*>(unprotectedBytes.get()), output.cbData}, result);
}

bool ConsumePrefix(std::wstring_view& text, std::wstring_view prefix) {
    if (text.rfind(prefix, 0) != 0) return false;
    text.remove_prefix(prefix.size());
    return true;
}

bool NextLine(std::wstring_view& text, std::wstring_view& line) {
    if (text.empty()) return false;
    const size_t end = text.find(L'\n');
    line = {text.data(), end == text.npos ? text.size() : end};
    text.remove_prefix(end == text.npos ? text.size() : end + 1);
    if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);
    return true;
}

bool IsValidLocationText(std::wstring_view path) {
    return !path.empty() && !IsDriveRelativePath(path) &&
        path.find_first_of(L"\r\n") == path.npos && path.find(L'\0') == path.npos;
}

bool HasGuidRoot(std::wstring_view path) {
    // Imported lines are slices, so terminate the GUID before passing it to COM.
    if (path.size() < 38 || path.front() != L'{' || path[37] != L'}' ||
        (path.size() > 38 && path[38] != L'\\')) return false;
    wchar_t text[39]{};
    memcpy(text, path.data(), 38 * sizeof(wchar_t));
    CLSID id{};
    return SUCCEEDED(CLSIDFromString(text, &id));
}

// Validate the root without probing offline shares or resolving Shell names.
bool IsImportLocation(std::wstring_view path) {
    if (!IsValidLocationText(path)) return false;
    if (ConsumePrefix(path, L"shell:") && path.rfind(L"::", 0) != 0)
        return path.find_first_not_of(L" \t") != path.npos;
    if (ConsumePrefix(path, L"::")) return HasGuidRoot(path);

    const bool extended = ConsumePrefix(path, L"\\\\?\\") || ConsumePrefix(path, L"\\\\.\\");
    if (path.find_first_of(L"<>\"|?*") != path.npos) return false;
    for (wchar_t character : path) if (character < L' ') return false;
    if (extended && path.size() >= 4 && EqualWideTextIgnoreAsciiCase(path.data(), L"UNC\\", 4)) {
        path.remove_prefix(4);
        const size_t share = path.find(L'\\');
        return share != path.npos && share > 0 && share + 1 < path.size() && path[share + 1] != L'\\';
    }
    if (extended && ConsumePrefix(path, L"Volume")) return path.size() > 38 && HasGuidRoot(path);
    // A plain network computer (without a share) is itself an Explorer location.
    if (!extended && ConsumePrefix(path, L"\\\\")) return !path.empty() && path.front() != L'\\';
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return false;
    const wchar_t drive = FoldAsciiCase(path[0]);
    return drive >= L'a' && drive <= L'z' && path.find(L':', 2) == path.npos;
}

bool IsFolderLocation(std::wstring_view path) {
    if (!IsValidLocationText(path)) return false;
    if (path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0) return true;
    DWORD attributes = GetFileAttributesW(path.data());
    if (attributes == INVALID_FILE_ATTRIBUTES) return true;
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsCanonicalShellGuidLocation(std::wstring_view path) {
    if (path.size() != 40 || path.rfind(L"::{", 0) != 0 || path.back() != L'}') return false;
    CLSID clsid{};
    return SUCCEEDED(CLSIDFromString(const_cast<LPOLESTR>(path.data() + 2), &clsid));
}

bool IsPersistedFolderLocation(std::wstring_view path) {
    if (!IsValidLocationText(path)) return false;
    DWORD attributes = GetFileAttributesW(path.data());
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    if (path.rfind(L"::", 0) != 0 && path.rfind(L"shell:", 0) != 0) {
        DWORD error = GetLastError();
        if (PathIsRelativeW(path.data())) return false;
        // A disconnected share/device or denied access is not proof of deletion.
        return !IsConfirmedDeletedFolder(path, error);
    }
    PIDLIST_ABSOLUTE parsed = nullptr;
    HRESULT hr = SHParseDisplayName(path.data(), nullptr, &parsed, 0, nullptr);
    if (SUCCEEDED(hr) && parsed != nullptr) {
        CoTaskMemFree(parsed);
        return true;
    }
    CoTaskMemFree(parsed);
    return IsCanonicalShellGuidLocation(path);
}
} // namespace

#ifdef NATIVE_TABBAR_TESTS
void TabState::SetTestReplaceFile(TestReplaceFile replace) { testReplaceFile = replace; }
#endif

bool TabState::LoadSnapshot(std::wstring_view snapshot, bool validateLocations, std::wstring_view generation) {
    TabState staged;
    struct HistoryItem { std::wstring_view path; ClosedPosition position{}; };
    using History = std::array<HistoryItem, kMaximumClosedTabs>;
    std::unique_ptr<History> storage(new (std::nothrow_t{}) History{});
    if (!storage) return false;
    auto& history = *storage;
    size_t head = 0, count = 0, group = 0, oversizedGroup = 0;
    size_t closedIndex = SIZE_MAX, storedGroup = 0, previousGroup = 0;
    bool hasGroup = false, previousHasGroup = false;
    std::array<size_t, kMaximumTabs> originalIndices{};
    size_t originalCount = 0, selected = 0;
    if (snapshot.find(L'\0') != snapshot.npos) return false;
    bool header = true, hasActive = false, hasIndex = false;
    while (!snapshot.empty()) {
        const size_t end = snapshot.find(L'\n');
        std::wstring_view line(snapshot.data(), end == snapshot.npos ? snapshot.size() : end);
        snapshot.remove_prefix(end == snapshot.npos ? snapshot.size() : end + 1);
        if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);
        if (header) {
            if (line != L"v2") return false;
            header = false;
        } else if (ConsumePrefix(line, L"active=")) {
            if (hasActive || hasIndex || hasGroup || !ParseIndex(line, MAXDWORD, selected)) return false;
            hasActive = true;
        } else if (ConsumePrefix(line, L"path=")) {
            if (hasIndex || hasGroup || originalCount == kMaximumTabs || line.empty() ||
                line.find(L'\r') != line.npos || (!validateLocations && IsDriveRelativePath(line))) return false;
            WideBuffer path;
            if (!path.Assign(line)) return false;
            if (!validateLocations || IsPersistedFolderLocation(path.View())) {
                originalIndices[staged.paths_.size()] = originalCount;
                staged.paths_.Insert(staged.paths_.size(), std::move(path));
            }
            ++originalCount;
        } else if (line.rfind(L"closedindex=", 0) == 0 || line.rfind(L"closedgroup=", 0) == 0) {
            const bool indexLine = line[6] == L'i';
            auto digits = line;
            digits.remove_prefix(12);
            size_t parsed;
            if ((indexLine ? hasIndex : hasGroup) || !ParseIndex(digits, SIZE_MAX, parsed)) return false;
            if (indexLine) { closedIndex = parsed; hasIndex = true; }
            else { storedGroup = parsed; hasGroup = true; }
        } else if (ConsumePrefix(line, L"closed=")) {
            const auto path = line;
            WideBuffer candidate;
            if (!validateLocations && IsDriveRelativePath(path)) return false;
            if (validateLocations && !candidate.Assign(path)) return false;
            if (!validateLocations || IsFolderLocation(candidate.View())) {
                if (!previousHasGroup || !hasGroup || previousGroup != storedGroup) ++group;
                previousHasGroup = hasGroup;
                previousGroup = storedGroup;
                // Evict complete batches, including the current one if it alone exceeds the cap.
                while (count && (count == history.size() || group - history[head].position.group >= 50)) {
                    const size_t oldest = history[head].position.group;
                    do { head = (head + 1) % history.size(); --count; }
                    while (count && history[head].position.group == oldest);
                    if (oldest == group) oversizedGroup = group;
                }
                if (group != oversizedGroup) {
                    history[(head + count) % history.size()] = {path, {closedIndex, group}};
                    ++count;
                }
            }
            closedIndex = SIZE_MAX;
            hasIndex = hasGroup = false;
        } else return false;
    }
    // Validate against the saved count before filtering missing folders.
    if (!hasActive || hasIndex || hasGroup || (originalCount ? selected >= originalCount : selected != 0)) return false;
    const size_t open = staged.paths_.size();
    const auto index = std::lower_bound(originalIndices.begin(), originalIndices.begin() + open, selected);
    staged.activeIndex_ = open ? min(size_t(index - originalIndices.begin()), open - 1) : 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& item = history[(head + i) % history.size()];
        staged.closedPositions_[i] = item.position;
        if (!staged.closedPaths_.Append(item.path)) return false;
    }
    if (!staged.SnapshotText(staged.committedSnapshot_) || !staged.generation_.Assign(generation)) return false;
    staged.useInitialBaseline_ = false;
    *this = std::move(staged);
    return true;
}

static bool SnapshotGeneration(const wchar_t* path, WideBuffer& generation) {
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        return (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) && generation.Assign(L"missing");
    }
    WideBuffer snapshot;
    return ReadStateFile(path, snapshot) && ProtectedGeneration(snapshot.View(), generation);
}

void TabState::AcceptSaveResult(TabState&& completed, bool newer, bool recovered) {
    // Even a failed first save may have published a recovery baseline.
    generation_ = std::move(completed.generation_);
    committedSnapshot_ = std::move(completed.committedSnapshot_);
    useInitialBaseline_ = completed.useInitialBaseline_;
    saveBlocked_ = (saveBlocked_ && !recovered) || completed.saveBlocked_;
    dirty_ = newer || completed.dirty_;
    // A newer edit may have reopened items or appended whole batches. Apply
    // only the committed prefix removal, without replacing the edited history.
    if (!completed.dirty_) {
        const size_t removedThrough = completed.closedPaths_.empty() ? pendingLastGroup_ :
            completed.closedPositions_[0].group - 1;
        size_t first = 0;
        while (first < closedPaths_.size() && closedPositions_[first].group <= removedThrough) ++first;
        if (first) {
            std::move(closedPositions_.begin() + first, closedPositions_.begin() + closedPaths_.size(), closedPositions_.begin());
            closedPaths_.Erase(0, first);
        }
    }
    pendingLastGroup_ = 0;
}

void TabState::RollbackTo(TabState previous) {
    previous.saveBlocked_ = saveBlocked_;
    previous.generation_ = std::move(generation_);
    previous.committedSnapshot_ = std::move(committedSnapshot_);
    previous.useInitialBaseline_ = useInitialBaseline_;
    *this = std::move(previous);
}

bool TabState::Load() {
    saveBlocked_ = true;
    dirty_ = false;
    StateFiles files;
    if (!files.Resolve()) return false;
    const DWORD attributes = GetFileAttributesW(files.snapshot);
    if (attributes != INVALID_FILE_ATTRIBUTES) {
        WideBuffer snapshot, generation, plain;
        return ReadStateFile(files.snapshot, snapshot) && ProtectedGeneration(snapshot.View(), generation) &&
            Unprotect(snapshot.View(), plain) && LoadSnapshot(plain.View(), true, generation.View());
    }
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    WideBuffer persisted, plain;
    if (!ReadStateFile(files.tabs, persisted) || persisted.View().empty()) {
        const DWORD fileAttributes = GetFileAttributesW(files.tabs);
        const DWORD fileError = GetLastError();
        saveBlocked_ = fileAttributes != INVALID_FILE_ATTRIBUTES ||
            (fileError != ERROR_FILE_NOT_FOUND && fileError != ERROR_PATH_NOT_FOUND);
        if (!saveBlocked_ && !generation_.Assign(L"missing")) saveBlocked_ = true;
        return false;
    }
    if (IsProtected(persisted.View())) {
        if (!Unprotect(persisted.View(), plain)) return false;
    } else {
        if (persisted.View().rfind(L"nativetabbar-dpapi-", 0) == 0 || persisted.View().rfind(L"kjtb-dpapi-", 0) == 0) return false;
        plain = std::move(persisted);
    }
    if (plain.View().empty()) return false;

    size_t requested = activeIndex_;
    WideBuffer active, activePlain;
    if (ReadStateFile(files.active, active)) {
        if (IsProtected(active.View())) {
            if (!Unprotect(active.View(), activePlain) && GetLastError() == ERROR_OUTOFMEMORY) return false;
        } else activePlain = std::move(active);
        auto lines = activePlain.View();
        std::wstring_view line;
        size_t parsed;
        if (NextLine(lines, line) && ConsumePrefix(line, L"index=") && ParseIndex(line, MAXDWORD, parsed))
            requested = parsed;
    } else if (GetLastError() == ERROR_OUTOFMEMORY) return false;

    TabState staged;
    auto lines = plain.View();
    std::wstring_view line;
    size_t count = 0;
    std::array<size_t, kMaximumTabs> retained{};
    while (NextLine(lines, line)) {
        if (count == kMaximumTabs) return false;
        WideBuffer path;
        if (!path.Assign(line)) return false;
        if (IsPersistedFolderLocation(path.View())) {
            retained[staged.paths_.size()] = count;
            staged.paths_.Insert(staged.paths_.size(), std::move(path));
        }
        ++count;
    }
    if (requested >= count) requested = count ? min(activeIndex_, count - 1) : 0;
    const size_t kept = staged.paths_.size();
    const size_t index = std::lower_bound(retained.begin(), retained.begin() + kept, requested) - retained.begin();
    staged.activeIndex_ = kept ? min(index, kept - 1) : 0;
    if (!staged.generation_.Assign(L"missing") || !staged.SnapshotText(staged.committedSnapshot_)) return false;
    staged.useInitialBaseline_ = false;
    *this = std::move(staged);
    return !paths_.empty();
}

bool TabState::ImportRestoreState(std::wstring_view value) {
    saveBlocked_ = true;
    SetLastError(ERROR_INVALID_DATA);
    std::wstring_view generation;
    if (ConsumePrefix(value, L"generation=")) {
        const size_t end = value.find(L'\n');
        if (end == value.npos || end > 64) return false;
        generation = {value.data(), end};
        if (generation != L"missing" && (generation.size() != 64 ||
            generation.find_first_not_of(L"0123456789abcdef") != generation.npos)) return false;
        value.remove_prefix(end + 1);
    }
    if (value.size() > kMaximumPersistedBytes / sizeof(wchar_t) || !ConsumePrefix(value, L"ready\n")) return false;
    return LoadSnapshot(value, false, generation);
}

bool TabState::ExportStartupResponse(SharedTextBuffer<char>& bytes) const {
    WideBuffer snapshot, response;
    if (!saveBlocked_ && !SnapshotText(snapshot)) return false;
    const bool legacy = saveBlocked_ || generation_.View() == L"missing";
    if (saveBlocked_) {
        if (!response.Assign(L"blocked")) return false;
    } else {
        if (snapshot.View().size() > kMaximumSnapshotChars) return false;
        if (!BuildText(response, [&](TextWriter& w) {
            if (!legacy && !(w.Append(L"generation=") && w.Append(generation_.View()) && w.Append(L"\n"))) return false;
            return w.Append(L"ready\n") && w.Append(snapshot.View());
        })) return false;
    }
    const auto text = response.View();
    if (!legacy) return EncodeUtf8(text, bytes);
    return bytes.Assign({reinterpret_cast<const char*>(text.data()), text.size() * sizeof(wchar_t)});
}

#ifdef NATIVE_TABBAR_TESTS
std::string TabState::ExportStartupResponse() const {
    SharedTextBuffer<char> bytes;
    return ExportStartupResponse(bytes) ? std::string(bytes.View()) : std::string();
}
#endif

bool TabState::DecodeStartupResponse(std::string_view response, SharedTextBuffer<wchar_t>& result) {
    if (response.empty() || response.size() > kMaximumPersistedBytes) return false;
    SharedTextBuffer<wchar_t> pending;
    if (response.rfind("generation=", 0) == 0) {
        const int bytes = static_cast<int>(response.size());
        const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, response.data(), bytes, nullptr, 0);
        if (!count) return false;
        wchar_t* output = pending.Allocate(count);
        if (!output || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, response.data(), bytes, output, count) != count) return false;
    } else {
        if (response.size() % sizeof(wchar_t)) return false;
        constexpr wchar_t ready[] = L"ready\n", missing[] = L"generation=missing\n";
        constexpr size_t marker = sizeof(ready) - sizeof(wchar_t);
        const bool legacy = response.size() >= marker && memcmp(response.data(), ready, marker) == 0;
        const size_t prefix = legacy ? ARRAYSIZE(missing) - 1 : 0;
        wchar_t* output = pending.Allocate(prefix + response.size() / sizeof(wchar_t));
        if (!output) return false;
        if (prefix) memcpy(output, missing, prefix * sizeof(wchar_t));
        memcpy(output + prefix, response.data(), response.size());
    }
    result = std::move(pending);
    return true;
}

#ifdef NATIVE_TABBAR_TESTS
std::wstring TabState::ExportRestoreState() const {
    if (saveBlocked_) return L"blocked";
    WideBuffer text;
    return SnapshotText(text) ? L"ready\n" + std::wstring(text.View()) : std::wstring();
}
#endif

bool TabState::SnapshotText(WideBuffer& snapshot, size_t firstClosed) const {
    return BuildText(snapshot, [&](TextWriter& w) {
        if (!w.Append(L"v2\nactive=") || !w.Index(activeIndex_)) return false;
        for (const auto path : paths_)
            if (!w.Append(L"\npath=") || !w.Append(path)) return false;
        for (size_t i = firstClosed; i < closedPaths_.size(); ++i) {
            if (!w.Append(L"\nclosedgroup=") || !w.Index(closedPositions_[i].group) ||
                !w.Append(L"\nclosedindex=") || !w.Index(closedPositions_[i].index) ||
                !w.Append(L"\nclosed=") || !w.Append(closedPaths_[i])) return false;
        }
        return true;
    });
}

// Resolve existing short names and compare directory identities so an alias
// of the profile cannot turn a plain-text export into a state-file replacement.
static bool CanExportTabList(wchar_t* path, wchar_t* name) {
    WIN32_FIND_DATAW entry{};
    HANDLE find = FindFirstFileW(path, &entry);
    const wchar_t* leaf = name;
    if (find != INVALID_HANDLE_VALUE) {
        FindClose(find);
        leaf = entry.cFileName;
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) return false;

    std::wstring_view filename(leaf);
    while (!filename.empty() && (filename.back() == L'.' || filename.back() == L' ')) filename.remove_suffix(1);
    if (!UserDataNames::IsReserved(filename)) return true;

    const auto identify = [](const wchar_t* directory, BY_HANDLE_FILE_INFORMATION& info) {
        HANDLE handle = CreateFileW(directory, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return GetLastError();
        const DWORD error = GetFileInformationByHandle(handle, &info) ? ERROR_SUCCESS : GetLastError();
        CloseHandle(handle);
        return error;
    };
    wchar_t directory[MAX_PATH + 128];
    if (!GetUserDataDirectory(directory, L"NativeTabBar")) return false;
    BY_HANDLE_FILE_INFORMATION profile{}, destination{};
    const DWORD error = identify(directory, profile);
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return true;
    if (error != ERROR_SUCCESS) return false;
    // Keep the separator on a drive root.
    wchar_t* end = name - (name - path >= 2 && name[-2] == L':' ? 0 : 1);
    const wchar_t saved = *end;
    *end = 0;
    const DWORD result = identify(path, destination);
    *end = saved;
    return result == ERROR_SUCCESS && (profile.dwVolumeSerialNumber != destination.dwVolumeSerialNumber ||
        profile.nFileIndexHigh != destination.nFileIndexHigh || profile.nFileIndexLow != destination.nFileIndexLow);
}

bool TabState::ExportTabList(const wchar_t* filePath) const {
    if (paths_.empty() || activeIndex_ >= paths_.size()) return false;
    wchar_t header[32];
    if (!FormatWide(header, L"active=%llu", static_cast<unsigned long long>(activeIndex_))) return false;
    const size_t headerLength = lstrlenW(header);
    constexpr size_t limit = kMaximumSnapshotChars;
    size_t length = headerLength;
    for (const auto& path : paths_) {
        if (length > limit - 2 || path.size() > limit - length - 2) return false;
        length += 2 + path.size();
    }
    SharedTextBuffer<wchar_t> text;
    wchar_t* cursor = text.Allocate(length);
    if (!cursor) return false;
    memcpy(cursor, header, headerLength * sizeof(wchar_t));
    cursor += headerLength;
    for (const auto& path : paths_) {
        *cursor++ = L'\r';
        *cursor++ = L'\n';
        memcpy(cursor, path.data(), path.size() * sizeof(wchar_t));
        cursor += path.size();
    }
    SharedTextBuffer<char> bytes;
    if (!EncodeUtf8(text.View(), bytes) || bytes.View().size() > kMaximumPersistedBytes) return false;
    GUID id{};
    wchar_t suffix[40]{};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, suffix, ARRAYSIZE(suffix))) return false;
    DWORD capacity = GetFullPathNameW(filePath, 0, nullptr, nullptr);
    SharedTextBuffer<wchar_t> destination;
    size_t directoryLength = 0;
    while (capacity) {
        wchar_t* buffer = destination.Allocate(capacity);
        if (!buffer) return false;
        wchar_t* name = nullptr;
        const DWORD size = GetFullPathNameW(filePath, capacity, buffer, &name);
        if (!size) return false;
        if (size >= capacity) { capacity = size; continue; }
        if (!name || !*name) return false;
        if (!CanExportTabList(buffer, name)) return false;
        directoryLength = static_cast<size_t>(name - buffer);
        break;
    }
    if (!capacity) return false;
    const size_t suffixLength = lstrlenW(suffix);
    SharedTextBuffer<wchar_t> temporary;
    wchar_t* target = temporary.Allocate(directoryLength + suffixLength + ARRAYSIZE(UserDataNames::TempSuffix) - 1);
    if (!target) return false;
    memcpy(target, destination.View().data(), directoryLength * sizeof(wchar_t));
    memcpy(target + directoryLength, suffix, suffixLength * sizeof(wchar_t));
    memcpy(target + directoryLength + suffixLength, UserDataNames::TempSuffix, sizeof(UserDataNames::TempSuffix));
    if (!WriteBytes(target, bytes.View(), CREATE_NEW)) return false;
    if (!MoveFileExW(target, destination.View().data(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(target);
        SetLastError(error);
        return false;
    }
    return true;
}

bool TabState::ImportTabList(const wchar_t* filePath, ImportLimit* limit) {
    if (limit) *limit = ImportLimit::None;
    const auto rejectLimit = [limit](ImportLimit reason) {
        if (limit) *limit = reason;
        return false;
    };
    WideBuffer file;
    if (!ReadStateFile(filePath, file)) {
        if (GetLastError() == ERROR_FILE_TOO_LARGE) return rejectLimit(ImportLimit::File);
        return false;
    }
    auto text = file.View();
    if (!text.empty() && text.front() == 0xfeff) text.remove_prefix(1);
    if (text.size() > kMaximumSnapshotChars) return rejectLimit(ImportLimit::Restore);
    if (text.find(L'\0') != text.npos ||
        (!text.empty() && text.back() == L'\r')) return false;
    std::wstring_view line;
    size_t selected;
    if (!NextLine(text, line) || !ConsumePrefix(line, L"active=") || !ParseIndex(line, kMaximumTabs - 1, selected)) return false;
    PathSnapshot imported;
    while (NextLine(text, line)) {
        if (!IsImportLocation(line) || !imported.Append(line)) return false;
    }
    if (selected >= imported.size()) return false;
    // Import data only: do not query files, shares or Shell providers here.
    // Keep persistence recovery information and the existing closed-tab history.
    TabState proposed = *this;
    proposed.paths_ = std::move(imported);
    proposed.activeIndex_ = selected;
    WideBuffer snapshot, protectedText;
    if (!proposed.SnapshotText(snapshot)) return false;
    if (snapshot.View().size() > kMaximumSnapshotChars) return rejectLimit(ImportLimit::Restore);
    // Save can trim closed history, but must always fit every open tab.
    if (!proposed.SnapshotText(snapshot, proposed.closedPaths_.size()) || !Protect(snapshot.View(), protectedText)) return false;
    if (!FitsProtectedFile(protectedText.View())) return rejectLimit(ImportLimit::Protected);
    proposed.dirty_ = true;
    *this = std::move(proposed);
    return true;
}

size_t TabState::NextClosedBatch(size_t firstClosed) const {
    const size_t group = closedPositions_[firstClosed].group;
    do { ++firstClosed; } while (firstClosed < closedPaths_.size() && closedPositions_[firstClosed].group == group);
    return firstClosed;
}

bool TabState::EstimateHistoryStart(size_t& firstClosed) const {
    firstClosed = 0;
    // Path text alone gives a lower bound. The encrypted size check accounts
    // for metadata and DPAPI overhead without discarding batches that fit.
    constexpr size_t maxBytes = (kMaximumPersistedBytes - (ARRAYSIZE(kProtectedPrefix) - 1)) / 4 * 3;
    size_t chars = 0;
    for (auto path : paths_) chars += path.size();
    for (auto path : closedPaths_) chars += path.size();
    while (chars > kMaximumSnapshotChars) {
        if (firstClosed == closedPaths_.size()) return false;
        const size_t start = firstClosed;
        firstClosed = NextClosedBatch(firstClosed);
        for (size_t i = start; i < firstClosed; ++i) chars -= closedPaths_[i].size();
    }
    // UTF-8 takes at most three bytes per UTF-16 code unit. Avoid this pass for small saves.
    if (chars > maxBytes / 3 && firstClosed < closedPaths_.size()) {
        const auto utf8Size = [](std::wstring_view path) {
            return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(),
                static_cast<int>(path.size()), nullptr, 0, nullptr, nullptr);
        };
        size_t bytes = 0;
        for (auto path : paths_) {
            const int length = utf8Size(path);
            if (!length && !path.empty()) return false;
            bytes += length;
        }
        if (bytes > maxBytes) return false;
        size_t cutoff = firstClosed;
        for (size_t i = closedPaths_.size(); i-- > firstClosed;) {
            const int length = utf8Size(closedPaths_[i]);
            if (!length && !closedPaths_[i].empty()) return false;
            bytes += length;
            if (bytes > maxBytes && cutoff == firstClosed) cutoff = i + 1;
        }
        while (firstClosed < cutoff) firstClosed = NextClosedBatch(firstClosed);
    }
    return true;
}

bool TabState::PrepareProtectedSnapshot(WideBuffer& snapshotProtected, size_t& firstClosed) const {
    if (!EstimateHistoryStart(firstClosed)) return false;
    WideBuffer snapshotPlain;
    for (;;) {
        if (!SnapshotText(snapshotPlain, firstClosed)) return false;
        if (snapshotPlain.View().size() <= kMaximumSnapshotChars) {
            if (!Protect(snapshotPlain.View(), snapshotProtected)) return false; // Encryption failure is not excess history.
            if (FitsProtectedFile(snapshotProtected.View())) return true;
        }
        if (firstClosed == closedPaths_.size()) return false; // Never discard open tabs.
        firstClosed = NextClosedBatch(firstClosed);
    }
}

bool TabState::Save() {
    return SaveCore(false);
}

bool TabState::SaveImportedRecovery() {
    if (!saveBlocked_ || paths_.empty() || !dirty_) {
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }
    return SaveCore(true);
}

bool TabState::SaveCore(bool recovery) {
    dirty_ = true;
    if (saveBlocked_ && !recovery) { SetLastError(ERROR_WRITE_PROTECT); return false; }
    StateFiles files;
    if (!files.Resolve() || (!CreateDirectoryW(files.directory, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)) return false;

    // Publish the retained history only after all files have been replaced.
    size_t firstClosed = 0;
    WideBuffer snapshotProtected;
    if (!PrepareProtectedSnapshot(snapshotProtected, firstClosed)) return false;

    WideBuffer plain, protectedText, activePlain, activeProtected;
    if (!BuildText(plain, [&](TextWriter& w) {
        for (size_t i = 0; i < paths_.size(); ++i)
            if ((i && !w.Append(L"\n")) || !w.Append(paths_[i])) return false;
        return true;
    }) || !Protect(plain.View(), protectedText) || !FitsProtectedFile(protectedText.View())) return false;
    if (!BuildText(activePlain, [&](TextWriter& w) {
        return w.Append(L"index=") && w.Index(activeIndex_) &&
            (activeIndex_ >= paths_.size() || (w.Append(L"\n") && w.Append(paths_[activeIndex_])));
    }) || !Protect(activePlain.View(), activeProtected) || !FitsProtectedFile(activeProtected.View())) return false;

    WideBuffer nextGeneration;
    if (!ProtectedGeneration(snapshotProtected.View(), nextGeneration)) return false;
    UserDataWriteLock writeLock(files.tabs);
    if (!writeLock) return false;
    if (recovery) {
        // Only a confirmed import can replace an unreadable generation.
        if (!files.Backup()) {
            const DWORD error = GetLastError();
            DiagnosticEvent(L"state-backup", error);
            SetLastError(error);
            return false;
        }
    } else if (!generation_.View().empty()) {
        WideBuffer current;
        if (!SnapshotGeneration(files.snapshot, current)) return false;
        if (current.View() != generation_.View()) {
            saveBlocked_ = true;
            SetLastError(ERROR_REVISION_MISMATCH);
            return false;
        }
    }

    constexpr size_t suffixLength = ARRAYSIZE(UserDataNames::TempSuffix) - 1;
    wchar_t snapshotTemp[ARRAYSIZE(files.snapshot) + suffixLength], temp[ARRAYSIZE(files.tabs) + suffixLength],
        activeTemp[ARRAYSIZE(files.active) + suffixLength];
    if (!FormatWide(snapshotTemp, L"%s%s", files.snapshot, UserDataNames::TempSuffix) ||
        !FormatWide(temp, L"%s%s", files.tabs, UserDataNames::TempSuffix) ||
        !FormatWide(activeTemp, L"%s%s", files.active, UserDataNames::TempSuffix)) return false;
    auto cleanup = [&]() {
        DeleteFileW(snapshotTemp);
        DeleteFileW(temp);
        DeleteFileW(activeTemp);
    };

    // Without an authoritative snapshot, partial compatibility replacement
    // would turn a failed save into a committed change on the next launch.
    if (!recovery && GetFileAttributesW(files.snapshot) == INVALID_FILE_ATTRIBUTES) {
        const DWORD attributeError = GetLastError();
        if (attributeError != ERROR_FILE_NOT_FOUND && attributeError != ERROR_PATH_NOT_FOUND) return false;
        // A previously committed snapshot removed externally must not be replaced with an empty baseline.
        if (!useInitialBaseline_ && committedSnapshot_.View().empty()) { SetLastError(ERROR_FILE_NOT_FOUND); return false; }
        WideBuffer baseline;
        if (!Protect(useInitialBaseline_ ? L"v2\nactive=0" : committedSnapshot_.View(), baseline) || !FitsProtectedFile(baseline.View())) return false;
        SharedTextBuffer<wchar_t> baselineGeneration;
        if (!ProtectedGeneration(baseline.View(), baselineGeneration)) return false;
        if (!WriteFile(snapshotTemp, baseline.View()) ||
            !MoveFileExW(snapshotTemp, files.snapshot, MOVEFILE_WRITE_THROUGH)) {
            const DWORD error = GetLastError();
            cleanup(); SetLastError(error); return false;
        }
        generation_ = std::move(baselineGeneration);
    }

    if (!WriteFile(temp, protectedText.View()) || !WriteFile(activeTemp, activeProtected.View()) ||
        !WriteFile(snapshotTemp, snapshotProtected.View())) {
        const DWORD error = GetLastError();
        cleanup();
        SetLastError(error);
        return false;
    }

    // Normal saves publish compatibility files first and the v2 snapshot last.
    // Recovery cannot construct a trustworthy baseline from unreadable legacy files.
    // Commit the authoritative snapshot first in this case, then refresh the copies.
    if (recovery) {
        if (!ReplaceStateFile(snapshotTemp, files.snapshot)) {
            const DWORD error = GetLastError();
            cleanup(); SetLastError(error); return false;
        }
        if (!ReplaceStateFile(temp, files.tabs) || !ReplaceStateFile(activeTemp, files.active)) {
            DiagnosticEvent(L"state-recovery-compatibility", GetLastError());
            cleanup();
        }
        saveBlocked_ = false;
    } else if (!ReplaceStateFile(temp, files.tabs) || !ReplaceStateFile(activeTemp, files.active) ||
        !ReplaceStateFile(snapshotTemp, files.snapshot)) {
        const DWORD error = GetLastError();
        cleanup();
        DiagnosticEvent(L"state-file-replace", error); SetLastError(error);
        return false;
    }
    // Publication succeeded. Erasing the prefix requires no further allocation.
    if (firstClosed) std::move(closedPositions_.begin() + firstClosed,
        closedPositions_.begin() + closedPaths_.size(), closedPositions_.begin());
    closedPaths_.Erase(0, firstClosed);
    dirty_ = false;
    generation_ = std::move(nextGeneration);
    useInitialBaseline_ = false;
    committedSnapshot_ = {}; // The on-disk snapshot is now authoritative.
    return true;
}

bool TabState::AddNew(const std::wstring& path) {
    if (!IsFolderLocation(path)) return false;
    return AddObservedLocation(path);
}

bool TabState::AddObservedLocation(std::wstring_view path) {
    if (paths_.size() >= kMaximumTabs) return false;
    if (!IsValidLocationText(path)) return false;
    if (!paths_.Append(path)) return false;
    activeIndex_ = paths_.size() - 1;
    return true;
}

bool TabState::AddOrActivate(std::wstring_view path) {
    SharedTextBuffer<wchar_t> owned;
    if (!owned.Assign(path) || !IsFolderLocation(owned.View())) return false;
    const auto matches = [&](std::wstring_view candidate) { return SameNormalizedLocation(candidate, path); };
    if (activeIndex_ < paths_.size() && matches(paths_[activeIndex_])) return false;
    for (size_t i = 0; i < paths_.size(); ++i) {
        if (matches(paths_[i])) {
            bool changed = activeIndex_ != i;
            activeIndex_ = i;
            return changed;
        }
    }
    return AddObservedLocation(path);
}

bool TabState::UpdateActiveLocation(std::wstring_view path, bool rememberPrevious) {
    return UpdateLocation(path, rememberPrevious, true);
}

bool TabState::UpdateObservedLocation(std::wstring_view path, bool rememberPrevious) {
    return UpdateLocation(path, rememberPrevious, false);
}

bool TabState::UpdateLocation(std::wstring_view path, bool rememberPrevious, bool validateFolder) {
    if (activeIndex_ >= paths_.size() || !IsValidLocationText(path)) return false;
    if (paths_[activeIndex_].size() == path.size() && EqualWideTextIgnoreAsciiCase(paths_[activeIndex_].data(), path.data(), path.size())) return false;
    SharedTextBuffer<wchar_t> nextPath;
    if (!nextPath.Assign(path) || (validateFolder && !IsFolderLocation(nextPath.View()))) return false;
    if (rememberPrevious && !SameNormalizedLocation(paths_[activeIndex_], path)) {
        if (!RememberClosedRange(activeIndex_, activeIndex_ + 1)) return false;
    }
    paths_.paths_[activeIndex_] = std::move(nextPath);
    return true;
}

bool TabState::SetActiveIndex(size_t index) {
    if (index >= paths_.size() || activeIndex_ == index) return false;
    activeIndex_ = index;
    return true;
}

bool TabState::RemoveAt(size_t index) {
    return index < paths_.size() && RemoveRange(index, index + 1);
}

bool TabState::RememberClosedRange(size_t first, size_t last) {
    const size_t oldSize = closedPaths_.size();
    const size_t nextSize = oldSize + (last - first);
    const size_t group = (std::max)(pendingLastGroup_, oldSize ? closedPositions_[oldSize - 1].group : size_t{0}) + 1;
    // Stage the history so a failed path copy leaves the previous batch intact.
    PathSnapshot next = closedPaths_;

    size_t batches = oldSize ? 2 : 1; // Existing batches plus the new one.
    for (size_t i = 1; i < oldSize; ++i)
        if (closedPositions_[i].group != closedPositions_[i - 1].group) ++batches;
    size_t remove = 0;
    while (batches > 50 || nextSize - remove > kMaximumClosedTabs) {
        const size_t oldest = closedPositions_[remove].group;
        do { ++remove; } while (remove < oldSize && closedPositions_[remove].group == oldest);
        --batches;
    }
    next.Erase(0, remove);
    for (size_t index = last; index-- > first;) {
        next.Insert(next.size(), paths_.paths_[index]);
    }
    if (remove) std::move(closedPositions_.begin() + remove, closedPositions_.begin() + oldSize, closedPositions_.begin());
    for (size_t index = last; index-- > first;) closedPositions_[oldSize - remove + last - 1 - index] = {index, group};
    closedPaths_ = std::move(next);
    return true;
}

bool TabState::RemoveRange(size_t first, size_t last) {
    if (first >= last || last > paths_.size() || !RememberClosedRange(first, last)) return false;
    paths_.Erase(first, last);
    if (activeIndex_ >= last) activeIndex_ -= last - first;
    else if (activeIndex_ >= first) activeIndex_ = paths_.empty() ? 0 : min(first, paths_.size() - 1);
    return true;
}

bool TabState::DuplicateAt(size_t index) {
    if (index >= paths_.size() || paths_.size() >= kMaximumTabs) return false;
    paths_.Insert(index + 1, paths_.paths_[index]);
    activeIndex_ = index + 1;
    return true;
}

bool TabState::Move(size_t from, size_t to) {
    if (from >= paths_.size() || to >= paths_.size() || from == to) return false;
    auto source = paths_.paths_.begin() + static_cast<std::ptrdiff_t>(from);
    auto destination = paths_.paths_.begin() + static_cast<std::ptrdiff_t>(to);
    if (from < to) std::rotate(source, source + 1, destination + 1);
    else std::rotate(destination, source, source + 1);
    if (activeIndex_ == from) {
        activeIndex_ = to;
    } else if (from < activeIndex_ && activeIndex_ <= to) {
        --activeIndex_;
    } else if (to <= activeIndex_ && activeIndex_ < from) {
        ++activeIndex_;
    }
    return true;
}
TabState::HistoryIndices TabState::LastClosedBatchIndices() const {
    HistoryIndices result;
    if (closedPaths_.empty()) return result;
    const size_t group = closedPositions_[closedPaths_.size() - 1].group;
    for (size_t i = closedPaths_.size(); i-- > 0 && closedPositions_[i].group == group;) result.values[result.count++] = i;
    std::sort(result.begin(), result.end(), [&](size_t a, size_t b) {
        // For equal positions, reopen in the same newest-first order as the history scan.
        return closedPositions_[a].index == closedPositions_[b].index ? a > b : closedPositions_[a].index < closedPositions_[b].index;
    });
    return result;
}

bool TabState::ReopenClosed(size_t index) {
    if (index >= closedPaths_.size() || paths_.size() >= kMaximumTabs) return false;
    size_t target = min(closedPositions_[index].index, paths_.size());
    paths_.Insert(target, closedPaths_.paths_[index]);
    activeIndex_ = target;
    std::move(closedPositions_.begin() + index + 1, closedPositions_.begin() + closedPaths_.size(),
        closedPositions_.begin() + index);
    closedPaths_.Erase(index, index + 1);
    return true;
}
} // namespace native_tabbar
