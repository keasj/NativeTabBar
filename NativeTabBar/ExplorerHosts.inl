bool ApplyHostPlacement(HWND host, WINDOWPLACEMENT placement, bool visible, bool afterQueuedMove = false) {
    placement.length = sizeof(placement);
    // A minimized source carries its restore state in flags, not showCmd.
    // Ignore stale restore flags once the source has returned to normal size.
    const bool restoreMaximized = placement.showCmd == SW_SHOWMAXIMIZED ||
        (placement.showCmd == SW_SHOWMINIMIZED && (placement.flags & WPF_RESTORETOMAXIMIZED));
    // Keep the final placement behind any offscreen move posted to this host.
    placement.flags = afterQueuedMove ? WPF_ASYNCWINDOWPLACEMENT : 0;
    placement.showCmd = visible ? (restoreMaximized ?
        SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE) : SW_HIDE;
    const DWORD previousError = GetLastError();
    const bool tracing = native_tabbar::DiagnosticsEnabled();
    TraceWindowPlacement(L"apply-before", host);
    RECT before{};
    const BOOL beforeKnown = tracing ? GetWindowRect(host, &before) : FALSE;
    // Explorer may maximize after startup parking. Reapplying SW_SHOWMAXIMIZED
    // to that already-maximized frame leaves its offscreen bounds unchanged.
    // Hide it first so Windows recomputes the maximized bounds when showing it.
    RECT parked{};
    const bool reshowMaximized = visible && placement.showCmd == SW_SHOWMAXIMIZED &&
        IsZoomed(host) && g_state && g_state->restoringStartupHost == host &&
        GetWindowRect(host, &parked) && parked.left == kHiddenWindowCoordinate &&
        parked.top == kHiddenWindowCoordinate;
    if (reshowMaximized) ShowWindow(host, SW_HIDE);
    SetLastError(previousError);
    const BOOL applied = SetWindowPlacement(host, &placement);
    const DWORD placementError = GetLastError();
    TraceWindowPlacement(L"apply-after", host);
    if (!applied && reshowMaximized) ShowWindow(host, SW_SHOWMAXIMIZED);
    if (tracing) {
        RECT after{};
        const BOOL afterKnown = GetWindowRect(host, &after);
        ControlPanelTrace(L"ApplyHostPlacement host=%p show=%u applied=%d error=%lu requested=%ld,%ld,%ld,%ld beforeKnown=%d before=%ld,%ld,%ld,%ld afterKnown=%d after=%ld,%ld,%ld,%ld",
            host, placement.showCmd, applied ? 1 : 0, applied ? 0UL : placementError,
            placement.rcNormalPosition.left, placement.rcNormalPosition.top,
            placement.rcNormalPosition.right, placement.rcNormalPosition.bottom,
            beforeKnown ? 1 : 0, before.left, before.top, before.right, before.bottom,
            afterKnown ? 1 : 0, after.left, after.top, after.right, after.bottom);
    }
    SetLastError(placementError);
    return applied != FALSE;
}

