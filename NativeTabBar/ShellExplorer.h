#pragma once

#include "BackgroundWorker.h"
#include "SharedTextBuffer.h"
#include "ShellProcess.h"
#include <windows.h>
#include <exdisp.h>
#include <shlobj.h>
#include <array>
#include <string>
#include <vector>

#include <atomic>
#include <memory>

namespace native_tabbar {

constexpr WPARAM kLocationQueryCompleted = 1;

bool SameNormalizedLocation(std::wstring_view first, std::wstring_view second);
bool IsExtendedDrivePath(std::wstring_view path);
bool IsFixedDrivePath(std::wstring_view path);
bool IsConfirmedDeletedFolder(std::wstring_view path, DWORD attributeError);
bool FindExplorerBrowser(HWND window, IWebBrowser2** browser);
bool ReadExplorerLocation(IWebBrowser2* browser, SharedTextBuffer<wchar_t>& location);
#ifdef NATIVE_TABBAR_TESTS
inline bool ReadExplorerLocation(IWebBrowser2* browser, std::wstring& location) {
    SharedTextBuffer<wchar_t> buffer;
    const bool read = ReadExplorerLocation(browser, buffer);
    location.assign(buffer.View());
    return read;
}
#endif
bool ParseShellLocation(std::wstring_view location, PIDLIST_ABSOLUTE& pidl);

bool IsFolderPath(const std::wstring& path);
bool ResolveDroppedFolderPath(std::wstring_view rawPath, SharedTextBuffer<wchar_t>& folderPath, bool* ignored = nullptr);
#ifdef NATIVE_TABBAR_TESTS
inline bool ResolveDroppedFolderPath(std::wstring_view path, std::wstring& folder, bool* ignored = nullptr) {
    SharedTextBuffer<wchar_t> text;
    const bool ok = ResolveDroppedFolderPath(path, text, ignored);
    folder.assign(text.View());
    return ok;
}
#endif

int RunLocationQuery(const wchar_t* windowHandle, bool includeBack = false);
int RunShellOperation(const wchar_t* operation, const wchar_t* windowHandle, const wchar_t* mappingHandle);

class ShellExplorer final {
public:
    ShellExplorer() = default;
    explicit ShellExplorer(bool workerProcess) : workerProcess_(workerProcess) {}
    ShellExplorer(const ShellExplorer&) = delete;
    ShellExplorer& operator=(const ShellExplorer&) = delete;

