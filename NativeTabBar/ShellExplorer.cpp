#include "WideFormat.h"
#include "NumberText.h"
#include "WideText.h"
#include "DiagnosticLog.h"
#include "ShellExplorer.h"
#include "SharedArray.h"
#include <algorithm>
#include "ShellProcess.h"
#include "TabState.h"
#include "NativeSettings.h"

#include <exdisp.h>
#include <olectl.h>
#include <shlguid.h>
#include <shlwapi.h>
#include <oleauto.h>
#include <shldisp.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <cstring>
#include <servprov.h>

#include <wrl/wrappers/corewrappers.h>
#include <atomic>


namespace native_tabbar {

bool IsExtendedDrivePath(std::wstring_view path) {
    return path.size() >= 7 && path.rfind(L"\\\\?\\", 0) == 0 &&
        ((path[4] >= L'A' && path[4] <= L'Z') || (path[4] >= L'a' && path[4] <= L'z')) && path[5] == L':' && path[6] == L'\\';
}

bool IsFixedDrivePath(std::wstring_view path) {
    const size_t root = IsExtendedDrivePath(path) ? 7 : 3;
    if (path.size() < root || path[root - 2] != L':' ||
        (path[root - 1] != L'\\' && path[root - 1] != L'/')) return false;
    wchar_t drive[8]{};
    memcpy(drive, path.data(), root * sizeof(wchar_t));
    return GetDriveTypeW(drive) == DRIVE_FIXED;
}

bool IsConfirmedDeletedFolder(std::wstring_view path, DWORD attributeError) {
    if (attributeError != ERROR_FILE_NOT_FOUND && attributeError != ERROR_PATH_NOT_FOUND) return false;
    if (!IsFixedDrivePath(path)) return false;
    const size_t root = IsExtendedDrivePath(path) ? 7 : 3;
    // A trailing separator belongs to the missing folder, not its parent.
    while (path.size() > root && (path.back() == L'\\' || path.back() == L'/')) path.remove_suffix(1);
    if (path.size() <= root) return false;
    const size_t separator = path.find_last_of(L"\\/");
    const auto parent = std::wstring_view(path.data(), (std::max)(root, separator));
    SharedTextBuffer<wchar_t> buffer;
    if (parent.size() >= 32768 || !buffer.Assign(parent)) return false;
    const DWORD attributes = GetFileAttributesW(buffer.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

void ShellNavigationTrace(const wchar_t* action, HWND explorerWindow, const wchar_t* location, HRESULT result) {
    native_tabbar::DiagnosticErrorGuard errorGuard;
    if (!native_tabbar::DiagnosticsEnabled()) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t message[2048]{};
    FormatWide(message,
        L"%04u-%02u-%02u %02u:%02u:%02u.%03u pid=%lu tid=%lu ShellExplorer %s hwnd=%p detail=%s hr=0x%08lX\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
        GetCurrentProcessId(), GetCurrentThreadId(), action, explorerWindow, location, static_cast<unsigned long>(result));
    OutputDebugStringW(message);
    native_tabbar::AppendDiagnosticLog(L"NativeTabBar.cp-tabs.log", message);
}

namespace {

void TraceElapsed(const wchar_t* action, HWND window, ULONGLONG started) {
    if (!DiagnosticsEnabled()) return;
    wchar_t elapsed[24];
    if (FormatWide(elapsed, L"%llu", GetTickCount64() - started)) native_tabbar::ShellNavigationTrace(action, window, elapsed);
}

void ReleaseUnknown(IUnknown* value) {
    if (value != nullptr) value->Release();
}

#ifdef NATIVE_TABBAR_TESTS
std::wstring PathFromShellString(const wchar_t* value) {
    if (value == nullptr) return std::wstring();
    if (EqualWideText(value, L"::", 2) || EqualWideText(value, L"shell:", 6)) return value;
    wchar_t path[MAX_PATH * 4]{};
    DWORD length = ARRAYSIZE(path);
    const HRESULT result = PathCreateFromUrlW(value, path, &length, 0);
    if (SUCCEEDED(result)) return path;
    if (result == E_POINTER && length > ARRAYSIZE(path)) {
        std::wstring expanded(length, L'\0');
        if (SUCCEEDED(PathCreateFromUrlW(value, expanded.data(), &length, 0))) {
            expanded.resize(length);
            return expanded;
        }
    }
    return value;
}

#endif
constexpr wchar_t kAllControlPanelPath[] = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
constexpr wchar_t kControlPanelCategoryPath[] = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}";

struct LocationSpelling {
    std::wstring_view text;
    bool fileSeparators = false;
    wchar_t at(size_t i) const { return fileSeparators && text[i] == L'/' ? L'\\' : text[i]; }
};

LocationSpelling CanonicalSpelling(std::wstring_view location) {
    size_t nul = location.find(L'\0');
    if (nul != std::wstring::npos) location.remove_suffix(location.size() - nul);
    while (location.size() > 1 && (location.back() == L'\r' || location.back() == L'\n')) location.remove_suffix(1);
    const bool shellLocation = location.rfind(L"::", 0) == 0 || location.rfind(L"shell:", 0) == 0;
    if (shellLocation) {
        // Numeric children of other namespaces are real folder names. Only
        // Control Panel's documented hierarchy carries numeric view state.
        auto identity = location;
        if (identity.rfind(L"shell:::", 0) == 0) identity.remove_prefix(6);
        const wchar_t* roots[] = { kAllControlPanelPath, kControlPanelCategoryPath,
            L"::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}", L"shell:ControlPanelFolder" };
        bool controlPanel = false;
        for (const wchar_t* root : roots) {
            const size_t length = wcslen(root);
            if (identity.size() > length && identity[length] == L'\\' &&
                EqualWideTextIgnoreAsciiCase(identity.data(), root, length)) controlPanel = true;
        }
        size_t separator = location.find_last_of(L'\\');
        if (controlPanel && separator != std::wstring::npos && separator + 1 < location.size()) {
            bool numericSuffix = true;
            for (size_t i = separator + 1; i < location.size(); ++i) {
                if (location[i] < L'0' || location[i] > L'9') { numericSuffix = false; break; }
            }
            if (numericSuffix) location.remove_suffix(location.size() - separator);
        }
        auto equals = [&](std::wstring_view name) {
            return location.size() == name.size() && EqualWideTextIgnoreAsciiCase(location.data(), name.data(), name.size());
        };
        if (equals(L"shell:ControlPanelFolder") ||
            equals(L"shell:::{21EC2020-3AEA-1069-A2DD-08002B30309D}") ||
            equals(L"shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}") ||
            equals(L"::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}") ||
            equals(L"shell:::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}") ||
            equals(kControlPanelCategoryPath)) {
            return {kAllControlPanelPath};
        }
        if (location.rfind(L"shell:::", 0) == 0) location.remove_prefix(6);
        const std::pair<const wchar_t*, const wchar_t*> aliases[] = {
            {L"shell:MyComputerFolder", L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"},
            {L"shell:NetworkPlacesFolder", L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}"},
            {L"shell:RecycleBinFolder", L"::{645FF040-5081-101B-9F08-00AA002F954E}"}
        };
        for (const auto& alias : aliases) if (equals(alias.first)) return {alias.second};
        return {location};
    }
    // PathIsRelativeW classifies the drive/UNC prefix. Terminate it explicitly
    // because the input can be a slice of the helper response.
    wchar_t prefix[8]{};
    const size_t prefixLength = (std::min)(location.size(), size_t(7));
    for (size_t i = 0; i < prefixLength; ++i) prefix[i] = location[i];
    if (PathIsRelativeW(prefix)) return {location};
    for (size_t i = 0; i < prefixLength; ++i) if (prefix[i] == L'/') prefix[i] = L'\\';
    const size_t rootLength = IsExtendedDrivePath(prefix) ? 7 : 3;
    while (location.size() > rootLength && (location.back() == L'\\' || location.back() == L'/')) location.remove_suffix(1);
    return {location, true};
}

bool CopyNormalizedLocation(std::wstring_view location, SharedTextBuffer<wchar_t>& result) {
    const auto spelling = CanonicalSpelling(location);
    if (spelling.text.empty()) { result = {}; return true; }
    auto text = result.Allocate(spelling.text.size());
    if (!text) return false;
    for (size_t i = 0; i < spelling.text.size(); ++i) text[i] = spelling.at(i);
    return true;
}

bool CopyBrowserLocation(const wchar_t* value, SharedTextBuffer<wchar_t>& location) {
    if (!value || !*value) { location = {}; return true; }
    if (EqualWideText(value, L"::", 2) || EqualWideText(value, L"shell:", 6)) return CopyNormalizedLocation(value, location);
    wchar_t path[MAX_PATH * 4];
    DWORD length = ARRAYSIZE(path);
    const HRESULT parsed = PathCreateFromUrlW(value, path, &length, 0);
    if (SUCCEEDED(parsed)) return CopyNormalizedLocation(path, location);
    if (parsed == E_POINTER && length > ARRAYSIZE(path)) {
        SharedTextBuffer<wchar_t> expanded;
        auto buffer = expanded.Allocate(length);
        if (!buffer) return false;
        if (SUCCEEDED(PathCreateFromUrlW(value, buffer, &length, 0))) return CopyNormalizedLocation(buffer, location);
    }
    return CopyNormalizedLocation(value, location);
}

#ifdef NATIVE_TABBAR_TESTS
std::wstring NormalizeShellLocation(std::wstring_view location) {
    const auto spelling = CanonicalSpelling(location);
    std::wstring result(spelling.text);
    if (spelling.fileSeparators) std::replace(result.begin(), result.end(), L'/', L'\\');
    return result;
}
#endif

bool ParseNavigationPidl(std::wstring_view rawLocation, PIDLIST_ABSOLUTE& pidl) {
    pidl = nullptr;
    SharedTextBuffer<wchar_t> normalized;
    if (!CopyNormalizedLocation(rawLocation, normalized)) return false;
    auto tryParse = [&](const wchar_t* candidate) {
        PIDLIST_ABSOLUTE parsed = nullptr;
        if (SUCCEEDED(SHParseDisplayName(candidate, nullptr, &parsed, 0, nullptr)) && parsed != nullptr) {
            pidl = parsed;
            return true;
        }
        CoTaskMemFree(parsed);
        return false;
    };
    auto standalone = normalized.View();
    if (standalone.rfind(L"shell:", 0) == 0) standalone.remove_prefix(6);
    SharedTextBuffer<wchar_t> alternate;
    if (standalone.rfind(L"::{", 0) == 0 && standalone.find(L'\\') == standalone.npos &&
        !EqualWideTextIgnoreAsciiCase(standalone.data(), kAllControlPanelPath) &&
        !EqualWideTextIgnoreAsciiCase(standalone.data(), kControlPanelCategoryPath)) {
        if (!alternate.AssignParts({kControlPanelCategoryPath, L"\\0\\", standalone})) return false;
        if (tryParse(alternate.c_str())) return true;
    }
    if (tryParse(normalized.c_str())) return true;
    return normalized.View().rfind(L"::{", 0) == 0 && alternate.AssignParts({L"shell:", normalized.View()}) &&
        tryParse(alternate.c_str());
}

bool BuildNavigationVariant(std::wstring_view rawLocation, VARIANT& target) {
    VariantInit(&target);
    SharedTextBuffer<wchar_t> normalized;
    if (!CopyNormalizedLocation(rawLocation, normalized)) return false;
    const auto location = normalized.View();
    if (location.rfind(L"::", 0) != 0 && location.rfind(L"shell:", 0) != 0) {
        target.vt = VT_BSTR;
        const wchar_t* path = normalized.c_str();
        if (IsExtendedDrivePath(location)) path += 4;
        target.bstrVal = SysAllocString(path);
        return target.bstrVal != nullptr;
    }

    PIDLIST_ABSOLUTE pidl = nullptr;
    if (!ParseNavigationPidl(location, pidl)) {
        CoTaskMemFree(pidl);
        return false;
    }
    UINT size = ILGetSize(pidl);
    SAFEARRAY* array = SafeArrayCreateVector(VT_UI1, 0, size);
    if (array == nullptr) {
        CoTaskMemFree(pidl);
        return false;
    }
    void* data = nullptr;
    HRESULT hr = SafeArrayAccessData(array, &data);
    if (SUCCEEDED(hr)) {
        memcpy(data, pidl, size);
        SafeArrayUnaccessData(array);
        target.vt = VT_ARRAY | VT_UI1;
        target.parray = array;
    } else {
        SafeArrayDestroy(array);
    }
    CoTaskMemFree(pidl);
    return SUCCEEDED(hr);
}

// A confirmed front native tab is sufficient; unconfirmed matches still require
// a complete search to distinguish a single hidden host from ambiguous tabs.
template<class Browser> class BrowserMatchSelection {
public:
    ~BrowserMatchSelection() { if (first_) first_->Release(); if (visible_) visible_->Release(); }
    template<class IsVisible> bool Add(Browser* browser, IsVisible isVisible) {
        ++count_;
        if (!visible_ && isVisible(browser)) { visible_ = browser; visible_->AddRef(); }
        if (!first_) first_ = browser;
        else browser->Release();
        return visible_ != nullptr;
    }
    Browser* Detach() {
        Browser* result = visible_;
        visible_ = nullptr;
        if (!result && count_ == 1) { result = first_; first_ = nullptr; }
        return result;
    }
private:
    Browser* first_ = nullptr;
    Browser* visible_ = nullptr;
    size_t count_ = 0;
};

bool IsFrontBrowserTab(HWND browserWindow) {
    if (!IsWindow(browserWindow)) return false;
    HWND parent = GetParent(browserWindow);
    return parent && FindWindowExW(parent, nullptr, L"ShellTabWindowClass", nullptr) == browserWindow &&
        // The host is hidden while Control Panel is active. Its visibility must
        // not hide the selected native tab from navigation/location queries.
        (GetWindowLongPtrW(browserWindow, GWL_STYLE) & WS_VISIBLE) != 0;
}

bool IsBrowserViewVisible(IWebBrowser2* browser) {
    IServiceProvider* provider = nullptr;
    IShellBrowser* shellBrowser = nullptr;
    HWND browserWindow = nullptr;
    bool visible = false;
    if (SUCCEEDED(browser->QueryInterface(IID_PPV_ARGS(&provider))) && provider &&
        SUCCEEDED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&shellBrowser))) && shellBrowser &&
        SUCCEEDED(shellBrowser->GetWindow(&browserWindow)) && IsWindow(browserWindow)) {
        // Windows 11 leaves inactive native tab views WS_VISIBLE. The selected
        // tab is the foremost ShellTabWindowClass child, not the first COM entry.
        visible = IsFrontBrowserTab(browserWindow);
    }
    ReleaseUnknown(shellBrowser); ReleaseUnknown(provider);
    return visible;
}

// ShellWindows already supplies IDispatch. Read its HWND before acquiring an
// IWebBrowser2 proxy: querying a newly opened, unrelated view can block the
// navigation of an existing window. Unknown properties retain the old fallback.
template<class Dispatch> bool IsDifferentBrowserWindow(Dispatch* item, HWND target) {
    DISPPARAMS parameters{};
    VARIANT value; VariantInit(&value);
    const HRESULT result = item->Invoke(DISPID_HWND, IID_NULL, LOCALE_USER_DEFAULT,
        DISPATCH_PROPERTYGET, &parameters, &value, nullptr, nullptr);
    bool different = false;
    if (SUCCEEDED(result)) {
        if (value.vt == VT_I4) different = reinterpret_cast<HWND>(static_cast<INT_PTR>(value.lVal)) != target;
        else if (value.vt == VT_I8) different = reinterpret_cast<HWND>(static_cast<INT_PTR>(value.llVal)) != target;
    }
    VariantClear(&value);
    return different;
}
bool FindBrowser(HWND explorerWindow, IWebBrowser2** result) {
    const ULONGLONG started = GetTickCount64();
    if (result == nullptr) return false;
    *result = nullptr;
    IShellWindows* windows = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows))) || windows == nullptr) return false;
    long count = 0;
    HRESULT hr = windows->get_Count(&count);
    BrowserMatchSelection<IWebBrowser2> matches;
    if (SUCCEEDED(hr)) {
        // Newly registered windows are normally at the end. Stop only after
        // confirming both the target HWND and its front native tab, so unrelated
        // Shell windows cannot delay an already identified destination.
        for (long index = count; index-- > 0;) {
            VARIANT position; VariantInit(&position);
            position.vt = VT_I4; position.lVal = index;
            IDispatch* item = nullptr;
            bool selected = false;
            if (SUCCEEDED(windows->Item(position, &item)) && item && !IsDifferentBrowserWindow(item, explorerWindow)) {
                IWebBrowser2* browser = nullptr;
                SHANDLE_PTR handle = 0;
                if (SUCCEEDED(item->QueryInterface(IID_PPV_ARGS(&browser))) &&
                    SUCCEEDED(browser->get_HWND(&handle)) && reinterpret_cast<HWND>(handle) == explorerWindow) {
                    selected = matches.Add(browser, IsBrowserViewVisible);
                } else if (browser) browser->Release();
            }
            if (item) item->Release();
            if (selected) break;
        }
    }
    *result = matches.Detach(); // Multiple matches without an identifiable front tab remain ambiguous.
    windows->Release();
    TraceElapsed(L"find-browser-ms", explorerWindow, started);
    return *result != nullptr;
}

} // namespace

