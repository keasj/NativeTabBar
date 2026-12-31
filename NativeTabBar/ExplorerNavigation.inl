bool AbsorbExplorer(HWND explorer, bool reuseExisting) {
    if (!g_state || g_state->pendingTabs || g_state->pendingCloseIndex != static_cast<size_t>(-1) ||
        !IsExplorer(explorer) || IsInternalExplorerHost(explorer) ||
        (!IsWindowVisible(explorer) && explorer != g_state->desktopCandidate)) return false;
    TitleText locationOwner;
    std::wstring_view location;
    if (!ReadLocation(explorer, locationOwner, location) || location.empty()) return false;
    ControlPanelTrace(L"AbsorbExplorer source=%p host=%p reuse=%d sourceLocation=%s", explorer, g_state->explorer, reuseExisting ? 1 : 0, native_tabbar::DiagnosticLocation(location));
    if (g_state->pendingSource) return false;
    const auto child = IsControlPanelChildLocation(location);
    if (!child) return false;
    if (*child) {
        native_tabbar::TabState proposed = g_state->tabState;
        if (reuseExisting) {
            const auto result = AddOrActivateDesktopLocation(proposed, location);
            if (result == DesktopLocationResult::Pending || result == DesktopLocationResult::Rejected) return false;
        } else if (!proposed.AddObservedLocation(location)) return false;
        if (!IsWindow(g_state->normalExplorer) && g_state->explorer != g_state->controlPanelExplorer)
            g_state->normalExplorer = g_state->explorer;
        if (!AdoptControlPanelHost(explorer)) return false;
        ForgetDesktopCandidateParking(explorer);
        g_state->tabState = std::move(proposed);
        g_state->explorerLocation = locationOwner;
        SaveTabs();
        InvalidateRect(g_state->tabBar, nullptr, FALSE);
        return true;
    }
    if (!reuseExisting && g_state->tabState.Paths().size() >= native_tabbar::TabState::kMaximumTabs) return false;
    if (!g_state->shellExplorer.GetSelectedItems(explorer, g_state->pendingSelectedItems, &g_state->pendingSelectionKnown)) return false;
    if (!NavigateTabLocation(location, true)) return false;
    g_state->shellExplorer.InvalidateLocation(explorer);
    g_state->pendingSource = explorer;
    g_state->pendingLocation = locationOwner;
    g_state->pendingReuseExisting = reuseExisting;
    g_state->pendingSourceWasDesktopCandidate = reuseExisting;
    g_state->pendingStarted = GetTickCount64();
    return true;
}

bool IsControlPanelRootLocation(std::wstring_view rawLocation) {
    return native_tabbar::SameNormalizedLocation(rawLocation, L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}");
}

std::optional<bool> IsControlPanelChildLocation(std::wstring_view rawLocation) {
    native_tabbar::DiagnosticDuration duration(L"classify-location-ms");
    TitleText normalized;
    if (!native_tabbar::ShellExplorer::NormalizeLocation(rawLocation, normalized)) return false;
    auto location = normalized.View();
    if (location.rfind(L"shell:", 0) == 0) location.remove_prefix(6);
    constexpr std::wstring_view category = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}";
    // Applets retain their category segment (for example \2\ for Hardware and Sound).
    if (location.size() > category.size() && location[category.size()] == L'\\' &&
        native_tabbar::EqualWideTextIgnoreAsciiCase(location.data(), category.data(), category.size())) return true;
    if (location.rfind(L"::{", 0) != 0 || location.find(L'\\') != std::wstring::npos) return false;
    if (native_tabbar::EqualWideTextIgnoreAsciiCase(location.data(), L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}") ||
        native_tabbar::EqualWideTextIgnoreAsciiCase(location.data(), L"::{26EE0668-A00A-44D7-9371-BEB064C98683}")) return false;
    TitleText contextual;
    if (!contextual.AssignParts({category, L"\\0\\", location})) return false;
    return g_state->shellExplorer.ClassifyControlPanelItem(contextual.View());
}

