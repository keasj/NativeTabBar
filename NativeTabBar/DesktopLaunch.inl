// Only desktop launches reuse an existing logical tab. A pending comparison
// must not commit a duplicate; prioritize the active match, then the leftmost.
enum class DesktopLocationResult { Pending, Unchanged, Changed, Rejected };

DesktopLocationResult UpdateDesktopLocation(native_tabbar::TabState& tabs, std::wstring_view path) {
    const auto current = tabs.Paths()[tabs.ActiveIndex()];
    if (current.size() == path.size() && native_tabbar::EqualWideTextIgnoreAsciiCase(current.data(), path.data(), path.size()))
        return DesktopLocationResult::Unchanged;
    return tabs.UpdateObservedLocation(path) ? DesktopLocationResult::Changed : DesktopLocationResult::Rejected;
}

DesktopLocationResult AddOrActivateDesktopLocation(native_tabbar::TabState& tabs, std::wstring_view path) {
    const auto& paths = tabs.Paths();
    auto& search = g_state->desktopSearch;
    if (search.target != path || search.active != tabs.ActiveIndex() || search.paths != paths ||
        GetTickCount64() - search.started >= 30000) {
        search = {};
        if (!search.target.Assign(path)) return DesktopLocationResult::Rejected;
        search.paths = paths; search.active = tabs.ActiveIndex();
        search.started = GetTickCount64();
    }
    if (!search.activeChecked && tabs.ActiveIndex() < paths.size()) {
        const auto same = SameLocation(paths[tabs.ActiveIndex()], path);
        if (!same) return DesktopLocationResult::Pending;
        search.activeChecked = true;
        if (*same) {
            search = {};
            return UpdateDesktopLocation(tabs, path);
        }
    }
    // One bounded helper request compares the list without paying process
    // startup for every preceding non-match. Preserve active-first/leftmost order.
    std::array<std::wstring_view, native_tabbar::TabState::kMaximumTabs> candidates;
    size_t count = 0;
    for (size_t i = 0; i < paths.size(); ++i) if (i != tabs.ActiveIndex()) candidates[count++] = paths[i];
    TitleText matches;
    const int batch = g_state->shellExplorer.CompareLocationBatch(candidates.data(), count, path, matches);
    if (batch == 0) return DesktopLocationResult::Pending;
    if (batch > 0) search.next = 0;
    size_t candidate = 0;
    for (; search.next < paths.size(); ++search.next) {
        const size_t index = search.next;
        if (index == tabs.ActiveIndex()) continue;
        // Oversized/failed batches retain the former bounded pair-query path.
        // Its progress and the absorption timeout remain unchanged.
        const auto same = batch > 0 ? std::optional<bool>(matches.View()[candidate++] == L'1') : SameLocation(paths[index], path);
        if (!same) return DesktopLocationResult::Pending;
        if (*same) {
            search = {};
            const size_t previous = tabs.ActiveIndex();
            tabs.SetActiveIndex(index);
            if (UpdateDesktopLocation(tabs, path) == DesktopLocationResult::Rejected) {
                tabs.SetActiveIndex(previous);
                return DesktopLocationResult::Rejected;
            }
            return DesktopLocationResult::Changed;
        }
    }
    search = {};
    return tabs.AddObservedLocation(path) ? DesktopLocationResult::Changed : DesktopLocationResult::Rejected;
}

