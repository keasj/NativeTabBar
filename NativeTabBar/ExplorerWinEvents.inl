void TraceDesktopTopLevelShow(HWND hwnd, DWORD eventTime, DWORD receivedTime) {
    // Observe transient top-level frames outside CabinetWClass during a
    // desktop launch. Do not log captions, paths or unrelated idle windows.
    if (native_tabbar::DiagnosticsEnabled() && hwnd &&
        (GetTickCount64() < g_state->desktopLaunchTokenUntil || g_state->pendingSource ||
         g_state->desktopCandidate) && !(GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD)) {
        RECT rect{};
        wchar_t className[128]{};
        DWORD process = 0;
        const DWORD thread = GetWindowThreadProcessId(hwnd, &process);
        GetClassNameW(hwnd, className, ARRAYSIZE(className));
        const BOOL known = GetWindowRect(hwnd, &rect);
        ControlPanelTrace(L"DesktopTopLevelShow hwnd=%p class=%s owner=%p process=%lu thread=%lu visible=%d rectKnown=%d rect=%ld,%ld,%ld,%ld eventTime=%lu receivedTime=%lu",
            hwnd, className, GetWindow(hwnd, GW_OWNER), process, thread,
            IsWindowVisible(hwnd) ? 1 : 0, known, rect.left, rect.top, rect.right, rect.bottom,
            eventTime, receivedTime);
    }
}

void TrackExplorerWindowEvent(DWORD event, HWND hwnd) {
    if (event == EVENT_OBJECT_SHOW &&
        g_state->parkedCandidates.count(hwnd) && IsWindowVisible(hwnd))
        g_state->parkedCandidateShown.insert(hwnd);
    if (event == EVENT_OBJECT_CREATE && IsExplorer(hwnd)) {
        for (auto it = g_state->newExplorerWindows.begin(); it != g_state->newExplorerWindows.end();)
            if (!IsWindow(it->first) || GetTickCount64() - it->second >= 16000) it = g_state->newExplorerWindows.erase(it);
            else ++it;
        if (auto tick = g_state->newExplorerWindows.GetOrAdd(hwnd)) *tick = GetTickCount64();
    }
    if (event == EVENT_OBJECT_DESTROY) {
        if (g_state->replacementCandidate == hwnd) {
            g_state->replacementCandidate = nullptr;
            g_state->replacementCandidateFromDesktop = false;
        }
        g_state->newExplorerWindows.erase(hwnd);
        g_state->hiddenControlPanelCandidates.erase(hwnd);
        g_state->shownOutsideDesktopLaunch.erase(hwnd);
        g_state->initializingNormalHosts.erase(hwnd);
        auto& waiting = g_state->desktopHostsAwaitingRegistration;
        waiting.erase(std::remove(waiting.begin(), waiting.end(), hwnd), waiting.end());
        auto& queued = g_state->desktopCandidates;
        queued.erase(std::remove_if(queued.begin(), queued.end(),
            [hwnd](const auto& candidate) { return candidate.first == hwnd; }), queued.end());
        ForgetDesktopCandidateParking(hwnd);
    }
}