// This DWM attribute is set-only. A parked target must stay suppressed until
// it is unparked, even if the host exchange is rolled back.
class ScopedHostTransitions {
public:
    ScopedHostTransitions(HWND previous, HWND target) : previous_(previous), target_(target),
        previousSuppressed_(SetDisabled(previous, TRUE)), targetSuppressed_(SetDisabled(target, TRUE)) {}
    ScopedHostTransitions(const ScopedHostTransitions&) = delete;
    ScopedHostTransitions& operator=(const ScopedHostTransitions&) = delete;
    ~ScopedHostTransitions() {
        if (previousSuppressed_) SetDisabled(previous_, FALSE);
        if (targetSuppressed_) SetDisabled(target_, g_state->parkedCandidateTransitions.count(target_) ? TRUE : FALSE);
    }
    bool Suppressed() const { return previousSuppressed_ || targetSuppressed_; }
private:
    static bool SetDisabled(HWND window, BOOL disabled) {
        return SUCCEEDED(DwmSetWindowAttribute(window, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled)));
    }
    HWND previous_, target_;
    bool previousSuppressed_, targetSuppressed_;
};

bool AttachTabBarToHost(HWND target, WINDOWPLACEMENT placement) {
    // Raise the destination before hiding the previous host to cover the desktop.
    if (!ApplyHostPlacement(target, placement, true) ||
        !SetWindowPos(target, HWND_TOP, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW) || !IsWindowVisible(target))
        return false;
    SetLastError(ERROR_SUCCESS);
    return SetWindowLongPtrW(g_state->tabBar, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(target)) != 0 ||
        GetLastError() == ERROR_SUCCESS;
}

void CommitExplorerHost(HWND previous, HWND target, bool transitionsSuppressed) {
    if (previous == g_state->normalExplorer)
        g_state->normalExplorerLocation = g_state->explorerLocation;
    g_state->explorer = target;
    // Present the destination while the old host still covers the desktop.
    // Visibility alone does not wait for the compositor to present its frame.
    // AttachTabBarToHost has already raised this target.
    PresentExplorerWindow(target, previous, true);
    if (transitionsSuppressed) {
        UiDiagnosticDuration duration(L"SwitchExplorerHost.DwmFlush");
        DwmFlush();
    }
    {
        UiDiagnosticDuration duration(L"SwitchExplorerHost.HidePrevious");
        ShowWindow(previous, SW_HIDE);
    }
    if (previous == g_state->restoringStartupHost) RestoreStartupPlacement();
    g_state->explorerLocation.clear();
    PositionTabBar();
}

bool SwitchExplorerHost(HWND target) {
    if (!g_state || !IsWindow(target) || !IsWindow(g_state->tabBar)) return false;
    if (target == g_state->explorer) return true;
    TraceTabTransition(L"host-switch-begin");
    HWND previous = g_state->explorer;
    WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
    if (!GetWindowPlacement(previous, &placement)) return false;
    if (previous == g_state->restoringStartupHost) placement = g_state->restoringStartupPlacement;
    WINDOWPLACEMENT originalTarget{ sizeof(WINDOWPLACEMENT) };
    if (!GetWindowPlacement(target, &originalTarget)) return false;
    const bool targetWasVisible = IsWindowVisible(target) != FALSE;
    {
        ScopedHostTransitions transitions(previous, target);
        if (!AttachTabBarToHost(target, placement)) {
            ControlPanelTrace(L"HostSwitch rollback target=%p error=%lu", target, GetLastError());
            TraceTabTransition(L"host-switch-rollback");
            // Keep an independently visible target visible on rollback.
            if (!targetWasVisible) originalTarget.showCmd = SW_HIDE;
            if (!SetWindowPlacement(target, &originalTarget))
                native_tabbar::DiagnosticEvent(L"host-placement-rollback", GetLastError());
            return false;
        }
        CommitExplorerHost(previous, target, transitions.Suppressed());
    }
    RememberExplorerHosts();
    ControlPanelTrace(L"SwitchExplorerHost previous=%p target=%p normal=%p", previous, target, g_state->normalExplorer);
    return true;
}

