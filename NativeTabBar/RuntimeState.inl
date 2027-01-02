// Nodes keep their addresses while Shell callbacks reenter the UI.
template<class T, size_t Limit = SIZE_MAX>
class CheckedList {
    struct Slot {
        T value;
        Slot* next;
        Slot* previous;
        Slot(T&& item, Slot* after, Slot* before)
            : value(std::move(item)), next(after), previous(before) {}
    };
    Slot* first_ = nullptr;
    Slot* last_ = nullptr;
    size_t count_ = 0;
public:
    struct Iterator {
        using iterator_category = std::forward_iterator_tag;
        using value_type = T;
        using difference_type = ptrdiff_t;
        using reference = T&;
        using pointer = T*;
        Slot* slot;
        T& operator*() const { return slot->value; }
        T* operator->() const { return &slot->value; }
        Iterator& operator++() { slot = slot->next; return *this; }
        Iterator operator++(int) { auto old = *this; ++*this; return old; }
        bool operator==(Iterator other) const { return slot == other.slot; }
        bool operator!=(Iterator other) const { return slot != other.slot; }
    };
    Iterator begin() const { return {first_}; }
    Iterator end() const { return {nullptr}; }
    size_t size() const { return count_; }
    bool empty() const { return !first_; }
    T& front() { return first_->value; }
    T& back() { return last_->value; }
    Iterator insertBefore(Iterator pos, T value) {
        if (count_ == Limit) return end();
        Slot* previous = pos.slot ? pos.slot->previous : last_;
        auto slot = new (std::nothrow_t{}) Slot{std::move(value), pos.slot, previous};
        if (!slot) return end();
        if (previous) previous->next = slot;
        else first_ = slot;
        if (pos.slot) pos.slot->previous = slot;
        else last_ = slot;
        ++count_;
        return {slot};
    }
    Iterator push_back(T value = {}) { return insertBefore(end(), std::move(value)); }
    CheckedList() = default;
    CheckedList(const CheckedList&) = delete;
    CheckedList& operator=(const CheckedList&) = delete;
    void swap(CheckedList& other) noexcept {
        std::swap(first_, other.first_); std::swap(last_, other.last_); std::swap(count_, other.count_);
    }
    ~CheckedList() { clear(); }
    void clear() { while (first_) erase(begin()); }
    Iterator erase(Iterator entry) {
        Slot* slot = entry.slot;
        Slot* next = slot->next;
        if (slot->previous) slot->previous->next = next;
        else first_ = next;
        if (next) next->previous = slot->previous;
        else last_ = slot->previous;
        --count_;
        delete slot;
        return {next};
    }
    void erase(Iterator first, Iterator last) { while (first != last) first = erase(first); }
    void pop_back() { erase({last_}); }
    void pop_front() { erase(begin()); }
};
template<class T> using DropJobList = CheckedList<T, 16>;

template<class K, class V>
class CheckedMap : public CheckedList<std::pair<K,V>> {
    using Base = CheckedList<std::pair<K,V>>;
public:
    template<class Key>
    auto find(const Key& key) const {
        auto it = this->begin();
        while (it != this->end() && !(it->first == key)) ++it;
        return it;
    }
    bool count(const K& key) const { return find(key) != this->end(); }
    V* GetOrAdd(const K& key) {
        auto it = this->begin();
        while (it != this->end() && Less(it->first, key)) ++it;
        if (it == this->end() || !(it->first == key))
            it = this->insertBefore(it, {key, V{}});
        return it.slot ? &it->second : nullptr;
    }
    using Base::erase;
    void erase(const K& key) { auto it = find(key); if (it != this->end()) Base::erase(it); }
private:
    static bool Less(const K& a, const K& b) {
        if constexpr (std::is_same_v<K, TitleText>) return a.View() < b.View();
        else return std::less<K>{}(a,b);
    }
};

class WindowSet : public CheckedList<HWND> {
public:
    bool count(HWND window) const { return std::find(begin(), end(), window) != end(); }
    bool insert(HWND window) {
        auto it = begin();
        while (it != end() && std::less<HWND>{}(*it, window)) ++it;
        return (it != end() && *it == window) || insertBefore(it, window).slot;
    }
    bool erase(HWND window) {
        auto it = std::find(begin(), end(), window);
        if (it == end()) return false;
        CheckedList<HWND>::erase(it);
        return true;
    }
};

// UI-thread owned. Workers receive value snapshots and publish futures only.
// pendingTabs owns uncommitted changes; tabState is the confirmed save source.
// Cached hosts and absorption sources must remain distinct through transitions.
using native_tabbar::QueuedWinEvent;
using native_tabbar::WinEventQueue;
using native_tabbar::WinEventRelay;