bool FindExplorerBrowser(HWND window, IWebBrowser2** browser) { return FindBrowser(window, browser); }

bool ParseShellLocation(std::wstring_view location, PIDLIST_ABSOLUTE& pidl) { return ParseNavigationPidl(location, pidl); }

bool ReadExplorerLocation(IWebBrowser2* browser, SharedTextBuffer<wchar_t>& location) {
    location = {};
    const ULONGLONG started = GetTickCount64();
    struct ShellString {
        BSTR value = nullptr;
        ~ShellString() { SysFreeString(value); }
    };
    ShellString url;
    if (SUCCEEDED(browser->get_LocationURL(&url.value)) && url.value &&
        !CopyBrowserLocation(url.value, location)) return false;
    TraceElapsed(L"read-url-ms", nullptr, started);
    if (location.HasValue()) return true;
    Microsoft::WRL::ComPtr<IDispatch> document;
    Microsoft::WRL::ComPtr<IShellFolderViewDual> view;
    Microsoft::WRL::ComPtr<Folder> folder;
    Microsoft::WRL::ComPtr<Folder2> folder2;
    Microsoft::WRL::ComPtr<FolderItem> self;
    ShellString path;
    if (SUCCEEDED(browser->get_Document(&document)) && document && SUCCEEDED(document.As(&view)) && view &&
        SUCCEEDED(view->get_Folder(&folder)) && folder && SUCCEEDED(folder.As(&folder2)) && folder2 &&
        SUCCEEDED(folder2->get_Self(&self)) && self && SUCCEEDED(self->get_Path(&path.value)) && path.value &&
        !CopyBrowserLocation(path.value, location)) return false;
    return location.HasValue();
}

bool SameNormalizedLocation(std::wstring_view first, std::wstring_view second) {
    const auto a = CanonicalSpelling(first), b = CanonicalSpelling(second);
    if (a.text.size() != b.text.size()) return false;
    for (size_t i = 0; i < a.text.size(); ++i)
        if (FoldAsciiCase(a.at(i)) != FoldAsciiCase(b.at(i))) return false;
    return true;
}

#ifdef NATIVE_TABBAR_TESTS
std::wstring ShellExplorer::NormalizeLocation(std::wstring_view location) {
    return NormalizeShellLocation(location);
}
#endif

bool ShellExplorer::NormalizeLocation(std::wstring_view value, SharedTextBuffer<wchar_t>& result) {
    return CopyNormalizedLocation(value, result);
}

