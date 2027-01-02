bool IsRemovalParent(std::wstring_view source, std::wstring_view location) {
    const size_t root = native_tabbar::IsExtendedDrivePath(source) ? 7 : 3;
    if (source.size() <= root || source[root - 2] != L':' || source[root - 1] != L'\\') return false;
    const size_t parent = (std::max)(root, source.find_last_of(L'\\'));
    return location.size() == parent && native_tabbar::EqualWideTextIgnoreAsciiCase(source.data(), location.data(), parent);
}

// Explorer can consume WM_CLOSE during automatic navigation out of a deleted folder.
// Only finish that close if the same native tab survives and reaches its parent.
void CheckRemovedFolderClose() {
    auto& removed = g_state->closingRemovedPath;
    if (removed.empty()) return;
    const HWND host = g_state->closingExplorer;
    if (!g_state->tabState.Paths().empty() ||
        FindWindowExW(host, nullptr, L"ShellTabWindowClass", nullptr) != g_state->closingRemovedTab) {
        removed.clear();
        return;
    }
    TitleText current;
    if (!g_state->removalProbe.GetLocation(host, current, 250) ||
        native_tabbar::EqualWideTextIgnoreAsciiCase(removed.c_str(), current.c_str())) return;
    const bool parent = IsRemovalParent(removed.View(), current.View());
    removed.clear();
    if (parent) PostMessageW(host, WM_CLOSE, 0, 0);
}

// Explorer can navigate up before the Shell removal notification arrives.
bool HandleActiveFolderRemoval(const TitleText& locationOwner) {
    const auto location = locationOwner.View();
    const auto& tabs = g_state->tabState;
    if (tabs.Paths().empty() || g_state->pendingTabs || g_state->pendingSource ||
        g_state->pendingCloseIndex != static_cast<size_t>(-1) || g_state->restoringHost ||
        g_state->desktopLaunchNewTab || g_state->retainTabLocation) {
        CancelRemovalCheck();
        return false;
    }
    const auto& path = tabs.Paths()[tabs.ActiveIndex()];
    const bool reported = !g_state->reportedRemoval.empty() && native_tabbar::EqualWideTextIgnoreAsciiCase(path.data(), g_state->reportedRemoval.c_str());
    bool movedUp = false;
    if (!reported && !location.empty() && !native_tabbar::EqualWideTextIgnoreAsciiCase(path.data(), location.data()) &&
        native_tabbar::EqualWideTextIgnoreAsciiCase(path.data(), g_state->explorerLocation.c_str())) {
        TitleText normalized;
        if (!native_tabbar::ShellExplorer::NormalizeLocation(path, normalized)) return false;
        movedUp = IsRemovalParent(normalized.View(), location);
    }
    if (!reported && !movedUp) {
        CancelRemovalCheck();
        return false;
    }
    if (g_state->removalHost != g_state->explorer || g_state->removalPath != path) {
        if (g_state->removalHost)
            g_state->removalProbe.CancelTabSelection(g_state->removalHost, g_state->removalPath);
        g_state->removalHost = g_state->explorer;
        g_state->removalPath = tabs.Paths().OwnedPath(tabs.ActiveIndex());
    }
    const int status = g_state->removalProbe.CheckAvailability(g_state->explorer, path);
    if (status == 0) return true;
    g_state->removalHost = nullptr;
    g_state->reportedRemoval.clear();
    g_state->removalPath.clear();
    if (status != 2) return false;
    if (!location.empty()) g_state->explorerLocation = locationOwner;
    TitleText removed;
    HWND tab = nullptr;
    if (tabs.Paths().size() == 1 && native_tabbar::ShellExplorer::NormalizeLocation(path, removed) &&
        (location.empty() || native_tabbar::EqualWideTextIgnoreAsciiCase(removed.c_str(), location.data())))
        tab = FindWindowExW(g_state->explorer, nullptr, L"ShellTabWindowClass", nullptr);
    if (!CloseTab(tabs.ActiveIndex())) return false;
    if (tab) {
        g_state->closingRemovedTab = tab;
        g_state->closingRemovedPath = removed;
        g_state->removalProbe.InvalidateLocation(g_state->closingExplorer);
    }
    return true;
}