enum class TaskbarReopen { None, Observing, Rechecking };

struct TitleCache {
    TitleList paths, sourceTitles, labels;
};

struct WidthCache {
    TitleList titles;
    WidthList widths;
    LOGFONTW font{};
    int dpi = 0;
};

// Keep timing in memory: disk/debug output must not run inside the input hook.
struct MouseHookTiming {
    ULONGLONG started = 0;
    ULONGLONG localMs = 0;
    ULONGLONG nextHookMs = 0;
    UINT message = 0;
};
struct MouseHookDiagnostics {
    bool enabled = false;
    MouseHookTiming samples[16]{};
    size_t count = 0;
    unsigned dropped = 0;
};

class TabIconCache {
public:
    struct Entry {
        TitleText key, resource;
        HICON icon = nullptr;
        ULONGLONG completed = 0;
        ~Entry() { if (icon) DestroyIcon(icon); }
    };
    Entry* begin() { return count_ ? &entries_[0] : nullptr; }
    Entry* end() { return count_ ? begin() + count_ : nullptr; }
    size_t size() const { return count_; }
    void clear() { count_ = 0; entries_ = {}; }
    Entry* find(std::wstring_view key) {
        for (Entry& entry : *this) if (entry.key.View() == key) return &entry;
        return nullptr;
    }
    Entry* GetOrAdd(std::wstring_view key) {
        if (auto entry = find(key)) return entry;
        TitleText stored;
        if (!stored.Assign(key) || (entries_.empty() && !entries_.Allocate(256))) return nullptr;
        Entry* slot;
        if (count_ == entries_.size()) {
            slot = std::min_element(begin(), end(), [](const Entry& a, const Entry& b) {
                return a.completed != b.completed ? a.completed < b.completed : a.key.View() < b.key.View();
            });
        } else slot = &entries_[count_++];
        slot->key = std::move(stored);
        return slot;
    }
private:
    native_tabbar::SharedArray<Entry> entries_;
    size_t count_ = 0;
};

// The Shell callback owns its inputs and a reference to its completion state.
// Closing the UI may discard its result while ShellExecute is still blocked.
struct ExplorerLaunch {
    struct Task : native_tabbar::WorkerSharedState {
        TitleText location;
        int show = SW_SHOWNORMAL;
        std::atomic<bool> cancelled{false};
        native_tabbar::ResultPublisher<bool> publisher;
        static void CALLBACK Run(PTP_CALLBACK_INSTANCE instance, void* context) noexcept;
    };
    Microsoft::WRL::ComPtr<Task> task;
    native_tabbar::WorkerResult<bool> result;

    DWORD start(TitleText location, int show);
    bool valid() const { return result.valid(); }
    bool ready(DWORD timeout = 0) const { return result.ready(timeout); }
    void cancel() const { if (task) task->cancelled = true; }
    bool take() {
        task.Reset();
        return result.take().value_or(false);
    }
};

struct TabSurface {
    static constexpr int segments = 20;
    HWND owner{};
    std::array<DWORD, segments + 1> colors{};
    std::array<DWORD, segments + 1> nearby{}; // Display only, never carried into the next sample.
    COLORREF selected = CLR_INVALID;
    bool themePending = false;
};