bool ShellExplorer::GetLocation(HWND explorerWindow, SharedTextBuffer<wchar_t>& location, ULONGLONG cacheAgeMs) const {
    location = {};
    if (!IsWindow(explorerWindow)) return false;
    for (auto entry = locations_.begin(); entry != locations_.end();) {
        if ((!IsWindow(entry->first) || (entry->first != explorerWindow &&
            entry->second.completed != 0 && GetTickCount64() - entry->second.completed > 10000)) && (!entry->second.pending.valid() ||
            entry->second.pending.ready()))
            entry = locations_.erase(entry);
        else ++entry;
    }
    if (locations_.find(explorerWindow) == locations_.end() && locations_.size() >= 8) {
        // Abandoned candidates may have ready futures that nobody has consumed.
        // Reclaim a finished slot, never an in-flight query or its worker.
        auto oldest = locations_.end();
        for (auto it = locations_.begin(); it != locations_.end(); ++it) {
            const auto& entry = it->second;
            if ((!entry.pending.valid() || entry.pending.ready()) &&
                (!entry.worker.valid() || entry.worker.ready()) &&
                (oldest == locations_.end() || entry.completed < oldest->second.completed)) oldest = it;
        }
        if (oldest == locations_.end()) return false;
        locations_.erase(oldest);
    }
    auto slot = locations_.GetOrAdd(explorerWindow);
    if (!slot) return false;
    LocationQuery& query = *slot;
    if (query.pending.valid()) {
        if (!query.pending.ready()) {
            location = query.cached;
            return location.HasValue();
        }
        auto received = query.pending.take();
        if (received) {
            const auto response = received->View();
            const size_t separator = response.find(L'\n');
            SharedTextBuffer<wchar_t> cached, back;
            query.backKnown = separator != response.npos;
            if (CopyNormalizedLocation(std::wstring_view(response.data(), query.backKnown ? separator : response.size()), cached) &&
                (!query.backKnown || CopyNormalizedLocation(std::wstring_view(response.data() + separator + 1, response.size() - separator - 1), back))) {
                query.cached = std::move(cached);
                query.back = std::move(back);
            } else received.reset();
        }
        if (!received) {
            query.cached = {};
            query.back = {};
            query.backKnown = false;
        }
        query.completed = GetTickCount64();
        if (query.discard) {
            query.cached = {};
            query.completed = 0;
            query.discard = false;
        }
    }
    if (query.completed != 0 && GetTickCount64() - query.completed < cacheAgeMs) {
        location = query.cached;
        return location.HasValue();
    }
    DWORD error = ResultPublisher<SharedTextBuffer<wchar_t>>::start(query.worker, query.pending,
        [explorerWindow, window = notificationWindow_, message = notificationMessage_](auto& resultPromise) noexcept {
            SharedTextBuffer<wchar_t> result;
            const ULONGLONG started = GetTickCount64();
            const bool succeeded = QueryLocation(explorerWindow, result);
            const ULONGLONG elapsed = GetTickCount64() - started;
            wchar_t duration[24];
            if (elapsed >= 200 && FormatWide(duration, L"%llu", elapsed))
                ShellNavigationTrace(L"location-query-ms", explorerWindow, duration);
            if (succeeded) resultPromise.publish(std::move(result));
            else resultPromise.publish({});
            // Publish the result before waking the UI; it must be ready when
            // the message is processed, even on a different CPU core.
            if (window && message) PostMessageW(window, message, kLocationQueryCompleted, 0);
        });
    if (error != ERROR_SUCCESS) {
        DiagnosticEvent(L"location-worker-start", error);
        query.pending = {};
        query.cached = {};
        query.completed = GetTickCount64();
    }
    location = query.cached;
    return location.HasValue();
}

bool ShellExplorer::GetBackLocation(HWND window, std::wstring_view location, SharedTextBuffer<wchar_t>& back) const {
    const auto query = locations_.find(window);
    if (query == locations_.end() || !query->second.backKnown ||
        !SameNormalizedLocation(query->second.cached.View(), location)) return false;
    back = query->second.back;
    return true;
}

#ifdef NATIVE_TABBAR_TESTS
void ShellExplorer::SetTestOperation(int kind, HWND window, const std::wstring& input, bool succeeded, const std::wstring& result) const {
    auto* slot = operations_.GetOrAdd({kind, window});
    if (!slot || !slot->input.Assign(input)) return;
    Operation& entry = *slot;
    entry.started = GetTickCount64();
    ResultPublisher<ShellTextResult> promise;
    if (promise.open(entry.pending) != ERROR_SUCCESS) return;
    promise.publish(ShellTextResult::ForTest(succeeded, result));
}
void ShellExplorer::SetTestPendingOperation(int kind, HWND window, const std::wstring& input,
    WorkerResult<ShellTextResult> pending, BackgroundWorker worker) const {
    auto* slot = operations_.GetOrAdd({kind, window});
    if (!slot || !slot->input.Assign(input)) return;
    Operation& entry = *slot;
    entry.retirement.reset(new (std::nothrow_t{}) RetiredWorker);
    if (!entry.retirement) { operations_.erase({kind, window}); return; }
    entry.pending = std::move(pending); entry.worker = std::move(worker); entry.completed = false;
}
void ShellExplorer::SetTestTitle(const std::wstring& path, const std::wstring& title) const {
    auto* entry = titles_.find(path);
    if (!entry) entry = titles_.Add(path);
    if (!entry) return;
    TitleQuery& query = *entry;
    query.pending = {}; query.title.Assign(title); query.completed = GetTickCount64();
}
void ShellExplorer::SetTestIconResource(const std::wstring& path, const std::wstring& resource, ULONGLONG completed) const {
    auto* entry = icons_.find(path);
    if (!entry) entry = icons_.Add(path);
    if (!entry) return;
    TitleQuery& query = *entry;
    query.pending = {};
    query.title.Assign(resource);
    query.completed = completed;
}
void ShellExplorer::SetTestLocation(HWND window, std::wstring_view location) const {
    auto slot = locations_.GetOrAdd(window);
    if (!slot) return;
    LocationQuery& query = *slot;
    query.pending = {};
    query.worker = {};
    if (!query.cached.Assign(location)) return;
    query.completed = GetTickCount64();
    query.discard = false;
}
#endif

void ShellExplorer::InvalidateLocation(HWND explorerWindow) const {
    auto entry = locations_.find(explorerWindow);
    if (entry == locations_.end()) return;
    entry->second.cached = {};
    entry->second.completed = 0;
    entry->second.discard = entry->second.pending.valid();
}

namespace {
bool NextPath(std::wstring_view& fields, std::wstring_view& path) {
    const size_t end = fields.find(L'\0');
    if (end == fields.npos) return false;
    path = {fields.data(), end};
    fields.remove_prefix(end + 1);
    return true;
}

bool PackNormalizedPaths(const std::wstring_view* paths, size_t count, SharedTextBuffer<wchar_t>& result) {
    constexpr size_t limit = (kMaximumShellBytes - sizeof(DWORD)) / sizeof(wchar_t);
    size_t length = 0;
    for (size_t i = 0; i < count; ++i) {
        const size_t size = CanonicalSpelling(paths[i]).text.size();
        if (size >= limit - length) return false;
        length += size + 1;
    }
    auto out = result.Allocate(length);
    if (!out) return false;
    for (size_t i = 0; i < count; ++i) {
        const auto spelling = CanonicalSpelling(paths[i]);
        for (size_t j = 0; j < spelling.text.size(); ++j) *out++ = spelling.at(j);
        *out++ = 0;
    }
    return true;
}

#ifdef NATIVE_TABBAR_TESTS
std::wstring PackPaths(const std::vector<std::wstring>& paths) {
    std::wstring result;
    for (const auto& path : paths) { result += path; result.push_back(L'\0'); }
    return result;
}
std::vector<std::wstring> UnpackPaths(std::wstring_view input) {
    std::vector<std::wstring> paths;
    for (size_t first = 0; first < input.size();) {
        size_t end = input.find(L'\0', first);
        if (end == std::wstring::npos) return {};
        paths.emplace_back(input.substr(first, end - first));
        first = end + 1;
    }
    return paths;
}
#endif
}



DWORD ShellExplorer::LoadStartupState(HWND window, UINT message, BackgroundWorker& worker, WorkerResult<SharedTextBuffer<wchar_t>>& pending) {
    return ResultPublisher<SharedTextBuffer<wchar_t>>::start(worker, pending, [window, message](auto& promise) noexcept {
        auto reply = RunShellProcess(L"restore-state", nullptr, {});
        SharedTextBuffer<wchar_t> text;
        if (reply.first && TabState::DecodeStartupResponse({reply.second.data(), reply.second.size()}, text))
            promise.publish(std::move(text));
        else promise.fail();
        if (window && message) PostMessageW(window, message, 0, 0);
    });
}

bool SameShellLocation(std::wstring_view a, std::wstring_view b) {
    if (SameNormalizedLocation(a, b)) return true;
    PIDLIST_ABSOLUTE left = nullptr, right = nullptr;
    const bool equal = ParseNavigationPidl(a, left) && ParseNavigationPidl(b, right) && ILIsEqual(left, right);
    CoTaskMemFree(left); CoTaskMemFree(right);
    return equal;
}
bool DesktopDirectoryTarget(std::wstring_view location, std::wstring_view desktopPath) {
    if (location.empty() || desktopPath.empty()) return false;
    while (desktopPath.size() > 3 && desktopPath.back() == L'\\') desktopPath.remove_suffix(1);
    if (location.size() == desktopPath.size() && EqualWideTextIgnoreAsciiCase(location.data(), desktopPath.data(), desktopPath.size())) return false;
    if (location.size() >= desktopPath.size() && EqualWideTextIgnoreAsciiCase(location.data(), desktopPath.data(), desktopPath.size()) &&
        (location.size() == desktopPath.size() || location[desktopPath.size()] == L'\\')) return true;

    SharedTextBuffer<wchar_t> pattern;
    if (!pattern.AssignParts({desktopPath, L"\\*.lnk"})) return false;
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return false;
    bool matched = false;
    do {
        SharedTextBuffer<wchar_t> shortcut;
        if (!shortcut.AssignParts({desktopPath, L"\\", data.cFileName})) break;
        IShellLinkW* link = nullptr;
        IPersistFile* persisted = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) && link != nullptr &&
            SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&persisted))) && persisted != nullptr) {
            if (SUCCEEDED(persisted->Load(shortcut.c_str(), STGM_READ))) {
                wchar_t target[MAX_PATH * 4]{};
                WIN32_FIND_DATAW targetData{};
                PIDLIST_ABSOLUTE pidl = nullptr;
                PWSTR parsingName = nullptr;
                if (SUCCEEDED(link->GetIDList(&pidl)) && pidl &&
                    SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &parsingName)) && parsingName)
                    matched = SameShellLocation(parsingName, location);
                CoTaskMemFree(parsingName);
                CoTaskMemFree(pidl);
                if (!matched && SUCCEEDED(link->GetPath(target, ARRAYSIZE(target), &targetData, 0)) && target[0])
                    matched = SameShellLocation(target, location);
            }
        }
        if (persisted != nullptr) persisted->Release();
        if (link != nullptr) link->Release();
        if (matched) break;
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return matched;
}