// A false result from a polling step stops this pass before later stages can publish state.
bool PrepareExplorerPoll() {
    if (native_tabbar::DiagnosticsEnabled() && !g_state->navigationTarget.empty()) {
        static ULONGLONG lastTrace = 0;
        if (GetTickCount64() - lastTrace >= 1000) {
            lastTrace = GetTickCount64();
            TraceTabTransition(L"navigation-poll");
        }
    }
    PresentDetachedExplorer();
    // Shell closes the frame asynchronously. Its final location is no longer an open tab.
    if (g_state->closingExplorer && g_state->closingExplorer == g_state->explorer &&
        IsWindow(g_state->closingExplorer) && GetTickCount64() - g_state->explorerCloseStarted < 10000) {
        CheckRemovedFolderClose();
        return false;
    }
    g_state->closingRemovedPath.clear();
    g_state->closingExplorer = nullptr;
    RetryDesktopCandidateRestores();
    if (!g_state->initializingNormalHosts.empty() &&
        (g_state->openingNormal.empty() || GetTickCount64() - g_state->openingNormalStarted >= kHostLaunchTimeoutMs))
        RestoreInitializingNormalHosts();
    if (g_state->startupState.valid()) {
        if (!g_state->startupState.ready()) {
            EnumWindows(FindExplorerProc, 0);
            return false;
        }
        auto restored = g_state->startupState.take();
        if (!restored || !g_state->tabState.ImportRestoreState(restored->View())) {
            native_tabbar::DiagnosticEvent(L"startup-restore-failed", restored ? GetLastError() : ERROR_READ_FAULT);
            g_state->tabState.BlockSaving();
        }
    }
    // Resolve restored history names asynchronously before the menu is opened.
    const auto& closedPaths = g_state->tabState.ClosedPaths();
    for (size_t i = 0; i < closedPaths.size(); ++i) {
        const auto path = closedPaths[i];
        if (path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0) { TitleText title; TabTitle(path, title); }
    }
    CloseOrphanedNormalHost();
    return true;
}

bool NeedsTransitionRetry() {
    return g_state->detachedPresentationPending ||
        (!g_state->navigationTarget.empty() && GetTickCount64() - g_state->navigationStarted < NavigationTimeoutMs()) ||
        g_state->pendingSource || !g_state->asyncDrops.empty() ||
        g_state->desktopCandidate || !g_state->desktopCandidates.empty() ||
        g_state->controlPanelCandidate || g_state->absorbCandidate ||
        g_state->pendingAvailability || g_state->queuedSelection != static_cast<size_t>(-1) ||
        !g_state->queuedFolders.empty() || g_state->historyRestore.active ||
        (g_state->restoringStartupHost && !g_state->restoringStartupRetryAfter) ||
        IsWindow(g_state->replacementCandidate);
}

// The normal idle poll remains one second. During a transition, retry
// only until the destination is ready (query completion also wakes us).
struct TransitionRetry {
    size_t displayedCount = DisplayedTabPaths().size();
    ~TransitionRetry() {
        if (g_state && displayedCount != DisplayedTabPaths().size()) {
            PositionTabBar();
            InvalidateRect(g_state->tabBar, nullptr, FALSE);
        }
        if (!g_state || !g_state->messageWindow) return;
        if (NeedsTransitionRetry()) {
            // Completion notifications must not reset an already due retry.
            if (!g_state->transitionTimerArmed)
                g_state->transitionTimerArmed = SetTimer(g_state->messageWindow, kTransitionTimer, 100, nullptr) != 0;
        } else {
            KillTimer(g_state->messageWindow, kTransitionTimer);
            g_state->transitionTimerArmed = false;
        }
    }
};