void ReleaseUnusedControlPanelHost() {
    if (!g_state) return;
    g_state->checkUnusedControlPanelHost = false;
    if (!IsWindow(g_state->controlPanelExplorer) || g_state->controlPanelExplorer == g_state->explorer) return;
    for (auto path : g_state->tabState.Paths()) {
        if (IsControlPanelRootLocation(path)) return;
        const auto child = IsControlPanelChildLocation(path);
        if (!child) g_state->checkUnusedControlPanelHost = true;
        if (child.value_or(true)) return;
    }
    HWND unused = g_state->controlPanelExplorer;
    g_state->controlPanelExplorer = nullptr;
    PostMessageW(unused, WM_CLOSE, 0, 0);
}

bool AdoptControlPanelHost(HWND target) {
    HWND previous = g_state->controlPanelExplorer;
    if (!SwitchExplorerHost(target)) return false;
    g_state->controlPanelExplorer = target;
    RememberExplorerHosts();
    // A newly opened applet replaces the cached special host. Its logical
    // tabs retain their locations and can navigate the replacement host.
    if (IsWindow(previous) && previous != target && previous != g_state->normalExplorer)
        PostMessageW(previous, WM_CLOSE, 0, 0);
    return true;
}

void CancelHostLaunches() {
    for (auto& job : g_state->hostLaunches) job.worker.cancel();
    RestoreInitializingNormalHosts();
    const ULONGLONG now = GetTickCount64();
    for (auto it = g_state->cancelledHostLaunches.begin(); it != g_state->cancelledHostLaunches.end();)
        if (it->second <= now) it = g_state->cancelledHostLaunches.erase(it);
        else ++it;
    const ULONGLONG expires = now + 30000;
    for (const auto* path : {&g_state->openingNormal, &g_state->openingControlPanel})
        if (!path->empty()) {
            TitleText key;
            if (native_tabbar::ShellExplorer::NormalizeLocation(*path, key)) {
                if (auto expiry = g_state->cancelledHostLaunches.GetOrAdd(key)) *expiry = expires;
            }
        }
    g_state->openingNormal.clear();
    g_state->hiddenControlPanelCandidates.clear();
    g_state->openingControlPanel.clear();
    g_state->controlPanelCandidate = nullptr;
    g_state->controlPanelRestoreTarget.clear();
}

bool IsNewExplorerWindow(HWND window) {
    auto found = g_state->newExplorerWindows.find(window);
    return found != g_state->newExplorerWindows.end() && GetTickCount64() - found->second < 16000;
}

bool StartHostLaunch(TitleText location, bool controlPanel) {
    if (g_state->closeAfterFileJobs) return false;
    auto job = g_state->hostLaunches.push_back();
    if (!job.slot) return false;
    job->controlPanel = controlPanel;
    for (auto& previous : g_state->hostLaunches) previous.worker.cancel();
    const DWORD error = job->worker.start(std::move(location), controlPanel ? SW_HIDE : SW_SHOWNOACTIVATE);
    if (error == ERROR_SUCCESS) return true;
    g_state->hostLaunches.erase(job);
    return false;
}

bool PollHostLaunchFailure() {
    bool failed = false;
    for (auto it = g_state->hostLaunches.begin(); it != g_state->hostLaunches.end();) {
        if (!it->worker.ready()) { ++it; continue; }
        const bool current = !it->worker.task->cancelled;
        const bool opened = it->worker.take();
        if (current &&
            !(it->controlPanel ? g_state->openingControlPanel : g_state->openingNormal).empty()) failed = !opened;
        it = g_state->hostLaunches.erase(it);
    }
    return failed;
}

