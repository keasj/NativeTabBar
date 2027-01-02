void ReportTabSave(bool saved, bool conflict, size_t previousHistorySize, bool trackingHistory) {
    auto& history = g_state->historyRestore;
    if (saved && trackingHistory && previousHistorySize > g_state->tabState.ClosedPaths().size()) {
        const size_t removed = previousHistorySize - g_state->tabState.ClosedPaths().size();
        history.expected.Erase(0, removed);
        history.remaining.count = static_cast<size_t>(std::remove_if(history.remaining.begin(), history.remaining.end(),
            [removed](size_t index) { return index < removed; }) - history.remaining.begin());
        for (size_t& index : history.remaining) index -= removed;
        if (history.current != static_cast<size_t>(-1))
            history.current = history.current < removed ? static_cast<size_t>(-1) : history.current - removed;
    }
    if (!saved && (conflict || !g_state->saveWarningShown)) {
        g_state->saveWarningShown = true;
        ModalMessageBox(g_state->tabBar, conflict ?
            UiText(L"他のセッションでタブが保存されました。現在の一覧が必要な場合はエクスポートし、再起動してください。",
                L"Saved tabs changed in another session. Export your current tabs if needed, then restart NativeTabBar.") :
            g_state->tabState.IsSaveBlocked() ?
            UiText(L"既存データを保護するため、タブの保存を停止しています。必要な一覧をエクスポートしてください。タブリストをインポートすると、既存データをバックアップして保存の再開を試みます。",
                L"Saving is disabled to protect existing data. Export any tabs you need. Import a tab list to back up existing data and try to resume saving.") :
            UiText(L"タブを保存できませんでした。既存データを保持し、保存を再試行します。", L"Could not save tabs. Existing saved data has been retained. Saving will be retried when possible."),
            L"NativeTabBar", MB_OK | MB_ICONWARNING);
    }
    if (saved) g_state->saveWarningShown = false;
}

bool SaveTabsNow() {
    if (!g_state || g_state->pendingTabs || g_state->tabSave.valid()) return false;
    g_state->lastSaveAttempt = GetTickCount64();
    const ULONGLONG started = GetTickCount64();
    auto& history = g_state->historyRestore;
    const size_t previousHistorySize = g_state->tabState.ClosedPaths().size();
    const bool trackingHistory = history.active && history.expected == g_state->tabState.ClosedPaths();
    bool saved = g_state->tabState.Save();
    const bool conflict = !saved && GetLastError() == ERROR_REVISION_MISMATCH;
    const ULONGLONG elapsed = GetTickCount64() - started;
    if (elapsed >= 100) native_tabbar::DiagnosticEvent(L"save-tabs-ms", static_cast<DWORD>(elapsed));
    ReportTabSave(saved, conflict, previousHistorySize, trackingHistory);
    return saved;
}

bool StartTabSave(const native_tabbar::TabState& tabs, bool dedicatedThread = false, bool recovery = false) {
    using Publisher = native_tabbar::ResultPublisher<State::TabSave>;
    std::unique_ptr<native_tabbar::TabState> snapshot(new (std::nothrow_t{}) native_tabbar::TabState(tabs));
    if (!snapshot) return false;
    const HWND window = g_state->messageWindow;
    g_state->lastSaveAttempt = GetTickCount64();
    auto save = [snapshot = std::move(snapshot), window, recovery](Publisher& publisher) mutable noexcept {
        const ULONGLONG started = GetTickCount64();
        const bool saved = recovery ? snapshot->SaveImportedRecovery() : snapshot->Save();
        const DWORD failure = saved ? ERROR_SUCCESS : GetLastError();
        const ULONGLONG elapsed = GetTickCount64() - started;
        if (elapsed >= 100) native_tabbar::DiagnosticEvent(L"save-tabs-ms", static_cast<DWORD>(elapsed));
        publisher.publish({std::move(snapshot), saved, failure, recovery});
        if (window) PostMessageW(window, kTabSaveMessage, 0, 0);
    };
    if (!dedicatedThread)
        return Publisher::start(g_state->tabSaveWorker, g_state->tabSave, std::move(save)) == ERROR_SUCCESS;

    // A timed-out fallback must own its snapshot and publish through the same result channel.
    struct Task {
        decltype(save) write;
        Publisher publisher;
        explicit Task(decltype(save)&& action) noexcept : write(std::move(action)) {}
    };
    std::unique_ptr<Task> task(new (std::nothrow_t{}) Task(std::move(save)));
    if (!task || task->publisher.open(g_state->tabSave) != ERROR_SUCCESS) return false;
    Task* context = task.release();
    HANDLE thread = CreateThread(nullptr, 0, [](void* raw) -> DWORD {
        std::unique_ptr<Task> owner(static_cast<Task*>(raw));
        owner->write(owner->publisher);
        return 0;
    }, context, 0, nullptr);
    if (!thread) {
        delete context;
        g_state->tabSave = {};
        return false;
    }
    CloseHandle(thread);
    return true;
}