    void SetQueryNotification(HWND window, UINT message) { notificationWindow_ = window; notificationMessage_ = message; }
#ifdef NATIVE_TABBAR_TESTS
    static std::wstring NormalizeLocation(std::wstring_view location);
#endif
    static bool NormalizeLocation(std::wstring_view location, SharedTextBuffer<wchar_t>& result);
#ifdef NATIVE_TABBAR_TESTS
    void SetTestLocation(HWND window, std::wstring_view location) const;
    void SetTestOperation(int kind, HWND window, const std::wstring& input, bool succeeded, const std::wstring& result = {}) const;
    void SetTestPendingOperation(int kind, HWND window, const std::wstring& input, WorkerResult<ShellTextResult> pending, BackgroundWorker worker = {}) const;
    size_t TestOperationCount() const { return operations_.size(); }
    size_t TestMetadataCount(bool icons) const { return icons ? icons_.size() : titles_.size(); }
    void SetTestDeferredComparisons(bool enabled) { testDeferredComparisons_ = enabled; }
    void SetTestTitle(const std::wstring& path, const std::wstring& title) const;
    void SetTestIconResource(const std::wstring& path, const std::wstring& resource, ULONGLONG completed) const;
#endif
    static DWORD LoadStartupState(HWND notificationWindow, UINT notificationMessage, BackgroundWorker& worker, WorkerResult<SharedTextBuffer<wchar_t>>& result);
    // 0 pending, 1 resolved folder, 2 ignored non-folder, -1 failed resolution.
    int PollDroppedFolder(HWND window, std::wstring_view rawPath, SharedTextBuffer<wchar_t>& path) const;
#ifdef NATIVE_TABBAR_TESTS
    int PollDroppedFolder(HWND window, std::wstring_view rawPath, std::wstring& path) const {
        SharedTextBuffer<wchar_t> buffer;
        const int status = PollDroppedFolder(window, rawPath, buffer);
        path.assign(buffer.View());
        return status;
    }
#endif
    // 0 pending, 1 eligible, -1 ineligible or failed.
    int CheckDesktopTarget(HWND window, std::wstring_view path) const;
    enum class DefaultView { Pending, Busy, Preserve, Restore };
    DefaultView CheckDefaultView(HWND window, std::wstring_view location, ULONGLONG observedSince) const;
    // 0 pending, 1 equivalent, -1 different or parsing failed.
    int CompareLocations(std::wstring_view first, std::wstring_view second) const;
    // 0 pending, 1 complete, -1 failed. Mark only the first equivalent input.
    int CompareLocationBatch(const std::wstring_view* paths, size_t count, std::wstring_view target,
        SharedTextBuffer<wchar_t>& matches) const;
#ifdef NATIVE_TABBAR_TESTS
    int CompareLocationBatch(const std::vector<std::wstring>& paths, const std::wstring& target, std::vector<bool>& matches) const;
#endif
    bool GetLocation(HWND explorerWindow, SharedTextBuffer<wchar_t>& location, ULONGLONG cacheAgeMs = 250) const;
#ifdef NATIVE_TABBAR_TESTS
    bool GetLocation(HWND window, std::wstring& location, ULONGLONG age = 250) const {
        SharedTextBuffer<wchar_t> text;
        const bool ok = GetLocation(window, text, age);
        location.assign(text.View());
        return ok;
    }
#endif
    bool Navigate(HWND explorerWindow, std::wstring_view location, bool reuseCurrent = false, bool* reusedCurrent = nullptr) const;
    bool GetBackLocation(HWND window, std::wstring_view location, SharedTextBuffer<wchar_t>& back) const;
    void InvalidateLocation(HWND explorerWindow) const;
    bool NavigationFailed(HWND window, std::wstring_view location = {}, bool consume = false) const;
    bool NavigationPending(HWND window) const;
    void CancelTabSelection(HWND window, std::wstring_view location) const;
    bool GetDisplayTitle(std::wstring_view path, std::wstring_view fallback, SharedTextBuffer<wchar_t>& result) const;
#ifdef NATIVE_TABBAR_TESTS
    std::wstring GetDisplayTitle(std::wstring_view path, std::wstring_view fallback = L"Folder") const {
        SharedTextBuffer<wchar_t> result;
        GetDisplayTitle(path, fallback, result);
        return std::wstring(result.View());
    }
#endif
    std::optional<bool> ClassifyControlPanelItem(std::wstring_view contextualPath) const;
    void GetIconResource(std::wstring_view path, SharedTextBuffer<wchar_t>& value, ULONGLONG* completed = nullptr) const;
#ifdef NATIVE_TABBAR_TESTS
    std::wstring GetIconResource(std::wstring_view path, ULONGLONG* completed = nullptr) const {
        SharedTextBuffer<wchar_t> result;
        GetIconResource(path, result, completed);
        return std::wstring(result.View());
    }
#endif
    // Parent: false while pending; true on completion, including optional query failure.
    // selectionKnown distinguishes successful empty selection from an unavailable query.
    bool GetSelectedItems(HWND window, SharedTextBuffer<wchar_t>& items, bool* known = nullptr) const;
    bool SelectPackedItems(HWND window, std::wstring_view items) const;
    int PollPackedSelection(HWND window, std::wstring_view items) const;
#ifdef NATIVE_TABBAR_TESTS
    bool GetSelectedItems(HWND explorerWindow, std::vector<std::wstring>& items, bool* selectionKnown = nullptr) const;
    bool SelectItems(HWND explorerWindow, const std::vector<std::wstring>& items) const;
    // 0 pending, 1 succeeded, -1 terminal failure (including unknown timeout outcome).
    int PollSelection(HWND explorerWindow, const std::vector<std::wstring>& items) const;
#endif
    // 0 pending, 1 folder available, 2 confirmed deleted local folder, -1 unavailable.
    int CheckAvailability(HWND explorerWindow, std::wstring_view path, bool resolveShell = false) const;
private:
    struct OperationSignals : WorkerSharedState {
        std::atomic<bool> requested{false};
        std::atomic<bool> finishedShellWork{false};
    };
    struct RetiredWorker {
        BackgroundWorker worker;
        HWND navigationWindow = nullptr;
        std::unique_ptr<RetiredWorker> next;
    };
    struct Operation {
        std::unique_ptr<RetiredWorker> retirement;
        BackgroundWorker worker;
        Microsoft::WRL::ComPtr<OperationSignals> signals;
        SharedTextBuffer<wchar_t> input;
        WorkerResult<ShellTextResult> pending;
        bool completed = false;
        bool succeeded = false;
        ULONGLONG started = 0;
        SharedTextBuffer<wchar_t> result;
    };
    struct TitleQuery {
        SharedTextBuffer<wchar_t> key;
        std::unique_ptr<TitleQuery> next;
        BackgroundWorker worker;
        WorkerResult<ShellTextResult> pending;
        SharedTextBuffer<wchar_t> title;
        ULONGLONG completed = 0;
    };
    class MetadataCache {
        std::unique_ptr<TitleQuery> head_;
        size_t count_ = 0;
    public:
        TitleQuery* first() const { return head_.get(); }
        size_t size() const { return count_; }
        TitleQuery* find(std::wstring_view path) const;
        TitleQuery* Add(std::wstring_view path, TitleQuery* replace = nullptr);
    };
    mutable MetadataCache titles_, icons_, comparisons_, batchComparisons_, controlPanelItems_;
#ifdef NATIVE_TABBAR_TESTS
    bool testDeferredComparisons_ = false;
#endif
    int CachedShellValue(const wchar_t* operation, std::wstring_view path,
        MetadataCache& cache, SharedTextBuffer<wchar_t>& value, ULONGLONG* completed = nullptr,
        size_t maximumEntries = 256) const;
    bool workerProcess_ = false;
    template<class Key, class Value>
    class QuerySlots {
        using Entry = std::pair<Key, Value>;
        std::array<Entry, 8> entries_;
        size_t count_ = 0;
    public:
        size_t size() const { return count_; }
        Entry* begin() { return entries_.data(); }
        Entry* end() { return begin() + count_; }
        Entry* find(Key key) {
            for (auto* entry = begin(); entry != end(); ++entry)
                if (entry->first == key) return entry;
            return end();
        }
        Value* GetOrAdd(Key key) {
            auto* entry = find(key);
            if (entry == end()) {
                if (count_ == entries_.size()) return nullptr;
                entry->first = key;
                ++count_;
            }
            return &entry->second;
        }
        Entry* erase(Entry* entry) {
            if (entry != end()) {
                for (auto* next = entry + 1; next != end(); ++next)
                    *(next - 1) = std::move(*next);
                entries_[--count_] = Entry{};
            }
            return entry;
        }
        void erase(Key key) { erase(find(key)); }
    };
    class Operations : public QuerySlots<std::pair<int, HWND>, Operation> {
    public:
        Operations() noexcept;
        ~Operations();
    };
    mutable Operations operations_;
    mutable std::unique_ptr<RetiredWorker> retired_;
    void RetireWorker(Operation& operation, HWND navigationWindow) const;
    int PollOperation(int kind, HWND window, std::wstring_view input, SharedTextBuffer<wchar_t>& output, ULONGLONG earliestStart = 0) const;
    struct LocationQuery {
        BackgroundWorker worker;
        WorkerResult<SharedTextBuffer<wchar_t>> pending;
        SharedTextBuffer<wchar_t> cached, back;
        bool backKnown = false;
        ULONGLONG completed = 0;
        bool discard = false;
    };
    class Locations : public QuerySlots<HWND, LocationQuery> {
    public:
        Locations() noexcept;
        ~Locations();
    };
    mutable Locations locations_;
    HWND notificationWindow_ = nullptr;
    UINT notificationMessage_ = 0;
    static bool QueryLocation(HWND explorerWindow, SharedTextBuffer<wchar_t>& location);
};

} // namespace native_tabbar
