#pragma once

#include "DiagnosticLog.h"
#include "SymbolicLinkElevation.h"
#include "WideText.h"
#include "DroppedPaths.h"

namespace native_tabbar {

enum class DropOperation { Copy, Move, SymbolicLink, Shortcut };

// Removing the extended prefix must not make Win32 resolve a different item.
inline bool SafeShellComponent(std::wstring_view part) {
    if (part.empty() || part.back() == L'.' || part.back() == L' ') return false;
    const size_t dot = part.find(L'.');
    if (dot != part.npos) part.remove_suffix(part.size() - dot);
    while (!part.empty() && part.back() == L' ') part.remove_suffix(1);
    for (const wchar_t* device : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
        if (part.size() == wcslen(device) && EqualWideTextIgnoreAsciiCase(part.data(), device, part.size())) return false;
    return !(part.size() == 4 && (EqualWideTextIgnoreAsciiCase(part.data(), L"COM", 3) ||
        EqualWideTextIgnoreAsciiCase(part.data(), L"LPT", 3)) &&
        std::wstring_view(L"0123456789¹²³").find(part[3]) != part.npos);
}

// The caller reserves the original length. Conversion can only shorten the path.
inline size_t WriteShellPath(wchar_t* output, std::wstring_view path) {
    if (!AbsoluteLinkPath(path)) return 0;
    const bool extended = path.rfind(L"\\\\?\\", 0) == 0;
    if (extended) path.remove_prefix(4);
    if (path.find_first_of(L"*?") != path.npos) return 0;
    size_t prefix = 0;
    if (extended) {
        std::wstring_view rest = path;
        if (path.size() >= 4 && EqualWideTextIgnoreAsciiCase(path.data(), L"UNC\\", 4)) {
            path.remove_prefix(4);
            rest = path;
            const size_t server = rest.find(L'\\');
            if (server == rest.npos || server + 1 == rest.size()) return 0;
            output[0] = output[1] = L'\\';
            prefix = 2;
        } else {
            if (path.size() < 3 || FoldAsciiCase(path[0]) < L'a' || FoldAsciiCase(path[0]) > L'z' ||
                path[1] != L':' || path[2] != L'\\') return 0;
            rest.remove_prefix(3);
        }
        if (rest.find_first_of(L"/:") != rest.npos) return 0;
        while (!rest.empty()) {
            const size_t slash = rest.find(L'\\');
            if (slash == rest.npos) {
                if (!SafeShellComponent(rest)) return 0;
                break;
            }
            if (!SafeShellComponent({rest.data(), slash})) return 0;
            rest.remove_prefix(slash + 1);
        }
    }
    memcpy(output + prefix, path.data(), path.size() * sizeof(wchar_t));
    return prefix + path.size();
}

inline std::wstring_view DroppedLinkName(std::wstring_view path) {
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.remove_suffix(1);
    // A drive root has no leaf. Keep its letter and leave the link source intact.
    if (path.rfind(L"\\\\?\\", 0) == 0 || path.rfind(L"\\\\.\\", 0) == 0) path.remove_prefix(4);
    if (path.size() == 2 && IsDriveRelativePath(path)) path.remove_suffix(1);
    path.remove_prefix(path.find_last_of(L"\\/") + 1);
    if (path == L"." || path == L".." || path.find(L':') != path.npos) return {};
    return path;
}

inline bool CreateDroppedLinks(const DroppedPaths& files, std::wstring_view destination, DropOperation operation, bool* cancelled, HANDLE closing) {
    if (native_tabbar::IsDriveRelativePath(destination)) return false;
    for (const auto file : files)
        if (IsDriveRelativePath(file) || DroppedLinkName(file).empty()) return false;
    bool success = true;
    native_tabbar::LinkRetries retry;
    for (const std::wstring_view file : files) {
        const auto name = DroppedLinkName(file);
        const size_t nameLength = name.size();
        const bool separator = destination.back() != L'\\';
        const bool suffix = operation == DropOperation::Shortcut &&
            (nameLength < 4 || !EqualWideTextIgnoreAsciiCase(name.data() + nameLength - 4, L".lnk", 4));
        if (destination.size() > SIZE_MAX / 2 || nameLength >= SIZE_MAX / 2 - 5) return false;
        native_tabbar::SharedTextBuffer<wchar_t> target;
        wchar_t* next = target.Allocate(destination.size() + separator + nameLength + (suffix ? 4 : 0));
        if (!next) return false;
        memcpy(next, destination.data(), destination.size() * sizeof(wchar_t));
        next += destination.size();
        if (separator) *next++ = L'\\';
        memcpy(next, name.data(), nameLength * sizeof(wchar_t));
        if (suffix) memcpy(next + nameLength, L".lnk", 4 * sizeof(wchar_t));
        if (operation == DropOperation::Shortcut) {
            const DWORD error = native_tabbar::SaveShellShortcut(file.data(), target.View().data());
            if (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD) {
                if (!retry.Add(std::move(target), file, false, true)) return false;
            }
            else if (error != ERROR_SUCCESS) {
                native_tabbar::DiagnosticEvent(L"shortcut-error", error);
                success = false;
            }
        }
        else {
            const DWORD attributes = GetFileAttributesW(file.data());
            DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE |
                ((attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
            if (!CreateSymbolicLinkW(target.View().data(), file.data(), flags)) {
                const DWORD error = GetLastError();
                if (error == ERROR_PRIVILEGE_NOT_HELD || error == ERROR_ACCESS_DENIED) {
                    if (!retry.Add(std::move(target), file, (flags & SYMBOLIC_LINK_FLAG_DIRECTORY) != 0, false)) return false;
                }
                else success = false;
            }
        }
    }
    if (retry.size()) {
        const DWORD result = native_tabbar::ElevateSymbolicLinks(retry, closing);
        if (cancelled && result == ERROR_CANCELLED && success) *cancelled = true;
        success = result == ERROR_SUCCESS && success;
    }
    return success;
}

constexpr FILEOP_FLAGS kDropFlags = FOF_NOCONFIRMMKDIR | FOF_ALLOWUNDO;

// A successful Shell parse can return an ancestor of a long UNC path.
// Verify the whole path before allowing the batch to run.
inline bool MatchesDropPath(IShellItem* item, std::wstring_view path) {
    PWSTR resolved = nullptr;
    const HRESULT result = item->GetDisplayName(SIGDN_FILESYSPATH, &resolved);
    bool matches = false;
    if (SUCCEEDED(result) && resolved) {
        const size_t length = path.find_last_not_of(L"\\/") + 1;
        if (length && length <= INT_MAX && length == std::wstring_view(resolved).find_last_not_of(L"\\/") + 1) {
            for (size_t i = 0; i < length; ++i)
                if (path[i] == L'/' && resolved[i] == L'\\') resolved[i] = L'/';
            const int count = static_cast<int>(length);
            matches = CompareStringOrdinal(path.data(), count, resolved, count, TRUE) == CSTR_EQUAL;
        }
    }
    CoTaskMemFree(resolved);
    return matches;
}

inline bool ResolveDropItem(const wchar_t* path, Microsoft::WRL::ComPtr<IShellItem>& item) {
    Microsoft::WRL::ComPtr<IShellItem> current;
    const HRESULT result = SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&current));
    std::wstring_view full(path);
    if (SUCCEEDED(result) && current && MatchesDropPath(current.Get(), full)) {
        item = std::move(current);
        return true;
    }

    // A long UNC parse can also fail with FILE_NOT_FOUND. Retry from the share
    // only for ordinary UNC names, never for device paths or access errors.
    if (FAILED(result) && result != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) &&
        result != HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) return false;
    if (full.size() < MAX_PATH || full.rfind(L"\\\\", 0) != 0 || full.find_first_of(L"/:") != full.npos) return false;
    if (full.back() == L'\\') full.remove_suffix(1);
    const size_t server = full.find(L'\\', 2);
    if (server == full.npos || !SafeShellComponent({path + 2, server - 2})) return false;
    size_t end = full.find(L'\\', server + 1);
    if (end == full.npos || !SafeShellComponent({path + server + 1, end - server - 1})) return false;

    SharedTextBuffer<wchar_t> buffer;
    wchar_t* parts = buffer.Allocate(full.size());
    if (!parts) return false;
    memcpy(parts, path, full.size() * sizeof(wchar_t));
    parts[end] = 0;
    current.Reset();
    if (FAILED(SHCreateItemFromParsingName(parts, nullptr, IID_PPV_ARGS(&current))) ||
        !current || !MatchesDropPath(current.Get(), {path, end})) return false;
    while (end < full.size()) {
        const size_t start = end + 1;
        end = full.find(L'\\', start);
        if (end == full.npos) end = full.size();
        if (!SafeShellComponent({path + start, end - start})) return false;
        parts[end] = 0;
        Microsoft::WRL::ComPtr<IShellItem> child;
        if (FAILED(SHCreateItemFromRelativeName(current.Get(), parts + start, nullptr, IID_PPV_ARGS(&child))) ||
            !child || !MatchesDropPath(child.Get(), {path, end})) return false;
        current = std::move(child);
    }
    item = std::move(current);
    return true;
}

inline bool CopyOrMoveLongPaths(const wchar_t* sources, const wchar_t* folder, DropOperation operation, bool* cancelled) {
    Microsoft::WRL::ComPtr<IFileOperation> batch;
    Microsoft::WRL::ComPtr<IShellItem> destination;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&batch))) ||
        FAILED(batch->SetOperationFlags(kDropFlags)) ||
        !ResolveDropItem(folder, destination)) return false;
    for (const wchar_t* path = sources; *path; path += wcslen(path) + 1) {
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (!ResolveDropItem(path, item)) return false;
        const HRESULT queued = operation == DropOperation::Move
            ? batch->MoveItem(item.Get(), destination.Get(), nullptr, nullptr)
            : batch->CopyItem(item.Get(), destination.Get(), nullptr, nullptr);
        if (FAILED(queued)) return false;
    }
    const HRESULT result = batch->PerformOperations();
    BOOL aborted = FALSE;
    if (FAILED(batch->GetAnyOperationsAborted(&aborted))) return false;
    if (cancelled) *cancelled = aborted != FALSE;
    return SUCCEEDED(result) && !aborted;
}

