#pragma once

#include "DroppedPaths.h"
#include <atomic>
#include <climits>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace native_tabbar {

// Walk the double-NUL list twice (count, then copy). Indexed DragQueryFileW
// searches from the beginning on every call, even for the length query.
template<class Char>
DroppedPaths ReadDropList(const Char* names, size_t capacity, const std::atomic<bool>* cancelled) {
    DroppedPaths files;
    size_t count = 0;
    for (int pass = 0; pass < 2; ++pass) {
        size_t pos = 0;
        while (pos < capacity && names[pos]) {
            if (cancelled && cancelled->load()) return {};
            const size_t start = pos;
            while (pos < capacity && names[pos]) {
                // Allow up to four input bytes per converted UTF-16 unit for ANSI/UTF-8.
                constexpr size_t limit = kMaximumDropBytes / sizeof(wchar_t) * (sizeof(Char) == 1 ? 4 : 1);
                if (pos >= limit) return DroppedPaths(E_OUTOFMEMORY);
                ++pos;
            }
            if (pos == capacity) return {};
            const size_t length = pos++ - start;
            if (!pass) {
                if (++count > kMaximumDropBytes / sizeof(std::wstring_view)) return DroppedPaths(E_OUTOFMEMORY);
            } else if constexpr (sizeof(Char) == sizeof(wchar_t)) {
                if (!files.Append({names + start, length})) return DroppedPaths(E_OUTOFMEMORY);
            } else {
                const int bytes = static_cast<int>(length);
                const int chars = MultiByteToWideChar(CP_ACP, 0, names + start, bytes, nullptr, 0);
                if (!chars) return {};
                auto path = files.AllocateNext(chars);
                if (!path) return DroppedPaths(E_OUTOFMEMORY);
                if (MultiByteToWideChar(CP_ACP, 0, names + start, bytes, path, chars) != chars) return {};
            }
        }
        if (pos == capacity || !count) return {};
        if (!pass && !files.Prepare(count)) return DroppedPaths(E_OUTOFMEMORY);
    }
    if (files.size() != count) return {};
    return files;
}

inline DroppedPaths ReadDroppedFiles(HDROP drop, const std::atomic<bool>* cancelled = nullptr) {
    if (!drop || (cancelled && cancelled->load())) return {};
    const HGLOBAL memory = reinterpret_cast<HGLOBAL>(drop);
    SetLastError(ERROR_SUCCESS);
    const SIZE_T bytes = GlobalSize(memory);
    if (!bytes && GetLastError() == ERROR_OUTOFMEMORY) return DroppedPaths(E_OUTOFMEMORY);
    if (bytes < sizeof(DROPFILES)) return {};
    const auto header = static_cast<const DROPFILES*>(GlobalLock(memory));
    if (!header) return DroppedPaths(GetLastError() == ERROR_NOT_ENOUGH_MEMORY ? E_OUTOFMEMORY : E_FAIL);
    struct Unlock { HGLOBAL handle; ~Unlock() { GlobalUnlock(handle); } } unlock{memory};
    const DWORD offset = header->pFiles;
    if (offset < sizeof(DROPFILES) || offset >= bytes) return {};
    const auto data = reinterpret_cast<const BYTE*>(header) + offset;
    if (!header->fWide) return ReadDropList(reinterpret_cast<const char*>(data), bytes - offset, cancelled);
    if (offset % alignof(wchar_t)) return {};
    return ReadDropList(reinterpret_cast<const wchar_t*>(data), (bytes - offset) / sizeof(wchar_t), cancelled);
}