void TraceExplorerWinEvent(DWORD event, HWND hwnd, LONG objectId, LONG childId,
    DWORD eventThread, DWORD eventTime, DWORD receivedTime, const unsigned& callbackDepth) {
    if (native_tabbar::DiagnosticsEnabled() &&
        (event == EVENT_SYSTEM_FOREGROUND || event == EVENT_OBJECT_CREATE || event == EVENT_OBJECT_SHOW ||
         event == EVENT_OBJECT_HIDE || event == EVENT_OBJECT_DESTROY ||
         (event == EVENT_OBJECT_LOCATIONCHANGE && objectId == OBJID_WINDOW && childId == CHILDID_SELF &&
          (g_state->parkedCandidates.find(hwnd) != g_state->parkedCandidates.end() ||
           hwnd == g_state->explorer || hwnd == g_state->normalExplorer || hwnd == g_state->controlPanelExplorer))) &&
        (IsExplorer(hwnd) || hwnd == g_state->explorer || hwnd == g_state->pendingSource ||
         hwnd == g_state->normalExplorer || hwnd == g_state->controlPanelExplorer)) {
        RECT rect{};
        const BOOL rectKnown = GetWindowRect(hwnd, &rect);
        ControlPanelTrace(L"WinEvent event=%lu hwnd=%p current=%p pendingSource=%p pendingSwitch=%p visible=%d rectKnown=%d rect=%ld,%ld,%ld,%ld normal=%p control=%p closing=%d openingNormal=%d object=%ld child=%ld eventThread=%lu eventTime=%lu receivedTime=%lu ageMs=%lu depth=%u",
            static_cast<unsigned long>(event), hwnd, g_state->explorer, g_state->pendingSource,
            g_state->pendingHostSwitch, IsWindowVisible(hwnd) ? 1 : 0, rectKnown ? 1 : 0,
            rect.left, rect.top, rect.right, rect.bottom, g_state->normalExplorer, g_state->controlPanelExplorer,
            g_state->pendingCloseIndex != static_cast<size_t>(-1), !g_state->openingNormal.empty(),
            objectId, childId, eventThread, eventTime, receivedTime,
            eventTime ? receivedTime - eventTime : 0UL, callbackDepth);
        TraceExplorerFrame(L"win-event", hwnd);
        TraceWindowPlacement(L"win-event", hwnd);
    }
}

bool HandleStartupWinEvent(DWORD event, HWND hwnd, bool windowEvent) {
    if (windowEvent && g_state->pendingTabBar && GetWindow(g_state->pendingTabBar, GW_OWNER) == hwnd &&
        (event == EVENT_OBJECT_LOCATIONCHANGE || event == EVENT_OBJECT_HIDE))
        ShowPendingTabBar(hwnd);
    if (!g_state->startupState.valid()) return false;
    if (event == EVENT_SYSTEM_FOREGROUND) g_state->lastForeground = hwnd;
    if ((event == EVENT_SYSTEM_FOREGROUND || (event == EVENT_OBJECT_SHOW && windowEvent)) &&
        IsExplorer(hwnd) && IsWindowVisible(hwnd))
        ShowPendingTabBar(hwnd);
    return true;
}

void PrepareForegroundNormalHost(HWND hwnd) {
    // Modern Explorer can emit FOREGROUND while still hidden, then SHOW before
    // CREATE. Place our requested normal host before that first visible frame.
    if (IsExplorer(hwnd) && !IsWindowVisible(hwnd) &&
        IsWindow(g_state->explorer) && g_state->explorer == g_state->controlPanelExplorer &&
        hwnd != g_state->explorer && hwnd != g_state->normalExplorer &&
        !g_state->openingNormal.empty() && GetTickCount64() - g_state->openingNormalStarted < kHostLaunchTimeoutMs) {
        PrepareNormalHost(hwnd);
    }
}

bool HandleCachedHostEvent(DWORD event, HWND hwnd) {
    // Cached hosts are background windows only while the active host still exists.
    // After it closes, a reopened cached host must trigger saved-tab restoration.
    if (!IsWindow(g_state->explorer) || hwnd == g_state->explorer ||
        (hwnd != g_state->normalExplorer && hwnd != g_state->controlPanelExplorer)) return false;
    // Shell can reuse our hidden normal host for a desktop shortcut instead
    // of creating a window. It remains a host, never an absorption source.
    const ULONGLONG now = GetTickCount64();
    if (hwnd == g_state->normalExplorer && event == EVENT_SYSTEM_FOREGROUND && IsWindowVisible(hwnd) &&
        (IsDesktopLaunchForeground(g_state->lastForeground) || now < g_state->desktopLaunchTokenUntil) &&
        !g_state->pendingTabs && !g_state->pendingSource && !g_state->pendingHostSwitch &&
        g_state->pendingCloseIndex == static_cast<size_t>(-1) && g_state->navigationTarget.empty() &&
        !g_state->restoringHost && SwitchExplorerHost(hwnd)) {
        g_state->lastForeground = hwnd;
        g_state->desktopLaunchTokenUntil = now + 5000;
        g_state->desktopReuseTokenUntil = 0;
        g_state->desktopLaunchNewTab = true;
        g_state->desktopReuseCachedHost = true;
        g_state->desktopReuseOriginalLocation = g_state->normalExplorerLocation;
        g_state->desktopLaunchStarted = now;
        g_state->desktopLaunchObservedLocation.clear();
        g_state->shellExplorer.InvalidateLocation(hwnd);
        ControlPanelTrace(L"CachedNormalDesktopReuse host=%p originalKnown=%d", hwnd,
            !g_state->desktopReuseOriginalLocation.empty());
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    }
    return true;
}