bool DesktopAbsorptionTarget(std::wstring_view location) {
    if (location.empty()) return false;
    if (location.rfind(L"::", 0) == 0 || location.rfind(L"shell:", 0) == 0) return true;
    wchar_t desktops[2][MAX_PATH]{};
    size_t count = 0;
    for (int folder : {CSIDL_DESKTOPDIRECTORY, CSIDL_COMMON_DESKTOPDIRECTORY}) {
        if (SUCCEEDED(SHGetFolderPathW(nullptr, folder, nullptr, SHGFP_TYPE_CURRENT, desktops[count]))) {
            if (SameNormalizedLocation(desktops[count], location)) return false;
            ++count;
        }
    }
    for (size_t i = 0; i < count; ++i) if (DesktopDirectoryTarget(location, desktops[i])) return true;
    // Virtual desktop items such as the user folder can be reported by Explorer
    // as filesystem paths outside either physical Desktop directory.
    IShellFolder* desktopFolder = nullptr;
    if (FAILED(SHGetDesktopFolder(&desktopFolder)) || !desktopFolder) return false;
    IEnumIDList* items = nullptr;
    const HRESULT enumerated = desktopFolder->EnumObjects(nullptr, SHCONTF_FOLDERS, &items);
    bool matched = false;
    if (SUCCEEDED(enumerated) && items) {
        PITEMID_CHILD item = nullptr;
        while (items->Next(1, &item, nullptr) == S_OK) {
            STRRET name{};
            wchar_t path[MAX_PATH * 4]{};
            if (SUCCEEDED(desktopFolder->GetDisplayNameOf(item, SHGDN_FORPARSING, &name)) &&
                SUCCEEDED(StrRetToBufW(&name, item, path, ARRAYSIZE(path))))
                matched = SameShellLocation(path, location);
            CoTaskMemFree(item);
            item = nullptr;
            if (matched) break;
        }
    }
    if (items) items->Release();
    desktopFolder->Release();
    return matched;
}

bool NormalizeDropPath(std::wstring_view path, SharedTextBuffer<wchar_t>& normalized) {
    const size_t nul = path.find(L'\0');
    if (nul != path.npos) path.remove_suffix(path.size() - nul);
    while (!path.empty() && (path.back() == L'\r' || path.back() == L'\n')) path.remove_suffix(1);
    if (path.size() < 5 || !EqualWideTextIgnoreAsciiCase(path.data(), L"file:", 5)) return CopyNormalizedLocation(path, normalized);
    SharedTextBuffer<wchar_t> url;
    return url.Assign(path) && CopyBrowserLocation(url.c_str(), normalized);
}

bool IsFolderPath(const std::wstring& path) {
    SharedTextBuffer<wchar_t> normalized;
    if (!NormalizeDropPath(path, normalized)) return false;
    DWORD attributes = GetFileAttributesW(normalized.c_str());
    return (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) ||
        normalized.View().rfind(L"::", 0) == 0 || normalized.View().rfind(L"shell:", 0) == 0;
}

bool ResolveDroppedFolderPath(std::wstring_view rawPath, SharedTextBuffer<wchar_t>& folderPath, bool* ignored) {
    DiagnosticDuration duration(L"resolve-drop-ms");
    folderPath = {};
    if (ignored) *ignored = false;
    const auto isFolder = [&](const SharedTextBuffer<wchar_t>& path) {
        if (path.View().rfind(L"::", 0) == 0 || path.View().rfind(L"shell:", 0) == 0) return true;
        const DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) return false;
        if (attributes & FILE_ATTRIBUTE_DIRECTORY) return true;
        if (ignored) *ignored = true;
        return false;
    };
    SharedTextBuffer<wchar_t> normalized;
    if (!NormalizeDropPath(rawPath, normalized)) return false;
    if (isFolder(normalized)) {
        folderPath = std::move(normalized);
        return true;
    }
    const wchar_t* extension = PathFindExtensionW(normalized.c_str());
    if (!extension || !EqualWideTextIgnoreAsciiCase(extension, L".lnk")) return false;
    if (ignored) *ignored = false;
    IShellLinkW* link = nullptr;
    IPersistFile* persisted = nullptr;
    bool resolved = SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) &&
        link != nullptr && SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&persisted))) && persisted != nullptr &&
        SUCCEEDED(persisted->Load(normalized.c_str(), STGM_READ));
    bool allocated = true;
    if (resolved) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(link->GetIDList(&pidl)) && pidl != nullptr) {
            PWSTR parsingName = nullptr;
            if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &parsingName)) &&
                parsingName != nullptr) {
                allocated = NormalizeDropPath(parsingName, normalized);
                if (allocated && isFolder(normalized)) folderPath = std::move(normalized);
            }
            if (parsingName != nullptr) CoTaskMemFree(parsingName);
            CoTaskMemFree(pidl);
        }
        if (allocated && !folderPath.HasValue()) {
            wchar_t target[MAX_PATH * 4]{};
            WIN32_FIND_DATAW targetData{};
            if (SUCCEEDED(link->GetPath(target, ARRAYSIZE(target), &targetData, SLGP_RAWPATH))) {
                allocated = NormalizeDropPath(target, normalized);
                if (allocated && isFolder(normalized)) folderPath = std::move(normalized);
            }
        }
    }
    if (persisted != nullptr) persisted->Release();
    if (link != nullptr) link->Release();
    if (!allocated && ignored) *ignored = false;
    return allocated && folderPath.HasValue();
}