inline bool ValidateShellIdList(const void* data, SIZE_T size, HRESULT* error = nullptr) {
    if (data == nullptr || size < sizeof(UINT) * 2) return false;
    const BYTE* bytes = static_cast<const BYTE*>(data);
    UINT count = 0;
    memcpy(&count, bytes, sizeof(count));
    const SIZE_T slots = (size - sizeof(UINT)) / sizeof(UINT);
    if (static_cast<SIZE_T>(count) >= slots) return false;
    const SIZE_T header = sizeof(UINT) + (static_cast<SIZE_T>(count) + 1) * sizeof(UINT);
    // Shared PIDLs and suffixes are valid; visit each item boundary only once.
    const size_t payload = size - header;
    const size_t bytesNeeded = payload / 8 + (payload % 8 != 0);
    if (bytesNeeded > kMaximumDropBytes || count > kMaximumDropBytes / sizeof(std::wstring_view)) {
        if (error) *error = E_OUTOFMEMORY;
        return false;
    }
    std::unique_ptr<BYTE[]> visited(new (std::nothrow_t{}) BYTE[bytesNeeded]());
    if (!visited) { if (error) *error = E_OUTOFMEMORY; return false; }
    for (SIZE_T i = 0; i <= static_cast<SIZE_T>(count); ++i) {
        UINT offset = 0;
        memcpy(&offset, bytes + sizeof(UINT) + i * sizeof(UINT), sizeof(offset));
        SIZE_T position = offset;
        if (position < header || position >= size) return false;
        for (;;) {
            if (size - position < sizeof(USHORT)) return false;
            BYTE& byte = visited[(position - header) / 8];
            const BYTE mask = static_cast<BYTE>(1u << ((position - header) % 8));
            if (byte & mask) break;
            // Positions strictly increase; any invalid chain returns before reuse.
            byte |= mask;
            USHORT itemSize = 0;
            memcpy(&itemSize, bytes + position, sizeof(itemSize));
            if (itemSize == 0) break;
            if (itemSize < sizeof(USHORT) || itemSize > size - position) return false;
            position += itemSize;
        }
    }
    return true;
}

struct DropMedium final {
    STGMEDIUM value{};
    HGLOBAL global() const {
        // STGMEDIUM selects one union member, unlike the FORMATETC request mask.
        switch (value.tymed) {
        case TYMED_HGLOBAL: return value.hGlobal;
        default: return nullptr;
        }
    }
    ~DropMedium() { ReleaseStgMedium(&value); }
};
template<class T> struct DropComRelease final {
    T*& value;
    ~DropComRelease() { if (value) value->Release(); }
};
template<class T> struct DropTaskFree final {
    T*& value;
    ~DropTaskFree() { CoTaskMemFree(value); }
};

