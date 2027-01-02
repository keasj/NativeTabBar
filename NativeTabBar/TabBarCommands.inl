void PositionTabBar() {
    UiDiagnosticDuration duration(L"PositionTabBar");
    if (!g_state || g_state->settingsLoad.valid() || g_state->positioningTabBar) return;
    g_state->positioningTabBar = true;
    struct Reset { bool& active; ~Reset() { active = false; } } reset{g_state->positioningTabBar};
    const HWND bar = g_state->pendingTabBar ? g_state->pendingTabBar : g_state->tabBar;
    if (!IsWindow(bar)) return;
    const HWND host = g_state->pendingTabBar ? GetWindow(bar, GW_OWNER) : g_state->explorer;
    if (!IsWindow(host)) return;
    if (DisplayedTabPaths().empty() || IsIconic(host) || !IsWindowVisible(host)) {
        ShowWindow(bar, SW_HIDE);
        g_state->barRaisedForExplorer = false;
        return;
    }
    RECT client{};
    RECT windowRect{};
    if (!GetClientRect(host, &client) || !GetWindowRect(host, &windowRect)) return;
    POINT clientOrigin{ 0, 0 };
    POINT clientRight{ client.right, 0 };
    if (!ClientToScreen(host, &clientOrigin) || !ClientToScreen(host, &clientRight)) return;
    int left = clientOrigin.x;
    int width = clientRight.x - clientOrigin.x;
    if (width <= kAddButtonWidth) return;
    // Keep the last settled position across closing/reopening a special-folder
    // host. Explorer may cascade a new frame beside our retained hidden host.
    if (!g_state->pendingTabBar && !g_state->restoringStartupHost && !g_state->restoringHost &&
        windowRect.left != kHiddenWindowCoordinate && windowRect.top != kHiddenWindowCoordinate) {
        WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
        if (GetWindowPlacement(host, &placement)) {
            if (!g_state->lastHostPlacementValid || placement.showCmd != g_state->lastHostPlacement.showCmd ||
                placement.flags != g_state->lastHostPlacement.flags)
                TraceWindowPlacement(L"remember-before", host);
            g_state->lastHostPlacement = placement;
            g_state->lastHostPlacementValid = true;
        }
    }
    // Keep the independent bar completely above Explorer's non-client area.
    // Using the shell view's top can place the bar over the command/menu strip.
    // SetWindowPos can synchronously send WM_DPICHANGED. Retry once, then
    // clip to the last placement even if the two monitor DPIs alternate.
    int height = 0;
    for (int pass = 0; pass < 2; ++pass) {
        const UINT dpi = GetDpiForWindow(bar);
        height = TabBarHeightFor(width, DisplayedTabPaths().size(), static_cast<int>(dpi));
        int top = windowRect.top - height;
        RECT desired{ left, top, left + width, top + height };
        RECT current{};
        bool samePosition = GetWindowRect(bar, &current) != FALSE &&
            current.left == desired.left && current.top == desired.top &&
            current.right == desired.right && current.bottom == desired.bottom;
        // Keep the bar in the normal top-level z-order. Raise it once when Explorer
        // becomes active, but do not reorder it on every location/poll event.
        const bool explorerActive = GetForegroundWindow() == host;
        if (!explorerActive) g_state->barRaisedForExplorer = false;
        if (!samePosition || !IsWindowVisible(bar) || (!g_state->barRaisedForExplorer && explorerActive)) {
            if (explorerActive) {
                SetWindowPos(bar, HWND_TOP, left, top, width, height,
                    SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
            } else {
                SetWindowPos(bar, nullptr, left, top, width, height,
                    SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOZORDER);
            }
            g_state->barRaisedForExplorer = explorerActive;
        }
        if (GetDpiForWindow(bar) == dpi) break;
    }
    if (width != g_state->barRegionWidth || height != g_state->barRegionHeight) {
        HRGN region = CreateRoundRectRgn(0, 0, width + 1, height + 1, 14, 14);
        if (region != nullptr) {
            if (SetWindowRgn(bar, region, TRUE) != FALSE) {
                g_state->barRegionWidth = width;
                g_state->barRegionHeight = height;
            } else {
                DeleteObject(region);
            }
        }
    }
}

void UpdateTabTooltipAtIndex(HWND hwnd, size_t index) {
    if (!g_state || g_state->dragging || !IsWindow(g_state->tooltip)) return;
    const auto& paths = DisplayedTabPaths();
    TitleText text;
    if (index < paths.size()) {
        const auto path = paths[index];
        if (path.rfind(L"::", 0) == 0 || path.rfind(L"shell:", 0) == 0) {
            if (!TabTitle(path, text)) return;
        } else if (!text.Assign(path)) return;
    }
    if (text.View() == g_state->tooltipText.View()) return;
    SendMessageW(g_state->tooltip, TTM_POP, 0, 0);
    g_state->tooltipText = text;
    TOOLINFOW info{}; info.cbSize = TTTOOLINFOW_V2_SIZE; info.uFlags = TTF_IDISHWND | TTF_SUBCLASS; info.hwnd = hwnd; info.uId = reinterpret_cast<UINT_PTR>(hwnd); info.lpszText = const_cast<LPWSTR>(g_state->tooltipText.HasValue() ? g_state->tooltipText.View().data() : L"");
    SendMessageW(g_state->tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&info));
}