int RunShellOperation(const wchar_t* operation, const wchar_t* windowHandle, const wchar_t* mappingHandle) {
    ULONG_PTR rawWindow = 0, rawMapping = 0;
    if (!operation || !ParseHandleArgument(windowHandle, rawWindow) ||
        !ParseHandleArgument(mappingHandle, rawMapping) || !rawMapping) return 2;
    if (EqualWideText(operation, L"location")) return RunLocationQuery(windowHandle);
    if (EqualWideText(operation, L"location-back")) return RunLocationQuery(windowHandle, true);
    HANDLE mapping = reinterpret_cast<HANDLE>(rawMapping);
    const BYTE* data = static_cast<const BYTE*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    if (!data) return 2;
    MEMORY_BASIC_INFORMATION info{};
    DWORD bytes = 0;
    bool valid = VirtualQuery(data, &info, sizeof(info)) == sizeof(info) && info.RegionSize >= sizeof(bytes);
    if (valid) memcpy(&bytes, data, sizeof(bytes));
    valid = valid && bytes <= kMaximumShellBytes - sizeof(bytes) && bytes % sizeof(wchar_t) == 0 && bytes <= info.RegionSize - sizeof(bytes);
    SharedTextBuffer<wchar_t> request;
    if (valid) valid = request.Assign({reinterpret_cast<const wchar_t*>(data + sizeof(bytes)), bytes / sizeof(wchar_t)});
    const auto input = request.View();
    UnmapViewOfFile(data);
    CloseHandle(mapping);
    if (!valid) return 2;
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return 3;
    ShellExplorer shell(true);
    HWND window = reinterpret_cast<HWND>(rawWindow);
    bool ok = false;
    std::wstring_view output;
    SharedTextBuffer<wchar_t> ownedOutput;
#ifdef NATIVE_TABBAR_TESTS
    if (EqualWideText(operation, L"test-echo")) { output = input; ok = true; }
    else if (EqualWideText(operation, L"test-stall")) { Sleep(INFINITE); }
    else
#endif
    if (EqualWideText(operation, L"desktop-target")) { output = DesktopAbsorptionTarget(input) ? L"1" : L"0"; ok = true; } else if (EqualWideText(operation, L"restore-state")) {
        TabState tabs;
        tabs.Load();
        SharedTextBuffer<char> responseBytes;
        const bool encoded = tabs.ExportStartupResponse(responseBytes);
        const auto response = responseBytes.View();
        DWORD written = 0;
        ok = encoded && !response.empty() && response.size() <= kMaximumShellBytes &&
            WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), response.data(), static_cast<DWORD>(response.size()), &written, nullptr) &&
            written == response.size();
    } else if (EqualWideText(operation, L"read-settings")) {
        SharedTextBuffer<char> xml;
        ok = NativeSettings::ReadXml(xml);
        // An absent settings file is a successful empty reply.
        if (ok && !xml.View().empty()) {
            DWORD written = 0;
            ok = WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), xml.View().data(), static_cast<DWORD>(xml.View().size()),
                &written, nullptr) && written == xml.View().size();
        }
    } else if (EqualWideText(operation, L"resolve-drop")) {
        bool ignored = false;
        ok = ResolveDroppedFolderPath(input, ownedOutput, &ignored);
        output = ownedOutput.View();
        if (!ok && ignored) ok = true; // Successful empty reply means an ordinary non-folder.
    } else if (EqualWideText(operation, L"control-panel-item")) {
        PIDLIST_ABSOLUTE pidl = nullptr;
#ifdef NATIVE_TABBAR_TESTS
        wchar_t delay[2]{};
        if (GetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_DELAY_CP_PARSE", delay, 2) == 1 && delay[0] == L'1') Sleep(3100);
#endif
        const bool parsed = SUCCEEDED(SHParseDisplayName(request.c_str(), nullptr, &pidl, 0, nullptr)) && pidl;
        CoTaskMemFree(pidl);
        output = parsed ? L"1" : L"0";
        ok = true;
    } else if (EqualWideText(operation, L"compare")) {
        auto fields = std::wstring_view(input);
        std::wstring_view a, b;
        if (NextPath(fields, a) && NextPath(fields, b) && fields.empty()) {
            output = SameShellLocation(a, b) ? L"same" : L"different";
            ok = true;
        }
    } else if (EqualWideText(operation, L"compare-tabs")) {
        auto fields = std::wstring_view(input);
        std::wstring_view target, path;
        const size_t count = std::count(fields.begin(), fields.end(), L'\0');
        if (count >= 2 && count <= TabState::kMaximumTabs + 1 && fields.back() == 0 && NextPath(fields, target)) {
            auto flags = ownedOutput.Allocate(count - 1);
            if (flags) {
                std::fill_n(flags, count - 1, L'0');
                for (size_t i = 0; NextPath(fields, path); ++i) {
                    if (SameShellLocation(path, target)) { flags[i] = L'1'; break; }
                }
                output = ownedOutput.View();
                ok = true;
            }
        }
    } else if (EqualWideText(operation, L"icon")) {
        SHFILEINFOW fileInfo{};
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (input == L"folder") {
            SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &fileInfo, sizeof(fileInfo),
                SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_SMALLICON);
        } else if (ParseNavigationPidl(input, pidl)) {
            SHGetFileInfoW(reinterpret_cast<LPCWSTR>(pidl), 0, &fileInfo, sizeof(fileInfo), SHGFI_PIDL | SHGFI_ICON | SHGFI_SMALLICON);
        }
        CoTaskMemFree(pidl);
        if (!fileInfo.hIcon) SHGetFileInfoW(L"folder", FILE_ATTRIBUTE_DIRECTORY, &fileInfo, sizeof(fileInfo),
            SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_SMALLICON);
        ICONINFO icon{};
        if (fileInfo.hIcon && GetIconInfo(fileInfo.hIcon, &icon)) {
            BITMAP bitmap{};
            if (icon.hbmColor && GetObjectW(icon.hbmColor, sizeof(bitmap), &bitmap) &&
                bitmap.bmWidth > 0 && bitmap.bmWidth <= 256 && bitmap.bmHeight > 0 && bitmap.bmHeight <= 256) {
                const DWORD colorBytes = bitmap.bmWidth * bitmap.bmHeight * 4;
                const DWORD maskBytes = ((bitmap.bmWidth + 31) / 32) * 4 * bitmap.bmHeight;
                const size_t bytesNeeded = sizeof(BITMAPINFOHEADER) + colorBytes + maskBytes;
                auto resource = reinterpret_cast<BYTE*>(ownedOutput.Allocate(bytesNeeded / sizeof(wchar_t)));
                BITMAPINFO color{};
                color.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                color.bmiHeader.biWidth = bitmap.bmWidth;
                color.bmiHeader.biHeight = bitmap.bmHeight;
                color.bmiHeader.biPlanes = 1;
                color.bmiHeader.biBitCount = 32;
                struct MaskInfo { BITMAPINFOHEADER header; RGBQUAD colors[2]; } mask{};
                mask.header = color.bmiHeader; mask.header.biBitCount = 1;
                mask.colors[1] = RGBQUAD{255,255,255,0};
                HDC dc = GetDC(nullptr);
                ok = resource && dc && GetDIBits(dc, icon.hbmColor, 0, bitmap.bmHeight, resource + sizeof(BITMAPINFOHEADER), &color, DIB_RGB_COLORS) == bitmap.bmHeight &&
                    GetDIBits(dc, icon.hbmMask, 0, bitmap.bmHeight, resource + sizeof(BITMAPINFOHEADER) + colorBytes,
                        reinterpret_cast<BITMAPINFO*>(&mask), DIB_RGB_COLORS) == bitmap.bmHeight;
                if (dc) ReleaseDC(nullptr, dc);
                if (ok) {
                    color.bmiHeader.biHeight *= 2;
                    color.bmiHeader.biSizeImage = colorBytes + maskBytes;
                    memcpy(resource, &color.bmiHeader, sizeof(BITMAPINFOHEADER));
                    output = ownedOutput.View();
                }
            }
            if (icon.hbmColor) DeleteObject(icon.hbmColor);
            if (icon.hbmMask) DeleteObject(icon.hbmMask);
        }
        if (fileInfo.hIcon) DestroyIcon(fileInfo.hIcon);
    } else if (EqualWideText(operation, L"available")) {
        ok = true; output = L"unknown";
        if (input.rfind(L"::", 0) == 0 || input.rfind(L"shell:", 0) == 0) output = L"available";
        else {
            DWORD attributes = GetFileAttributesW(request.c_str());
            DWORD error = GetLastError();
            if (attributes != INVALID_FILE_ATTRIBUTES) {
                if (attributes & FILE_ATTRIBUTE_DIRECTORY) output = L"available";
            } else if (IsConfirmedDeletedFolder(input, error)) output = L"deleted";
        }
    } else if (EqualWideText(operation, L"home-available")) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        IShellItem* item = nullptr;
        SFGAOF attributes = 0;
        ok = true;
        output = L"unknown";
        if (ParseNavigationPidl(input, pidl) && SUCCEEDED(SHCreateItemFromIDList(pidl, IID_PPV_ARGS(&item))) &&
            SUCCEEDED(item->GetAttributes(SFGAO_FOLDER, &attributes)) && (attributes & SFGAO_FOLDER)) output = L"available";
        if (item) item->Release();
        CoTaskMemFree(pidl);
    } else if (EqualWideText(operation, L"title")) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (ParseNavigationPidl(input, pidl)) {
            PWSTR name = nullptr;
            ok = SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_NORMALDISPLAY, &name)) && name;
            if (ok) { ok = ownedOutput.Assign(name); output = ownedOutput.View(); }
            CoTaskMemFree(name); CoTaskMemFree(pidl);
        }
    } else if (EqualWideText(operation, L"navigate") && !input.empty()) {
        bool reused = false;
        const bool reuse = input[0] == L'1';
        auto destination = input;
        destination.remove_prefix(1);
        ok = shell.Navigate(window, destination, reuse, &reused);
        if (ok) output = reused ? L"reused" : L"accepted";
    } else if (EqualWideText(operation, L"restore-default-view")) {
        IWebBrowser2* browser = nullptr;
        if (FindBrowser(window, &browser)) {
            VARIANT_BOOL busy = VARIANT_TRUE;
            if (SUCCEEDED(browser->get_Busy(&busy))) {
                if (busy != VARIANT_FALSE) {
                    ok = true;
                    output = L"busy";
                } else {
                    IDispatch* document = nullptr;
                    IShellFolderViewDual* view = nullptr;
                    FolderItems* selected = nullptr;
                    long count = -1;
                    SharedTextBuffer<wchar_t> current;
                    ok = SUCCEEDED(browser->get_Document(&document)) && document &&
                        SUCCEEDED(document->QueryInterface(IID_PPV_ARGS(&view))) && view &&
                        SUCCEEDED(view->SelectedItems(&selected)) && selected &&
                        SUCCEEDED(selected->get_Count(&count)) && count == 0 &&
                        ReadExplorerLocation(browser, current) && EqualWideTextIgnoreAsciiCase(current.View().data(), request.c_str()) &&
                        SUCCEEDED(browser->get_Busy(&busy));
                    if (ok && busy != VARIANT_FALSE) output = L"busy";
                    ReleaseUnknown(selected); ReleaseUnknown(view); ReleaseUnknown(document);
                }
            }
            browser->Release();
        }
    } else if (EqualWideText(operation, L"selected")) {
        ok = shell.GetSelectedItems(window, ownedOutput);
        output = ownedOutput.View();
    } else if (EqualWideText(operation, L"select")) {
        ok = shell.SelectPackedItems(window, input);
    }
    if (ok && !output.empty()) {
        DWORD written = 0;
        DWORD count = static_cast<DWORD>(output.size() * sizeof(wchar_t));
        ok = WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), output.data(), count, &written, nullptr) && written == count;
    }
    CoUninitialize();
    return ok ? 0 : 1;
}

#ifdef NATIVE_TABBAR_TESTS
bool TestExtendedDriveNavigation() {
    const std::wstring folder = L"E:\\" + std::wstring(109, L'a') + L"\\";
    std::wstring path = folder;
    for (int i = 0; i < 9; ++i) path += folder.substr(3);
    VARIANT target;
    for (const wchar_t* root : {LR"(C:\)", LR"(\\?\C:\)"}) {
        const bool isRoot = BuildNavigationVariant(root, target) && target.vt == VT_BSTR &&
            EqualWideText(target.bstrVal, LR"(C:\)");
        VariantClear(&target);
        if (!isRoot) return false;
    }
    const bool built = BuildNavigationVariant(L"\\\\?\\" + path + L"R2 Target", target);
    const bool correct = built && target.vt == VT_BSTR && target.bstrVal == path + L"R2 Target";
    VariantClear(&target);
    return correct;
}

bool TestFileUrlPath(bool drop) {
    for (int depth : {1, 130}) {
        std::wstring url = L"file:///C:/", expected = L"C:\\";
        for (int i = 0; i < depth; ++i) { url += L"directory/"; expected += L"directory\\"; }
        const std::wstring input = url + L"folder%20name";
        SharedTextBuffer<wchar_t> decoded;
        if (drop && !NormalizeDropPath(input, decoded)) return false;
        const std::wstring actual = drop ? std::wstring(decoded.View()) : PathFromShellString(input.c_str());
        if (actual != expected + L"folder name") return false;
    }
    return true;
}