inline bool CopyOrMoveDroppedFiles(const DroppedPaths& files, std::wstring_view destination,
    DropOperation operation, bool* cancelled) {
    SharedTextBuffer<wchar_t> sources, target;
    if (destination.size() > SIZE_MAX - 2) return false;
    wchar_t* folder = target.Allocate(destination.size() + 2);
    if (!folder) return false;
    size_t folderLength = WriteShellPath(folder, destination);
    if (!folderLength) return false;
    const bool appendSlash = folder[folderLength - 1] != L'\\';
    folder[folderLength] = 0;

    size_t length = 0;
    for (const auto path : files) {
        if (path.size() >= SIZE_MAX - length) return false;
        length += path.size() + 1;
    }
    wchar_t* cursor = sources.Allocate(length);
    if (!cursor) return false;
    // Validate the entire batch before dispatch. Include the resulting file name
    // when deciding whether the legacy Shell path limit can be exceeded.
    bool longPath = false;
    for (const auto path : files) {
        const size_t count = WriteShellPath(cursor, path);
        if (!count) return false;
        std::wstring_view source(cursor, count);
        while (!source.empty() && (source.back() == L'\\' || source.back() == L'/')) source.remove_suffix(1);
        const size_t leaf = source.size() - (source.find_last_of(L"\\/") + 1);
        longPath |= count >= MAX_PATH || folderLength + appendSlash + leaf >= MAX_PATH;
        cursor += count;
        *cursor++ = 0;
    }
    *cursor = 0;
    if (longPath) return CopyOrMoveLongPaths(sources.c_str(), folder, operation, cancelled);

    if (appendSlash) folder[folderLength++] = L'\\';
    folder[folderLength] = folder[folderLength + 1] = 0;
    SHFILEOPSTRUCTW fileOperation{};
    fileOperation.wFunc = operation == DropOperation::Move ? FO_MOVE : FO_COPY;
    fileOperation.pFrom = sources.View().data();
    fileOperation.pTo = folder;
    fileOperation.fFlags = kDropFlags;
    const int result = SHFileOperationW(&fileOperation);
    if (cancelled) *cancelled = fileOperation.fAnyOperationsAborted != FALSE;
    return result == 0 && !fileOperation.fAnyOperationsAborted;
}

inline bool CopyDroppedFiles(const DroppedPaths& files, std::wstring_view destination, DropOperation operation, bool* cancelled = nullptr, HANDLE closing = nullptr) {
    if (cancelled) *cancelled = false;
    native_tabbar::DiagnosticDuration duration(L"drop-operation-ms");
    if (files.empty() || destination.empty()) return false;
    const bool link = operation == DropOperation::SymbolicLink || operation == DropOperation::Shortcut;
    if (link || destination.rfind(L"\\\\?\\", 0) != 0) {
        if (PathIsRelativeW(destination.data()) ||
            (!PathIsUNCW(destination.data()) && (destination.size() < 3 || destination[1] != L':'))) return false;
    }
    if (link) {
        return CreateDroppedLinks(files, destination, operation, cancelled, closing);
    }
    return CopyOrMoveDroppedFiles(files, destination, operation, cancelled);
}

} // namespace native_tabbar