void PollStartupPlacement() {
    if (!g_state || !g_state->restoringStartupHost) return;
    if (IsExplorer(g_state->restoringStartupHost)) {
        if (g_state->restoringStartupRetryAfter) {
            if (GetTickCount64() < g_state->restoringStartupRetryAfter) return;
        } else {
            // Keep the temporary frame hidden while the host or its navigation can still complete.
            if (GetTickCount64() - g_state->restoringStartupStarted < 5000) return;
            if (!g_state->navigationTarget.empty() &&
                GetTickCount64() - g_state->navigationStarted < NavigationTimeoutMs()) return;
        }
    }
    RestoreStartupPlacement();
}

void SupersedePendingSelection() {
    // Only supersede an existing-tab selection, never an addition/close/absorption.
    if (g_state->pendingSelectionPreview && g_state->pendingTabs &&
        !g_state->pendingSource && g_state->pendingCloseIndex == static_cast<size_t>(-1) &&
        g_state->queuedSelection != static_cast<size_t>(-1) &&
        g_state->queuedSelection != g_state->pendingTabs->ActiveIndex() &&
        g_state->pendingTabs->Paths() == g_state->tabState.Paths() &&
        SameSelectionPaths(g_state->queuedSelectionPaths, g_state->tabState.Paths())) {
        const HWND target = g_state->pendingHostSwitch ? g_state->pendingHostSwitch : g_state->explorer;
        const auto superseded = g_state->pendingTabs->Paths().OwnedPath(g_state->pendingTabs->ActiveIndex());
        g_state->shellExplorer.CancelTabSelection(target, superseded);
        if (target != g_state->availabilityHost) g_state->shellExplorer.CancelTabSelection(g_state->availabilityHost, superseded);
        CancelHostLaunches();
        if (!g_state->navigationTarget.empty()) {
            g_state->rejectedTabLocation = g_state->navigationTarget;
            g_state->retainedExplorerLocation = g_state->explorerLocation;
            g_state->retainTabLocation = true;
        }
        g_state->navigationTarget.clear();
        g_state->pendingHostSwitch = nullptr;
        g_state->pendingTabs.reset();
        g_state->pendingAvailability = false;
        g_state->pendingSelectionPreview = false;
        g_state->availability.clear();
        ContinueQueuedSelection();
    }
}