bool TestBrowserMatchSelection() {
    struct Dispatch {
        HRESULT result = S_OK;
        VARTYPE type = VT_I8;
        LONGLONG handle = 0;
        bool validCall = false;
        HRESULT Invoke(DISPID id, REFIID iid, LCID, WORD flags, DISPPARAMS* parameters,
            VARIANT* value, EXCEPINFO*, UINT*) {
            validCall = id == DISPID_HWND && iid == IID_NULL && flags == DISPATCH_PROPERTYGET &&
                parameters && parameters->cArgs == 0 && parameters->cNamedArgs == 0;
            value->vt = type;
            if (type == VT_I4) value->lVal = static_cast<LONG>(handle);
            else if (type == VT_I8) value->llVal = handle;
            else if (type == VT_BSTR) value->bstrVal = SysAllocString(L"not a window handle");
            return result;
        }
    } dispatch;
    const HWND target = reinterpret_cast<HWND>(static_cast<INT_PTR>(123));
    for (VARENUM type : {VT_I4, VT_I8, VT_EMPTY, VT_BSTR}) {
        for (HRESULT result : {S_OK, E_FAIL}) {
            for (LONGLONG handle : {123LL, 456LL}) {
                dispatch.type = static_cast<VARTYPE>(type); dispatch.result = result; dispatch.handle = handle;
                const bool expected = SUCCEEDED(result) && (type == VT_I4 || type == VT_I8) && handle != 123;
                if (IsDifferentBrowserWindow(&dispatch, target) != expected || !dispatch.validCall) return false;
            }
        }
    }
    // A property error or unsupported type must not skip the authoritative
    // IWebBrowser2/selected-native-tab checks; matching HWNDs still reach them.
    struct Browser {
        int references = 1;
        bool visible = false;
        void AddRef() { ++references; }
        void Release() { --references; }
    };
    // Single hidden hosts are valid, but multiple hidden native tabs must not
    // select an arbitrary view. Check every visibility combination and ownership.
    for (int count = 0; count <= 5; ++count) {
        for (int mask = 0; mask < (1 << count); ++mask) {
            Browser browsers[5];
            int expected = count == 1 ? 0 : -1;
            int probes = 0;
            for (int i = 0; i < count; ++i) {
                browsers[i].visible = (mask & (1 << i)) != 0;
                if (expected == -1 && browsers[i].visible) expected = i;
            }
            {
                BrowserMatchSelection<Browser> matches;
                for (int i = 0; i < count; ++i) {
                    if (matches.Add(&browsers[i], [&](Browser* browser) { ++probes; return browser->visible; })) break;
                }
                Browser* selected = matches.Detach();
                if (selected != (expected < 0 ? nullptr : &browsers[expected])) return false;
                if (selected) selected->Release();
            }
            // A confirmed first/front view must not probe subsequent entries;
            // those unrelated COM calls may stall. An unconfirmed view cannot
            // stop the search, even when it is the first matching HWND.
            const int visited = mask == 0 ? count : expected + 1;
            if (probes != visited) return false;
            for (int i = 0; i < count; ++i)
                if (browsers[i].references != (i < visited ? 0 : 1)) return false;
        }
    }
    // Inactive Windows 11 tabs retain WS_VISIBLE. Reproduce that window layout
    // and verify that changing z-order, not COM enumeration order, changes target.
    WNDCLASSW cls{};
    cls.lpfnWndProc = DefWindowProcW;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"ShellTabWindowClass";
    ATOM atom = RegisterClassW(&cls);
    if (!atom) return false;
    HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_POPUP | WS_VISIBLE,
        -30000, -30000, 10, 10, nullptr, nullptr, cls.hInstance, nullptr);
    HWND first = CreateWindowExW(0, cls.lpszClassName, L"", WS_CHILD | WS_VISIBLE,
        0, 0, 10, 10, parent, nullptr, cls.hInstance, nullptr);
    HWND second = CreateWindowExW(0, cls.lpszClassName, L"", WS_CHILD | WS_VISIBLE,
        0, 0, 10, 10, parent, nullptr, cls.hInstance, nullptr);
    bool ok = parent && first && second && IsWindowVisible(first) && IsWindowVisible(second);
    SetWindowPos(second, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    ok = ok && IsFrontBrowserTab(second) && !IsFrontBrowserTab(first);
    SetWindowPos(first, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    ok = ok && IsFrontBrowserTab(first) && !IsFrontBrowserTab(second);
    ShowWindow(parent, SW_HIDE);
    // Hiding the host for Control Panel must preserve the selected native tab.
    ok = ok && !IsWindowVisible(first) && IsFrontBrowserTab(first) && !IsFrontBrowserTab(second);
    SetWindowPos(second, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    ok = ok && IsFrontBrowserTab(second) && !IsFrontBrowserTab(first);
    ShowWindow(second, SW_HIDE);
    ok = ok && !IsFrontBrowserTab(first) && !IsFrontBrowserTab(second);
    DestroyWindow(parent);
    UnregisterClassW(cls.lpszClassName, cls.hInstance);
    return ok;
}


#endif

int ShellExplorer::PollOperation(int kind, HWND window, std::wstring_view input, SharedTextBuffer<wchar_t>& output, ULONGLONG earliestStart) const {
    BackgroundWorker predecessor;
    auto* link = &retired_;
    while (*link) {
        auto& entry = **link;
        if (entry.worker.ready()) {
            auto completed = std::move(*link);
            *link = std::move(completed->next);
        } else {
            if (kind == 0 && entry.navigationWindow == window && !predecessor.valid())
                predecessor = entry.worker;
            link = &entry.next;
        }
    }
    const auto key = std::make_pair(kind, window);
    auto found = operations_.find(key);
    if (found != operations_.end()) {
        Operation& entry = found->second;
        if (entry.pending.valid()) {
            if (!entry.pending.ready()) return entry.input.View() == input || kind == 3 || kind == 4 || kind == 5 || kind == 6 || kind == 7 ? 0 : -1;
            // The result promise is published before the async worker exits.
            if (entry.worker.valid() && !entry.worker.ready()) {
                if (!entry.signals || !entry.signals->finishedShellWork) return 0;
                RetireWorker(entry, kind == 0 ? window : nullptr);
            }
            auto result = entry.pending.take();
            entry.succeeded = result && result->succeeded;
            if (result) entry.result = std::move(result->text);
            else DiagnosticEvent(L"shell-result-exception", ERROR_UNHANDLED_EXCEPTION);
            entry.completed = true;
        }
        if (entry.input.View() == input && entry.completed && entry.started >= earliestStart) { output = entry.result; return entry.succeeded ? 1 : -1; }
        operations_.erase(found);
    }
    for (auto it = operations_.begin(); it != operations_.end();) {
        if (!IsWindow(it->first.second) && (!it->second.pending.valid() ||
            it->second.pending.ready()) &&
            (!it->second.worker.valid() || it->second.worker.ready())) it = operations_.erase(it);
        else ++it;
    }
    if (operations_.size() >= 8) {
        // Only abandoned read-only queries may be repeated. Never discard an
        // unconsumed navigation/selection result or a running worker.
        for (auto it = operations_.begin(); it != operations_.end(); ++it) {
            const auto& entry = it->second;
            if ((it->first.first == 3 || it->first.first == 4 || it->first.first == 5 || it->first.first == 6 || it->first.first == 7) &&
                (!entry.pending.valid() || entry.pending.ready()) &&
                (!entry.worker.valid() || entry.worker.ready())) {
                operations_.erase(it);
                break;
            }
        }
    }
    if (operations_.size() >= 8 || !IsWindow(window)) return -1;
    Operation* slot = operations_.GetOrAdd(key);
    if (!slot) return -1;
    Operation& entry = *slot;
    if (kind == 7) entry.started = GetTickCount64();
    const wchar_t* operation = kind == 0 ? L"navigate" : kind == 1 ? L"selected" : kind == 2 ? L"select" : kind == 4 ? L"desktop-target" : kind == 5 ? L"home-available" : kind == 6 ? L"resolve-drop" : kind == 7 ? L"restore-default-view" : L"available";
    entry.signals.Attach(new (std::nothrow_t{}) OperationSignals);
    entry.retirement.reset(new (std::nothrow_t{}) RetiredWorker);
    if (!entry.retirement || !entry.signals) {
        operations_.erase(key);
        DiagnosticEvent(L"shell-worker-start", ERROR_OUTOFMEMORY);
        return -1;
    }
    if (!entry.input.Assign(input)) {
        operations_.erase(key);
        DiagnosticEvent(L"shell-worker-start", ERROR_OUTOFMEMORY);
        return -1;
    }
    const DWORD error = ResultPublisher<ShellTextResult>::start(entry.worker, entry.pending,
        [operation, window, input = entry.input, predecessor, signals = entry.signals,
         notify = notificationWindow_, message = notificationMessage_](auto& resultPromise) noexcept {
        if (predecessor.valid()) predecessor.wait();
        auto result = RunShellTextOperation(operation, window, input.View(), &signals->requested);
        signals->finishedShellWork = true;
        resultPromise.publish(std::move(result));
        // Publish before waking the UI so it never needs a timer to consume this result.
        if (notify && message) PostMessageW(notify, message, 0, 0);
    });
    if (error != ERROR_SUCCESS) {
        DiagnosticEvent(L"shell-worker-start", error);
        operations_.erase(key);
        return -1;
    }
    return 0;
}

int ShellExplorer::PollDroppedFolder(HWND window, std::wstring_view rawPath, SharedTextBuffer<wchar_t>& path) const {
    path = {};
    if (rawPath.rfind(L"::", 0) == 0 || rawPath.rfind(L"shell:", 0) == 0) {
        return CopyNormalizedLocation(rawPath, path) ? 1 : -1;
    }
    const int status = PollOperation(6, window, rawPath, path);
    if (status != 0) operations_.erase({6, window});
    return status > 0 && path.View().empty() ? 2 : status;
}

ShellExplorer::DefaultView ShellExplorer::CheckDefaultView(HWND window, std::wstring_view location, ULONGLONG observedSince) const {
    SharedTextBuffer<wchar_t> output;
    const int status = PollOperation(7, window, location, output, observedSince);
    if (status == 0) return DefaultView::Pending;
    operations_.erase({7, window});
    if (status < 0) return DefaultView::Preserve;
    return output.View() == L"busy" ? DefaultView::Busy : DefaultView::Restore;
}

int ShellExplorer::CheckDesktopTarget(HWND window, std::wstring_view path) const {
    if (path.empty()) return -1;
    if (path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0) return 1;
    SharedTextBuffer<wchar_t> output;
    const int status = PollOperation(4, window, path, output);
    if (status == 0) return 0;
    operations_.erase(std::make_pair(4, window));
    return status == 1 && output.View() == L"1" ? 1 : -1;
}
ShellExplorer::TitleQuery* ShellExplorer::MetadataCache::find(std::wstring_view path) const {
    for (auto* entry = first(); entry; entry = entry->next.get())
        if (entry->key.View() == path) return entry;
    return nullptr;
}

ShellExplorer::TitleQuery* ShellExplorer::MetadataCache::Add(std::wstring_view path, TitleQuery* replace) {
    std::unique_ptr<TitleQuery> next(new (std::nothrow_t{}) TitleQuery);
    if (!next || !next->key.Assign(path)) return nullptr;
    // Keep completed metadata until its replacement has been allocated.
    if (replace) {
        auto* link = &head_;
        while (link->get() != replace) link = &(*link)->next;
        auto removed = std::move(*link);
        *link = std::move(removed->next);
    } else ++count_;
    next->next = std::move(head_);
    head_ = std::move(next);
    return head_.get();
}

bool ShellExplorer::GetDisplayTitle(std::wstring_view path, std::wstring_view fallback, SharedTextBuffer<wchar_t>& result) const {
    SharedTextBuffer<wchar_t> value;
    CachedShellValue(L"title", path, titles_, value);
    if (value.View().empty()) return result.Assign(fallback);
    result = std::move(value);
    return true;
}

std::optional<bool> ShellExplorer::ClassifyControlPanelItem(std::wstring_view contextualPath) const {
    SharedTextBuffer<wchar_t> result;
    if (CachedShellValue(L"control-panel-item", contextualPath, controlPanelItems_, result) != 1)
        return std::nullopt;
    return result.View() == L"1";
}

void ShellExplorer::GetIconResource(std::wstring_view path, SharedTextBuffer<wchar_t>& value, ULONGLONG* completed) const {
    CachedShellValue(L"icon", path, icons_, value, completed);
}

int ShellExplorer::CachedShellValue(const wchar_t* operation, std::wstring_view path,
    MetadataCache& cache, SharedTextBuffer<wchar_t>& value, ULONGLONG* completed, size_t maximumEntries) const {
    if (completed) *completed = 0;
    TitleQuery* found = nullptr;
    size_t pending = 0;
    for (auto* entry = cache.first(); entry; entry = entry->next.get()) {
        if (!found && entry->key.View() == path) found = entry;
        if (!entry->pending.valid()) continue;
        if (entry->pending.ready()) {
            auto received = entry->pending.take();
            if (!received) DiagnosticEvent(L"metadata-result-exception", ERROR_UNHANDLED_EXCEPTION);
            else if (received->succeeded) entry->title = std::move(received->text);
            entry->completed = GetTickCount64();
            if (notificationWindow_) PostMessageW(notificationWindow_, notificationMessage_, 0, 0);
        } else ++pending;
    }
    // Do not evict useful results merely to insert requests that cannot start.
    if (!found && pending >= 2) return 0;
    TitleQuery* oldest = nullptr;
    if (!found && cache.size() >= maximumEntries) {
        for (auto* it = cache.first(); it; it = it->next.get())
            if (!it->pending.valid() && (!oldest || it->completed < oldest->completed ||
                (it->completed == oldest->completed && it->key.View() < oldest->key.View()))) oldest = it;
        if (!oldest) return 0;
        // Larger visible sets must not continuously evict fresh metadata and
        // launch helpers on every paint. Identity comparisons retain progress
        // independently and must still admit searches longer than 256 entries.
        if (!EqualWideText(operation, L"compare") && !EqualWideText(operation, L"compare-tabs") &&
            !EqualWideText(operation, L"control-panel-item") && oldest->completed &&
            GetTickCount64() - oldest->completed < 30000) return 0;
    }
    if (!found) found = cache.Add(path, oldest);
    if (!found) return -1;
    TitleQuery& query = *found;
    if (!query.pending.valid() && pending < 2 && (!query.completed || GetTickCount64() - query.completed >= 30000)) {
#ifdef NATIVE_TABBAR_TESTS
        // Keep the real cache/eviction/pending path, but avoid hundreds of
        // Shell child processes in the bounded-cache regression.
        if (testDeferredComparisons_ && (EqualWideText(operation, L"compare") || EqualWideText(operation, L"compare-tabs"))) {
            std::wstring result = L"different";
            if (EqualWideText(operation, L"compare-tabs")) {
                const auto paths = UnpackPaths(path);
                result.assign(paths.size() - 1, L'0');
                for (size_t i = 1; i < paths.size(); ++i) {
                    if (EqualWideTextIgnoreAsciiCase(paths[0].c_str(), paths[i].c_str())) { result[i - 1] = L'1'; break; }
                }
            }
            ResultPublisher<ShellTextResult> promise;
            if (promise.open(query.pending) != ERROR_SUCCESS) return 0;
            promise.publish(ShellTextResult::ForTest(true, result));
            value = query.title;
            return value.View().empty() ? 0 : 1;
        }
#endif
        DWORD error = ResultPublisher<ShellTextResult>::start(query.worker, query.pending,
            [operation, path = query.key, window = notificationWindow_, message = notificationMessage_](auto& promise) noexcept {
            promise.publish(RunShellTextOperation(operation, nullptr, path.View()));
            if (window && message) PostMessageW(window, message, 0, 0);
        });
        if (error != ERROR_SUCCESS) {
            DiagnosticEvent(L"metadata-worker-start", error);
            query.completed = GetTickCount64();
        }
    }
    value = query.title;
    if (completed) *completed = query.completed;
    return !value.View().empty() ? 1 : query.completed ? -1 : 0;
}

int ShellExplorer::CompareLocations(std::wstring_view first, std::wstring_view second) const {
    if (SameNormalizedLocation(first, second)) return 1;
    if (CanonicalSpelling(first).text.empty() || CanonicalSpelling(second).text.empty()) return -1;
    std::wstring_view pair[]{first, second};
    SharedTextBuffer<wchar_t> key, result;
    if (!PackNormalizedPaths(pair, 2, key)) return -1;
    const int status = CachedShellValue(L"compare", key.View(), comparisons_, result);
    return status > 0 ? (result.View() == L"same" ? 1 : -1) : status;
}

int ShellExplorer::CompareLocationBatch(const std::wstring_view* paths, size_t count, std::wstring_view target,
    SharedTextBuffer<wchar_t>& matches) const {
    matches = {};
    if (!count) return 1;
    if (count > TabState::kMaximumTabs || target.empty()) return -1;
    std::array<std::wstring_view, TabState::kMaximumTabs + 1> input;
    input[0] = target;
    std::copy_n(paths, count, input.begin() + 1);
    SharedTextBuffer<wchar_t> key;
    if (!PackNormalizedPaths(input.data(), count + 1, key)) return -1;
    // Bound whole-list snapshots separately from the existing pair cache.
    SharedTextBuffer<wchar_t> reply;
    const int status = CachedShellValue(L"compare-tabs", key.View(), batchComparisons_, reply, nullptr, 8);
    if (status <= 0) return status;
    const auto result = reply.View();
    if (result.size() != count || result.find_first_not_of(L"01") != std::wstring::npos) return -1;
    matches = reply;
    // Retain positive alias comparisons for the existing active-first fast path.
    // Never replace a running pair query or exceed its bounded cache.
    for (size_t i = 0; i < count; ++i) {
        if (result[i] != L'1' || SameNormalizedLocation(paths[i], target)) continue;
        std::wstring_view fields[]{paths[i], target};
        SharedTextBuffer<wchar_t> pair;
        if (!PackNormalizedPaths(fields, 2, pair)) continue;
        auto found = comparisons_.find(pair.View());
        if (found && (found->pending.valid() ||
            (found->worker.valid() && !found->worker.ready()))) continue;
        if (!found && comparisons_.size() >= 256) continue;
        if (!found) found = comparisons_.Add(pair.View());
        if (!found || !found->title.Assign(L"same")) continue;
        found->completed = GetTickCount64();
    }
    return 1;
}

#ifdef NATIVE_TABBAR_TESTS
int ShellExplorer::CompareLocationBatch(const std::vector<std::wstring>& paths, const std::wstring& target, std::vector<bool>& matches) const {
    std::vector<std::wstring_view> fields(paths.begin(), paths.end());
    SharedTextBuffer<wchar_t> result;
    int status = CompareLocationBatch(fields.data(), fields.size(), target, result);
    matches.clear();
    for (auto flag : result.View()) matches.push_back(flag == L'1');
    return status;
}
#endif

int ShellExplorer::CheckAvailability(HWND window, std::wstring_view path, bool resolveShell) const {
    if (!resolveShell && (path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0)) return 1;
    SharedTextBuffer<wchar_t> output;
    int status = PollOperation(resolveShell ? 5 : 3, window, path, output);
    if (status == 0) return 0;
    operations_.erase({resolveShell ? 5 : 3, window});
    return status > 0 ? (output.View() == L"available" ? 1 : output.View() == L"deleted" ? 2 : -1) : -1;
}

bool ShellExplorer::NavigationFailed(HWND window, std::wstring_view location, bool consume) const {
    auto entry = operations_.find({0, window});
    if (entry == operations_.end()) return false;
    auto target = entry->second.input.View();
    if (target.empty()) return false;
    target.remove_prefix(1);
    if (!location.empty() && target != location) return false;
    SharedTextBuffer<wchar_t> output;
    const int status = PollOperation(0, window, entry->second.input.View(), output);
    if (consume && status != 0) {
        wchar_t code[16];
        if (FormatWide(code, L"%d", status)) native_tabbar::ShellNavigationTrace(L"navigation-result", window, code);
        operations_.erase({0, window});
    }
    return status < 0;
}

void ShellExplorer::RetireWorker(Operation& operation, HWND navigationWindow) const {
    auto retired = std::move(operation.retirement);
    retired->worker = std::move(operation.worker);
    retired->navigationWindow = navigationWindow;
    retired->next = std::move(retired_);
    retired_ = std::move(retired);
}

void ShellExplorer::CancelTabSelection(HWND window, std::wstring_view location) const {
    for (int kind : {0, 3, 5}) {
        const auto found = operations_.find({kind, window});
        if (found == operations_.end()) continue;
        Operation& entry = found->second;
        auto target = entry.input.View();
        if (kind == 0) {
            if (target.empty()) continue;
            target.remove_prefix(1);
        }
        if (target != location) continue;
        if (entry.signals) entry.signals->requested.store(true);
        if (entry.worker.valid()) RetireWorker(entry, kind == 0 ? window : nullptr);
        // Futures from promises do not block destruction. Keep async workers above.
        operations_.erase(found);
    }
    InvalidateLocation(window);
}

bool ShellExplorer::NavigationPending(HWND window) const {
    // NavigationFailed(..., true) consumes the result only after the worker exits.
    // A ready but unconsumed result must still block arrival (it may be a failure).
    return operations_.find({0, window}) != operations_.end();
}

bool ShellExplorer::QueryLocation(HWND explorerWindow, SharedTextBuffer<wchar_t>& location) {
    if (!IsWindow(explorerWindow)) return false;
    auto response = RunShellProcess(L"location-back", explorerWindow, {});
    if (!response.first || response.second.empty()) return false;
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, response.second.data(), static_cast<int>(response.second.size()), nullptr, 0);
    if (chars <= 0) return false;
    wchar_t* buffer = location.Allocate(static_cast<size_t>(chars));
    return buffer && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, response.second.data(),
        static_cast<int>(response.second.size()), buffer, chars) == chars;
}