void TraceExplorerFrame(const wchar_t* phase, HWND hwnd) {
    if (!native_tabbar::DiagnosticsEnabled()) return;
    RECT rect{};
    RECT frame{};
    const BOOL rectKnown = GetWindowRect(hwnd, &rect);
    const BOOL visible = IsWindowVisible(hwnd);
    const BOOL iconic = IsIconic(hwnd);
    // DWM bounds are observation only, not proof of a presented frame.
    const HRESULT frameResult = visible && !iconic
        ? DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame)) : E_PENDING;
    COLORREF colorKey = 0; BYTE alpha = 255; DWORD alphaFlags = 0;
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const BOOL alphaKnown = GetLayeredWindowAttributes(hwnd, &colorKey, &alpha, &alphaFlags);
    ControlPanelTrace(L"ExplorerFrame phase=%s hwnd=%p visible=%d iconic=%d rectKnown=%d rect=%ld,%ld,%ld,%ld frameResult=0x%08lX frame=%ld,%ld,%ld,%ld parked=%d layered=%d alphaKnown=%d alpha=%u alphaFlags=%lu",
        phase, hwnd, visible, iconic, rectKnown, rect.left, rect.top, rect.right, rect.bottom,
        static_cast<unsigned long>(frameResult), frame.left, frame.top, frame.right, frame.bottom,
        g_state && g_state->parkedCandidates.find(hwnd) != g_state->parkedCandidates.end(),
        (style & WS_EX_LAYERED) != 0, alphaKnown != FALSE, static_cast<unsigned>(alpha), alphaFlags);
}

bool ForgetDesktopCandidateParking(HWND hwnd) {
    if (g_state->parkedCandidateLayered.count(hwnd)) {
        if (IsWindow(hwnd)) {
            const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            SetLastError(ERROR_SUCCESS);
            if (!SetWindowLongPtrW(hwnd, GWL_EXSTYLE, style & ~WS_EX_LAYERED) && GetLastError()) {
                native_tabbar::DiagnosticEvent(L"candidate-transparency-restore", GetLastError());
                auto parked = g_state->parkedCandidates.find(hwnd);
                if (parked != g_state->parkedCandidates.end()) parked->second.retry = true;
                return false;
            }
            RedrawWindow(hwnd, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
        }
        g_state->parkedCandidateLayered.erase(hwnd);
    }
    if (g_state->parkedCandidateTransitions.erase(hwnd) && IsWindow(hwnd)) {
        const BOOL disabled = FALSE;
        const HRESULT result = DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED,
            &disabled, sizeof(disabled));
        if (FAILED(result)) native_tabbar::DiagnosticEvent(L"candidate-transition-restore", result);
    }
    g_state->parkedCandidates.erase(hwnd);
    g_state->parkedCandidateShown.erase(hwnd);
    return true;
}

void ParkDesktopCandidate(HWND hwnd) {
    if (!g_state || !IsWindow(hwnd)) return;
    if (g_state->parkedCandidates.find(hwnd) != g_state->parkedCandidates.end()) return;
    // WinEvent CREATE/SHOW can arrive after Explorer has become visible. Move
    // the candidate outside the virtual desktop before it can paint in its
    // saved position before switching the host.
    RECT originalRect{};
    // Without a recovery position, leave the source visible.
    if (!GetWindowRect(hwnd, &originalRect)) return;
    TraceExplorerFrame(L"park-before", hwnd);
    auto original = g_state->parkedCandidates.GetOrAdd(hwnd);
    if (!original) return;
    original->original = originalRect;
    if (IsWindowVisible(hwnd) && !g_state->parkedCandidateShown.insert(hwnd)) {
        g_state->parkedCandidates.erase(hwnd);
        return;
    }
    // Disable transitions before changing styles: Explorer can SHOW while
    // SetWindowLongPtr is still running on its owner thread.
    // Keep that transition disabled until the source is closed, adopted or restored.
    const BOOL disabled = TRUE;
    const HRESULT transitionResult = g_state->parkedCandidateTransitions.insert(hwnd)
        ? DwmSetWindowAttribute(hwnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled)) : E_OUTOFMEMORY;
    if (FAILED(transitionResult)) g_state->parkedCandidateTransitions.erase(hwnd);
    ControlPanelTrace(L"ParkCandidateTransitions hwnd=%p result=0x%08lX", hwnd,
        static_cast<unsigned long>(transitionResult));
    // Explorer may SHOW at its saved position before the asynchronous move is
    // processed. Suppress that frame until this source is closed or restored.
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (!(style & WS_EX_LAYERED) && g_state->parkedCandidateLayered.insert(hwnd)) {
        SetLastError(ERROR_SUCCESS);
        if (SetWindowLongPtrW(hwnd, GWL_EXSTYLE, style | WS_EX_LAYERED) || !GetLastError()) {
            if (!SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA))
                native_tabbar::DiagnosticEvent(L"candidate-transparency-set", GetLastError());
        } else {
            native_tabbar::DiagnosticEvent(L"candidate-transparency-style", GetLastError());
            g_state->parkedCandidateLayered.erase(hwnd);
        }
    }
    // Do not stall WinEvent delivery while another Explorer thread initializes.
    // A slow source must not delay parking the next desktop launch.
    if (!SetWindowPos(hwnd, nullptr, kHiddenWindowCoordinate, kHiddenWindowCoordinate, 0, 0,
            SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS)) {
        ShowWindow(hwnd, SW_HIDE);
    }
    TraceExplorerFrame(L"park-after", hwnd);
}