void UpdateTabTooltip(HWND hwnd, POINT clientPoint) {
    if (!g_state || g_state->dragging || !IsWindow(g_state->tooltip)) return;
    RECT client{}; GetClientRect(hwnd, &client);
    const auto layout = LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd));
    UpdateTabTooltipAtIndex(hwnd, HitTestTab(layout, clientPoint));
}

bool TabListImportBusy() {
    return !g_state || g_state->startupState.valid() || (g_state->tabState.IsSaveBlocked() && g_state->tabSave.valid()) ||
        g_state->transfer.valid() || g_state->detachedPresentationPending || g_state->pendingTabs || g_state->pendingSource ||
        g_state->pendingCloseIndex != static_cast<size_t>(-1) ||
        !g_state->navigationTarget.empty() || g_state->restoringHost ||
        g_state->historyRestore.active || !g_state->queuedFolders.empty() ||
        g_state->queuedSelection != static_cast<size_t>(-1) || g_state->deferredClick;
}

bool ApplyImportedTabList(native_tabbar::TabState proposed, bool ending = false) {
    if (TabListImportBusy() || proposed.Paths().empty()) return false;
    auto& tabs = g_state->tabState;
    if (tabs.IsSaveBlocked()) {
        // Queue only the accepted import, never a stale transfer or an ordinary edit.
        proposed.BlockSaving();
        proposed.MarkSavePending();
        if (!StartTabSave(proposed, false, true)) return false;
        tabs = std::move(proposed);
    } else {
        tabs.ApplyImportedPaths(std::move(proposed));
        if (!ending) SaveTabs();
        else if (g_state->tabSave.valid()) g_state->saveAgain = true;
    }
    if (ending) return true;
    g_state->retainTabLocation = true;
    // Keep the imported selection for normal host restoration if Explorer closed during the read.
    if (!IsWindow(g_state->explorer)) return true;
    PositionTabBar();
    RequestTabSelection(g_state->tabState.ActiveIndex());
    if (IsWindow(g_state->tabBar)) InvalidateRect(g_state->tabBar, nullptr, TRUE);
    return true;
}

void ReportTransferFailure(HWND owner, bool exporting,
    native_tabbar::TabState::ImportLimit limit = native_tabbar::TabState::ImportLimit::None) {
    using Limit = native_tabbar::TabState::ImportLimit;
    ModalMessageBox(owner, exporting ?
        UiText(L"タブリストをエクスポートできませんでした。", L"Could not export the tab list.") :
        limit == Limit::File ?
        UiText(L"ファイルが 8 MiB を超えています。一覧は変更していません。", L"The file exceeds 8 MiB. The current tabs have not changed.") :
        limit == Limit::Restore ?
        UiText(L"閉じたタブの履歴を含む復元データが 8 MiB を超えます。一覧は変更していません。",
            L"Restore data including closed tabs would exceed 8 MiB. The current tabs have not changed.") :
        limit == Limit::Protected ?
        UiText(L"開くタブの暗号化後の保存データが 8 MiB を超えます。一覧は変更していません。",
            L"Encrypted data for the open tabs would exceed 8 MiB. The current tabs have not changed.") :
        UiText(L"タブリストを読み込めませんでした。一覧は変更していません。", L"Could not import the tab list. The current tabs have not changed."),
        L"NativeTabBar", MB_OK | MB_ICONWARNING);
}