bool NavigateTabLocation(std::wstring_view rawLocation, bool deferHostPresentation) {
    TitleText location;
    if (!location.Assign(rawLocation)) return false;
    if (!g_state || g_state->navigating || location.empty()) return false;
    TitleText normalized;
    if (!native_tabbar::ShellExplorer::NormalizeLocation(location, normalized)) return false;
    auto cancelled = g_state->cancelledHostLaunches.find(normalized.View());
    if (cancelled != g_state->cancelledHostLaunches.end()) g_state->cancelledHostLaunches.erase(cancelled);
    TraceTabTransition(L"navigate-enter");
    ControlPanelTrace(L"NavigateTabLocation requested host=%p", g_state->explorer);
    // Keep the root and its applets in one classic browser so Explorer owns
    // the Back/Forward history without replacing the frame on each child open.
    const auto child = IsControlPanelChildLocation(location);
    const bool checkBack = g_state->restoringHost && g_state->controlPanelBackTarget == normalized.View() &&
        !g_state->controlPanelBackLocation.empty() && !IsWindow(g_state->controlPanelExplorer);
    const auto backChild = checkBack && (IsControlPanelRootLocation(location) || child.value_or(false))
        ? IsControlPanelChildLocation(g_state->controlPanelBackLocation) : std::optional<bool>(false);
    if (!child || !backChild) {
        if (g_state->classificationTarget != location || g_state->classificationHost != g_state->explorer)
            g_state->navigationStarted = GetTickCount64();
        g_state->navigationTarget = g_state->classificationTarget = location;
        g_state->classificationHost = g_state->explorer;
        g_state->classificationDefersPresentation = deferHostPresentation;
        return true;
    }
    g_state->classificationTarget.clear();
    const bool controlPanel = IsControlPanelRootLocation(location) || *child;
    if (!controlPanel && !IsWindow(g_state->normalExplorer) &&
        g_state->explorer == g_state->controlPanelExplorer) {
        if (g_state->openingNormal == location &&
            GetTickCount64() - g_state->openingNormalStarted < kHostLaunchTimeoutMs) return true;
        g_state->openingNormal = location;
        g_state->openingNormalStarted = GetTickCount64();
        // Modern Explorer must initialize its navigation/command layout visibly.
        // Starting with SW_HIDE leaves those controls collapsed after host transfer.
        if (!StartHostLaunch(location, false)) {
            g_state->openingNormal.clear();
            return false;
        }
        g_state->navigationTarget = location;
        g_state->navigationStarted = GetTickCount64();
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        return true;
    }
    if (controlPanel && !IsWindow(g_state->controlPanelExplorer)) {
        if ((g_state->openingControlPanel == location || g_state->controlPanelRestoreTarget == location) &&
            GetTickCount64() - g_state->openingControlPanelStarted < kHostLaunchTimeoutMs) return true;
        auto initialLocation = location;
        bool restoreTarget = false;
        if (checkBack && (IsControlPanelRootLocation(g_state->controlPanelBackLocation) || *backChild)) {
            initialLocation = g_state->controlPanelBackLocation;
            restoreTarget = true;
        }
        if (restoreTarget) g_state->controlPanelRestoreTarget = location;
        else g_state->controlPanelRestoreTarget.clear();
        g_state->hiddenControlPanelCandidates.clear();
        g_state->openingControlPanel = initialLocation;
        g_state->openingControlPanelStarted = GetTickCount64();
        if (!StartHostLaunch(initialLocation, true)) {
            g_state->openingControlPanel.clear();
            g_state->controlPanelRestoreTarget.clear();
            return false;
        }
        g_state->navigationTarget = location;
        g_state->navigationStarted = GetTickCount64();
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        return true;
    }
    HWND target = controlPanel ? g_state->controlPanelExplorer : g_state->normalExplorer;
    if (!IsWindow(target)) target = g_state->explorer;
    const auto previousTarget = g_state->navigationTarget;
    const ULONGLONG previousStarted = g_state->navigationStarted;
    const HWND previousSwitch = g_state->pendingHostSwitch;
    // Navigate the hidden host first. Showing it before Navigate2 exposes its
    // previous folder briefly, and then repaints it as the requested folder.
    g_state->pendingHostSwitch = target != g_state->explorer ? target : nullptr;
    g_state->navigationTarget = location;
    g_state->navigationStarted = previousTarget == location && previousStarted != 0 ? previousStarted : GetTickCount64();
    g_state->navigating = true;
    bool reusedCurrent = false;
    const bool unchangedSelection = g_state->pendingTabs &&
        g_state->pendingTabs->Paths() == g_state->tabState.Paths() &&
        g_state->pendingTabs->ActiveIndex() == g_state->tabState.ActiveIndex();
    const bool accepted = g_state->shellExplorer.Navigate(target, location,
        target != g_state->explorer || unchangedSelection, &reusedCurrent);
    g_state->navigating = false;
    ControlPanelTrace(L"NavigateTabLocation submitted target=%p control=%d accepted=%d reused=%d", target, controlPanel, accepted, reusedCurrent);
    if (!accepted) {
        g_state->navigationTarget = previousTarget;
        g_state->navigationStarted = previousStarted;
        g_state->pendingHostSwitch = previousSwitch;
    } else {
        // Navigate verified the live, idle browser already has this location.
        // Do not wait for a second location query before revealing that view.
        if (!deferHostPresentation && reusedCurrent && g_state->pendingHostSwitch == target && SwitchExplorerHost(target))
            g_state->pendingHostSwitch = nullptr;
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    }
    return accepted;
}