// Only confirmed edits can supersede the snapshot currently being written.
bool SaveTabs() {
    if (!g_state || g_state->pendingTabs) return false;
    if (g_state->tabSave.valid()) {
        g_state->saveAgain = true;
        return true;
    }
    auto& tabs = g_state->tabState;
    tabs.MarkSavePending();
    if (!StartTabSave(tabs)) {
        g_state->lastSaveAttempt = GetTickCount64();
        ReportTabSave(false, false, 0, false);
        return false;
    }
    return true;
}

std::optional<bool> ConfirmSavedAbsorption();
void FinishAbsorptionSave(State::TabSave& result, bool allowClose);

void FinishTabSave(bool notify = true, bool allowClose = true) {
    auto result = g_state->tabSave.take();
    const bool newer = g_state->saveAgain;
    g_state->saveAgain = false;
    auto& tabs = g_state->tabState;
    const size_t before = tabs.ClosedPaths().size();
    const bool tracking = g_state->historyRestore.active && g_state->historyRestore.expected == tabs.ClosedPaths();
    if (g_state->absorptionSave && result) {
        FinishAbsorptionSave(*result, allowClose && !g_state->closeAfterFileJobs && !newer);
        if (notify && !result->saved) ReportTabSave(false, result->error == ERROR_REVISION_MISMATCH, 0, false);
        return;
    }
    if (result) {
        tabs.AcceptSaveResult(std::move(*result->snapshot), newer, result->recovery && result->saved);
        if (result->recovery && !result->saved) {
            native_tabbar::DiagnosticEvent(L"state-recovery-failed", result->error);
            g_state->saveWarningShown = false;
        }
    }
    if (notify) ReportTabSave(result && result->saved, result && result->error == ERROR_REVISION_MISMATCH, before, tracking);
}

void PollTabSave() {
    // A navigation proposal still carries the previous generation. Resolve it
    // before advancing the confirmed state or trimming its history.
    if (!g_state || g_state->modalDepth || g_state->pendingTabs || !g_state->tabSave.ready()) return;
    const bool newer = g_state->saveAgain;
    bool allowClose = false;
    const bool absorption = g_state->absorptionSave.has_value();
    if (absorption && !newer && !g_state->closeAfterFileJobs) {
        const auto confirmed = ConfirmSavedAbsorption();
        if (!confirmed) return;
        allowClose = *confirmed;
    }
    FinishTabSave(true, allowClose);
    if ((newer || (absorption && g_state->tabState.NeedsSave())) && !g_state->tabSave.valid() && !g_state->tabState.IsSaveBlocked()) SaveTabs();
}

void FlushTabSaves(ULONGLONG deadline = 0) {
    const bool endingSession = deadline != 0;
    if (g_state->tabSave.valid()) {
        if (endingSession && !WaitForUiCompletion(g_state->tabSave.completionEvent(), deadline)) return;
        FinishTabSave(!endingSession, false);
    }
    if (!g_state->tabState.NeedsSave() || g_state->tabState.IsSaveBlocked()) return;
    // Windows can terminate the process after WM_ENDSESSION without WM_DESTROY.
    // Only the confirmed state may be written, and no dialog can wait for input.
    if (!endingSession) {
        SaveTabsNow();
        return;
    }
    if (GetTickCount64() >= deadline) return;
    auto& tabs = g_state->tabState;
    if (!StartTabSave(tabs)) {
        tabs.MarkSavePending();
        // Never fall back to blocking file I/O on the session-ending UI thread.
        if (GetTickCount64() >= deadline || !StartTabSave(tabs, true)) return;
    }
    if (WaitForUiCompletion(g_state->tabSave.completionEvent(), deadline)) FinishTabSave(false, false);
}