void PollTabTransfer(bool ending = false) {
    if (!g_state->transfer.valid() || !g_state->transfer.ready()) return;
    // Keep the pressed tab's index valid until release. Recheck the snapshot on the next poll.
    if (!ending && !g_state->closeAfterFileJobs && !g_state->exportingTabs &&
        g_state->tabBar && GetCapture() == g_state->tabBar) return;
    auto result = g_state->transfer.take();
    bool ok = result && result->snapshot;
    const bool exporting = g_state->exportingTabs;
    if (ok && !exporting) {
        const auto& tabs = g_state->tabState;
        ok = tabs.Paths() == g_state->transferPaths && tabs.ClosedPaths() == g_state->transferHistory &&
            tabs.ActiveIndex() == g_state->transferActive && !TabListImportBusy();
        if (ok) ok = ApplyImportedTabList(std::move(*result->snapshot), ending);
    }
    g_state->transferPaths.clear();
    g_state->transferHistory.clear();
    if (!ok && !ending) ReportTransferFailure(g_state->tabBar, exporting,
        result ? result->limit : native_tabbar::TabState::ImportLimit::None);
}

void TransferTabList(HWND owner, bool exporting) {
    if (g_state->transfer.valid()) return;
    if (!exporting && TabListImportBusy()) return;
    ScopedModalGuard modal;
    struct DialogPath { wchar_t text[32768] = L"NativeTabBar-tabs.txt"; };
    std::unique_ptr<DialogPath> storage(new (std::nothrow_t{}) DialogPath);
    if (!storage) { ReportTransferFailure(owner, exporting); return; }
    auto& path = storage->text;
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = UiText(L"テキストファイル (*.txt)\0*.txt\0すべてのファイル (*.*)\0*.*\0",
        L"Text files (*.txt)\0*.txt\0All files (*.*)\0*.*\0");
    dialog.lpstrFile = path;
    dialog.nMaxFile = ARRAYSIZE(path);
    dialog.lpstrDefExt = L"txt";
    dialog.lpstrTitle = exporting ? UiText(L"タブリストをエクスポート", L"Export tab list") :
        UiText(L"タブリストをインポート（現在の一覧を置換）", L"Import tab list (replace current tabs)");
    dialog.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
        (exporting ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    const BOOL accepted = exporting ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog);
    if (!accepted) {
        if (CommDlgExtendedError())
            ModalMessageBox(owner, UiText(L"ファイル選択画面を開けませんでした。", L"Could not open the file dialog."),
                L"NativeTabBar", MB_OK | MB_ICONWARNING);
        return;
    }
    TitleText filename;
    auto snapshot = std::unique_ptr<native_tabbar::TabState>(new (std::nothrow_t{}) native_tabbar::TabState(g_state->tabState));
    if (!snapshot || !filename.Assign(path)) { ReportTransferFailure(owner, exporting); return; }
    if (!exporting) {
        if (TabListImportBusy()) { ReportTransferFailure(owner, false); return; }
        g_state->transferPaths = snapshot->Paths();
        g_state->transferHistory = snapshot->ClosedPaths();
        g_state->transferActive = snapshot->ActiveIndex();
    }
    g_state->exportingTabs = exporting;
    const DWORD error = g_state->transfer.tryStart([snapshot = std::move(snapshot), filename, exporting]() mutable noexcept {
        State::TabTransfer result;
        const bool ok = exporting ? snapshot->ExportTabList(filename.c_str()) : snapshot->ImportTabList(filename.c_str(), &result.limit);
        if (ok) result.snapshot = std::move(snapshot);
        return result;
    });
    if (error != ERROR_SUCCESS) {
        g_state->transferPaths.clear();
        g_state->transferHistory.clear();
        ReportTransferFailure(owner, exporting);
    }
}