bool IsInternalExplorerHost(HWND window) {
    return window && (window == g_state->explorer || window == g_state->normalExplorer ||
        window == g_state->controlPanelExplorer);
}

// Preserve each desktop launch while a previous source is still being absorbed.
// CREATE/SHOW/FOREGROUND for the same window must not reorder or restart its deadline.
void QueueDesktopCandidate(HWND hwnd) {
    if (g_state && g_state->shownOutsideDesktopLaunch.count(hwnd)) return;
    if (!g_state || hwnd == g_state->pendingSource || hwnd == g_state->desktopCandidate ||
        IsInternalExplorerHost(hwnd)) return;
    for (const auto& candidate : g_state->desktopCandidates) if (candidate.first == hwnd) return;
    if (!g_state->desktopCandidate) {
        g_state->desktopCandidate = hwnd;
        g_state->desktopCandidateStarted = GetTickCount64();
    } else {
        if (!g_state->desktopCandidates.push_back({hwnd, GetTickCount64()}).slot) return;
    }
    ParkDesktopCandidate(hwnd);
}

void RestoreDesktopCandidate(HWND hwnd) {
    if (!g_state) return;
    if (!IsWindow(hwnd)) {
        ForgetDesktopCandidateParking(hwnd);
        return;
    }
    auto parked = g_state->parkedCandidates.find(hwnd);
    if (parked == g_state->parkedCandidates.end()) {
        ForgetDesktopCandidateParking(hwnd);
        return;
    }
    const RECT original = parked->second.original;
    if (!SetWindowPos(hwnd, nullptr, original.left, original.top, 0, 0,
        SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER)) {
        auto entry = g_state->parkedCandidates.find(hwnd);
        if (entry != g_state->parkedCandidates.end()) entry->second.retry = true;
        return;
    }
    const bool shown = IsWindowVisible(hwnd) || g_state->parkedCandidateShown.count(hwnd);
    if (!ForgetDesktopCandidateParking(hwnd)) return;
    // A pre-created Explorer that never showed must remain hidden on timeout.
    if (shown) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    ControlPanelTrace(L"RestoreDesktopCandidate hwnd=%p shown=%d", hwnd, shown);
}

void RetryDesktopCandidateRestores() {
    for (auto it = g_state->parkedCandidates.begin(); it != g_state->parkedCandidates.end();) {
        auto entry = it++;
        if (!entry->second.retry) continue;
        HWND hwnd = entry->first;
        if (hwnd == g_state->explorer || hwnd == g_state->normalExplorer || hwnd == g_state->controlPanelExplorer)
            ForgetDesktopCandidateParking(hwnd);
        else RestoreDesktopCandidate(hwnd);
    }
}

void RestoreAllDesktopCandidates() {
    g_state->desktopCandidates.clear();
    // A persistent OS failure must not make shutdown loop forever.
    for (auto it = g_state->parkedCandidates.begin(); it != g_state->parkedCandidates.end();) {
        HWND hwnd = (it++)->first;
        RestoreDesktopCandidate(hwnd);
    }
}

void PrepareNormalHost(HWND window) {
    // Keep WS_VISIBLE initialization without presenting the unfinished frame.
    ParkDesktopCandidate(window);
    if (g_state->parkedCandidates.count(window) && !g_state->initializingNormalHosts.insert(window))
        RestoreDesktopCandidate(window);
}