template<class Snapshot, class Paths = std::vector<std::wstring>>
bool SameSelectionPaths(const Snapshot& snapshot, const Paths& paths) {
    if (snapshot.size() != paths.size()) return false;
    for (size_t i = 0; i < paths.size(); ++i) {
        // Explorer can publish the canonical spelling on arrival. Preserve the
        // clicked index (including duplicate tabs), but reject changed locations.
        if (snapshot[i] != paths[i] && !native_tabbar::SameNormalizedLocation(snapshot[i], paths[i])) return false;
    }
    return true;
}

size_t DisplayedActiveTab() {
    // Preview only an existing-tab selection. The committed state, history and
    // persistence still wait for confirmed arrival, so failures can roll back.
    if (g_state->queuedSelection < g_state->tabState.Paths().size() &&
        SameSelectionPaths(g_state->queuedSelectionPaths, g_state->tabState.Paths())) return g_state->queuedSelection;
    if (g_state->pendingTabs && (!g_state->pendingAvailability || g_state->pendingSelectionPreview) &&
        g_state->pendingTabs->Paths() == g_state->tabState.Paths())
        return g_state->pendingTabs->ActiveIndex();
    return g_state->tabState.ActiveIndex();
}

void CancelRemovalCheck() {
    if (g_state->removalHost)
        g_state->removalProbe.CancelTabSelection(g_state->removalHost, g_state->removalPath);
    g_state->removalHost = nullptr;
    g_state->removalPath.clear();
    g_state->reportedRemoval.clear();
}

template<class Proposed>
bool BeginTabChange(Proposed&& proposed, bool closeMissing, bool historyOperation, bool afterClose) {
    if (!g_state || (g_state->pendingTabs && !g_state->pendingAvailability) || g_state->pendingSource ||
        g_state->pendingCloseIndex != static_cast<size_t>(-1) || proposed.Paths().empty()) return false;
    const auto& target = proposed.Paths()[proposed.ActiveIndex()];
    auto originalPaths = g_state->tabState.Paths();
    State::AvailabilityQueue availability;
    availability.append(proposed.ActiveIndex());
    // Each old tab accounts for one occurrence, including duplicate locations.
    bool matched[native_tabbar::TabState::kMaximumTabs]{};
    for (size_t i = 0; i < proposed.Paths().size(); ++i) {
        const auto& path = proposed.Paths()[i];
        size_t index = 0;
        while (index < originalPaths.size() && (matched[index] || originalPaths[index] != path)) ++index;
        if (index < originalPaths.size()) matched[index] = true;
        else if (path != target) availability.append(i);
    }
    std::unique_ptr<native_tabbar::TabState> pending(new (std::nothrow_t{}) native_tabbar::TabState(std::forward<Proposed>(proposed)));
    if (!pending) return false;
    if (!historyOperation) g_state->historyRestore = {};
    CancelRemovalCheck();
    g_state->pendingTabs.swap(pending);
    g_state->pendingOriginalPaths = std::move(originalPaths);
    g_state->availability = availability;
    g_state->desktopLaunchNewTab = false;
    g_state->desktopReuseCachedHost = false;
    g_state->desktopReuseOriginalLocation.clear();
    g_state->pendingOriginalActive = g_state->tabState.ActiveIndex();
    ControlPanelTrace(L"TabChange begin");
    g_state->pendingAvailability = true;
    g_state->pendingSelectionPreview = false;
    g_state->closeMissingSelection = closeMissing;
    g_state->selectingAfterClose = afterClose;
    g_state->availabilityHost = g_state->explorer;
    PositionTabBar();
    if (HWND bar = g_state->tabBar) {
        InvalidateRect(bar, nullptr, FALSE);
        UpdateWindow(bar);
    }
    PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    return true;
}