// A partial Shell item array can only be replaced by the complete ID list.
inline DroppedPaths ReadCidaPaths(IDataObject* data, DWORD expectedCount, const std::atomic<bool>* cancelled = nullptr) {
    DroppedPaths paths;
    UINT formatId = RegisterClipboardFormatW(CFSTR_SHELLIDLIST);
    FORMATETC format{ static_cast<CLIPFORMAT>(formatId), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    DropMedium ownedMedium;
    STGMEDIUM& medium = ownedMedium.value;
    if (!formatId || (cancelled && cancelled->load())) return paths;
    const HRESULT result = data->GetData(&format, &medium);
    if (result == E_OUTOFMEMORY) return DroppedPaths(result);
    if (FAILED(result) || (cancelled && cancelled->load())) return paths;
    if (!ownedMedium.global()) {
        return paths;
    }
    CIDA* cida = static_cast<CIDA*>(GlobalLock(medium.hGlobal));
    struct Unlock { HGLOBAL handle; void* data; ~Unlock() { if (data) GlobalUnlock(handle); } } unlock{medium.hGlobal, cida};
    SetLastError(ERROR_SUCCESS);
    const SIZE_T bytes = GlobalSize(medium.hGlobal);
    if (!bytes && GetLastError() == ERROR_OUTOFMEMORY) return DroppedPaths(E_OUTOFMEMORY);
    if (cida && ValidateShellIdList(cida, bytes, &paths.status)) {
        if (expectedCount && cida->cidl != expectedCount) return {};
        if (!paths.Prepare(cida->cidl)) return DroppedPaths(E_OUTOFMEMORY);
        BYTE* base = reinterpret_cast<BYTE*>(cida);
        ITEMIDLIST* parent = reinterpret_cast<ITEMIDLIST*>(base + cida->aoffset[0]);
        for (UINT i = 0; i < cida->cidl; ++i) {
            if (cancelled && cancelled->load()) return {};
            ITEMIDLIST* child = reinterpret_cast<ITEMIDLIST*>(base + cida->aoffset[i + 1]);
            PIDLIST_ABSOLUTE combined = ILCombine(parent, child);
            DropTaskFree<ITEMIDLIST> combinedGuard{combined};
            if (combined != nullptr) {
                PWSTR name = nullptr;
                DropTaskFree<wchar_t> nameGuard{name};
                HRESULT nameResult = SHGetNameFromIDList(combined, SIGDN_DESKTOPABSOLUTEPARSING, &name);
                if (cancelled && cancelled->load()) return {};
                if (nameResult == E_OUTOFMEMORY) return DroppedPaths(nameResult);
                if (FAILED(nameResult) || name == nullptr || *name == L'\0') {
                    if (name != nullptr) CoTaskMemFree(name);
                    name = nullptr;
                    nameResult = SHGetNameFromIDList(combined, SIGDN_FILESYSPATH, &name);
                    if (cancelled && cancelled->load()) return {};
                }
                if (nameResult == E_OUTOFMEMORY) return DroppedPaths(nameResult);
                if (FAILED(nameResult) || name == nullptr || *name == L'\0') return {};
                if (!paths.Append(name)) return DroppedPaths(E_OUTOFMEMORY);
            } else return DroppedPaths(E_OUTOFMEMORY);
        }
    }
    return paths;
}

inline DroppedPaths ReadShellIdList(IDataObject* data, const std::atomic<bool>* cancelled = nullptr) {
    DroppedPaths paths;
    if (data == nullptr) return paths;
    IShellItemArray* itemArray = nullptr;
    DropComRelease<IShellItemArray> arrayGuard{itemArray};
    DWORD expectedCount = 0;
    HRESULT result = SHCreateShellItemArrayFromDataObject(data, IID_PPV_ARGS(&itemArray));
    if (result == E_OUTOFMEMORY) return DroppedPaths(result);
    if (cancelled && cancelled->load()) return {};
    if (SUCCEEDED(result) && itemArray != nullptr) {
        DWORD count = 0;
        result = itemArray->GetCount(&count);
        if (result == E_OUTOFMEMORY) return DroppedPaths(result);
        if (SUCCEEDED(result)) {
            expectedCount = count;
            if (!paths.Prepare(count)) return DroppedPaths(E_OUTOFMEMORY);
            for (DWORD i = 0; i < count; ++i) {
                if (cancelled && cancelled->load()) return {};
                IShellItem* item = nullptr;
                DropComRelease<IShellItem> itemGuard{item};
                PWSTR name = nullptr;
                DropTaskFree<wchar_t> nameGuard{name};
                result = itemArray->GetItemAt(i, &item);
                if (cancelled && cancelled->load()) return {};
                if (SUCCEEDED(result) && item) result = item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &name);
                if (cancelled && cancelled->load()) return {};
                if (result == E_OUTOFMEMORY) return DroppedPaths(result);
                if (SUCCEEDED(result) && name != nullptr && *name != L'\0') {
                    if (!paths.Append(name)) return DroppedPaths(E_OUTOFMEMORY);
                } else {
                    paths.clear();
                    break;
                }
            }
        }
    }
    if (!paths.empty()) return paths;
    return ReadCidaPaths(data, expectedCount, cancelled);
}

inline DroppedPaths ReadDroppedData(IDataObject* data, const std::atomic<bool>* cancelled = nullptr) {
    DroppedPaths paths;
    if (!data || (cancelled && cancelled->load())) return paths;
    FORMATETC format{ CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
    DropMedium ownedMedium;
    STGMEDIUM& medium = ownedMedium.value;
    const HRESULT result = data->GetData(&format, &medium);
    if (result == E_OUTOFMEMORY) return DroppedPaths(result);
    if (SUCCEEDED(result)) {
        if (HGLOBAL handle = ownedMedium.global())
            paths = ReadDroppedFiles(static_cast<HDROP>(handle), cancelled);
    }
    if (cancelled && cancelled->load()) return {};
    if (SUCCEEDED(paths.status) && paths.empty()) paths = ReadShellIdList(data, cancelled);
    return paths;
}

} // namespace native_tabbar