void HandleExplorerForeground(HWND hwnd) {
    if (native_tabbar::DiagnosticsEnabled()) {
        wchar_t foregroundClass[64]{};
        wchar_t previousClass[64]{};
        GetClassNameW(hwnd, foregroundClass, ARRAYSIZE(foregroundClass));
        GetClassNameW(g_state->lastForeground, previousClass, ARRAYSIZE(previousClass));
        ControlPanelTrace(L"Foreground observed hwnd=%p class=%s previous=%p previousClass=%s host=%p desktopPrevious=%d reuse=%d pending=%p desktopTokenActive=%d",
            hwnd, foregroundClass, g_state->lastForeground, previousClass, g_state->explorer,
            IsDesktopLaunchForeground(g_state->lastForeground), g_state->desktopLaunchNewTab, g_state->pendingSource,
            GetTickCount64() < g_state->desktopLaunchTokenUntil);
    }
    HWND previousForeground = g_state->lastForeground;
    ULONGLONG now = GetTickCount64();
    UpdateDesktopLaunchOrigin(hwnd, previousForeground, now);
    if (IsExplorer(hwnd)) {
        if (!IsWindow(g_state->explorer)) {
            const bool desktopOrigin = !g_state->initialHostDiscovery &&
                (IsDesktopLaunchForeground(previousForeground) || now < g_state->desktopLaunchTokenUntil);
            EnsureTabBar(hwnd, !desktopOrigin);
        }
        else if (hwnd != g_state->explorer && TryAbsorbControlPanelExplorer(hwnd)) {
            // Control Panel applets opened as separate Explorer windows are absorbed into the current tab.
        }
        // Shell may send hidden FOREGROUND, then SHOW, and only later
        // CREATE. Park desktop launches before that first visible frame.
        else if (hwnd != g_state->explorer && !g_state->initialHostDiscovery &&
            (IsNewExplorerWindow(hwnd) || (!IsWindowVisible(hwnd) &&
                g_state->openingControlPanel.empty() && g_state->openingNormal.empty())) &&
            (IsDesktopLaunchForeground(previousForeground) || now < g_state->desktopLaunchTokenUntil)) {
            QueueDesktopCandidate(hwnd);
            PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        } else if (hwnd == g_state->explorer && previousForeground != hwnd &&
            now < g_state->desktopReuseTokenUntil) {
            // Shell items can reuse the existing Explorer window instead of creating a new one.
            // Treat that desktop-origin navigation like a double-click adoption.
            // Repeated foreground notifications from clicking our own bar are not new launches.
            // A newly observed minimize/restore is independent of the previous
            // launch's location query, which can remain pending for five seconds.
            ArmDesktopMaximizeRestore(hwnd);
            if (!g_state->pendingTabs && !g_state->pendingSource && g_state->navigationTarget.empty() &&
                !g_state->desktopLaunchNewTab && !g_state->tabState.Paths().empty()) {
                ControlPanelTrace(L"DesktopReuse armed host=%p", hwnd);
                g_state->desktopReuseCachedHost = false;
                g_state->desktopReuseOriginalLocation = g_state->tabState.Paths().OwnedPath(g_state->tabState.ActiveIndex());
                g_state->desktopLaunchNewTab = true;
                g_state->desktopLaunchStarted = now;
                g_state->desktopLaunchObservedLocation.clear();
                g_state->shellExplorer.InvalidateLocation(hwnd);
                PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
            }
        }
    }
    if (IsWindow(g_state->tabBar)) {
        if (hwnd == g_state->explorer) PositionTabBar();
        else g_state->barRaisedForExplorer = false;
    }
}