bool ShellExplorer::Navigate(HWND explorerWindow, std::wstring_view location, bool reuseCurrent, bool* reusedCurrent) const {
    if (reusedCurrent) *reusedCurrent = false;
    if (explorerWindow == nullptr || location.empty()) return false;
    if (!workerProcess_) {
        auto existing = operations_.find({0, explorerWindow});
        if (existing != operations_.end() && !existing->second.pending.valid()) operations_.erase(existing);
        auto selection = operations_.find({2, explorerWindow});
        if (selection != operations_.end()) {
            if (selection->second.pending.valid() && !selection->second.pending.ready()) return false;
            operations_.erase(selection);
        }
        InvalidateLocation(explorerWindow);
        SharedTextBuffer<wchar_t> result;
        SharedTextBuffer<wchar_t> command;
        if (!command.AssignParts({reuseCurrent ? L"1" : L"0", location})) return false;
        int status = PollOperation(0, explorerWindow, command.View(), result);
        if (status > 0 && reusedCurrent) *reusedCurrent = result.View() == L"reused";
        return status >= 0;
    }
    IWebBrowser2* browser = nullptr;
    ShellNavigationTrace(L"navigate-find-begin", explorerWindow, L"");
    if (!FindBrowser(explorerWindow, &browser)) {
        ShellNavigationTrace(L"navigate-browser-missing", explorerWindow, L"", E_FAIL);
        return false;
    }
    ShellNavigationTrace(L"navigate-find-end", explorerWindow, L"");
    SharedTextBuffer<wchar_t> targetLocation;
    if (!CopyNormalizedLocation(location, targetLocation)) { browser->Release(); return false; }
    bool navigated = false;
    if (reuseCurrent) {
        VARIANT_BOOL busy = VARIANT_TRUE;
        SharedTextBuffer<wchar_t> current;
        navigated = SUCCEEDED(browser->get_Busy(&busy)) && busy == VARIANT_FALSE &&
            ReadExplorerLocation(browser, current) && EqualWideTextIgnoreAsciiCase(current.View().data(), targetLocation.c_str());
        if (navigated && reusedCurrent) *reusedCurrent = true;
    }
    if (!navigated) {
        VARIANT target{};
        if (BuildNavigationVariant(targetLocation.View(), target)) {
            VARIANT empty; VariantInit(&empty);
            ShellNavigationTrace(L"navigate2-begin", explorerWindow, L"");
            const HRESULT result = browser->Navigate2(&target, &empty, &empty, &empty, &empty);
            navigated = SUCCEEDED(result);
            ShellNavigationTrace(L"navigate2-end", explorerWindow, L"", result);
            VariantClear(&target);
        } else ShellNavigationTrace(L"navigate-variant-failed", explorerWindow, L"", E_FAIL);
    }
    ShellNavigationTrace(L"navigate-complete", explorerWindow, navigated ? L"success" : L"failure");
    browser->Release();
    return navigated;
}