void ContinueQueuedSelection() {
    if (g_state->queuedSelection == static_cast<size_t>(-1) || g_state->pendingTabs ||
        g_state->pendingSource || g_state->pendingCloseIndex != static_cast<size_t>(-1) ||
        !g_state->navigationTarget.empty() || g_state->deferredClick ||
        (g_state->tabBar && GetCapture() == g_state->tabBar)) return;
    const size_t index = g_state->queuedSelection;
    const bool current = SameSelectionPaths(g_state->queuedSelectionPaths, g_state->tabState.Paths()) &&
        index < g_state->tabState.Paths().size();
    g_state->queuedSelection = static_cast<size_t>(-1);
    g_state->queuedSelectionPaths.clear();
    ControlPanelTrace(L"Selection dequeue index=%llu current=%d", static_cast<unsigned long long>(index), current);
    if (current) {
        native_tabbar::TabState proposed = g_state->tabState;
        proposed.SetActiveIndex(index);
        if (BeginTabChange(std::move(proposed), true)) g_state->pendingSelectionPreview = true;
    }
    InvalidateRect(g_state->tabBar, nullptr, FALSE);
}

void RequestTabSelection(size_t index) {
    if (index >= g_state->tabState.Paths().size()) return;
    {
        native_tabbar::DiagnosticErrorGuard guard;
        if (native_tabbar::DiagnosticsEnabled()) {
            ControlPanelTrace(L"Selection request index=%llu deferred=%d captured=%d",
                static_cast<unsigned long long>(index), !!g_state->deferredClick,
                g_state->tabBar && GetCapture() == g_state->tabBar);
            TraceTabTransition(L"selection-request");
        }
    }
    g_state->queuedSelection = index;
    g_state->queuedSelectionPaths = g_state->tabState.Paths();
    g_state->historyRestore = {};
    ContinueQueuedSelection();
    if (HWND bar = g_state->tabBar) {
        InvalidateRect(bar, nullptr, FALSE);
        UpdateWindow(bar);
    }
    PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
}

bool BeginHistoryRestore(size_t index = static_cast<size_t>(-1)) {
    if (!g_state || g_state->pendingTabs || g_state->pendingSource ||
        g_state->pendingCloseIndex != static_cast<size_t>(-1)) return false;
    State::HistoryRestore history;
    if (index == static_cast<size_t>(-1)) history.remaining = g_state->tabState.LastClosedBatchIndices();
    else history.remaining.values[history.remaining.count++] = index;
    if (history.remaining.empty() || history.remaining.front() >= g_state->tabState.ClosedPaths().size()) return false;
    history.expected = g_state->tabState.ClosedPaths();
    history.active = true;
    g_state->historyRestore = std::move(history);
    PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    return true;
}

void ContinueHistoryRestore() {
    auto& history = g_state->historyRestore;
    if (!history.active || g_state->pendingTabs || g_state->pendingSource ||
        g_state->pendingCloseIndex != static_cast<size_t>(-1) || !g_state->navigationTarget.empty()) return;
    // A failed item was never committed, so its original history remains intact.
    history.current = static_cast<size_t>(-1);
    if (history.expected != g_state->tabState.ClosedPaths()) { history = {}; return; }
    native_tabbar::TabState proposed = g_state->tabState;
    if (history.remaining.empty()) {
        const size_t first = history.firstRestored;
        history = {};
        if (first < proposed.Paths().size() && proposed.SetActiveIndex(first)) BeginTabChange(std::move(proposed));
        return;
    }
    const size_t index = history.remaining.front();
    std::move(history.remaining.begin() + 1, history.remaining.end(), history.remaining.begin());
    --history.remaining.count;
    if (!proposed.ReopenClosed(index) || !BeginTabChange(std::move(proposed), false, true)) {
        history = {};
        return;
    }
    history.current = index;
}

