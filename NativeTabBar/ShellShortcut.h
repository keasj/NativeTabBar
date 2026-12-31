#pragma once
#include "WideFormat.h"
#include <windows.h>
#include <shlobj.h>
#include <string>
#include <string_view>
#include <memory>

namespace native_tabbar {
inline DWORD ShortcutError(HRESULT result) {
    if (SUCCEEDED(result)) return ERROR_SUCCESS;
    if (result == STG_E_ACCESSDENIED) return ERROR_ACCESS_DENIED;
    return HRESULT_FACILITY(result) == FACILITY_WIN32 ? HRESULT_CODE(result) : static_cast<DWORD>(result);
}
inline DWORD SaveShellShortcut(const wchar_t* source, const wchar_t* target) {
    if (GetFileAttributesW(target) != INVALID_FILE_ATTRIBUTES) return ERROR_ALREADY_EXISTS;
    IShellLinkW* link = nullptr;
    HRESULT result = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (FAILED(result)) return ShortcutError(result);
    result = link->SetPath(source);
    IPersistFile* file = nullptr;
    if (SUCCEEDED(result)) result = link->QueryInterface(IID_PPV_ARGS(&file));
    DWORD error = ShortcutError(result);
    if (SUCCEEDED(result)) {
        GUID id{}; wchar_t suffix[25]{};
        result = CoCreateGuid(&id);
        error = ShortcutError(result);
        if (SUCCEEDED(result)) {
            if (!FormatWide(suffix, L"%08lX%04X%04X.tmp.lnk", id.Data1, id.Data2, id.Data3)) error = ERROR_INVALID_DATA;
            else {
                // Keep the staging name independent of the final filename. CREATE_NEW
                // still rejects a collision without modifying the existing file.
                const size_t separator = std::wstring_view(target).find_last_of(L"\\/");
                const size_t prefix = separator == std::wstring_view::npos ? 0 : separator + 1;
                std::unique_ptr<wchar_t[]> temporary(new (std::nothrow_t{}) wchar_t[prefix + ARRAYSIZE(suffix)]);
                if (!temporary) {
                    file->Release();
                    link->Release();
                    return ERROR_NOT_ENOUGH_MEMORY;
                }
                memcpy(temporary.get(), target, prefix * sizeof(wchar_t));
                memcpy(temporary.get() + prefix, suffix, sizeof(suffix));
                HANDLE reserved = CreateFileW(temporary.get(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (reserved == INVALID_HANDLE_VALUE) error = GetLastError();
                else {
                    CloseHandle(reserved);
                    result = file->Save(temporary.get(), TRUE);
                    error = ShortcutError(result);
                    if (SUCCEEDED(result) && !MoveFileExW(temporary.get(), target, MOVEFILE_WRITE_THROUGH)) error = GetLastError();
                    DeleteFileW(temporary.get()); // Never replace an existing destination.
                }
            }
        }
        file->Release();
    }
    link->Release();
    if (error == ERROR_SUCCESS) SHChangeNotify(SHCNE_CREATE, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, target, nullptr);
    return error;
}
inline DWORD SaveShellShortcut(const std::wstring& source, const std::wstring& target) {
    return SaveShellShortcut(source.c_str(), target.c_str());
}

}
