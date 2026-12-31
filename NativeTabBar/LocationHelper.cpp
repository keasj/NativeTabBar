#include "NumberText.h"
#include "ShellExplorer.h"
#include <exdisp.h>
#include <shldisp.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <oleauto.h>
#include <string>
#include <servprov.h>
#include <tlogstg.h>

static bool WriteLocation(HWND target, bool includeBack) {
    Microsoft::WRL::ComPtr<IWebBrowser2> browser;
    if (!native_tabbar::FindExplorerBrowser(target, &browser)) return false;
    native_tabbar::SharedTextBuffer<wchar_t> location;
    if (!native_tabbar::ReadExplorerLocation(browser.Get(), location)) return false;

    bool hasTravelLog = false;
    struct TravelUrl { PWSTR value = nullptr; ~TravelUrl() { CoTaskMemFree(value); } } url;
    if (includeBack) {
        Microsoft::WRL::ComPtr<IServiceProvider> services;
        Microsoft::WRL::ComPtr<ITravelLogStg> travel;
        Microsoft::WRL::ComPtr<ITravelLogEntry> entry;
        hasTravelLog = SUCCEEDED(browser.As(&services)) && services &&
            SUCCEEDED(services->QueryService(__uuidof(ITravelLogStg), IID_PPV_ARGS(&travel))) && travel;
        if (hasTravelLog && SUCCEEDED(travel->GetRelativeEntry(-1, &entry)) && entry &&
            FAILED(entry->GetURL(&url.value))) {
            CoTaskMemFree(url.value);
            url.value = nullptr;
        }
    }
    const wchar_t* fields[] = {location.View().data(), hasTravelLog ? L"\n" : L"", url.value ? url.value : L""};
    int lengths[3]{};
    DWORD total = 0;
    for (size_t i = 0; i < ARRAYSIZE(fields); ++i) {
        lengths[i] = WideCharToMultiByte(CP_UTF8, 0, fields[i], -1, nullptr, 0, nullptr, nullptr);
        if (!lengths[i] || DWORD(lengths[i] - 1) > MAXDWORD - total) return false;
        total += lengths[i] - 1;
    }
    // Each conversion writes a terminator which the next field overwrites.
    std::unique_ptr<char[]> bytes(new (std::nothrow_t{}) char[size_t(total) + 1]);
    if (!bytes) return false;
    size_t offset = 0;
    for (size_t i = 0; i < ARRAYSIZE(fields); ++i) {
        if (WideCharToMultiByte(CP_UTF8, 0, fields[i], -1, bytes.get() + offset, lengths[i], nullptr, nullptr) != lengths[i]) return false;
        offset += lengths[i] - 1;
    }
    DWORD written = 0;
    return WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), bytes.get(), total, &written, nullptr) && written == total;
}

int native_tabbar::RunLocationQuery(const wchar_t* windowHandle, bool includeBack) {
    ULONG_PTR raw = 0;
    if (!ParseHandleArgument(windowHandle, raw) || !raw) return 2;
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init)) return 3;
    const bool ok = WriteLocation(reinterpret_cast<HWND>(raw), includeBack);
    CoUninitialize();
    return ok ? 0 : 1;
}