void AppendHistoryMenu(HMENU menu) {
    if (!g_state || g_state->tabState.ClosedPaths().empty()) return;
    HMENU history = CreatePopupMenu();
    if (!history) return;
    const auto& paths = g_state->tabState.ClosedPaths();
    for (size_t i = paths.size(); i-- > 0;) {
        auto label = paths[i];
        TitleText title, escaped;
        if (label.rfind(L"::", 0) == 0 || label.rfind(L"shell:", 0) == 0) {
            if (!TabTitle(label, title)) { DestroyMenu(history); return; }
            label = title.View();
        }
        const size_t extra = std::count(label.begin(), label.end(), L'&');
        if (extra) {
            auto out = escaped.Allocate(label.size() + extra);
            if (!out) { DestroyMenu(history); return; }
            for (auto c : label) {
                if (c == L'&') *out++ = c;
                *out++ = c;
            }
            label = escaped.View();
        }
        AppendMenuW(history, MF_STRING, static_cast<UINT_PTR>(100 + i), label.data());
    }
    if (!AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(history), UiText(L"履歴から開く", L"Open from history")))
        DestroyMenu(history);
}

void HideTabDragFeedback(HWND hwnd) {
    TOOLINFOW info{}; info.cbSize = TTTOOLINFOW_V2_SIZE; info.hwnd = hwnd; info.uId = 1;
    SendMessageW(g_state->tooltip, TTM_TRACKACTIVATE, FALSE, reinterpret_cast<LPARAM>(&info));
    g_state->dragTooltipText = {};
    InvalidateRect(hwnd, nullptr, FALSE);
}

void UpdateTabDragFeedback(HWND hwnd, POINT point) {
    const size_t source = g_state->dragIndex;
    const size_t target = TabReorderTarget(hwnd, point, source);
    g_state->dragTargetIndex = target;
    POINT screen = point;
    ClientToScreen(hwnd, &screen);
    RECT bar{}, explorer{};
    GetWindowRect(hwnd, &bar);
    GetWindowRect(g_state->explorer, &explorer);
    const wchar_t* action = UiText(L"移動しない", L"No move");
    if (!PtInRect(&bar, screen) && !PtInRect(&explorer, screen))
        action = UiText(L"別ウィンドウで開く（元のタブを閉じる）", L"Open in a separate window (close original tab)");
    else if (target < g_state->tabState.Paths().size() && target != source)
        action = UiText(L"この位置へ移動", L"Move to this position");
    g_state->dragTooltipText = action;
    TOOLINFOW info{}; info.cbSize = TTTOOLINFOW_V2_SIZE;
    info.hwnd = hwnd; info.uId = 1;
    info.lpszText = const_cast<LPWSTR>(g_state->dragTooltipText.data());
    SendMessageW(g_state->tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&info));
    const int offset = ScaleForDpi(20, GetDpiForWindow(hwnd));
    SendMessageW(g_state->tooltip, TTM_TRACKPOSITION, 0, MAKELPARAM(screen.x + offset, screen.y + offset));
    SendMessageW(g_state->tooltip, TTM_TRACKACTIVATE, TRUE, reinterpret_cast<LPARAM>(&info));
    InvalidateRect(hwnd, nullptr, FALSE);
}
bool IsTabDragMovement(HWND hwnd, size_t index, POINT start, POINT point) {
    if (abs(point.x - start.x) < GetSystemMetrics(SM_CXDRAG) &&
        abs(point.y - start.y) < GetSystemMetrics(SM_CYDRAG)) return false;
    RECT client{}; GetClientRect(hwnd, &client);
    const auto layout = LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd));
    // Small hand movement inside a tab is still a selection. Reordering or
    // detaching starts only when the pointer leaves the pressed tab.
    return index < layout.rects.size() && !PtInRect(&layout.rects[index], point);
}