void HandleExplorerCreate(HWND hwnd) {
    if (IsExplorer(hwnd) && !IsWindow(g_state->explorer)) {
        const bool desktopOrigin = !g_state->initialHostDiscovery &&
            (IsDesktopLaunchForeground(g_state->lastForeground) || GetTickCount64() < g_state->desktopLaunchTokenUntil ||
             (g_state->replacementCandidate == hwnd && g_state->replacementCandidateFromDesktop));
        PrepareStartupPlacement(hwnd, !desktopOrigin);
        if (g_state->restoringStartupHost == hwnd) {
            EnsureTabBar(hwnd);
            PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        }
    }
    // A host launched hidden for a tab may never emit SHOW or FOREGROUND.
    // Discover it on CREATE and wait for its Shell registration/location.
    if (IsExplorer(hwnd) && IsWindow(g_state->explorer) &&
        hwnd != g_state->explorer &&
        ((!g_state->openingControlPanel.empty() && GetTickCount64() - g_state->openingControlPanelStarted < kHostLaunchTimeoutMs) ||
         (!g_state->openingNormal.empty() && GetTickCount64() - g_state->openingNormalStarted < kHostLaunchTimeoutMs))) {
        // A missing normal host is launched visibly so its command layout can
        // initialize. Align it before Shell registration and host handoff.
        if (g_state->explorer == g_state->controlPanelExplorer &&
            !g_state->openingNormal.empty() && GetTickCount64() - g_state->openingNormalStarted < kHostLaunchTimeoutMs) {
            PrepareNormalHost(hwnd);
        }
        if (!g_state->openingControlPanel.empty() && !IsWindowVisible(hwnd))
            g_state->hiddenControlPanelCandidates.insert(hwnd);
        g_state->controlPanelCandidate = hwnd;
        g_state->controlPanelCandidateStarted = GetTickCount64();
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    }
    if (IsExplorer(hwnd) && IsWindow(g_state->explorer) &&
        hwnd != g_state->explorer && !g_state->initialHostDiscovery &&
        (IsDesktopLaunchForeground(g_state->lastForeground) || GetTickCount64() < g_state->desktopLaunchTokenUntil)) {
        QueueDesktopCandidate(hwnd);
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    }
}

void HandleExplorerShow(HWND hwnd) {
    if (IsExplorer(hwnd) && IsWindowVisible(hwnd)) {
        // Once shown independently, this window is no longer a new desktop
        // launch merely because another launch occurs within its age limit.
        if (hwnd != g_state->explorer && hwnd != g_state->pendingSource &&
            !g_state->parkedCandidates.count(hwnd) &&
            !IsDesktopLaunchForeground(g_state->lastForeground) &&
            GetTickCount64() >= g_state->desktopLaunchTokenUntil)
            g_state->shownOutsideDesktopLaunch.insert(hwnd);
        if (!IsWindow(g_state->explorer)) {
            const bool desktopOrigin = !g_state->initialHostDiscovery &&
                (IsDesktopLaunchForeground(g_state->lastForeground) ||
                 GetTickCount64() < g_state->desktopLaunchTokenUntil);
            EnsureTabBar(hwnd, !desktopOrigin);
        }
        else if (hwnd != g_state->explorer && TryAbsorbControlPanelExplorer(hwnd)) {
            // The candidate is hidden after the same-browser navigation has been accepted.
        }
        else if (hwnd != g_state->explorer && IsNewExplorerWindow(hwnd) && !g_state->initialHostDiscovery &&
            GetTickCount64() < g_state->desktopLaunchTokenUntil) {
            QueueDesktopCandidate(hwnd);
            PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        }
    }
    if (IsExplorer(hwnd) && !IsWindowVisible(hwnd) && hwnd == g_state->desktopCandidate) {
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    }
}