// Shell can restore a minimized desktop target to maximized, then immediately
// show it normally. Preserve only a positively observed maximize-on-restore.
void ObserveDesktopMaximizeRestore(DWORD event, HWND host) {
    auto& restore = g_state->desktopMaximizeRestore;
    if (restore.host && (restore.host != g_state->explorer || !IsWindow(restore.host) ||
        (event == EVENT_OBJECT_DESTROY && host == restore.host) ||
        (restore.armedAt && (GetTickCount64() - restore.armedAt > 1000 ||
            (event == EVENT_SYSTEM_FOREGROUND && host != restore.host))))) restore = {};
    if (event != EVENT_OBJECT_LOCATIONCHANGE || !host || host != g_state->explorer) return;
    WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
    if (!GetWindowPlacement(host, &placement)) return;
    if (IsIconic(host)) {
        restore = {};
        if (placement.showCmd == SW_SHOWMINIMIZED && (placement.flags & WPF_RESTORETOMAXIMIZED)) {
            restore.host = host;
            restore.placement = placement;
        }
        return;
    }
    if (restore.host != host) return;
    if (!restore.armedAt || !IsWindowVisible(host)) { restore = {}; return; }
    LASTINPUTINFO input{ sizeof(LASTINPUTINFO) };
    const BOOL inputKnown = GetLastInputInfo(&input);
    // FOREGROUND can arrive before the launching double-click's final release.
    // Accept only that single release with an exactly matching input timestamp;
    // motion, a new press, or later keyboard input still cancels the correction.
    if (inputKnown && input.dwTime != restore.inputTime &&
        restore.lastMouseMessage == WM_LBUTTONUP && input.dwTime == restore.lastMouseTime &&
        restore.mouseReleases == 1 && restore.mousePresses == 0 && restore.mouseMoves == 0) {
        restore.inputTime = input.dwTime;
        ControlPanelTrace(L"DesktopMaximizeRestore continued-release host=%p input=%lu", host, input.dwTime);
    }
    if (!inputKnown || input.dwTime != restore.inputTime) {
        ControlPanelTrace(L"DesktopMaximizeRestore cancelled-input host=%p known=%d armedInput=%lu currentInput=%lu ageMs=%llu mouseMessage=%u mouseTime=%lu moves=%u releases=%u presses=%u",
            host, inputKnown, restore.inputTime, input.dwTime, GetTickCount64() - restore.armedAt,
            restore.lastMouseMessage, restore.lastMouseTime, restore.mouseMoves, restore.mouseReleases, restore.mousePresses);
        restore = {};
        return;
    }
    if (placement.showCmd != SW_SHOWNORMAL) return;
    // The Shell restore flag is necessary, but alone cannot identify user intent.
    if (!(placement.flags & WPF_RESTORETOMAXIMIZED)) { restore = {}; return; }
    // Ignore the intermediate animation frame whose normal rect is still maximized.
    if (!EqualRect(&placement.rcNormalPosition, &restore.placement.rcNormalPosition)) return;
    const WINDOWPLACEMENT saved = restore.placement;
    restore = {}; // Consume before synchronous window callbacks; never force repeatedly.
    const bool applied = ApplyHostPlacement(host, saved, true);
    ControlPanelTrace(L"DesktopMaximizeRestore host=%p applied=%d", host, applied);
}

void ArmDesktopMaximizeRestore(HWND host) {
    if (g_state->desktopMaximizeRestore.host == host) {
        LASTINPUTINFO input{ sizeof(LASTINPUTINFO) };
        if (!GetLastInputInfo(&input)) { g_state->desktopMaximizeRestore = {}; return; }
        g_state->desktopMaximizeRestore.inputTime = input.dwTime;
        g_state->desktopMaximizeRestore.armedAt = GetTickCount64();
        ControlPanelTrace(L"DesktopMaximizeRestore armed host=%p", host);
    }
}

void RestoreStartupPlacement() {
    if (!g_state || !g_state->restoringStartupHost) return;
    HWND host = g_state->restoringStartupHost;
    const WINDOWPLACEMENT placement = g_state->restoringStartupPlacement;
    if (IsExplorer(host) && !ApplyHostPlacement(host, placement, IsWindowVisible(host) != FALSE, g_state->startupReparkSubmitted)) {
        native_tabbar::DiagnosticEvent(L"startup-placement-restore", GetLastError());
        g_state->restoringStartupRetryAfter = GetTickCount64() + 1000;
        return; // Keep the recovery owner and placement until success or destruction.
    }
    if (g_state->restoringStartupLayered && IsWindow(host)) {
        const LONG_PTR style = GetWindowLongPtrW(host, GWL_EXSTYLE);
        SetLastError(ERROR_SUCCESS);
        if (!SetWindowLongPtrW(host, GWL_EXSTYLE, style & ~WS_EX_LAYERED) && GetLastError()) {
            native_tabbar::DiagnosticEvent(L"startup-transparency-restore", GetLastError());
            g_state->restoringStartupRetryAfter = GetTickCount64() + 1000;
            return;
        }
        RedrawWindow(host, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN);
    }
    g_state->startupReparkSubmitted = false;
    g_state->restoringStartupLayered = false;
    g_state->restoringStartupHost = nullptr;
    g_state->restoringStartupRetryAfter = 0;
    if (host == g_state->explorer) PositionTabBar();
    ControlPanelTrace(L"RestoreStartupPlacement host=%p", host);
}