void RestoreInitializingNormalHosts() {
    for (HWND window : g_state->initializingNormalHosts) RestoreDesktopCandidate(window);
    g_state->initializingNormalHosts.clear();
}

bool CompletePendingTabClose() {
    if (g_state->pendingCloseIndex != static_cast<size_t>(-1)) TraceTabTransition(L"close-arrived");
    if (g_state->pendingCloseIndex != static_cast<size_t>(-1) &&
        g_state->pendingCloseIndex >= g_state->tabState.Paths().size()) return false;
    if (g_state->pendingCloseIndex != static_cast<size_t>(-1) &&
        g_state->pendingCloseIndex < g_state->tabState.Paths().size()) {
        if (g_state->tabState.Paths() != g_state->pendingClosePaths ||
            g_state->tabState.ActiveIndex() != g_state->pendingCloseIndex) return false;
        const size_t destinationIndex = min(g_state->pendingCloseIndex, g_state->tabState.Paths().size() - 2);
        if (!g_state->tabState.RemoveAt(g_state->pendingCloseIndex)) return false;
        if (g_state->tabState.Paths().empty()) g_state->tabState.AddOrActivate(g_state->pendingCloseDestination);
        else g_state->tabState.SetActiveIndex(destinationIndex);
        SaveTabs();
        ReleaseUnusedControlPanelHost();
        TraceTabTransition(L"close-committed");
    }
    return true;
}

void CloseOrphanedNormalHost() {
    if (!g_state || !g_state->explorer || IsWindow(g_state->explorer) ||
        g_state->explorer != g_state->controlPanelExplorer) return;
    HWND normal = g_state->normalExplorer;
    if (IsWindow(normal) && !IsWindowVisible(normal)) {
        // Do not leave Home available for Shell to show before the next restore.
        PostMessageW(normal, WM_CLOSE, 0, 0);
        ControlPanelTrace(L"CloseOrphanedNormalHost host=%p", normal);
        g_state->normalExplorer = nullptr;
    }
}