struct State {
    native_tabbar::LinkEvent linkShutdown{nullptr}; // Outlives all file jobs, including async drops.
    bool endingSession = false;
    native_tabbar::DropMarshal* synchronousDropRead = nullptr; // Owned by the active Drop callback.
    MouseHookDiagnostics mouseTiming;
    unsigned winEventDepth = 0;
    TitleCache titleCache;
    WidthCache widthCache;
    UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    WinEventRelay* eventRelay = nullptr;
    native_tabbar::BackgroundWorker startupWorker;
    native_tabbar::WorkerResult<native_tabbar::SharedTextBuffer<wchar_t>> startupState;
    HWND messageWindow{};
    HWND tabBar{};
    HWND pendingTabBar{}; // Visible before Shell registration, with input disabled.
    HWND tooltip{};
    TitleText tooltipText;
    std::wstring_view dragTooltipText;
    size_t hoveredClose = static_cast<size_t>(-1);
    HWND explorer{};
    HWND closingExplorer{};
    HWND closingRemovedTab{};
    TitleText closingRemovedPath;
    ULONGLONG explorerCloseStarted{};
    HWND normalExplorer{};
    HWND controlPanelExplorer{};
    HWND pendingHostSwitch{};
    CheckedMap<HWND, ULONGLONG> newExplorerWindows;
    WindowSet shownOutsideDesktopLaunch;
    CheckedMap<TitleText, ULONGLONG> cancelledHostLaunches;
    TitleText openingControlPanel;
    TitleText controlPanelBackTarget;
    TitleText controlPanelBackLocation;
    TitleText controlPanelRestoreTarget;
    ULONGLONG openingControlPanelStarted = 0;
    HWND controlPanelCandidate{};
    WindowSet hiddenControlPanelCandidates;
    ULONGLONG controlPanelCandidateStarted = 0;
    struct HostLaunch {
        ExplorerLaunch worker;
        bool controlPanel = false;
    };
    CheckedList<HostLaunch, 4> hostLaunches;
    TitleText openingNormal;
    ULONGLONG openingNormalStarted = 0;
    WindowSet initializingNormalHosts;
    HWND replacementCandidate{};
    bool replacementCandidateFromDesktop = false;
    ULONGLONG taskbarClickUntil = 0;
    TaskbarReopen taskbarReopen = TaskbarReopen::None; // Belongs to replacementCandidate.
    CheckedList<HWND> desktopHostsAwaitingRegistration;
    ULONGLONG replacementCandidateStarted = 0;
    TitleText replacementDefaultLocation;
    ULONGLONG replacementDefaultSince = 0;
    HWND restoringStartupHost{};
    bool restoringStartupLayered = false;
    bool startupReparkSubmitted = false;
    WINDOWPLACEMENT restoringStartupPlacement{ sizeof(WINDOWPLACEMENT) };
    WINDOWPLACEMENT lastHostPlacement{ sizeof(WINDOWPLACEMENT) };
    bool lastHostPlacementValid = false;
    ULONGLONG restoringStartupStarted = 0;
    ULONGLONG restoringStartupRetryAfter = 0;
    bool positionUpdatePending = false;
    bool navigating = false;
    bool transitionTimerArmed = false;
    std::unique_ptr<native_tabbar::TabState> pendingTabs;
    bool pendingAvailability = false;
    DropJobList<native_tabbar::DroppedFileJob> fileJobs; // 1 success, 0 cancelled, -1 failure
    bool closeAfterFileJobs = false;
    int fontWheelRemainder = 0;
    DropJobList<std::unique_ptr<AsyncDrop>> asyncDrops;
    bool pollingDrops = false;
    bool pollingFileJobs = false;
    size_t modalDepth = 0;
    bool pendingSelectionPreview = false;
    size_t queuedSelection = static_cast<size_t>(-1);
    native_tabbar::TabState::PathSnapshot queuedSelectionPaths;
    bool deferredClick = false;
    bool discardSelectionRelease = false;
    size_t deferredClickIndex = static_cast<size_t>(-1);
    POINT deferredClickStart{};
    native_tabbar::TabState::PathSnapshot deferredClickPaths;
    bool closeMissingSelection = false;
    bool selectingAfterClose = false;
    HWND availabilityHost = nullptr;
    // Indices refer to pendingTabs, which owns the paths throughout availability polling.
    struct AvailabilityQueue {
        std::array<size_t, native_tabbar::TabState::kMaximumTabs> indices{};
        size_t first = 0, last = 0;
        bool empty() const { return first == last; }
        size_t size() const { return last - first; }
        size_t front() const { return indices[first]; }
        void clear() { first = last = 0; }
        void pop_front() { ++first; }
        void append(size_t index) { indices[last++] = index; }
    } availability;
    native_tabbar::TabState::PathSnapshot pendingOriginalPaths;
    size_t pendingOriginalActive = 0;
    native_tabbar::TabState::PathSnapshot queuedFolders;
    size_t rejectedFolderDrops = 0;
    size_t cancelledFolderDrops = 0;
    struct HistoryRestore {
        native_tabbar::TabState::HistoryIndices remaining;
        native_tabbar::TabState::PathSnapshot expected;
        size_t current = static_cast<size_t>(-1);
        size_t firstRestored = static_cast<size_t>(-1);
        bool active = false;
    } historyRestore;
    struct TabSave {
        std::unique_ptr<native_tabbar::TabState> snapshot;
        bool saved;
        DWORD error;
        bool recovery = false;
    };
    native_tabbar::BackgroundWorker tabSaveWorker;
    native_tabbar::WorkerResult<TabSave> tabSave;
    struct AbsorptionSave {
        HWND source;
        HWND destination;
        HWND host;
        TitleText arrived;
        bool cancelled = false;
    };
    std::optional<AbsorptionSave> absorptionSave;
    bool saveAgain = false;
    bool saveWarningShown = false;
    ULONGLONG lastSaveAttempt = 0;
    bool retainTabLocation = false;
    TitleText rejectedTabLocation;
    TitleText retainedExplorerLocation;
    struct ParkedWindow { RECT original{}; bool retry = false; };
    CheckedMap<HWND, ParkedWindow> parkedCandidates;
    WindowSet parkedCandidateTransitions;
    WindowSet parkedCandidateLayered;
    WindowSet parkedCandidateShown;
    bool hostEstablished = false;
    bool initialHostDiscovery = true;
    HHOOK desktopMouseHook{};
    NOTIFYICONDATAW tray{};
    HICON icon{};
    TitleText explorerLocation;
    bool restoringHost = false;
    bool desktopLaunchNewTab = false;
    ULONGLONG desktopLaunchStarted = 0;
    TitleText desktopLaunchObservedLocation;
    TitleText desktopReuseOriginalLocation;
    TitleText normalExplorerLocation;
    bool desktopReuseCachedHost = false;
    struct DesktopMaximizeRestore {
        HWND host{};
        WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
        ULONGLONG armedAt = 0;
        DWORD inputTime = 0;
        UINT lastMouseMessage = 0;
        DWORD lastMouseTime = 0;
        unsigned mouseMoves = 0, mouseReleases = 0, mousePresses = 0;
    } desktopMaximizeRestore;
    HWND desktopEligibleWindow{};
    TitleText desktopEligibleLocation;
    struct DesktopSearch {
        native_tabbar::TabState::PathSnapshot paths;
        TitleText target;
        size_t active = 0;
        size_t next = 0;
        bool activeChecked = false;
        ULONGLONG started = 0;
    } desktopSearch;
    native_tabbar::ShellExplorer shellExplorer;
    native_tabbar::ShellExplorer removalProbe;
    HWND removalHost{};
    TitleText removalPath;
    TitleText reportedRemoval;
    native_tabbar::TabState tabState;
    native_tabbar::NativeSettings settings;
    // Declared before the job so the cancellation flag outlives its callback.
    std::atomic<bool> cancelSettingsRead{false};
    native_tabbar::BackgroundJob<std::optional<native_tabbar::NativeSettings>> settingsLoad;
    bool settingsLoadFailed = false;
    SettingsWriteJob settingsWrite;
    double wheelSaveBaseline = 0;
    struct TabTransfer {
        std::unique_ptr<native_tabbar::TabState> snapshot;
        native_tabbar::TabState::ImportLimit limit = native_tabbar::TabState::ImportLimit::None;
    };
    native_tabbar::BackgroundJob<TabTransfer> transfer;
    native_tabbar::TabState::PathSnapshot transferPaths, transferHistory;
    size_t transferActive = 0;
    bool exportingTabs = false;
    bool darkMode = false;
    size_t dragIndex = 0;
    size_t dragTargetIndex = static_cast<size_t>(-1);
    int dragStartX = 0;
    int dragStartY = 0;
    TitleText navigationTarget;
    TitleText classificationTarget;
    HWND classificationHost{};
    bool classificationDefersPresentation = false;
    bool checkUnusedControlPanelHost = false;
    ULONGLONG navigationStarted = 0;
    size_t pendingCloseIndex = static_cast<size_t>(-1);
    TitleText pendingCloseDestination;
    native_tabbar::TabState::PathSnapshot pendingClosePaths;
    bool dragging = false;
    bool detachedDragLaunched = false;
    ULONGLONG detachedDragTokenUntil = 0;
    TitleText detachedDragLocation;
    ExplorerLaunch detachedLaunch;
    bool detachedPresentationPending = false;
    HWND detachedPresentedWindow{};
    CheckedList<HWND> detachedExistingWindows;
    size_t detachedSourceIndex = static_cast<size_t>(-1);
    native_tabbar::TabState::PathSnapshot detachedSourcePaths;
    HWND lastForeground{};
    bool runDialogForeground = false;
    HWND desktopAfterRun{};
    HHOOK desktopEnterHook{};
    TabIconCache tabIcons;
    size_t closePressed = static_cast<size_t>(-1);
    bool menuOpen = false;
    bool positioningTabBar = false;
    bool barRaisedForExplorer = false;
    TabSurface tabSurface;
    TabSurface inactiveTabSurface;
    int barRegionWidth = 0;
    int barRegionHeight = 0;
    HWND pendingSource{};
    TitleText pendingLocation;
    TitleText pendingSelectedItems;
    bool pendingSelectionKnown = false;
    bool pendingReuseExisting = false;
    bool pendingSourceWasDesktopCandidate = false;
    ULONGLONG pendingStarted = 0;
    CheckedList<std::pair<HWND, ULONGLONG>> desktopCandidates;
    HWND desktopCandidate{};
    ULONGLONG desktopCandidateStarted = 0;
    ULONGLONG desktopLaunchTokenUntil = 0;
    ULONGLONG desktopReuseTokenUntil = 0;
    HWND absorbCandidate{};
    ULONGLONG absorbCandidateStarted = 0;
};
