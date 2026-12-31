int CheckDesktopCandidateTarget(HWND window, std::wstring_view location) {
    if (g_state->desktopEligibleWindow == window && g_state->desktopEligibleLocation == location) return 1;
    g_state->desktopEligibleWindow = nullptr;
    g_state->desktopEligibleLocation.clear();
    const int eligible = g_state->shellExplorer.CheckDesktopTarget(window, location);
    if (eligible > 0) {
        if (g_state->desktopEligibleLocation.Assign(location)) g_state->desktopEligibleWindow = window;
    }
    return eligible;
}

void ClearPendingAbsorptionSource() {
    if (g_state->absorptionSave) g_state->absorptionSave->cancelled = true;
    g_state->pendingSource = nullptr;
    g_state->pendingSelectedItems = {};
    g_state->pendingSelectionKnown = false;
    g_state->pendingReuseExisting = false;
    g_state->pendingSourceWasDesktopCandidate = false;
}

void CancelPendingAbsorption() {
    if (IsWindow(g_state->pendingSource)) {
        if (g_state->pendingSourceWasDesktopCandidate) RestoreDesktopCandidate(g_state->pendingSource);
        else ShowWindow(g_state->pendingSource, SW_SHOW);
    }
    ClearPendingAbsorptionSource();
    g_state->pendingHostSwitch = nullptr;
    g_state->pendingLocation.clear();
    // The host may already have navigated. Keep the existing logical tab
    // at its original location when the source could not be absorbed.
    const auto& paths = g_state->tabState.Paths();
    if (IsWindow(g_state->explorer) && !paths.empty())
        NavigateTabLocation(paths[g_state->tabState.ActiveIndex()]);
}

enum class AbsorptionReadiness { Waiting, Cancel, Ready };

struct AbsorptionProposal {
    native_tabbar::TabState tabs;
    TitleText arrivedOwner;
    std::wstring_view arrived;
    HWND source = nullptr;
    HWND destination = nullptr;
};

AbsorptionReadiness PollAbsorption(AbsorptionProposal& proposal) {
    auto& proposed = proposal.tabs;
    const auto desktopResult = g_state->pendingReuseExisting
        ? AddOrActivateDesktopLocation(proposed, g_state->pendingLocation) : DesktopLocationResult::Unchanged;
    if (desktopResult == DesktopLocationResult::Rejected) return AbsorptionReadiness::Cancel;
    TitleText sourceOwner;
    std::wstring_view source;
    proposal.source = g_state->pendingSource;
    proposal.destination = g_state->pendingHostSwitch ? g_state->pendingHostSwitch : g_state->explorer;
    if (!IsWindow(proposal.destination)) return AbsorptionReadiness::Cancel;
    // Start both queries on each pass so neither window waits for the other.
    const bool hostReady = ReadLocation(proposal.destination, proposal.arrivedOwner, proposal.arrived, 50);
    const bool sourceReady = ReadLocation(proposal.source, sourceOwner, source, 50);
    if (!hostReady || !sourceReady) return AbsorptionReadiness::Waiting;
    const auto sameSource = SameLocation(source, g_state->pendingLocation);
    if (!sameSource) return AbsorptionReadiness::Waiting;
    if (!*sameSource) return AbsorptionReadiness::Cancel;
    const auto sameDestination = SameLocation(proposal.arrived, g_state->pendingLocation);
    if (!sameDestination || !*sameDestination) return AbsorptionReadiness::Waiting;
    if (g_state->pendingReuseExisting) {
        if (desktopResult == DesktopLocationResult::Pending) return AbsorptionReadiness::Waiting;
        if (UpdateDesktopLocation(proposed, proposal.arrived) == DesktopLocationResult::Rejected)
            return AbsorptionReadiness::Cancel;
    } else if (!proposed.AddObservedLocation(proposal.arrived)) {
        return AbsorptionReadiness::Cancel;
    }
    if (g_state->pendingSelectionKnown) {
        const int selection = g_state->shellExplorer.PollPackedSelection(proposal.destination, g_state->pendingSelectedItems.View());
        if (selection == 0) return AbsorptionReadiness::Waiting;
        if (selection < 0) return AbsorptionReadiness::Cancel;
    }
    return AbsorptionReadiness::Ready;
}

void RefreshAbsorptionCandidates() {
    if (g_state->desktopEligibleWindow != g_state->desktopCandidate || !g_state->desktopCandidate) {
        g_state->desktopEligibleWindow = nullptr;
        g_state->desktopEligibleLocation.clear();
    }
    // A queued candidate can become an internal host during a tab switch.
    // Never navigate to, reveal, or close that host as an absorption source.
    if (IsInternalExplorerHost(g_state->desktopCandidate)) {
        ForgetDesktopCandidateParking(g_state->desktopCandidate);
        g_state->desktopCandidate = nullptr;
    }
    while (!g_state->desktopCandidate && !g_state->desktopCandidates.empty()) {
        const auto candidate = g_state->desktopCandidates.front();
        g_state->desktopCandidates.pop_front();
        if (!IsWindow(candidate.first) || IsInternalExplorerHost(candidate.first)) {
            ForgetDesktopCandidateParking(candidate.first);
            continue;
        }
        g_state->desktopCandidate = candidate.first;
        g_state->desktopCandidateStarted = candidate.second;
    }
    if (IsInternalExplorerHost(g_state->absorbCandidate)) g_state->absorbCandidate = nullptr;
    if (IsInternalExplorerHost(g_state->pendingSource)) {
        // A separate tab switch may still need pendingHostSwitch.
        ClearPendingAbsorptionSource();
        g_state->pendingLocation.clear();
    }
}