// Once the bar is shown, registration retries and completion must respect
// moves made by the user while Explorer's location is still being resolved.
bool IsPendingTabBarVisibleOn(HWND host) {
    const HWND bar = g_state->pendingTabBar;
    return bar && GetWindow(bar, GW_OWNER) == host && IsWindowVisible(bar);
}

void PrepareStartupPlacement(HWND host, bool restoreSaved = true) {
    if (g_state->restoringStartupHost == host) {
        // Explorer can apply its saved maximized state after CREATE. Keep the
        // temporary frame offscreen without recapturing the saved placement.
        RECT rect{};
        if (GetWindowRect(host, &rect) &&
            (rect.left != kHiddenWindowCoordinate || rect.top != kHiddenWindowCoordinate)) {
            if (!SetWindowPos(host, nullptr, kHiddenWindowCoordinate, kHiddenWindowCoordinate, 0, 0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS))
                native_tabbar::DiagnosticEvent(L"startup-placement-park", GetLastError());
            else g_state->startupReparkSubmitted = true;
            ControlPanelTrace(L"ReparkStartupPlacement host=%p savedShow=%u", host,
                g_state->restoringStartupPlacement.showCmd);
        }
        return;
    }
    if (g_state->restoringStartupHost || !g_state->hostEstablished ||
        g_state->initialHostDiscovery || IsWindow(g_state->explorer) || IsPendingTabBarVisibleOn(host) ||
        g_state->tabState.ActiveIndex() >= g_state->tabState.Paths().size()) return;
    const auto saved = g_state->tabState.Paths()[g_state->tabState.ActiveIndex()];
    const bool taskbarReopen = GetTickCount64() < g_state->taskbarClickUntil ||
        (g_state->replacementCandidate == host && g_state->taskbarReopen != TaskbarReopen::None);
    // A user reopening Explorer can use its first frame while we distinguish
    // Home from a delayed explicit destination. Only an internal Shell frame
    // replacement needs to conceal the intermediate Control Panel transition.
    const bool awaitingShellReplacement = !g_state->navigationTarget.empty() || !g_state->openingControlPanel.empty();
    const bool checkSaved = restoreSaved && !taskbarReopen && awaitingShellReplacement;
    const auto child = checkSaved ? IsControlPanelChildLocation(saved) : std::optional<bool>(false);
    if (!child) return;
    if (!checkSaved || (!IsControlPanelRootLocation(saved) && !*child)) {
        // Settle the first visible frame before asynchronous Shell registration.
        // Preserve Explorer's own SHOW, including while a saved Control Panel tab loads.
        if (g_state->lastHostPlacementValid) {
            if (IsWindowVisible(host)) {
                ApplyHostPlacement(host, g_state->lastHostPlacement, true);
            } else if (g_state->lastHostPlacement.showCmd != SW_SHOWMAXIMIZED && !IsZoomed(host)) {
                // A saved maximized launch must wait for SHOW. Explorer can
                // maximize after IsZoomed but before SetWindowPos, so even a
                // currently normal hidden frame must not receive normal bounds.
                // Resizing a maximized frame with SetWindowPos leaves WS_MAXIMIZE
                // set but gives it normal bounds. Defer that frame to SHOW, where
                // ApplyHostPlacement can preserve or restore its actual state.
                // SHOW can occur after the visibility check. SW_HIDE in
                // SetWindowPlacement would cancel it and strand this launch.
                RECT rect = g_state->lastHostPlacement.rcNormalPosition;
                if (!(GetWindowLongPtrW(host, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) {
                    MONITORINFO monitor{ sizeof(MONITORINFO) };
                    if (!GetMonitorInfoW(MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST), &monitor)) {
                        native_tabbar::DiagnosticEvent(L"desktop-placement-monitor", GetLastError());
                        return;
                    }
                    OffsetRect(&rect, monitor.rcWork.left - monitor.rcMonitor.left,
                        monitor.rcWork.top - monitor.rcMonitor.top);
                }
                TraceWindowPlacement(L"desktop-hidden-before", host);
                if (!SetWindowPos(host, nullptr, rect.left, rect.top,
                    rect.right - rect.left, rect.bottom - rect.top,
                    SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER))
                    native_tabbar::DiagnosticEvent(L"desktop-placement-position", GetLastError());
                TraceWindowPlacement(L"desktop-hidden-after", host);
            }
        }
        return;
    }
    RECT rect{};
    if (!GetWindowRect(host, &rect) || rect.right <= rect.left || rect.bottom <= rect.top ||
        IsIconic(host)) return;
    WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
    if (!GetWindowPlacement(host, &placement)) return;
    if (g_state->lastHostPlacementValid) placement = g_state->lastHostPlacement;
    if (SetWindowPos(host, nullptr, kHiddenWindowCoordinate, kHiddenWindowCoordinate, 0, 0,
        SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER)) {
        g_state->restoringStartupHost = host;
        g_state->restoringStartupPlacement = placement;
        g_state->restoringStartupStarted = GetTickCount64();
        // Explorer can maximize into the visible desktop before its SHOW event
        // lets us repark it. Suppress presentation until navigation and placement
        // are settled. Leave any pre-existing layered-window configuration alone.
        const LONG_PTR style = GetWindowLongPtrW(host, GWL_EXSTYLE);
        if (!(style & WS_EX_LAYERED)) {
            SetLastError(ERROR_SUCCESS);
            if (SetWindowLongPtrW(host, GWL_EXSTYLE, style | WS_EX_LAYERED) || !GetLastError()) {
                g_state->restoringStartupLayered = true;
                if (!SetLayeredWindowAttributes(host, 0, 0, LWA_ALPHA))
                    native_tabbar::DiagnosticEvent(L"startup-transparency-set", GetLastError());
            } else {
                native_tabbar::DiagnosticEvent(L"startup-transparency-style", GetLastError());
            }
        }
        ControlPanelTrace(L"PrepareStartupPlacement host=%p layered=%d", host, g_state->restoringStartupLayered);
    }
}

// Window properties survive a debugger stop with the Explorer windows, but
// disappear when those windows are destroyed. Require reciprocal references
// so an unrelated window or a recycled HWND cannot become a cached host.
constexpr wchar_t kNormalHostProperty[] = L"NativeTabBar.NormalHost";
constexpr wchar_t kControlPanelHostProperty[] = L"NativeTabBar.ControlPanelHost";

void RememberExplorerHosts() {
    HWND normal = g_state->normalExplorer;
    HWND control = g_state->controlPanelExplorer;
    if (!IsExplorer(normal) || !IsExplorer(control) || normal == control) return;
    SetPropW(control, kNormalHostProperty, normal);
    SetPropW(normal, kControlPanelHostProperty, control);
}

void RestoreExplorerHosts(HWND host, bool controlPanelHost) {
    const wchar_t* partnerProperty = controlPanelHost ? kNormalHostProperty : kControlPanelHostProperty;
    const wchar_t* reverseProperty = controlPanelHost ? kControlPanelHostProperty : kNormalHostProperty;
    HWND partner = static_cast<HWND>(GetPropW(host, partnerProperty));
    if (partner == host || !IsExplorer(partner) || IsWindowVisible(partner) ||
        GetPropW(partner, reverseProperty) != host) return;
    if (controlPanelHost) g_state->normalExplorer = partner;
    else g_state->controlPanelExplorer = partner;
}

HWND NewTabBarWindow(HWND owner, DWORD style) {
    g_state->barRegionWidth = 0;
    g_state->barRegionHeight = 0;
    return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kBarClassName, L"NativeTabBar",
        WS_POPUP | style, 0, 0, 400, kBaseTabBarHeight, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
}

void ShowPendingTabBar(HWND host) {
    if (g_state->pendingTabBar && GetWindow(g_state->pendingTabBar, GW_OWNER) != host) {
        DestroyWindow(g_state->pendingTabBar);
        g_state->pendingTabBar = nullptr;
    }
    if (!IsWindowVisible(host) || IsIconic(host) || host == g_state->restoringStartupHost) {
        if (g_state->pendingTabBar) ShowWindow(g_state->pendingTabBar, SW_HIDE);
        return;
    }
    if (!g_state->pendingTabBar)
        g_state->pendingTabBar = NewTabBarWindow(host, WS_DISABLED);
    if (g_state->pendingTabBar) PositionTabBar();
}

void CreateTabBarWindow() {
    UiDiagnosticDuration duration(L"CreateTabBarWindow");
    if (!g_state || !IsExplorer(g_state->explorer) || IsWindow(g_state->tabBar)) return;
    if (g_state->pendingTabBar && GetWindow(g_state->pendingTabBar, GW_OWNER) == g_state->explorer) {
        g_state->tabBar = g_state->pendingTabBar;
        g_state->pendingTabBar = nullptr;
        EnableWindow(g_state->tabBar, TRUE);
        InvalidateRect(g_state->tabBar, nullptr, FALSE);
    } else {
        if (g_state->pendingTabBar) DestroyWindow(g_state->pendingTabBar);
        g_state->pendingTabBar = nullptr;
        g_state->tabBar = NewTabBarWindow(g_state->explorer, 0);
    }
    if (!g_state->tabBar) {
        RestoreStartupPlacement();
        return;
    }
    PositionTabBar();
    g_state->tooltipText = {};
    g_state->hoveredClose = static_cast<size_t>(-1);
    g_state->tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, g_state->tabBar, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (g_state->tooltip != nullptr) {
        // The application also runs with Common Controls 5 (no v6 manifest).
        TOOLINFOW info{}; info.cbSize = TTTOOLINFOW_V2_SIZE; info.uFlags = TTF_IDISHWND | TTF_SUBCLASS; info.hwnd = g_state->tabBar; info.uId = reinterpret_cast<UINT_PTR>(g_state->tabBar); info.lpszText = const_cast<LPWSTR>(L"");
        SendMessageW(g_state->tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
        info.uFlags = TTF_TRACK | TTF_ABSOLUTE;
        info.uId = 1;
        SendMessageW(g_state->tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
        SendMessageW(g_state->tooltip, TTM_SETMAXTIPWIDTH, 0, ScaleForDpi(600, GetDpiForWindow(g_state->tabBar)));
    }
    TabDropTarget* dropTarget = new (std::nothrow_t{}) TabDropTarget(g_state->tabBar);
    HRESULT dropRegistration = dropTarget ? RegisterDragDrop(g_state->tabBar, dropTarget) : E_OUTOFMEMORY;
    DragAcceptFiles(g_state->tabBar, FAILED(dropRegistration));
    wchar_t diagnostic[96]{};
    native_tabbar::FormatWide(diagnostic, L"NativeTabBar RegisterDragDrop HRESULT=0x%08lX\n", static_cast<unsigned long>(dropRegistration));
    OutputDebugStringW(diagnostic);
    if (dropTarget) dropTarget->Release();
}

bool ReadLocation(HWND window, TitleText& owner, std::wstring_view& location, ULONGLONG age = 250) {
    const bool ready = g_state->shellExplorer.GetLocation(window, owner, age);
    location = owner.View();
    return ready;
}

void EnsureTabBar(HWND explorer, bool restoreSaved = true) {
    if (!IsExplorer(explorer)) return;
    if (g_state->startupState.valid()) {
        ShowPendingTabBar(explorer);
        return;
    }
    // Shell registration is asynchronous. A later foreground change must not
    // turn this already captured desktop launch into saved-tab replacement.
    if (!IsWindow(g_state->explorer) && g_state->replacementCandidate == explorer &&
        g_state->replacementCandidateFromDesktop) restoreSaved = false;
    if (!IsWindow(g_state->explorer)) {
        if (g_state->replacementCandidate != explorer) {
            g_state->replacementCandidate = explorer;
            g_state->replacementCandidateStarted = GetTickCount64();
            g_state->replacementDefaultLocation.clear();
            g_state->taskbarReopen = g_state->replacementCandidateStarted < g_state->taskbarClickUntil
                ? TaskbarReopen::Observing : TaskbarReopen::None;
            g_state->taskbarClickUntil = 0;
        }
        if (g_state->taskbarReopen != TaskbarReopen::None) restoreSaved = true;
        auto& waiting = g_state->desktopHostsAwaitingRegistration;
        const bool captured = std::find(waiting.begin(), waiting.end(), explorer) != waiting.end();
        if (captured) restoreSaved = false;
        else if (!restoreSaved && !waiting.push_back(explorer).slot) return;
    }
    PrepareStartupPlacement(explorer, restoreSaved);
    bool shellReplacement = false;
    bool controlPanelHost = false;
    TitleText replacementLocationOwner;
    std::wstring_view replacementLocation;
    if (!IsWindow(g_state->explorer)) {
        // Native navigation can replace a modern frame with a classic Control
        // Panel frame. The initial host can also be a classic frame already.
        // Observe its destination before restoring any saved path.
        g_state->replacementCandidateFromDesktop = !restoreSaved;
        const ULONGLONG age = GetTickCount64() - g_state->replacementCandidateStarted;
        // Missing Shell registration is transient during launch. Retry on the next
        // transition tick instead of keeping the empty location for the idle cache interval.
        const ULONGLONG cacheAge = g_state->taskbarReopen == TaskbarReopen::None ? 250 : 50;
        if ((g_state->taskbarReopen == TaskbarReopen::Rechecking && age < 100) ||
            (!ReadLocation(explorer, replacementLocationOwner, replacementLocation, cacheAge) && age < 5000)) {
            ShowPendingTabBar(explorer);
            return;
        }
        // A lost registration after observing Home is not confirmation of a default launch.
        if (replacementLocation.empty() && !g_state->replacementDefaultLocation.empty()) restoreSaved = false;
        const auto normalized = replacementLocation;
        const bool defaultLocation = !normalized.empty() && (
            native_tabbar::EqualWideTextIgnoreAsciiCase(normalized.data(), L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}") ||
            native_tabbar::EqualWideTextIgnoreAsciiCase(normalized.data(), L"::{679F85CB-0220-4080-B29B-5540CC05AAB6}") ||
            native_tabbar::EqualWideTextIgnoreAsciiCase(normalized.data(), L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"));
        const auto child = defaultLocation ? std::optional<bool>(false) : IsControlPanelChildLocation(replacementLocation);
        if (!child) { ShowPendingTabBar(explorer); return; }
        controlPanelHost = IsControlPanelRootLocation(replacementLocation) || *child;
        // A desktop launch after closing the host must preserve the saved tabs.
        shellReplacement = restoreSaved && g_state->hostEstablished && controlPanelHost &&
            (!g_state->navigationTarget.empty() || !g_state->openingControlPanel.empty());
        // An absent host alone is not evidence of Shell frame replacement.
        // External folder launches must keep their destination and selection too.
        if (!g_state->initialHostDiscovery && !shellReplacement && restoreSaved && !replacementLocation.empty()) {
            // Home/This PC can appear before an explicit folder is ready. Only
            // restore saved tabs if this default view remains after the grace period.
            if (defaultLocation && g_state->taskbarReopen == TaskbarReopen::None) {
                if (g_state->replacementDefaultLocation != normalized) {
                    g_state->replacementDefaultLocation = replacementLocationOwner;
                    g_state->replacementDefaultSince = GetTickCount64();
                }
                if (GetTickCount64() - g_state->replacementDefaultSince < 250) {
                    ShowPendingTabBar(explorer);
                    return;
                }
                using DefaultView = native_tabbar::ShellExplorer::DefaultView;
                const DefaultView view = g_state->shellExplorer.CheckDefaultView(explorer, normalized, g_state->replacementDefaultSince);
                if (view == DefaultView::Pending || (view == DefaultView::Busy && age < 5000)) {
                    if (view == DefaultView::Busy) g_state->replacementDefaultSince = GetTickCount64();
                    ShowPendingTabBar(explorer);
                    return;
                }
                if (view != DefaultView::Restore) {
                    // Keep the external view. Resolve its current location again before
                    // classifying the host, since a navigation may have just completed.
                    g_state->replacementCandidateFromDesktop = true;
                    g_state->shellExplorer.InvalidateLocation(explorer);
                    ShowPendingTabBar(explorer);
                    return;
                }
            } else if (defaultLocation && g_state->taskbarReopen == TaskbarReopen::Observing) {
                // Invalidate the first default view now, before another poll starts a redundant query.
                g_state->taskbarReopen = TaskbarReopen::Rechecking;
                g_state->shellExplorer.InvalidateLocation(explorer);
                PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
                ShowPendingTabBar(explorer);
                return;
            }
            if (!defaultLocation) restoreSaved = false;
        }
    }
    ControlPanelTrace(L"EnsureTabBar candidate=%p current=%p restoreSaved=%d", explorer, g_state->explorer, restoreSaved ? 1 : 0);
    if (IsWindow(g_state->explorer) && IsWindow(g_state->tabBar) && g_state->explorer != explorer) {
        ControlPanelTrace(L"EnsureTabBar ignoredDifferentHost candidate=%p current=%p", explorer, g_state->explorer);
        return;
    }
    if (g_state->explorer == explorer && IsWindow(g_state->tabBar)) {
        PositionTabBar();
        return;
    }
    if (IsWindow(g_state->tabBar)) {
        RevokeDragDrop(g_state->tabBar);
        DestroyWindow(g_state->tabBar);
    }
    if (!IsWindow(g_state->explorer) && !g_state->initialHostDiscovery &&
        !g_state->restoringStartupHost && g_state->lastHostPlacementValid && !IsPendingTabBarVisibleOn(explorer))
        ApplyHostPlacement(explorer, g_state->lastHostPlacement, true);
    g_state->explorer = explorer;
    g_state->closingExplorer = nullptr;
    g_state->replacementCandidate = nullptr;
    g_state->replacementCandidateFromDesktop = false;
    if (controlPanelHost) {
        if (IsWindow(g_state->controlPanelExplorer) && g_state->controlPanelExplorer != explorer)
            PostMessageW(g_state->controlPanelExplorer, WM_CLOSE, 0, 0);
        g_state->controlPanelExplorer = explorer;
    } else {
        // A reopened Explorer replaces the normal host retained from the old session.
        g_state->normalExplorer = explorer;
    }
    RestoreExplorerHosts(explorer, controlPanelHost);
    if (shellReplacement) {
        g_state->tabState.UpdateActiveLocation(replacementLocation);
        SaveTabs();
        g_state->navigationTarget.clear();
    }
    g_state->barRegionWidth = 0;
    g_state->barRegionHeight = 0;
    g_state->hostEstablished = true;
    g_state->initialHostDiscovery = false;
    // Complete host initialization even if UI creation fails; the idle timer
    // retries only the missing UI, without repeating restoration/navigation.
    CreateTabBarWindow();

    g_state->explorerLocation.clear();
    g_state->restoringHost = false;
    g_state->desktopReuseOriginalLocation.clear();
    g_state->desktopReuseCachedHost = false;
    g_state->desktopLaunchNewTab = !restoreSaved && !shellReplacement;
    g_state->desktopLaunchStarted = restoreSaved ? 0 : GetTickCount64();
    g_state->desktopLaunchObservedLocation.clear();
    if (restoreSaved && !shellReplacement && g_state->tabState.ActiveIndex() < g_state->tabState.Paths().size()) {
        TitleText active;
        if (!native_tabbar::ShellExplorer::NormalizeLocation(g_state->tabState.Paths()[g_state->tabState.ActiveIndex()], active)) return;
        const auto activePath = active.View();
        if (!native_tabbar::EqualWideTextIgnoreAsciiCase(activePath.data(), g_state->tabState.Paths()[g_state->tabState.ActiveIndex()].data())) {
            g_state->tabState.UpdateActiveLocation(activePath);
            SaveTabs();
        }
        g_state->navigationTarget = active;
        g_state->navigationStarted = GetTickCount64();
        // PollExplorer waits for this request's result and arrival, or cancels
        // on failure/timeout while retaining the saved tab. It does not retry
        // the navigation request automatically.
        g_state->restoringHost = true;
        NavigateTabLocation(activePath);
    } else if (g_state->restoringStartupHost == explorer) {
        // Classification may identify an explicit Shell destination instead
        // of saved-tab restoration. There is no navigation left to wait for.
        RestoreStartupPlacement();
    }
}

void DestroyTabBar() {
    if (!g_state) return;
    CancelRemovalCheck();
    CancelHostLaunches();
    g_state->historyRestore = {};
    g_state->pendingTabs.reset();
    g_state->pendingAvailability = false;
    g_state->availability.clear();
    g_state->queuedFolders.clear();
    g_state->queuedSelection = static_cast<size_t>(-1);
    g_state->queuedSelectionPaths.clear();
    g_state->deferredClick = false;
    g_state->deferredClickPaths.clear();
    g_state->pendingCloseIndex = static_cast<size_t>(-1);
    g_state->pendingClosePaths.clear();
    g_state->pendingCloseDestination.clear();
    g_state->pendingHostSwitch = nullptr;
    g_state->navigationTarget.clear();
    if (IsWindow(g_state->tooltip)) DestroyWindow(g_state->tooltip);
    g_state->tooltip = nullptr;
    if (!IsWindow(g_state->tabBar)) return;
    RevokeDragDrop(g_state->tabBar);
    DestroyWindow(g_state->tabBar);
    g_state->tabBar = nullptr;
    g_state->barRegionWidth = 0;
    g_state->barRegionHeight = 0;
    g_state->restoringHost = false;
    g_state->navigationTarget.clear();
    g_state->desktopLaunchNewTab = false;
    g_state->desktopReuseCachedHost = false;
    g_state->desktopReuseOriginalLocation.clear();
    g_state->desktopLaunchStarted = 0;
    g_state->desktopLaunchObservedLocation.clear();
}

BOOL CALLBACK FindExplorerProc(HWND hwnd, LPARAM) {
    if (IsExplorer(hwnd) && IsWindowVisible(hwnd)) {
        const bool desktopOrigin = !g_state->initialHostDiscovery &&
            (IsDesktopLaunchForeground(g_state->lastForeground) ||
             GetTickCount64() < g_state->desktopLaunchTokenUntil);
        EnsureTabBar(hwnd, !desktopOrigin);
        return FALSE;
    }
    return TRUE;
}