bool TryAbsorbControlPanelExplorer(HWND candidate) {
    if (!g_state || candidate == nullptr || candidate == g_state->pendingSource || candidate == g_state->explorer ||
        candidate == g_state->normalExplorer || candidate == g_state->controlPanelExplorer || !IsExplorer(candidate)) return false;
    TitleText hostLocationOwner;
    std::wstring_view hostLocation;
    TitleText candidateLocationOwner;
    std::wstring_view candidateLocation;
    const bool hostReady = ReadLocation(g_state->explorer, hostLocationOwner, hostLocation);
    // A just-created host can report no location until Shell registration ends.
    // During an explicit host launch, retry that transient result as quickly as
    // navigation arrival; ordinary unsolicited candidates keep the idle cache.
    const ULONGLONG now = GetTickCount64();
    const bool launchingHost =
        (!g_state->openingControlPanel.empty() && now - g_state->openingControlPanelStarted < kHostLaunchTimeoutMs) ||
        (!g_state->openingNormal.empty() && now - g_state->openingNormalStarted < kHostLaunchTimeoutMs);
    // New desktop windows use origin-gated add-or-select absorption, including applets.
    // Requested internal hosts still use the host-switch path below.
    if (!launchingHost && !g_state->initialHostDiscovery && IsNewExplorerWindow(candidate)) return false;
    const bool candidateReady = ReadLocation(candidate, candidateLocationOwner, candidateLocation, launchingHost ? 50 : 250);
    if (!hostReady || !candidateReady) {
        if (g_state->controlPanelCandidate != candidate) {
            g_state->controlPanelCandidate = candidate;
            g_state->controlPanelCandidateStarted = GetTickCount64();
        }
        return false;
    }
    if (g_state->controlPanelCandidate != candidate) {
        g_state->controlPanelCandidate = candidate;
        g_state->controlPanelCandidateStarted = GetTickCount64();
    }
    for (auto it = g_state->cancelledHostLaunches.begin(); it != g_state->cancelledHostLaunches.end();) {
        if (GetTickCount64() >= it->second) it = g_state->cancelledHostLaunches.erase(it);
        else {
            const auto same = SameLocation(candidateLocation, it->first);
            if (!same) return false;
            if (*same) { g_state->controlPanelCandidate = nullptr; return false; }
            ++it;
        }
    }
    const auto normal = !g_state->openingNormal.empty() && GetTickCount64() - g_state->openingNormalStarted < kHostLaunchTimeoutMs
        ? SameLocation(candidateLocation, g_state->openingNormal) : std::optional<bool>(false);
    if (!normal) return false;
    if (*normal) {
        g_state->controlPanelCandidate = nullptr;
        if (!SwitchExplorerHost(candidate)) return false;
        g_state->normalExplorer = candidate;
        g_state->initializingNormalHosts.erase(candidate);
        ForgetDesktopCandidateParking(candidate);
        RememberExplorerHosts();
        g_state->openingNormal.clear();
        g_state->navigationStarted = GetTickCount64();
        return true;
    }
    const auto child = IsControlPanelChildLocation(candidateLocation);
    if (!child) { g_state->controlPanelCandidate = candidate; return false; }
    if (!IsControlPanelRootLocation(candidateLocation) && !*child) {
        g_state->controlPanelCandidate = nullptr; return false;
    }
    const auto requestedLocation = !g_state->openingControlPanel.empty() && GetTickCount64() - g_state->openingControlPanelStarted < kHostLaunchTimeoutMs
        ? SameLocation(candidateLocation, g_state->openingControlPanel) : std::optional<bool>(false);
    if (!requestedLocation) return false;
    const bool requested = *requestedLocation;
    g_state->controlPanelCandidate = nullptr;
    if (!requested && (candidate == g_state->desktopCandidate || IsControlPanelRootLocation(candidateLocation))) {
        ControlPanelTrace(L"ControlPanelCandidate deferred candidate=%p root=%d desktopQueued=%d desktopTokenActive=%d",
            candidate, IsControlPanelRootLocation(candidateLocation), candidate == g_state->desktopCandidate,
            GetTickCount64() < g_state->desktopLaunchTokenUntil);
        return false;
    }
    // Absorption may itself launch this host. Only its requested destination may
    // proceed while the source window is waiting for arrival confirmation.
    if ((g_state->pendingTabs || g_state->pendingSource) && !requested) return false;
    if (!requested && (!IsNewExplorerWindow(candidate) || !IsControlPanelRootLocation(hostLocation))) return false;
    ControlPanelTrace(L"TryAbsorbControlPanel host=%p hostLocation=%s candidate=%p candidateLocation=%s", g_state->explorer, native_tabbar::DiagnosticLocation(hostLocation), candidate, native_tabbar::DiagnosticLocation(candidateLocation));
    // Detach protection prevents automatic reabsorption, not an explicitly requested host.
    if (!requested && GetTickCount64() < g_state->detachedDragTokenUntil && !g_state->detachedDragLocation.empty()) {
        const auto detached = SameLocation(candidateLocation, g_state->detachedDragLocation);
        if (!detached) { g_state->controlPanelCandidate = candidate; return false; }
        if (*detached) return false;
    }

    // Moving the applet back into the modern Explorer destroys its native tab
    // frame. Keep that frame and use the applet's existing window for this tab.
    if (!IsWindow(g_state->normalExplorer) && g_state->explorer != g_state->controlPanelExplorer)
            g_state->normalExplorer = g_state->explorer;
    if (requested && !g_state->controlPanelRestoreTarget.empty()) {
        // Seed the actual Back destination in the hidden classic frame, then
        // navigate to the saved tab. Only reveal it after final arrival.
        const auto destination = g_state->controlPanelRestoreTarget;
        g_state->controlPanelExplorer = candidate;
        g_state->controlPanelRestoreTarget.clear();
        g_state->openingControlPanel.clear();
        g_state->navigationStarted = GetTickCount64();
        ForgetDesktopCandidateParking(candidate);
        return NavigateTabLocation(destination);
    }
    if (!AdoptControlPanelHost(candidate)) return false;
    g_state->openingControlPanel.clear();
    if (requested) g_state->navigationStarted = GetTickCount64();
    ForgetDesktopCandidateParking(candidate);
    // Tab changes, closes and absorption own the logical state until confirmation.
    if (!g_state->pendingTabs && !g_state->pendingSource && g_state->pendingCloseIndex == static_cast<size_t>(-1)) {
        g_state->tabState.UpdateActiveLocation(candidateLocation, !requested);
        SaveTabs();
    }
    g_state->explorerLocation = candidateLocationOwner;
    InvalidateRect(g_state->tabBar, nullptr, FALSE);
    PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    return true;
}

std::optional<bool> SameLocation(std::wstring_view a, std::wstring_view b) {
    const int result = g_state->shellExplorer.CompareLocations(a, b);
    if (result == 0) return std::nullopt;
    return result > 0;
}