bool ShellExplorer::GetSelectedItems(HWND explorerWindow, SharedTextBuffer<wchar_t>& items, bool* selectionKnown) const {
    if (selectionKnown) *selectionKnown = false;
    items = {};
    if (!workerProcess_) {
        SharedTextBuffer<wchar_t> result;
        int status = PollOperation(1, explorerWindow, L"", result);
        if (status == 0) return false;
        if (status > 0 && (result.View().empty() || result.View().back() == 0)) {
            items = std::move(result);
            if (selectionKnown) *selectionKnown = true;
        }
        operations_.erase({1, explorerWindow});
        return true; // A failed optional selection query does not prevent absorption.
    }
    IWebBrowser2* browser = nullptr;
    if (!FindBrowser(explorerWindow, &browser)) return false;
    IDispatch* document = nullptr; IShellFolderViewDual* view = nullptr; Folder* folder = nullptr; FolderItems* selected = nullptr;
    bool ok = SUCCEEDED(browser->get_Document(&document)) && document && SUCCEEDED(document->QueryInterface(IID_PPV_ARGS(&view))) && view &&
        SUCCEEDED(view->get_Folder(&folder)) && folder && SUCCEEDED(view->SelectedItems(&selected)) && selected;
    if (ok) {
        long count = 0;
        ok = SUCCEEDED(selected->get_Count(&count)) && count >= 0;
        struct Path { BSTR value = nullptr; ~Path() { SysFreeString(value); } };
        SharedArray<Path> paths;
        if (ok) ok = paths.Allocate(static_cast<size_t>(count));
        size_t length = 0;
        for (long i = 0; ok && i < count; ++i) {
            VARIANT index; VariantInit(&index); index.vt = VT_I4; index.lVal = i;
            Microsoft::WRL::ComPtr<FolderItem> item;
            auto& path = paths[i].value;
            ok = SUCCEEDED(selected->Item(index, &item)) && item &&
                SUCCEEDED(item->get_Path(&path)) && path && *path;
            if (ok) {
                const size_t chars = wcslen(path) + 1;
                ok = chars <= kMaximumShellBytes / sizeof(wchar_t) - length;
                if (ok) length += chars;
            }
        }
        if (ok && length) {
            auto cursor = items.Allocate(length);
            ok = cursor != nullptr;
            if (ok) for (const auto& path : paths) {
                const size_t chars = wcslen(path.value) + 1;
                memcpy(cursor, path.value, chars * sizeof(wchar_t));
                cursor += chars;
            }
        }
    }
    if (selectionKnown) *selectionKnown = ok;
    if (selected) selected->Release(); if (folder) folder->Release(); if (view) view->Release(); if (document) document->Release(); browser->Release();
    return ok;
}

int ShellExplorer::PollPackedSelection(HWND explorerWindow, std::wstring_view items) const {
    SharedTextBuffer<wchar_t> output;
    const int status = PollOperation(2, explorerWindow, items, output);
    if (status != 0) operations_.erase({2, explorerWindow});
    return status;
}

bool ShellExplorer::SelectPackedItems(HWND explorerWindow, std::wstring_view items) const {
    if (!items.empty() && items.back() != 0) return false;
    if (!workerProcess_) return PollPackedSelection(explorerWindow, items) > 0;
    IWebBrowser2* browser = nullptr;
    if (!FindBrowser(explorerWindow, &browser)) return false;
    IDispatch* document = nullptr;
    IShellFolderViewDual* view = nullptr;
    bool ok = SUCCEEDED(browser->get_Document(&document)) && document &&
        SUCCEEDED(document->QueryInterface(IID_PPV_ARGS(&view))) && view;
    if (items.empty()) {
        // Control Panel's view can expose SelectedItems but reject IShellView::SelectItem.
        // Use the same automation interface as nonempty restoration; an empty view needs no mutation.
        FolderItems* selected = nullptr;
        long count = 0;
        ok = ok && SUCCEEDED(view->SelectedItems(&selected)) && selected &&
            SUCCEEDED(selected->get_Count(&count)) && count >= 0;
        for (long i = count; ok && i > 0; --i) {
            VARIANT index; VariantInit(&index); index.vt = VT_I4; index.lVal = i - 1;
            FolderItem* item = nullptr;
            ok = SUCCEEDED(selected->Item(index, &item)) && item;
            if (ok) {
                VARIANT entry; VariantInit(&entry); entry.vt = VT_DISPATCH; entry.pdispVal = item;
                ok = SUCCEEDED(view->SelectItem(&entry, SVSI_DESELECT));
                VariantClear(&entry);
            } else ReleaseUnknown(item);
        }
        ReleaseUnknown(selected); ReleaseUnknown(view); ReleaseUnknown(document); browser->Release();
        return ok;
    }
    Folder* folder = nullptr;
    FolderItems* all = nullptr;
    ok = ok && SUCCEEDED(view->get_Folder(&folder)) && folder && SUCCEEDED(folder->Items(&all)) && all;
    struct Entry {
        BSTR path = nullptr;
        Microsoft::WRL::ComPtr<FolderItem> item;
        ~Entry() { SysFreeString(path); }
    };
    SharedArray<Entry> entries;
    if (ok) {
        long count = 0;
        ok = SUCCEEDED(all->get_Count(&count)) && count >= 0 && entries.Allocate(static_cast<size_t>(count));
        for (long i = 0; ok && i < count; ++i) {
            VARIANT index; VariantInit(&index); index.vt = VT_I4; index.lVal = i;
            Entry& entry = entries[i];
            if (SUCCEEDED(all->Item(index, &entry.item)) && entry.item &&
                FAILED(entry.item->get_Path(&entry.path))) entry.item.Reset();
        }
        bool replaceSelection = true;
        if (!ok) items = {};
        while (!items.empty()) {
            const wchar_t* wanted = items.data();
            items.remove_prefix(wcslen(wanted) + 1);
            FolderItem* item = nullptr;
            for (const auto& entry : entries)
                if (entry.item && entry.path && EqualWideTextIgnoreAsciiCase(entry.path, wanted)) {
                    item = entry.item.Get(); item->AddRef(); break;
                }
            if (!item) {
                BSTR name = SysAllocString(wanted);
                if (name) folder->ParseName(name, &item);
                SysFreeString(name);
            }
            if (!item) { ok = false; continue; }
            VARIANT selected; VariantInit(&selected);
            selected.vt = VT_DISPATCH;
            selected.pdispVal = item; // Transfer the owned reference to the VARIANT.
            // Replace stale host selection once; retain every subsequently restored item.
            const int flags = SVSI_SELECT | SVSI_FOCUSED | (replaceSelection ? SVSI_DESELECTOTHERS : 0);
            if (FAILED(view->SelectItem(&selected, flags))) ok = false;
            else replaceSelection = false;
            VariantClear(&selected);
        }
    }
    ReleaseUnknown(all); ReleaseUnknown(folder); ReleaseUnknown(view); ReleaseUnknown(document); browser->Release();
    return ok;
}

#ifdef NATIVE_TABBAR_TESTS
bool ShellExplorer::GetSelectedItems(HWND window, std::vector<std::wstring>& items, bool* known) const {
    SharedTextBuffer<wchar_t> packed;
    bool ok = GetSelectedItems(window, packed, known);
    items = UnpackPaths(packed.View());
    return ok;
}
int ShellExplorer::PollSelection(HWND window, const std::vector<std::wstring>& items) const {
    return PollPackedSelection(window, PackPaths(items));
}
bool ShellExplorer::SelectItems(HWND window, const std::vector<std::wstring>& items) const {
    return SelectPackedItems(window, PackPaths(items));
}
#endif

} // namespace native_tabbar