void RotateDesktopCandidate() {
    // A hidden pre-created Explorer may remain unregistered for the
    // entire deadline. Let later desktop launches make progress.
    if (!g_state->desktopCandidates.push_back({g_state->desktopCandidate, g_state->desktopCandidateStarted}).slot) return;
    const auto next = g_state->desktopCandidates.front();
    g_state->desktopCandidates.pop_front();
    g_state->desktopCandidate = next.first;
    g_state->desktopCandidateStarted = next.second;
}

enum class DesktopCandidateAction { Wait, Rotate, Restore, KeepIndependent, Absorb };

DesktopCandidateAction EvaluateDesktopCandidate() {
    TitleText owner;
    std::wstring_view location;
    const bool ready = ReadLocation(g_state->desktopCandidate, owner, location, 50);
    if ((!ready || location.empty()) && !g_state->desktopCandidates.empty()) return DesktopCandidateAction::Rotate;

    // A cancelled internal launch may arrive late through the same events.
    if (ready) {
        for (const auto& cancelled : g_state->cancelledHostLaunches) {
            if (GetTickCount64() >= cancelled.second) continue;
            const auto same = SameLocation(location, cancelled.first);
            if (!same) return DesktopCandidateAction::Wait;
            if (*same) return DesktopCandidateAction::Restore;
        }
        if (GetTickCount64() < g_state->detachedDragTokenUntil) {
            const auto detached = SameLocation(location, g_state->detachedDragLocation);
            if (!detached) return DesktopCandidateAction::Wait;
            if (*detached) return DesktopCandidateAction::KeepIndependent;
        }
    }
    if (location.empty()) return DesktopCandidateAction::Wait;
    // A new window may expose Home before its requested folder.
    if ((native_tabbar::EqualWideTextIgnoreAsciiCase(location.data(), L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}") ||
         native_tabbar::EqualWideTextIgnoreAsciiCase(location.data(), L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}")) &&
        GetTickCount64() - g_state->desktopCandidateStarted < 3000) return DesktopCandidateAction::Wait;
    const int eligible = CheckDesktopCandidateTarget(g_state->desktopCandidate, location);
    if (eligible < 0) return DesktopCandidateAction::Restore;
    return eligible > 0 ? DesktopCandidateAction::Absorb : DesktopCandidateAction::Wait;
}

void CommitAbsorption(AbsorptionProposal& proposal) {
    if (!StartTabSave(proposal.tabs)) {
        CancelPendingAbsorption();
        ReportTabSave(false, false, 0, false);
        return;
    }
    g_state->absorptionSave.emplace(State::AbsorptionSave{
        proposal.source, proposal.destination, g_state->explorer, proposal.arrivedOwner});
    // The final close decision must observe both windows again after the write.
    g_state->shellExplorer.InvalidateLocation(proposal.source);
    g_state->shellExplorer.InvalidateLocation(proposal.destination);
}

std::optional<bool> ConfirmSavedAbsorption() {
    const auto& save = *g_state->absorptionSave;
    if (save.cancelled || save.source != g_state->pendingSource ||
        g_state->explorer != save.host || IsInternalExplorerHost(save.source) ||
        !IsWindow(save.source) || !IsWindow(save.destination) ||
        save.destination != (g_state->pendingHostSwitch ? g_state->pendingHostSwitch : g_state->explorer) ||
        GetTickCount64() - g_state->pendingStarted > 5000) return false;
    TitleText sourceOwner, destinationOwner;
    std::wstring_view sourceLocation, destinationLocation;
    const bool sourceReady = ReadLocation(save.source, sourceOwner, sourceLocation, 50);
    const bool destinationReady = ReadLocation(save.destination, destinationOwner, destinationLocation, 50);
    if (!sourceReady || !destinationReady) return std::nullopt;
    const auto source = SameLocation(sourceLocation, g_state->pendingLocation);
    const auto destination = SameLocation(destinationLocation, save.arrived.View());
    if (!source || !destination) return std::nullopt;
    return *source && *destination;
}

void FinishAbsorptionSave(State::TabSave& result, bool allowClose) {
    const auto save = *g_state->absorptionSave;
    g_state->absorptionSave.reset();
    const HWND sourceWindow = save.source;
    const HWND destination = save.destination;
    const auto arrived = save.arrived.View();
    const bool current = !save.cancelled && g_state->pendingSource == sourceWindow;
    const bool confirmed = result.saved && allowClose && current;
    if (!confirmed || (destination != save.host && !SwitchExplorerHost(destination))) {
        // Retain current edits, but carry forward the generation the worker actually wrote.
        result.snapshot->RollbackTo(std::move(g_state->tabState));
        g_state->tabState = std::move(*result.snapshot);
        if (result.saved) g_state->tabState.MarkSavePending();
        if (current && !IsInternalExplorerHost(sourceWindow)) CancelPendingAbsorption();
        else if (current) ClearPendingAbsorptionSource();
        return;
    }
    g_state->tabState = std::move(*result.snapshot);
    g_state->saveWarningShown = false;
    if (destination != save.host) {
        g_state->pendingHostSwitch = nullptr;
        InvalidateRect(g_state->tabBar, nullptr, FALSE);
        UpdateWindow(g_state->tabBar);
    }
    // Consume only same-host reuse, preserving acceptance of later windows.
    if (g_state->pendingSourceWasDesktopCandidate) g_state->desktopReuseTokenUntil = 0;
    ClearPendingAbsorptionSource();
    ControlPanelTrace(L"ProcessPendingAbsorption closingSource=%p host=%p location=%s", sourceWindow, g_state->explorer, native_tabbar::DiagnosticLocation(arrived));
    PresentOpenedExplorer(sourceWindow);
    DWORD sourceProcess = 0;
    const DWORD sourceThread = GetWindowThreadProcessId(sourceWindow, &sourceProcess);
    const BOOL closePosted = PostMessageW(sourceWindow, WM_CLOSE, 0, 0);
    const DWORD closeError = closePosted ? ERROR_SUCCESS : GetLastError();
    ControlPanelTrace(L"ProcessPendingAbsorption close-post source=%p pid=%lu tid=%lu posted=%d error=%lu",
        sourceWindow, sourceProcess, sourceThread, closePosted, closeError);
    InvalidateRect(g_state->tabBar, nullptr, FALSE);
}

void ProcessPendingAbsorption() {
    if (!g_state) return;
    if (g_state->absorptionSave) {
        PollTabSave();
        return;
    }
    RefreshAbsorptionCandidates();
    if (g_state->pendingTabs) return;
    if (g_state->absorbCandidate && !g_state->pendingSource) {
        if (!IsWindow(g_state->absorbCandidate) || GetTickCount64() - g_state->absorbCandidateStarted > 10000) {
            g_state->absorbCandidate = nullptr;
        } else if (AbsorbExplorer(g_state->absorbCandidate, false)) {
            g_state->absorbCandidate = nullptr;
        }
    }
    if (g_state->desktopCandidate && !g_state->pendingSource) {
        if (!IsWindow(g_state->desktopCandidate) || GetTickCount64() - g_state->desktopCandidateStarted > 16000) {
            if (IsWindow(g_state->desktopCandidate)) RestoreDesktopCandidate(g_state->desktopCandidate);
            g_state->desktopCandidate = nullptr;
        } else {
            switch (EvaluateDesktopCandidate()) {
            case DesktopCandidateAction::Wait:
                return;
            case DesktopCandidateAction::Rotate:
                RotateDesktopCandidate();
                return;
            case DesktopCandidateAction::KeepIndependent:
                // Preserve explicit detachment after the launch token expires.
                g_state->shownOutsideDesktopLaunch.insert(g_state->desktopCandidate);
                [[fallthrough]];
            case DesktopCandidateAction::Restore:
                RestoreDesktopCandidate(g_state->desktopCandidate);
                g_state->desktopCandidate = nullptr;
                return;
            case DesktopCandidateAction::Absorb:
                if (AbsorbExplorer(g_state->desktopCandidate, true)) g_state->desktopCandidate = nullptr;
                break;
            }
        }
    }
    if (!g_state->pendingSource) return;
    if (!IsWindow(g_state->pendingSource) || !IsWindow(g_state->explorer) || GetTickCount64() - g_state->pendingStarted > 5000) {
        CancelPendingAbsorption();
        return;
    }
    // A proposal must inherit the last committed generation before taking ownership.
    if (g_state->tabSave.valid()) return;
    // Publish the proposal only after both locations and the selection are confirmed.
    AbsorptionProposal proposal{g_state->tabState};
    switch (PollAbsorption(proposal)) {
    case AbsorptionReadiness::Waiting: return;
    case AbsorptionReadiness::Cancel: CancelPendingAbsorption(); return;
    case AbsorptionReadiness::Ready: CommitAbsorption(proposal); return;
    }
}

bool AbsorbExplorer(HWND explorer, bool reuseExisting);

bool IsCursorInAbsorbZone(HWND source) {
    if (!g_state) return false;
    POINT cursor{};
    if (!GetCursorPos(&cursor) || !CanAcceptBackgroundDrop(g_state->tabBar, source, &cursor)) return false;
    RECT client{};
    if (!GetClientRect(g_state->tabBar, &client)) return false;
    if (!ScreenToClient(g_state->tabBar, &cursor)) return false;
    const RECT zone = AbsorbZoneRect(client.right, client.bottom, GetDpiForWindow(g_state->tabBar));
    return PtInRect(&zone, cursor) != FALSE;
}