bool CompletePendingTabChange() {
    if (!g_state || !g_state->pendingTabs) return true;
    g_state->pendingAvailability = false;
    g_state->availability.clear();
    const bool unchanged = g_state->pendingOriginalPaths == g_state->tabState.Paths() &&
        g_state->tabState.ActiveIndex() == g_state->pendingOriginalActive;
    if (unchanged) {
        auto& history = g_state->historyRestore;
        if (history.active && history.current != static_cast<size_t>(-1)) {
            const size_t inserted = g_state->pendingTabs->ActiveIndex();
            if (history.firstRestored == static_cast<size_t>(-1)) history.firstRestored = inserted;
            else if (inserted <= history.firstRestored) ++history.firstRestored;
            for (size_t& index : history.remaining) if (index > history.current) --index;
            history.current = static_cast<size_t>(-1);
            history.expected = g_state->pendingTabs->ClosedPaths();
        }
        g_state->tabState = *g_state->pendingTabs;
        g_state->retainTabLocation = false;
    }
    g_state->pendingTabs.reset();
    if (!unchanged) { g_state->historyRestore = {}; return false; }
    SaveTabs();
    ControlPanelTrace(L"TabChange committed");
    ReleaseUnusedControlPanelHost();
    InvalidateRect(g_state->tabBar, nullptr, FALSE);
    return true;
}

bool CloseTabRange(size_t first, size_t last) {
    if (!g_state || first >= last || last > g_state->tabState.Paths().size()) return false;
    native_tabbar::TabState proposed = g_state->tabState;
    const size_t active = proposed.ActiveIndex();
    if (!proposed.RemoveRange(first, last)) return false;
    const bool lastTab = proposed.Paths().empty();
    if (lastTab || active < first || active >= last) {
        if (g_state->pendingTabs || g_state->pendingSource || g_state->pendingCloseIndex != static_cast<size_t>(-1)) return false;
        if (lastTab) {
            HWND host = g_state->explorer;
            if (!IsWindow(host) || !PostMessageW(host, WM_CLOSE, 0, 0)) return false;
            g_state->closingRemovedPath.clear();
            g_state->closingExplorer = host;
            g_state->explorerCloseStarted = GetTickCount64();
        }
        g_state->historyRestore = {};
        g_state->tabState = std::move(proposed);
        if (lastTab) PositionTabBar();
        SaveTabs();
        ReleaseUnusedControlPanelHost();
        InvalidateRect(g_state->tabBar, nullptr, FALSE);
        return true;
    }
    return BeginTabChange(std::move(proposed));
}

bool CloseTab(size_t index, bool waitForArrival = false) {
    ControlPanelTrace(L"TabClose request index=%llu", static_cast<unsigned long long>(index));
    TraceTabTransition(L"close-request");
    auto& tabs = g_state->tabState;
    if (index >= tabs.Paths().size() || g_state->pendingTabs || g_state->pendingSource ||
        g_state->pendingCloseIndex != static_cast<size_t>(-1)) {
        TraceTabTransition(L"close-rejected-busy-or-index");
        return false;
    }
    g_state->historyRestore = {};
    if (index == tabs.ActiveIndex()) {
        if (tabs.Paths().size() == 1) return CloseTabRange(0, 1);
        if (!waitForArrival) {
            // The user has closed this tab even if opening its neighbor later fails.
            auto retained = g_state->explorerLocation;
            auto rejected = tabs.Paths().OwnedPath(index);
            if (!tabs.RemoveAt(index)) return false;
            g_state->retainTabLocation = true;
            g_state->retainedExplorerLocation = retained;
            g_state->rejectedTabLocation = rejected;
            InvalidateRect(g_state->tabBar, nullptr, FALSE);
            UpdateWindow(g_state->tabBar);
            SaveTabs();
            return BeginTabChange(tabs, true, false, true);
        }
        auto destination = tabs.Paths().OwnedPath(index + 1 < tabs.Paths().size() ? index + 1 : index - 1);
        if (!NavigateTabLocation(destination)) {
            TraceTabTransition(L"close-navigation-rejected");
            return false;
        }
        g_state->navigationTarget = destination;
        g_state->navigationStarted = GetTickCount64();
        g_state->pendingCloseIndex = index;
        g_state->pendingCloseDestination = destination;
        g_state->pendingClosePaths = tabs.Paths();
        TraceTabTransition(L"close-accepted");
        return true;
    } else if (!tabs.RemoveAt(index)) return false;
    SaveTabs();
    ReleaseUnusedControlPanelHost();
    InvalidateRect(g_state->tabBar, nullptr, FALSE);
    return true;
}