void PresentExplorerWindow(HWND destination, HWND source, bool alreadyRaised = false) {
    // A desktop open or absorption is an explicit open request. A background process can be
    // denied foreground activation, so also raise the destination normally.
    // HWND_TOP does not make it permanently topmost over other applications.
    ControlPanelTrace(L"OpenPresentation begin host=%p foreground=%p iconic=%d visible=%d",
        destination, GetForegroundWindow(), IsIconic(destination), IsWindowVisible(destination));
    if (IsIconic(destination)) ShowWindow(destination, SW_RESTORE);
    const BOOL raised = alreadyRaised || SetWindowPos(destination, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    // Attach before the first activation request. A rejected
    // preliminary request can flash the taskbar even if a later retry succeeds.
    // The caller selects the permitted foreground source for this presentation.
    const DWORD currentThread = GetCurrentThreadId();
    const DWORD sourceThread = source && GetForegroundWindow() == source
        ? GetWindowThreadProcessId(source, nullptr) : 0;
    const BOOL attached = sourceThread && sourceThread != currentThread &&
        AttachThreadInput(currentThread, sourceThread, TRUE);
    const DWORD destinationThread = GetWindowThreadProcessId(destination, nullptr);
    const BOOL destinationAttached = destinationThread && destinationThread != currentThread &&
        destinationThread != sourceThread && AttachThreadInput(currentThread, destinationThread, TRUE);
    ControlPanelTrace(L"OpenPresentation threads current=%lu source=%lu destination=%lu sourceAttached=%d destinationAttached=%d",
        currentThread, sourceThread, destinationThread, attached, destinationAttached);
    BOOL activated = FALSE;
    const HWND beforeActivation = GetForegroundWindow();
    const bool requested = !attached || beforeActivation == source || beforeActivation == destination;
    if (requested) activated = SetForegroundWindow(destination);
    ControlPanelTrace(L"OpenPresentation activation requested=%d before=%p result=%d after=%p",
        requested, beforeActivation, activated, GetForegroundWindow());
    if (destinationAttached) AttachThreadInput(currentThread, destinationThread, FALSE);
    if (attached) {
        const BOOL detached = AttachThreadInput(currentThread, sourceThread, FALSE);
        ControlPanelTrace(L"OpenPresentation transfer activated=%d detached=%d", activated, detached);
    }
    // Joining and separating input queues can restore the source's Z-order
    // even when the destination is already reported as the foreground window.
    // Finalize stacking only after both queues have been detached.
    SetWindowPos(destination, HWND_TOP, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ControlPanelTrace(L"OpenPresentation end host=%p raised=%d activated=%d foreground=%p above=%p",
        destination, raised, activated, GetForegroundWindow(), GetWindow(destination, GW_HWNDPREV));
}

void PresentOpenedExplorer(HWND source = nullptr) {
    PresentExplorerWindow(g_state->explorer, source);
}

void PresentDetachedExplorer() {
    bool launchFailed = false;
    if (g_state->detachedLaunch.valid() && g_state->detachedLaunch.ready())
        launchFailed = !g_state->detachedLaunch.take();
    if (!g_state->detachedPresentationPending && !launchFailed) return;
    if (launchFailed || g_state->closeAfterFileJobs || GetTickCount64() >= g_state->detachedDragTokenUntil) {
        g_state->detachedPresentationPending = false;
        g_state->detachedPresentedWindow = nullptr;
        g_state->detachedExistingWindows.clear();
        g_state->detachedSourceIndex = static_cast<size_t>(-1);
        g_state->detachedSourcePaths.clear();
        if (launchFailed) {
            g_state->detachedDragLocation.clear();
            g_state->detachedDragTokenUntil = 0;
            if (!g_state->closeAfterFileJobs) ReportIndependentLaunchFailure(g_state->tabBar);
        }
        return;
    }
    // Match a new Explorer frame only after the launch has reported success.
    if (g_state->detachedLaunch.valid()) return;
    CheckedList<HWND> windows;
    if (!ExplorerWindows(windows)) return;
    for (HWND window : windows) {
        if (window == g_state->explorer || window == g_state->normalExplorer ||
            window == g_state->controlPanelExplorer || !IsWindowVisible(window) ||
            std::find(g_state->detachedExistingWindows.begin(), g_state->detachedExistingWindows.end(), window) !=
                g_state->detachedExistingWindows.end()) continue;
        TitleText locationOwner;
        std::wstring_view location;
        if (!ReadLocation(window, locationOwner, location, 50)) continue;
        const auto same = SameLocation(location, g_state->detachedDragLocation);
        if (!same || !*same) continue;
        if (!IsWindow(g_state->detachedPresentedWindow)) {
            g_state->detachedPresentedWindow = window;
            PresentExplorerWindow(window, GetForegroundWindow());
        }
        if (g_state->pendingTabs || g_state->pendingSource || g_state->pendingHostSwitch || !g_state->navigationTarget.empty() ||
            g_state->pendingCloseIndex != static_cast<size_t>(-1) || g_state->navigating) return;
        if (g_state->detachedSourceIndex != static_cast<size_t>(-1)) {
            const size_t source = g_state->detachedSourceIndex;
            const bool unchanged = g_state->detachedSourcePaths == g_state->tabState.Paths();
            // Consume before closing: saving may dispatch nested window messages.
            g_state->detachedSourceIndex = static_cast<size_t>(-1);
            g_state->detachedSourcePaths.clear();
            if (unchanged && CloseTab(source, true) &&
                (g_state->pendingTabs || g_state->pendingCloseIndex != static_cast<size_t>(-1))) return;
        }
        // Source close may have activated another host in the meantime.
        if (GetForegroundWindow() != window) PresentExplorerWindow(window, GetForegroundWindow());
        g_state->detachedPresentationPending = false;
        g_state->detachedPresentedWindow = nullptr;
        g_state->detachedExistingWindows.clear();
        return;
    }
}