bool PollTabAvailability() {
    if (g_state->pendingAvailability && g_state->pendingTabs) {
        if (g_state->availabilityHost != g_state->explorer || !IsWindow(g_state->explorer) ||
            g_state->pendingOriginalPaths != g_state->tabState.Paths() ||
            g_state->pendingOriginalActive != g_state->tabState.ActiveIndex()) {
            g_state->pendingAvailability = false;
            g_state->pendingTabs.reset();
            g_state->historyRestore = {};
            g_state->availability.clear();
        } else {
            int status = g_state->shellExplorer.CheckAvailability(g_state->explorer, g_state->pendingTabs->Paths()[g_state->availability.front()]);
            if (status == 0) return false;
            if (status == 1) {
                g_state->availability.pop_front();
                if (!g_state->availability.empty()) return false;
                ControlPanelTrace(L"TabChange available");
                g_state->pendingAvailability = false;
                const auto target = g_state->pendingTabs->Paths().OwnedPath(g_state->pendingTabs->ActiveIndex());
                if (!NavigateTabLocation(target)) {
                    const bool adding = HasPendingTabAddition();
                    g_state->pendingTabs.reset();
                    if (!adding) g_state->cancelledFolderDrops += g_state->queuedFolders.size();
                    g_state->queuedFolders.clear();
                    if (!adding) ModalMessageBox(g_state->tabBar, UiText(L"フォルダーへ移動できませんでした。", L"Could not navigate to the folder."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
                }
                InvalidateRect(g_state->tabBar, nullptr, FALSE);
                UpdateWindow(g_state->tabBar);
                ControlPanelTrace(L"TabChange selection-presented index=%llu", static_cast<unsigned long long>(DisplayedActiveTab()));
            } else {
                const bool adding = HasPendingTabAddition();
                const bool remove = status == 2 && g_state->closeMissingSelection;
                const size_t index = g_state->pendingTabs->ActiveIndex();
                g_state->pendingAvailability = false;
                g_state->pendingTabs.reset();
                g_state->availability.clear();
                if (!adding) g_state->cancelledFolderDrops += g_state->queuedFolders.size();
                g_state->queuedFolders.clear();
                if (remove) CloseTab(index, !g_state->selectingAfterClose);
                else if (!adding) ModalMessageBox(g_state->tabBar, UiText(L"フォルダーを利用できません。タブと履歴は保持されます。", L"The folder is unavailable. Tabs and history have been retained."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
                return false;
            }
        }
    }
    return true;
}

bool PollHostLaunchFailure();

bool PollPendingNavigation() {
    bool launchFailed = PollHostLaunchFailure();
    const bool navigationTimedOut = !g_state->navigationTarget.empty() &&
        GetTickCount64() - g_state->navigationStarted >= NavigationTimeoutMs();
    if (!g_state->classificationTarget.empty()) {
        if (g_state->classificationTarget != g_state->navigationTarget) g_state->classificationTarget.clear();
        else if (!navigationTimedOut && !launchFailed && g_state->classificationHost == g_state->explorer) {
            launchFailed = !NavigateTabLocation(g_state->classificationTarget, g_state->classificationDefersPresentation);
            if (!launchFailed && !g_state->classificationTarget.empty()) return false;
        } else launchFailed = true;
        g_state->classificationTarget.clear();
    }
    if (!g_state->navigationTarget.empty() && (navigationTimedOut || launchFailed ||
        g_state->shellExplorer.NavigationFailed(g_state->pendingHostSwitch ? g_state->pendingHostSwitch : g_state->explorer, g_state->navigationTarget, true))) {
        ControlPanelTrace(L"Navigation cancelled elapsedMs=%llu host=%p hostValid=%d switch=%p restoring=%d openingControl=%d controlAgeMs=%llu openingNormal=%d normalAgeMs=%llu candidate=%p candidateValid=%d",
            GetTickCount64() - g_state->navigationStarted, g_state->explorer, IsWindow(g_state->explorer),
            g_state->pendingHostSwitch, g_state->restoringHost, !g_state->openingControlPanel.empty(),
            g_state->openingControlPanel.empty() ? 0 : GetTickCount64() - g_state->openingControlPanelStarted,
            !g_state->openingNormal.empty(),
            g_state->openingNormal.empty() ? 0 : GetTickCount64() - g_state->openingNormalStarted,
            g_state->controlPanelCandidate, IsWindow(g_state->controlPanelCandidate));
        TraceTabTransition(navigationTimedOut
            ? L"cancel-timeout" : L"cancel-shell-failure");
        const bool adding = HasPendingTabAddition();
        const bool afterClose = g_state->pendingTabs && g_state->selectingAfterClose;
        const bool pendingOperation = g_state->restoringHost || g_state->pendingTabs || g_state->pendingCloseIndex != static_cast<size_t>(-1);
        CancelHostLaunches();
        g_state->pendingTabs.reset();
        InvalidateRect(g_state->tabBar, nullptr, FALSE);
        if (!adding) g_state->cancelledFolderDrops += g_state->queuedFolders.size();
        g_state->queuedFolders.clear();
        g_state->pendingCloseIndex = static_cast<size_t>(-1);
        g_state->pendingClosePaths.clear();
        g_state->pendingCloseDestination.clear();
        g_state->pendingHostSwitch = nullptr;
        g_state->rejectedTabLocation = g_state->navigationTarget;
        g_state->retainedExplorerLocation = g_state->explorerLocation;
        g_state->navigationTarget.clear();
        g_state->restoringHost = false;
        RestoreStartupPlacement();
        if (g_state->pendingSource) {
            // A late arrival must not commit an absorption whose navigation failed.
            CancelPendingAbsorption();
            return false;
        }
        if (pendingOperation) {
            g_state->retainTabLocation = true;
            if (!adding) ModalMessageBox(g_state->tabBar, afterClose
                ? UiText(L"次のタブのフォルダーを開けませんでした。", L"Could not open the next tab’s folder.")
                : UiText(L"フォルダーを利用できなかったため、タブの変更を取り消しました。", L"The folder did not become available. The tab change was cancelled."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
            // Do not apply an unconfirmed Explorer location to a retained logical tab.
            g_state->explorerLocation.clear();
            return false;
        }
    }
    // Explorer can expose the destination before the navigation helper exits.
    // Keep the transaction until it finishes so a queued click cannot collide
    // with the previous operation or commit before its failure is reported.
    if (!g_state->navigationTarget.empty() && g_state->shellExplorer.NavigationPending(
        g_state->pendingHostSwitch ? g_state->pendingHostSwitch : g_state->explorer)) return false;
    return true;
}

void ContinueQueuedTabChanges() {
    ContinueQueuedSelection();
    ContinueHistoryRestore();
    if (!g_state->historyRestore.active && !g_state->pendingTabs && !g_state->pendingSource &&
        g_state->pendingCloseIndex == static_cast<size_t>(-1) && g_state->navigationTarget.empty() &&
        !g_state->queuedFolders.empty()) {
        native_tabbar::SharedTextBuffer<wchar_t> path;
        const int resolved = g_state->shellExplorer.PollDroppedFolder(g_state->explorer, g_state->queuedFolders.front(), path);
        if (resolved != 0) {
            g_state->queuedFolders.Erase(0, 1);
            native_tabbar::TabState proposed = g_state->tabState;
            if (resolved == 1 && proposed.AddObservedLocation(path.View())) BeginTabChange(std::move(proposed));
        }
    }
}

bool PollPendingHostSwitch() {
    // An absorption validates its hidden destination before presenting it.
    if (g_state && g_state->pendingHostSwitch && !g_state->pendingSource) {
        TitleText locationOwner;
        std::wstring_view location;
        std::optional<bool> same;
        if (IsWindow(g_state->pendingHostSwitch) &&
            ReadLocation(g_state->pendingHostSwitch, locationOwner, location, 50))
            same = SameLocation(location, g_state->navigationTarget);
        if (same && *same && SwitchExplorerHost(g_state->pendingHostSwitch)) {
            g_state->pendingHostSwitch = nullptr;
        } else if (IsWindow(g_state->pendingHostSwitch) &&
            GetTickCount64() - g_state->navigationStarted < NavigationTimeoutMs()) return false;
        else g_state->pendingHostSwitch = nullptr;
    }
    return true;
}

void PollControlPanelCandidates() {
    if (!g_state) return;
    const HWND polledCandidate = g_state->controlPanelCandidate;
    if (polledCandidate) {
        if (!IsWindow(g_state->controlPanelCandidate) ||
            GetTickCount64() - g_state->controlPanelCandidateStarted >=
                (g_state->openingControlPanel.empty() && g_state->openingNormal.empty() ? 10000 : kHostLaunchTimeoutMs))
            g_state->controlPanelCandidate = nullptr;
        else TryAbsorbControlPanelExplorer(g_state->controlPanelCandidate);
    }
    // A second taskbar launch can replace the most recent CREATE. The hidden
    // frame need not send another event when its Shell location becomes ready.
    if (!g_state->openingControlPanel.empty() &&
        GetTickCount64() - g_state->openingControlPanelStarted < kHostLaunchTimeoutMs) {
        for (HWND candidate : g_state->hiddenControlPanelCandidates) {
            if (candidate == polledCandidate || !IsExplorer(candidate) || IsWindowVisible(candidate)) continue;
            TitleText locationOwner;
            std::wstring_view location;
            if (ReadLocation(candidate, locationOwner, location, 50) &&
                SameLocation(location, g_state->openingControlPanel).value_or(false)) {
                TryAbsorbControlPanelExplorer(candidate);
                break;
            }
        }
    }
}

bool RefreshExplorerHost() {
    if (g_state && !IsWindow(g_state->explorer)) {
        g_state->explorer = nullptr;
        DestroyTabBar();
    } else if (g_state && !IsWindowVisible(g_state->explorer)) {
        // Explorer can be hidden briefly while a shell view or native tab is
        // switched. Keep the host and tab state until its destroy event.
        PositionTabBar();
        return false;
    }
    if (g_state && !IsWindow(g_state->explorer)) {
        EnumWindows(FindExplorerProc, 0);
        // Once startup enumeration finds no host, later windows are new launches.
        if (!IsWindow(g_state->explorer) && !IsWindow(g_state->replacementCandidate))
            g_state->initialHostDiscovery = false;
    }
    return true;
}

bool ConfirmNavigationArrival(const TitleText& locationOwner) {
    const auto location = locationOwner.View();
    if (!g_state->navigationTarget.empty()) {
        const auto same = SameLocation(location, g_state->navigationTarget);
        if (!same) return false;
        if (*same) {
            ControlPanelTrace(L"Navigation arrived host=%p elapsedMs=%llu", g_state->explorer, GetTickCount64() - g_state->navigationStarted);
            g_state->navigationTarget.clear();
            if (!CompletePendingTabChange()) return false;
            g_state->restoringHost = false;
            RestoreStartupPlacement();
            const bool closed = CompletePendingTabClose();
            g_state->pendingCloseIndex = static_cast<size_t>(-1);
            g_state->pendingCloseDestination.clear();
            g_state->pendingClosePaths.clear();
            if (!closed) {
                const auto& paths = g_state->tabState.Paths();
                if (!paths.empty()) NavigateTabLocation(paths[g_state->tabState.ActiveIndex()]);
                return false;
            }
        } else if (GetTickCount64() - g_state->navigationStarted < NavigationTimeoutMs()) {
            return false;
        } else {
            g_state->navigationTarget.clear();
            g_state->pendingCloseIndex = static_cast<size_t>(-1);
            g_state->pendingCloseDestination.clear();
            g_state->pendingClosePaths.clear();
            if (g_state->restoringHost) {
                g_state->restoringHost = false;
                RestoreStartupPlacement();
                g_state->explorerLocation = locationOwner;
                return false;
            }
        }
    }
    return true;
}

bool CheckRetainedTabLocation(const TitleText& locationOwner) {
    const auto location = locationOwner.View();
    if (g_state->retainTabLocation && !g_state->tabState.Paths().empty()) {
        const auto logical = g_state->tabState.Paths()[g_state->tabState.ActiveIndex()];
        const auto same = SameLocation(location, logical);
        if (!same) return false;
        if (!*same) {
            const auto rejected = SameLocation(location, g_state->rejectedTabLocation);
            if (!rejected || *rejected) return false;
            if (g_state->retainedExplorerLocation.empty()) {
                g_state->retainedExplorerLocation = locationOwner;
                return false;
            }
            const auto retained = SameLocation(location, g_state->retainedExplorerLocation);
            if (!retained || *retained) return false;
            // A later independent Explorer navigation may update the tab normally.
        }
        g_state->retainTabLocation = false;
    }
    return true;
}

bool PollDesktopReuse(const TitleText& locationOwner) {
    const auto location = locationOwner.View();
    if (g_state->desktopLaunchNewTab && !g_state->desktopReuseOriginalLocation.empty()) {
        ControlPanelTrace(L"DesktopReuse poll host=%p age=%llu foreground=%p", g_state->explorer,
            GetTickCount64() - g_state->desktopLaunchStarted, GetForegroundWindow());
        const auto same = SameLocation(location, g_state->desktopReuseOriginalLocation);
        if (!same) return false;
        if (*same) {
            // Reopening a different, cached host is already an explicit
            // folder request, even when its location has not changed.
            if (!g_state->desktopReuseCachedHost) {
                if (GetTickCount64() - g_state->desktopLaunchStarted < 5000) return false;
                g_state->desktopLaunchNewTab = false;
            }
        } else {
            const int eligible = g_state->shellExplorer.CheckDesktopTarget(g_state->explorer, location);
            if (eligible == 0) return false;
            if (eligible < 0) {
                g_state->desktopLaunchNewTab = false;
                if (g_state->desktopReuseCachedHost) {
                    // A failed target check must not fall through to
                    // updating the still-selected Control Panel tab.
                    g_state->desktopReuseCachedHost = false;
                    g_state->desktopReuseOriginalLocation.clear();
                    g_state->retainTabLocation = true;
                    g_state->rejectedTabLocation = locationOwner;
                    g_state->retainedExplorerLocation = g_state->tabState.Paths().OwnedPath(g_state->tabState.ActiveIndex());
                    return false;
                }
            }
        }
        g_state->desktopReuseOriginalLocation.clear();
        g_state->desktopReuseCachedHost = false;
    }
    return true;
}

bool ApplyObservedTabLocation(const TitleText& locationOwner, bool& tabChanged) {
    const auto location = locationOwner.View();
    if (g_state->desktopLaunchNewTab) {
        // A new host with an explicit destination is a tab target.
        // Do not restore the old active tab into it; select an existing
        // matching tab or add this location as a new tab.
        if (g_state->desktopLaunchObservedLocation.empty()) {
            const auto initialHome = SameLocation(location, L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}");
            if (!initialHome) return false;
            g_state->desktopLaunchObservedLocation = locationOwner;
            g_state->desktopLaunchStarted = GetTickCount64();
            if (*initialHome) return false;
        }
        const auto locationStable = SameLocation(location, g_state->desktopLaunchObservedLocation);
        const auto initialHome = SameLocation(location, L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}");
        if (!locationStable || !initialHome) return false;
        const bool waitingForInitialHome = *locationStable && *initialHome &&
            GetTickCount64() - g_state->desktopLaunchStarted < 3000;
        if (waitingForInitialHome) return false;
        const auto result = AddOrActivateDesktopLocation(g_state->tabState, location);
        if (result == DesktopLocationResult::Pending) return false;
        tabChanged = result == DesktopLocationResult::Changed;
        if (result == DesktopLocationResult::Rejected) {
            g_state->retainTabLocation = true;
            g_state->rejectedTabLocation = locationOwner;
            g_state->retainedExplorerLocation = locationOwner;
        }
        g_state->desktopLaunchNewTab = false;
        g_state->desktopReuseTokenUntil = 0;
        // Commit the first host's tab before processing other windows
        // captured while none of their Shell locations was ready.
        for (HWND waiting : g_state->desktopHostsAwaitingRegistration)
            if (IsWindow(waiting)) QueueDesktopCandidate(waiting);
        g_state->desktopHostsAwaitingRegistration.clear();
        g_state->desktopLaunchObservedLocation.clear();
        if (tabChanged) SaveTabs();
        PresentOpenedExplorer();
    } else if (g_state->tabState.Paths().empty()) {
        tabChanged = g_state->tabState.AddObservedLocation(location);
        if (tabChanged) SaveTabs();
    } else if (!g_state->restoringHost && g_state->tabState.UpdateObservedLocation(location, true)) {
        SaveTabs();
        tabChanged = true;
    }
    return true;
}

bool PollActiveExplorerLocation() {
    if (!g_state || !IsWindow(g_state->explorer) || g_state->pendingSource) return true;
    TitleText locationOwner;
    std::wstring_view location;
    // Refresh faster only while waiting for a requested destination. Idle polling is unchanged.
    if (!ReadLocation(g_state->explorer, locationOwner, location, g_state->navigationTarget.empty() ? 250 : 50)) {
        // Shell can report the deletion while the view has no readable location.
        if (!g_state->reportedRemoval.empty() && g_state->navigationTarget.empty())
            return !HandleActiveFolderRemoval(TitleText{});
        return true;
    }

    const bool locationChanged = g_state->explorerLocation.empty() ||
        !native_tabbar::EqualWideTextIgnoreAsciiCase(g_state->explorerLocation.c_str(), location.data());
    if (!ConfirmNavigationArrival(locationOwner)) return false;
    if (!CheckRetainedTabLocation(locationOwner)) return false;
    if (HandleActiveFolderRemoval(locationOwner)) return false;
    g_state->explorerLocation = locationOwner;
    if (g_state->explorer == g_state->controlPanelExplorer &&
        g_state->navigationTarget.empty() && !g_state->restoringHost) {
        TitleText back;
        if (g_state->shellExplorer.GetBackLocation(g_state->explorer, location, back)) {
            g_state->controlPanelBackTarget = locationOwner;
            g_state->controlPanelBackLocation = back;
        }
    }
    if (!PollDesktopReuse(locationOwner)) return false;
    bool tabChanged = false;
    if (!ApplyObservedTabLocation(locationOwner, tabChanged)) return false;
    if ((locationChanged || tabChanged) && IsWindow(g_state->tabBar)) {
        InvalidateRect(g_state->tabBar, nullptr, FALSE);
    }
    return true;
}

// Sample only on the UI thread. A gap measures poll spacing, not necessarily a hang.
void TraceSelectionPoll() {
    native_tabbar::DiagnosticErrorGuard guard;
    if (!native_tabbar::DiagnosticsEnabled() || !g_state) return;
    static ULONGLONG previous = 0;
    static ULONGLONG lastSample = 0;
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG gap = previous ? now - previous : 0;
    previous = now;
    const bool pending = g_state->pendingTabs || !g_state->navigationTarget.empty() ||
        g_state->queuedSelection != static_cast<size_t>(-1) || g_state->deferredClick;
    if (gap < 2000 && (!pending || now - lastSample < 1000)) return;
    lastSample = now;
    ControlPanelTrace(L"Selection poll gapMs=%llu queued=%llu deferred=%d captured=%d menu=%d",
        gap, static_cast<unsigned long long>(g_state->queuedSelection), !!g_state->deferredClick,
        g_state->tabBar && GetCapture() == g_state->tabBar, g_state->menuOpen);
    TraceTabTransition(L"selection-poll");
}

void PollExplorer() {
    TraceSelectionPoll();
    UiDiagnosticDuration duration(L"PollExplorer");
    if (!g_state || g_state->modalDepth != 0 || g_state->closeAfterFileJobs) return;
    PollTabSave();
    if (g_state->checkUnusedControlPanelHost) ReleaseUnusedControlPanelHost();
    if (!PrepareExplorerPoll()) return;

    TransitionRetry retry;
    PollStartupPlacement();
    if (g_state && (g_state->menuOpen || g_state->navigating)) return;

    SupersedePendingSelection();
    {
        UiDiagnosticDuration phase(L"PollTabAvailability");
        if (!PollTabAvailability()) return;
    }
    {
        UiDiagnosticDuration phase(L"PollPendingNavigation");
        if (!PollPendingNavigation()) return;
    }
    if (!g_state->tabSave.valid() && !g_state->pendingTabs && !g_state->pendingSource &&
        g_state->tabState.NeedsSave() && !g_state->tabState.IsSaveBlocked() &&
        GetTickCount64() - g_state->lastSaveAttempt >= 5000) SaveTabs();
    ContinueQueuedTabChanges();
    if (!PollPendingHostSwitch()) return;
    PollControlPanelCandidates();
    ProcessPendingAbsorption();

    if (!RefreshExplorerHost()) return;
    if (!PollActiveExplorerLocation()) return;
    PositionTabBar();
}