void HandleExplorerMoveSizeEnd(HWND hwnd) {
    // Preserve immediate final positioning when the native move loop ends.
    if (hwnd == g_state->explorer) PositionTabBar();
    if (IsExplorer(hwnd) && hwnd != g_state->explorer) {
        // Capture drop eligibility once; later mouse movement is unrelated.
        g_state->absorbCandidate = IsCursorInAbsorbZone(hwnd) ? hwnd : nullptr;
        g_state->absorbCandidateStarted = GetTickCount64();
        if (g_state->absorbCandidate && AbsorbExplorer(hwnd, false)) g_state->absorbCandidate = nullptr;
        if (g_state->absorbCandidate) PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
    }
}

void CALLBACK WinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG objectId, LONG childId, DWORD eventThread, DWORD eventTime) {
    UiDiagnosticDuration duration(L"WinEventProc", event);
    if (!g_state || g_state->closeAfterFileJobs) return;
    const bool windowEvent = objectId == OBJID_WINDOW && childId == CHILDID_SELF;
    if (event == EVENT_SYSTEM_FOREGROUND) {
        ObserveRunForeground(hwnd);
        const HWND bar = g_state->pendingTabBar ? g_state->pendingTabBar : g_state->tabBar;
        if (bar && IsWindow(bar)) {
            const HWND owner = GetWindow(bar, GW_OWNER);
            if (owner && (hwnd == owner || g_state->lastForeground == owner))
                ScheduleTabSurface(bar);
        }
    }
    if (event == EVENT_SYSTEM_FOREGROUND || windowEvent) ObserveDesktopMaximizeRestore(event, hwnd);
    const DWORD receivedTime = static_cast<DWORD>(GetTickCount64()); // Same clock width as eventTime.
    unsigned& callbackDepth = g_state->winEventDepth;
    struct TraceDepth {
        unsigned& value;
        explicit TraceDepth(unsigned& depth) : value(depth) { ++value; }
        ~TraceDepth() { --value; }
    } traceDepth(callbackDepth);

    // Keep lifetime tracking active even while startup or a cached host consumes the event.
    if (windowEvent) {
        if (event == EVENT_OBJECT_SHOW) TraceDesktopTopLevelShow(hwnd, eventTime, receivedTime);
        TrackExplorerWindowEvent(event, hwnd);
    }
    TraceExplorerWinEvent(event, hwnd, objectId, childId, eventThread, eventTime, receivedTime, callbackDepth);
    if (HandleStartupWinEvent(event, hwnd, windowEvent)) return;
    if (event == EVENT_SYSTEM_FOREGROUND) PrepareForegroundNormalHost(hwnd);
    if (HandleCachedHostEvent(event, hwnd)) return;

    // System events do not require OBJID_WINDOW / CHILDID_SELF.
    if (event == EVENT_SYSTEM_FOREGROUND) {
        HandleExplorerForeground(hwnd);
        return;
    }
    if (event == EVENT_SYSTEM_MOVESIZEEND) {
        HandleExplorerMoveSizeEnd(hwnd);
        return;
    }
    if (!windowEvent) return;

    if ((event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_LOCATIONCHANGE) &&
        hwnd == g_state->restoringStartupHost) PrepareStartupPlacement(hwnd);
    switch (event) {
    case EVENT_OBJECT_CREATE:
        HandleExplorerCreate(hwnd);
        break;
    case EVENT_OBJECT_SHOW:
        HandleExplorerShow(hwnd);
        break;
    case EVENT_OBJECT_HIDE:
    case EVENT_OBJECT_DESTROY:
        if (hwnd == g_state->explorer) {
            if (event == EVENT_OBJECT_DESTROY) CloseOrphanedNormalHost();
            PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        }
        break;
    case EVENT_OBJECT_LOCATIONCHANGE:
        if (hwnd == g_state->explorer && !g_state->positionUpdatePending)
            g_state->positionUpdatePending = PostMessageW(g_state->messageWindow, kPositionExplorerMessage, 0, 0) != FALSE;
        break;
    }
}
