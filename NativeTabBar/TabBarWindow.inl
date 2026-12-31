bool SettingsBusy() {
    return g_state->settingsLoad.valid() || g_state->settingsWrite.valid();
}

void EditTabBarSettings(HWND hwnd) {
    if (SettingsBusy() || g_state->settingsLoadFailed) return;
    ScopedModalGuard modal;
    if (ShowSettingsDialog(hwnd, g_state->settings)) {
        PositionTabBar();
        InvalidateRect(hwnd, nullptr, TRUE);
    }
}

void StartWheelSave(double baseline, bool notify = true) {
    g_state->wheelSaveBaseline = baseline;
    const DWORD error = StartSettingsWrite(g_state->settingsWrite, g_state->settings);
    if (error == ERROR_SUCCESS) return;
    g_state->settings.fontSize = baseline;
    native_tabbar::DiagnosticEvent(L"settings-worker-start", error);
    if (notify) ModalMessageBox(g_state->tabBar, SettingsSaveError(error), L"NativeTabBar", MB_OK | MB_ICONWARNING);
}

void PollSettingsWork(ULONGLONG deadline = 0) {
    const bool ending = deadline != 0;
    // A pending startup read has no edits to flush during session shutdown.
    if (g_state->settingsLoad.valid() && g_state->settingsLoad.ready()) {
        auto loaded = g_state->settingsLoad.take();
        g_state->settingsLoadFailed = !loaded || !*loaded;
        if (!g_state->settingsLoadFailed) g_state->settings = std::move(**loaded);
        else if (!ending && !g_state->closeAfterFileJobs) ModalMessageBox(g_state->tabBar,
            UiText(L"設定を読み込めませんでした。設定を変更するには NativeTabBar を再起動してください。",
                L"Could not load settings. Restart NativeTabBar to edit them."),
            L"NativeTabBar", MB_OK | MB_ICONWARNING);
    } else if (g_state->settingsWrite.valid() && (ending || g_state->settingsWrite.ready())) {
        if (ending && !WaitForUiCompletion(g_state->settingsWrite.completionEvent(), deadline)) return;
        const double requested = g_state->settings.fontSize;
        auto result = g_state->settingsWrite.take();
        if (!result || result->error != ERROR_SUCCESS) {
            g_state->settings.fontSize = g_state->wheelSaveBaseline;
            if (!ending) ModalMessageBox(g_state->tabBar, SettingsSaveError(result ? result->error : ERROR_WRITE_FAULT),
                L"NativeTabBar", MB_OK | MB_ICONWARNING);
        } else {
            g_state->settings = std::move(result->settings);
            const double committed = g_state->settings.fontSize;
            if (requested != committed) {
                g_state->settings.fontSize = requested;
                StartWheelSave(committed, !ending);
                if (ending && g_state->settingsWrite.valid()) PollSettingsWork(deadline);
            }
        }
    } else return;
    const HWND bar = g_state->pendingTabBar ? g_state->pendingTabBar : g_state->tabBar;
    if (!ending && IsWindow(bar)) {
        PositionTabBar();
        InvalidateRect(bar, nullptr, TRUE);
    }
}

void UpdateTabBackdrop(HWND hwnd) {
    HIGHCONTRASTW contrast{ sizeof(contrast) };
    const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0)
        && (contrast.dwFlags & HCF_HIGHCONTRASTON);
    const BOOL dark = DetectDarkMode();
    // The bar may receive the broadcast before the hidden message window.
    // Switch text and discard the old Explorer colors together.
    if (g_state->darkMode != (dark != FALSE)) {
        g_state->darkMode = dark != FALSE;
        g_state->tabSurface = {};
        g_state->inactiveTabSurface = {};
        g_state->tabSurface.themePending = true;
    }
    // The DWM backdrop escapes SetWindowRgn, and rounding it casts a shadow
    // onto the Explorer pixels sampled below. Keep the popup opaque instead.
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, !highContrast);
    if (highContrast) g_state->tabSurface.themePending = false;
}

constexpr UINT_PTR kTabSurfaceTimer = 0x4d41;

void ScheduleTabSurface(HWND bar) {
    if (!GetWindowLongPtrW(bar, GWLP_USERDATA)) {
        KillTimer(bar, kTabSurfaceTimer);
        return;
    }
    // Wait for the owner's activation animation or move to settle.
    if (!SetTimer(bar, kTabSurfaceTimer, 300, nullptr)) g_state->tabSurface.themePending = false;
    InvalidateRect(bar, nullptr, FALSE);
}

void ResolveTabSurface(TabSurface& surface, const TabSurface& previous) {
    if (surface.selected == CLR_INVALID && surface.owner && surface.owner == previous.owner)
        surface.selected = previous.selected;
    const auto visible = surface.colors;
    for (int i = 1; i < TabSurface::segments; ++i) {
        if (visible[i]) continue;
        if (surface.owner && surface.owner == previous.owner)
            surface.colors[i] = previous.colors[i];
        if (surface.colors[i]) continue;
        for (int distance = 1; distance < TabSurface::segments; ++distance) {
            if (i > distance) surface.nearby[i] = visible[i - distance];
            if (!surface.nearby[i] && i + distance < TabSurface::segments)
                surface.nearby[i] = visible[i + distance];
            if (surface.nearby[i]) break;
        }
    }
    surface.colors.front() = surface.colors[1];
    surface.colors.back() = surface.colors[TabSurface::segments - 1];
    surface.nearby.front() = surface.nearby[1];
    surface.nearby.back() = surface.nearby[TabSurface::segments - 1];
}

// Look for a continuous strip inside the raised native tab, above its text and icon.
// Ignore the caption buttons, hidden windows and isolated changes such as separators.
COLORREF SelectedTabFill(HDC row, HWND owner, const RECT& bounds, int y, int offset, int dpi) {
    const int step = (std::max)(1, ScaleForDpi(12, dpi));
    const int end = bounds.right - bounds.left - ScaleForDpi(140, dpi);
    int run = 0;
    COLORREF previous = CLR_INVALID;
    const auto difference = [](COLORREF a, COLORREF b) {
        return (std::max)({ abs(GetRValue(a) - GetRValue(b)), abs(GetGValue(a) - GetGValue(b)),
            abs(GetBValue(a) - GetBValue(b)) });
    };
    for (int x = ScaleForDpi(20, dpi); x < end; x += step) {
        const COLORREF top = GetPixel(row, x, 0);
        const COLORREF fill = GetPixel(row, x, offset);
        if (top == CLR_INVALID || fill == CLR_INVALID || difference(top, fill) < 4) {
            run = 0;
            continue;
        }
        const POINT point{ bounds.left + x, y + offset };
        if (!MonitorFromPoint(point, MONITOR_DEFAULTTONULL) ||
            GetAncestor(WindowFromPoint(point), GA_ROOT) != owner ||
            GetAncestor(WindowFromPoint({ point.x, y }), GA_ROOT) != owner) {
            run = 0;
            continue;
        }
        run = run && difference(previous, fill) <= 3 ? run + 1 : 1;
        if (run == 3) return previous;
        previous = fill;
    }
    return CLR_INVALID;
}

void ReadTabSurface(HWND bar) {
    const HWND owner = GetWindow(bar, GW_OWNER);
    if (!owner || !IsWindowVisible(bar) || IsIconic(owner)) return;
    RECT frame{}, bounds{};
    if (FAILED(DwmGetWindowAttribute(owner, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) ||
        !GetWindowRect(bar, &bounds)) return;
    const int width = bounds.right - bounds.left;
    if (width < 2) return;
    // The narrow margin above Explorer's tabs has no captions or icons.
    const int dpi = GetDpiForWindow(owner);
    const int y = frame.top + ScaleForDpi(3, dpi);
    const int offset = ScaleForDpi(12, dpi) - ScaleForDpi(3, dpi);
    HDC screen = GetDC(nullptr);
    if (!screen) return;
    HDC row = CreateCompatibleDC(screen);
    HBITMAP bitmap = row ? CreateCompatibleBitmap(screen, width, offset + 1) : nullptr;
    HGDIOBJ old = bitmap ? SelectObject(row, bitmap) : nullptr;
    TabSurface surface{};
    if (old && old != HGDI_ERROR) {
        if (BitBlt(row, 0, 0, width, offset + 1, screen, bounds.left, y, SRCCOPY)) {
            surface.selected = SelectedTabFill(row, owner, bounds, y, offset, dpi);
            for (int i = 1; i < TabSurface::segments; ++i) {
                const int x = width * i / TabSurface::segments;
                const POINT point{ bounds.left + x, y };
                // WindowFromPoint can still hit Explorer where BitBlt returned offscreen black.
                if (!MonitorFromPoint(point, MONITOR_DEFAULTTONULL) ||
                    GetAncestor(WindowFromPoint(point), GA_ROOT) != owner) continue;
                const COLORREF c = GetPixel(row, x, 0);
                if (c != CLR_INVALID) surface.colors[i] = 0xff000000u | RGB(GetBValue(c), GetGValue(c), GetRValue(c));
            }
        }
        SelectObject(row, old);
    }
    if (bitmap) DeleteObject(bitmap);
    if (row) DeleteDC(row);
    ReleaseDC(nullptr, screen);
    surface.owner = owner;
    TabSurface& cached = owner == GetForegroundWindow() ? g_state->tabSurface : g_state->inactiveTabSurface;
    ResolveTabSurface(surface, cached);
    cached = surface;
    InvalidateRect(bar, nullptr, FALSE);
}

DWORD TabSurfaceColor(const TabSurface& surface, int x, int width, DWORD base) {
    const int position = x * TabSurface::segments;
    const int index = position / width;
    const auto color = [&](int i) {
        if (surface.colors[i]) return surface.colors[i];
        return surface.nearby[i] ? surface.nearby[i] : base;
    };
    const DWORD a = color(index), b = color(index + 1);
    if (a == b) return a;
    const int offset = position % width;
    const auto mix = [=](int left, int right) {
        return (left * (width - offset) + right * offset + width / 2) / width;
    };
    return 0xff000000u | RGB(mix(GetRValue(a), GetRValue(b)), mix(GetGValue(a), GetGValue(b)),
        mix(GetBValue(a), GetBValue(b)));
}

// Populate the background before any icons or text are rasterized.
void CompositeTabBackdrop(DWORD* pixels, int width, int height, COLORREF background, const TabSurface* surface) {
    const DWORD base = 0xff000000u | RGB(GetBValue(background), GetGValue(background), GetRValue(background));
    GdiFlush();
    // Reuse the gradient across rows while keeping pixel accesses contiguous.
    constexpr int blockWidth = 256;
    DWORD colors[blockWidth];
    for (int start = 0; start < width; start += blockWidth) {
        const int count = (std::min)(blockWidth, width - start);
        for (int x = 0; x < count; ++x)
            colors[x] = !surface ? 0 : surface->themePending ? base : TabSurfaceColor(*surface, start + x, width, base);
        for (int y = 0; y < height; ++y) {
            DWORD* row = pixels + static_cast<size_t>(y) * width + start;
            for (int x = 0; x < count; ++x) {
                const DWORD pixel = row[x] | 0xff000000u;
                row[x] = pixel == base ? colors[x] : pixel;
            }
        }
    }
}

void PaintTabBar(HWND hwnd) {
    PAINTSTRUCT paint{};
    HDC paintDc = BeginPaint(hwnd, &paint);
    const int dpi = GetDpiForWindow(hwnd);
    const auto scale = [dpi](int value) { return ScaleForDpi(value, dpi); };
    RECT rect{};
    GetClientRect(hwnd, &rect);
    // Present the complete bar at once. Direct painting exposes the cleared
    // background while shell titles are resolved and before Absorb is drawn.
    HDC bufferDc = CreateCompatibleDC(paintDc);
    void* pixels = nullptr;
    HBITMAP bitmap = nullptr;
    if (bufferDc && rect.right > 0 && rect.bottom > 0) {
        if (GetWindowLongPtrW(hwnd, GWLP_USERDATA)) {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = rect.right;
            info.bmiHeader.biHeight = -rect.bottom;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            bitmap = CreateDIBSection(paintDc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        }
        if (!bitmap) bitmap = CreateCompatibleBitmap(paintDc, rect.right, rect.bottom);
    }
    HGDIOBJ oldBitmap = bitmap ? SelectObject(bufferDc, bitmap) : nullptr;
    const bool buffered = oldBitmap && oldBitmap != HGDI_ERROR;
    HDC dc = buffered ? bufferDc : paintDc;
    COLORREF backgroundColor = g_state->darkMode ? RGB(38, 38, 38) : RGB(250, 250, 250);
    const bool useBackdrop = buffered && pixels;
    const HWND owner = GetWindow(hwnd, GW_OWNER);
    const bool active = owner && owner == GetForegroundWindow();
    const TabSurface empty{};
    const TabSurface& cached = active ? g_state->tabSurface : g_state->inactiveTabSurface;
    const TabSurface& surface = owner == cached.owner ? cached : empty;
    if (useBackdrop && !active) backgroundColor = g_state->darkMode ? RGB(32, 32, 32) : RGB(232, 232, 232);
    const COLORREF inactiveColor = g_state->darkMode ? RGB(45, 45, 45) : RGB(242, 245, 248);
    HBRUSH background = CreateSolidBrush(backgroundColor);
    FillRect(dc, &rect, background);
    DeleteObject(background);
    // GDI must blend glyph edges with the final gradient, not a temporary solid fill.
    if (useBackdrop) CompositeTabBackdrop(static_cast<DWORD*>(pixels), rect.right, rect.bottom, backgroundColor, &surface);
    HPEN borderPen = CreatePen(PS_SOLID, 1, g_state->darkMode ? RGB(110, 110, 110) : RGB(150, 160, 170));
    HGDIOBJ oldBorderPen = SelectObject(dc, borderPen);
    HGDIOBJ oldBorderBrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    RoundRect(dc, 0, 0, rect.right - 1, rect.bottom - 1, 14, 14);
    SelectObject(dc, oldBorderBrush);
    SelectObject(dc, oldBorderPen);
    DeleteObject(borderPen);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, g_state->darkMode ? RGB(235, 235, 235) : RGB(32, 32, 32));
    LOGFONTW logFont = TabFont(dpi);
    HFONT font = CreateFontIndirectW(&logFont);
    HGDIOBJ oldFont = font != nullptr ? SelectObject(dc, font) : nullptr;
    const auto& paths = DisplayedTabPaths();
    const size_t displayedActive = DisplayedActiveTab();
    TabLayout layout = LayoutTabs(rect.right, paths.size(), GetDpiForWindow(hwnd));
    if (!paths.empty()) {
        const auto& titles = layout.titles;
        for (size_t i = 0; i < paths.size() && i < layout.rects.size(); ++i) {
            RECT tab = layout.rects[i];
            const int tabWidth = tab.right - tab.left;
            const COLORREF activeColor = useBackdrop && surface.selected != CLR_INVALID ? surface.selected :
                (g_state->darkMode ? RGB(44, 44, 44) : RGB(243, 243, 243));
            HBRUSH tabBrush = i == displayedActive || !useBackdrop ?
                CreateSolidBrush(i == displayedActive ? activeColor : inactiveColor) : nullptr;
            const bool dragSource = g_state->dragging && i == g_state->dragIndex;
            HPEN tabPen = CreatePen(PS_SOLID, dragSource ? scale(3) : 1,
                dragSource
                    ? (g_state->darkMode ? RGB(255, 180, 70) : RGB(190, 90, 0))
                    : (i == displayedActive
                        ? (g_state->darkMode ? RGB(120, 190, 255) : RGB(160, 160, 160))
                        : (g_state->darkMode ? RGB(95, 95, 95) : RGB(185, 195, 205))));
            HGDIOBJ oldPen = SelectObject(dc, tabPen);
            HGDIOBJ oldBrush = SelectObject(dc, tabBrush ? tabBrush : GetStockObject(HOLLOW_BRUSH));
            RoundRect(dc, tab.left, tab.top + 2, tab.right, tab.bottom + 1, 10, 10);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(tabPen);
            if (tabBrush) DeleteObject(tabBrush);
            int tabHeight = tab.bottom - tab.top;
            if (tabWidth >= scale(48)) {
                HICON icon = TabIcon(paths[i]);
                if (icon) DrawIconEx(dc, tab.left + scale(6), tab.top + max(0, (tabHeight - scale(16)) / 2), icon, scale(16), scale(16), 0, nullptr, DI_NORMAL);
                else {
                    RECT folder{tab.left + scale(6), tab.top + max(0, (tabHeight - scale(12)) / 2), tab.left + scale(22), tab.top + max(0, (tabHeight - scale(12)) / 2) + scale(12)};
                    HBRUSH fallback = CreateSolidBrush(RGB(245, 190, 65));
                    FillRect(dc, &folder, fallback);
                    RECT flap{folder.left, folder.top - scale(3), folder.left + scale(7), folder.top};
                    FillRect(dc, &flap, fallback); DeleteObject(fallback);
                }
                RECT closeRect = TabCloseRect(tab, dpi);
                closeRect.right -= scale(2);
                if (i < g_state->tabState.Paths().size()) {
                    const COLORREF previousColor = GetTextColor(dc);
                    if (i == g_state->hoveredClose) {
                        const int diameter = min(closeRect.right - closeRect.left, closeRect.bottom - closeRect.top);
                        const int left = closeRect.left + (closeRect.right - closeRect.left - diameter) / 2;
                        const int top = closeRect.top + (closeRect.bottom - closeRect.top - diameter) / 2 + scale(2);
                        HBRUSH hoverBrush = CreateSolidBrush(RGB(196, 43, 28));
                        HGDIOBJ previousBrush = SelectObject(dc, hoverBrush);
                        HGDIOBJ previousPen = SelectObject(dc, GetStockObject(NULL_PEN));
                        Ellipse(dc, left, top, left + diameter, top + diameter + scale(2));
                        SelectObject(dc, previousPen);
                        SelectObject(dc, previousBrush);
                        DeleteObject(hoverBrush);
                        SetTextColor(dc, RGB(255, 255, 255));
                    }
                    DrawTextW(dc, L"x", -1, &closeRect, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
                    SetTextColor(dc, previousColor);
                }
            }
            tab.left += tabWidth >= scale(48) ? scale(28) : scale(2);
            tab.right -= tabWidth >= scale(48) ? scale(24) : scale(2);
            const auto title = titles[i].View();
            DrawTextW(dc, title.empty() ? L"" : title.data(), static_cast<int>(title.size()), &tab, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
    }
    if (g_state->dragging && g_state->dragTargetIndex < layout.rects.size() &&
        g_state->dragTargetIndex != g_state->dragIndex) {
        const RECT& target = layout.rects[g_state->dragTargetIndex];
        const int x = g_state->dragTargetIndex < g_state->dragIndex ? target.left : target.right;
        RECT marker{x - scale(2), target.top + scale(2), x + scale(2), target.bottom};
        HBRUSH markerBrush = CreateSolidBrush(g_state->darkMode ? RGB(120, 190, 255) : RGB(30, 105, 190));
        FillRect(dc, &marker, markerBrush);
        DeleteObject(markerBrush);
    }
    RECT absorbZone = AbsorbZoneRect(rect.right, rect.bottom, GetDpiForWindow(hwnd));
    HPEN absorbPen = CreatePen(PS_SOLID, 1, g_state->darkMode ? RGB(110, 150, 190) : RGB(100, 130, 165));
    HGDIOBJ oldPen = SelectObject(dc, absorbPen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(HOLLOW_BRUSH));
    RoundRect(dc, absorbZone.left, absorbZone.top, absorbZone.right, absorbZone.bottom, 8, 8);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(absorbPen);
    SetTextColor(dc, g_state->darkMode ? RGB(180, 200, 220) : RGB(70, 90, 115));
    DrawTextW(dc, UiText(L"吸収", L"Absorb"), -1, &absorbZone, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    RECT addButton = AddButtonRect(layout, dpi);
    SetTextColor(dc, g_state->darkMode ? RGB(235, 235, 235) : RGB(32, 32, 32));
    DrawTextW(dc, L"+", -1, &addButton, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    if (oldFont != nullptr) SelectObject(dc, oldFont);
    if (font != nullptr) DeleteObject(font);
    if (buffered) {
        BitBlt(paintDc, 0, 0, rect.right, rect.bottom, bufferDc, 0, 0, SRCCOPY);
        SelectObject(bufferDc, oldBitmap);
    }
    if (bitmap) DeleteObject(bitmap);
    if (bufferDc) DeleteDC(bufferDc);
    EndPaint(hwnd, &paint);
}

void AddPickedTab(std::wstring_view path) {
    native_tabbar::TabState proposed = g_state->tabState;
    if (proposed.AddObservedLocation(path)) BeginTabChange(std::move(proposed));
}

void DuplicateSelectedTab(size_t selected) {
    native_tabbar::TabState proposed = g_state->tabState;
    if (proposed.DuplicateAt(selected)) BeginTabChange(std::move(proposed));
}

void TraceTabHit(HWND hwnd, const wchar_t* phase, const TabLayout& layout, POINT point, int dpi) {
    native_tabbar::DiagnosticErrorGuard guard;
    if (!native_tabbar::DiagnosticsEnabled()) return;
    RECT client{};
    GetClientRect(hwnd, &client);
    const size_t hit = HitTestTab(layout, point);
    const bool tab = hit < layout.rects.size();
    const RECT bounds = tab ? layout.rects[hit] : RECT{};
    const RECT close = TabCloseRect(bounds, dpi);
    const RECT add = AddButtonRect(layout, dpi);
    const RECT absorb = AbsorbZoneRect(client.right, client.bottom, dpi);
    const wchar_t* target = tab ? (PtInRect(&close, point) ? L"close" : L"tab") :
        !PtInRect(&client, point) ? L"outside" : PtInRect(&add, point) ? L"add" :
        PtInRect(&absorb, point) ? L"absorb" : L"background";
    ControlPanelTrace(L"TabHit phase=%s hwnd=%p x=%ld y=%ld target=%s index=%lld rect=%ld,%ld,%ld,%ld "
        L"client=%ld,%ld dpi=%d rects=%llu count=%llu pending=%d closing=%d deferred=%d",
        phase, hwnd, point.x, point.y, target, tab ? static_cast<long long>(hit) : -1LL,
        bounds.left, bounds.top, bounds.right, bounds.bottom, client.right, client.bottom, dpi,
        static_cast<unsigned long long>(layout.rects.size()), static_cast<unsigned long long>(DisplayedTabPaths().size()),
        !!g_state->pendingTabs, g_state->pendingCloseIndex != static_cast<size_t>(-1), !!g_state->deferredClick);
}

// UI thread only. ReleaseCapture sends WM_CAPTURECHANGED synchronously.
static const wchar_t* tabReleaseReason = nullptr;

void ReleaseTabCapture(const wchar_t* reason) {
    const wchar_t* previous = tabReleaseReason;
    tabReleaseReason = reason;
    const BOOL released = ReleaseCapture();
    tabReleaseReason = previous;
    if (!released) ControlPanelTrace(L"TabCapture release-failed reason=%s", reason);
}

void CaptureTabPress(HWND hwnd, const wchar_t* reason) {
    // A duplicate button-down can arrive while activating Explorer. Recapturing
    // the same HWND sends WM_CAPTURECHANGED during the new press.
    if (GetCapture() == hwnd) {
        ControlPanelTrace(L"TabCapture retained reason=%s hwnd=%p", reason, hwnd);
        return;
    }
    const HWND previous = SetCapture(hwnd);
    native_tabbar::DiagnosticErrorGuard guard;
    if (native_tabbar::DiagnosticsEnabled())
        ControlPanelTrace(L"TabCapture set reason=%s hwnd=%p previous=%p current=%p", reason, hwnd, previous, GetCapture());
}

LRESULT CALLBACK TabBarProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (!g_state) return DefWindowProcW(hwnd, message, wParam, lParam);
    UiDiagnosticDuration duration(L"TabBarProc", message);
    if (message == WM_NCDESTROY && g_state && hwnd == g_state->pendingTabBar)
        g_state->pendingTabBar = nullptr;
    if (g_state && (message == WM_MOUSEMOVE || message == WM_MOUSELEAVE)) {
        size_t hoveredClose = static_cast<size_t>(-1);
        if (message == WM_MOUSEMOVE) {
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            RECT client{};
            GetClientRect(hwnd, &client);
            const int dpi = GetDpiForWindow(hwnd);
            const TabLayout layout = LayoutTabs(client.right, DisplayedTabPaths().size(), dpi);
            const size_t index = HitTestTab(layout, point);
            UpdateTabTooltipAtIndex(hwnd, index);
            if (index < layout.rects.size() && index < g_state->tabState.Paths().size()) {
                const RECT close = TabCloseRect(layout.rects[index], dpi);
                if (PtInRect(&close, point)) hoveredClose = index;
            }
            TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tracking);
        } else {
            UpdateTabTooltip(hwnd, POINT{-1, -1});
        }
        if (g_state->hoveredClose != hoveredClose) {
            g_state->hoveredClose = hoveredClose;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }
    if (message == WM_SETCURSOR && g_state && !g_state->asyncDrops.empty() && LOWORD(lParam) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, IDC_APPSTARTING));
        return TRUE;
    }
    if (message == WM_NCHITTEST) return HTCLIENT;
    if (g_state && (message == WM_LBUTTONDOWN || message == WM_LBUTTONUP))
        ControlPanelTrace(L"TabInput message=%u x=%d y=%d active=%llu navigating=%d messageAgeMs=%lu", message,
            GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam),
            static_cast<unsigned long long>(g_state->tabState.ActiveIndex()), g_state->navigating,
            static_cast<DWORD>(GetTickCount64()) - static_cast<DWORD>(GetMessageTime()));
    // Capture a complete selection gesture while navigation owns the normal
    // input path. Keep intercepting its release even if navigation finishes.
    if (g_state && message == WM_LBUTTONDOWN) {
        g_state->discardSelectionRelease = false;
        // The non-activating bar must explicitly foreground its Explorer on a click.
        RECT client{};
        GetClientRect(hwnd, &client);
        const int dpi = GetDpiForWindow(hwnd);
        const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        const auto layout = LayoutTabs(client.right, DisplayedTabPaths().size(), dpi);
        const RECT absorbZone = AbsorbZoneRect(client.right, client.bottom, dpi);
        TraceTabHit(hwnd, L"down", layout, point, dpi);
        if ((HitTestTab(layout, point) < layout.rects.size() || PtInRect(&absorbZone, point)) &&
            IsWindow(g_state->explorer)) {
            SetForegroundWindow(g_state->explorer);
        }
    }
    if (g_state && message == WM_LBUTTONUP && g_state->discardSelectionRelease) {
        g_state->discardSelectionRelease = false;
        ControlPanelTrace(L"TabInput up ignored=discarded-release");
        return 0;
    }
    const bool blocked = g_state && (g_state->pendingTabs ||
        g_state->pendingCloseIndex != static_cast<size_t>(-1));
    if (g_state && (blocked || g_state->deferredClick)) {
        if (message == WM_LBUTTONDOWN) {
            g_state->deferredClick = true;
            g_state->deferredClickStart = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            g_state->deferredClickPaths = g_state->tabState.Paths();
            g_state->deferredClickIndex = static_cast<size_t>(-1);
            // Structural transactions still protect close/add/history indices.
            if (g_state->pendingTabs && g_state->pendingTabs->Paths() == g_state->tabState.Paths()) {
                RECT client{}; GetClientRect(hwnd, &client);
                const auto layout = LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd));
                const size_t hit = HitTestTab(layout, g_state->deferredClickStart);
                if (hit < layout.rects.size()) {
                    const RECT close = TabCloseRect(layout.rects[hit], GetDpiForWindow(hwnd));
                    if (!PtInRect(&close, g_state->deferredClickStart)) g_state->deferredClickIndex = hit;
                }
            }
            CaptureTabPress(hwnd, L"deferred");
            return 0;
        }
        if (message == WM_MOUSEMOVE && g_state->deferredClick) {
            if (IsTabDragMovement(hwnd, g_state->deferredClickIndex, g_state->deferredClickStart,
                POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)})) {
                if (g_state->deferredClickIndex != static_cast<size_t>(-1))
                    ControlPanelTrace(L"TabInput deferred ignored=drag-movement");
                g_state->deferredClickIndex = static_cast<size_t>(-1);
            }
            return 0;
        }
        if (message == WM_LBUTTONUP) {
            const size_t index = g_state->deferredClickIndex;
            RECT client{}; GetClientRect(hwnd, &client);
            const auto layout = LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd));
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            TraceTabHit(hwnd, L"deferred-up", layout, point, GetDpiForWindow(hwnd));
            const bool samePaths = g_state->deferredClick && SameSelectionPaths(g_state->deferredClickPaths, g_state->tabState.Paths());
            bool select = samePaths &&
                index < layout.rects.size() && HitTestTab(layout, point) == index;
            if (select) {
                const RECT close = TabCloseRect(layout.rects[index], GetDpiForWindow(hwnd));
                select = !PtInRect(&close, point);
            }
            ControlPanelTrace(L"TabInput deferred index=%lld samePaths=%d select=%d",
                index == static_cast<size_t>(-1) ? -1LL : static_cast<long long>(index), samePaths, select);
            g_state->deferredClick = false;
            g_state->deferredClickIndex = static_cast<size_t>(-1);
            g_state->deferredClickPaths.clear();
            if (GetCapture() == hwnd) ReleaseTabCapture(L"deferred-up");
            if (select) RequestTabSelection(index);
            return 0;
        }
        if (message == WM_RBUTTONUP) return 0;
    }
    if (message == WM_LBUTTONDOWN && g_state != nullptr) {
        POINT clickPoint{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        g_state->dragIndex = g_state->tabState.Paths().size();
        g_state->detachedDragLaunched = false;
        RECT client{};
        GetClientRect(hwnd, &client);
        TabLayout layout = LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd));
        g_state->dragIndex = HitTestTab(layout, clickPoint);
        g_state->dragTargetIndex = g_state->dragIndex;
        g_state->closePressed = static_cast<size_t>(-1);
        if (g_state->dragIndex < g_state->tabState.Paths().size()) {
            RECT tabRect = layout.rects[g_state->dragIndex];
            const RECT closeRect = TabCloseRect(tabRect, GetDpiForWindow(hwnd));
            if (PtInRect(&closeRect, clickPoint)) {
                g_state->closePressed = g_state->dragIndex;
                g_state->dragIndex = g_state->tabState.Paths().size();
                CaptureTabPress(hwnd, L"close");
                return 0;
            }
        }
        g_state->dragStartX = clickPoint.x;
        g_state->dragStartY = GET_Y_LPARAM(lParam);
        g_state->dragging = false;
        // Delegate background dragging to the current Explorer's native move loop.
        // The bar itself remains positioned by PositionTabBar.
        const RECT absorbZone = AbsorbZoneRect(client.right, client.bottom, GetDpiForWindow(hwnd));
        if ((IsFolderDropZone(hwnd, clickPoint) || PtInRect(&absorbZone, clickPoint)) && IsWindow(g_state->explorer)) {
            POINT screenPoint = clickPoint;
            if (ClientToScreen(hwnd, &screenPoint)) {
                if (GetCapture() == hwnd) ReleaseTabCapture(L"move-window");
                SetForegroundWindow(g_state->explorer);
                if (PostMessageW(g_state->explorer, WM_NCLBUTTONDOWN, HTCAPTION,
                    MAKELPARAM(screenPoint.x, screenPoint.y))) {
                    // A release over a tab or '+' must not become a click.
                    g_state->discardSelectionRelease = true;
                    ControlPanelTrace(L"TabInput discard=move-window");
                }
            }
            return 0;
        }
        if (g_state->dragIndex < g_state->tabState.Paths().size()) CaptureTabPress(hwnd, L"tab");
        return 0;
    }
    if (message == WM_MOUSEMOVE && g_state != nullptr && !g_state->detachedDragLaunched &&
        g_state->dragIndex < g_state->tabState.Paths().size() && (wParam & MK_LBUTTON) != 0) {
        int x = GET_X_LPARAM(lParam);
        if (!g_state->dragging && IsTabDragMovement(hwnd, g_state->dragIndex,
            POINT{g_state->dragStartX, g_state->dragStartY}, POINT{x, GET_Y_LPARAM(lParam)})) {
            UpdateTabTooltip(hwnd, POINT{-1, -1});
            g_state->dragging = true;
        }
        if (g_state->dragging)
            UpdateTabDragFeedback(hwnd, POINT{x, GET_Y_LPARAM(lParam)});
        return 0;
    }
    if (message == WM_MOUSEWHEEL && g_state != nullptr && (GET_KEYSTATE_WPARAM(wParam) & (MK_CONTROL | MK_SHIFT)) == MK_CONTROL &&
        !(GetKeyState(VK_MENU) & 0x8000) && GET_WHEEL_DELTA_WPARAM(wParam) != 0) {
        const int total = g_state->fontWheelRemainder + GET_WHEEL_DELTA_WPARAM(wParam);
        const int delta = total / WHEEL_DELTA;
        g_state->fontWheelRemainder = total % WHEEL_DELTA;
        if (!delta) return 0;
        if (g_state->settingsLoad.valid() || g_state->settingsLoadFailed || g_state->closeAfterFileJobs) return 0;
        const double previous = g_state->settings.fontSize;
        g_state->settings.fontSize = max(8.0, min(32.0, previous + delta));
        if (g_state->settings.fontSize == previous) return 0;
        if (!g_state->settingsWrite.valid()) StartWheelSave(previous);
        PositionTabBar();
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    if (message == WM_CANCELMODE) ControlPanelTrace(L"TabCapture cancel-mode hwnd=%p", hwnd);
    if (message == WM_CAPTURECHANGED && g_state != nullptr) {
        const HWND next = reinterpret_cast<HWND>(lParam);
        if (next == hwnd) {
            ControlPanelTrace(L"TabCapture retained reason=same-window hwnd=%p", hwnd);
            return 0;
        }
        ControlPanelTrace(L"TabCapture changed hwnd=%p reason=%s next=%p deferred=%d closePressed=%d tabPressed=%d dragging=%d",
            hwnd, tabReleaseReason ? tabReleaseReason : (next ? L"transfer" : L"unknown-release"), next,
            !!g_state->deferredClick, g_state->closePressed != static_cast<size_t>(-1),
            g_state->dragIndex < g_state->tabState.Paths().size(), !!g_state->dragging);
        HideTabDragFeedback(hwnd);
        if (g_state->deferredClick || g_state->closePressed != static_cast<size_t>(-1) ||
            g_state->dragIndex < g_state->tabState.Paths().size())
            g_state->discardSelectionRelease = true;
        g_state->deferredClick = false;
        g_state->deferredClickIndex = static_cast<size_t>(-1);
        g_state->deferredClickPaths.clear();
        g_state->closePressed = static_cast<size_t>(-1);
        g_state->dragging = false;
        g_state->dragIndex = g_state->tabState.Paths().size();
        g_state->dragTargetIndex = static_cast<size_t>(-1);
        return 0;
    }
    if (message == WM_LBUTTONUP && g_state != nullptr) {
        if (g_state->closePressed != static_cast<size_t>(-1)) {
            size_t index = g_state->closePressed;
            g_state->closePressed = static_cast<size_t>(-1);
            ReleaseTabCapture(L"close-up");
            RECT client{};
            GetClientRect(hwnd, &client);
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            TabLayout layout = LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd));
            TraceTabHit(hwnd, L"close-up", layout, point, GetDpiForWindow(hwnd));
            if (index < layout.rects.size()) {
                const RECT closeRect = TabCloseRect(layout.rects[index], GetDpiForWindow(hwnd));
                if (PtInRect(&closeRect, point)) CloseTab(index);
            }
            return 0;
        }
        HideTabDragFeedback(hwnd);
        bool wasDragging = g_state->dragging;
        size_t releasedIndex = g_state->dragIndex;
        size_t dropTarget = g_state->dragTargetIndex;
        // Retire the press before ReleaseCapture synchronously sends WM_CAPTURECHANGED.
        g_state->dragIndex = g_state->tabState.Paths().size();
        if (GetCapture() == hwnd) ReleaseTabCapture(wasDragging ? L"drag-up" : L"tab-up");
        g_state->dragTargetIndex = static_cast<size_t>(-1);
        g_state->dragging = false;
        if (wasDragging) {
            ControlPanelTrace(L"TabInput up ignored=drag index=%llu", static_cast<unsigned long long>(releasedIndex));
            POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &point);
            RECT bar{}, explorer{};
            GetWindowRect(hwnd, &bar);
            GetWindowRect(g_state->explorer, &explorer);
            if (PtInRect(&bar, point)) {
                POINT clientPoint = point;
                ScreenToClient(hwnd, &clientPoint);
                dropTarget = TabReorderTarget(hwnd, clientPoint, releasedIndex);
                if (releasedIndex < g_state->tabState.Paths().size() && dropTarget < g_state->tabState.Paths().size() &&
                    dropTarget != releasedIndex && g_state->tabState.Move(releasedIndex, dropTarget)) {
                    SaveTabs();
                    PositionTabBar();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            } else if (!PtInRect(&explorer, point) && releasedIndex < g_state->tabState.Paths().size()) {
                auto paths = g_state->tabState.Paths();
                if (OpenIndependentExplorer(hwnd, paths[releasedIndex], true)) {
                    // Launch acceptance is not confirmation of a new Explorer view.
                    g_state->detachedSourceIndex = releasedIndex;
                    g_state->detachedSourcePaths = std::move(paths);
                    if (g_state->messageWindow) PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
                }
            }
            return 0;
        }
        int x = GET_X_LPARAM(lParam);
        RECT client{};
        GetClientRect(hwnd, &client);
        const int dpi = GetDpiForWindow(hwnd);
        const auto& paths = DisplayedTabPaths();
        const TabLayout layout = LayoutTabs(client.right, paths.size(), dpi);
        const RECT addButton = AddButtonRect(layout, dpi);
        TraceTabHit(hwnd, L"up", layout, POINT{x, GET_Y_LPARAM(lParam)}, dpi);
        if (PtInRect(&addButton, POINT{x, GET_Y_LPARAM(lParam)})) {
            TitleText selectedPath;
            if (!PickFolder(hwnd, selectedPath)) return 0;
            AddPickedTab(selectedPath.View());
            return 0;
        }
        size_t hit = HitTestTab(layout, POINT{x, GET_Y_LPARAM(lParam)});
        if (hit < paths.size()) {
            RequestTabSelection(hit);
        }
        return 0;
    }
    if (message == WM_RBUTTONUP && g_state != nullptr) {
        size_t selected = g_state->tabState.Paths().size();
        RECT client{};
        GetClientRect(hwnd, &client);
        TabLayout layout = LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd));
        selected = HitTestTab(layout, POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)});
        g_state->menuOpen = true;
        SetForegroundWindow(g_state->explorer);
        HMENU menu = CreatePopupMenu();
        POINT point{};
        GetCursorPos(&point);
        UINT command = 0;
        const auto originalHistory = g_state->tabState.ClosedPaths();
        AppendMenuW(menu, g_state->tabState.HasClosedTabs() ? MF_STRING : (MF_STRING | MF_GRAYED), 14, UiText(L"閉じたタブを開く", L"Reopen closed tabs"));
        AppendHistoryMenu(menu);
        if (selected >= g_state->tabState.Paths().size()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (g_state->transfer.valid() ? MF_GRAYED : 0), 16, UiText(L"タブリストをエクスポート...", L"Export tab list..."));
        AppendMenuW(menu, MF_STRING | (TabListImportBusy() ? MF_GRAYED : 0), 17,
            UiText(L"タブリストをインポート...", L"Import tab list..."));
        if (selected < g_state->tabState.Paths().size()) {
            const auto originalPaths = g_state->tabState.Paths();
            AppendMenuW(menu, MF_STRING, 1, UiText(L"閉じる", L"Close"));
            AppendMenuW(menu, MF_STRING, 2, UiText(L"パスをコピー", L"Copy path"));
            AppendMenuW(menu, MF_STRING, 3, UiText(L"タブを複製", L"Duplicate tab"));
            AppendMenuW(menu, MF_STRING | ((g_state->detachedPresentationPending || g_state->detachedLaunch.valid()) ? MF_GRAYED : 0), 4, UiText(L"新しいウインドウで開く", L"Open in new window"));
            AppendMenuW(menu, selected + 1 < g_state->tabState.Paths().size() ? MF_STRING : (MF_STRING | MF_GRAYED), 5, UiText(L"右側のタブを閉じる", L"Close tabs to the right"));
            AppendMenuW(menu, selected > 0 ? MF_STRING : (MF_STRING | MF_GRAYED), 6, UiText(L"左側のタブを閉じる", L"Close tabs to the left"));
            command = ModalPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, hwnd);
            if (command >= 1 && command <= 6 && g_state->tabState.Paths() != originalPaths) command = 0;
            if (command == 2) {
                if (!CopyToClipboard(g_state->tabState.Paths()[selected]))
                    ModalMessageBox(hwnd, UiText(L"パスをコピーできませんでした。", L"Could not copy the path."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
            } else if (command == 3) {
                DuplicateSelectedTab(selected);
            } else if (command == 4) {
                OpenIndependentExplorer(hwnd, g_state->tabState.Paths()[selected]);
            } else if (command == 5) {
                CloseTabRange(selected + 1, g_state->tabState.Paths().size());
                InvalidateRect(hwnd, nullptr, TRUE);
            } else if (command == 6) {
                CloseTabRange(0, selected);
                InvalidateRect(hwnd, nullptr, TRUE);
            } else if (command == 1) {
                CloseTab(selected);
            } else if (command == 14) {
                BeginHistoryRestore();
            }
        } else {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | ((SettingsBusy() || g_state->settingsLoadFailed) ? MF_GRAYED : 0), 15, UiText(L"設定...", L"Settings..."));
            command = ModalPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, hwnd);
            if (command == 15) EditTabBarSettings(hwnd);
            if (command == 14) {
                BeginHistoryRestore();
            }
            if (command == 14) InvalidateRect(hwnd, nullptr, TRUE);
        }
        if (command >= 100 && g_state->tabState.ClosedPaths() == originalHistory) {
            BeginHistoryRestore(command - 100);
        }
        DestroyMenu(menu);
        if (command == 16 || command == 17) TransferTabList(hwnd, command == 16);
        g_state->menuOpen = false;
        SetForegroundWindow(g_state->explorer);
        return 0;
    }
    if (message == WM_DROPFILES && g_state != nullptr) {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        // OLE owns drops after successful registration. Ignore legacy delivery
        // so an optimized MOVE returning NONE cannot start the operation twice.
        if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_ACCEPTFILES) == 0) {
            DragFinish(drop);
            return 0;
        }
        POINT clientPoint{};
        DragQueryPoint(drop, &clientPoint);
        bool folderZone = IsFolderDropZone(hwnd, clientPoint);
        if ((folderZone && CanAcceptFolderDrop(hwnd, clientPoint)) || IsDropZone(hwnd, clientPoint, false)) {
            std::wstring_view destination;
            if (!folderZone) {
                RECT client{}; GetClientRect(hwnd, &client);
                size_t index = HitTestTab(LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd)), clientPoint);
                if (index < g_state->tabState.Paths().size()) destination = g_state->tabState.Paths()[index];
            }
            HandleDroppedFiles(hwnd, ReadDroppedFiles(drop), folderZone, 0, destination);
        }
        DragFinish(drop);
        return 0;
    }
    if (message == WM_CREATE || message == WM_SETTINGCHANGE || message == WM_THEMECHANGED ||
        message == WM_DWMCOMPOSITIONCHANGED) {
        UpdateTabBackdrop(hwnd);
        ScheduleTabSurface(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    if (message == WM_TIMER && wParam == kTabSurfaceTimer) {
        KillTimer(hwnd, kTabSurfaceTimer);
        // A timer message may already be queued when high contrast disables sampling.
        if (g_state && GetWindowLongPtrW(hwnd, GWLP_USERDATA)) {
            if (g_state->tabSurface.themePending) {
                g_state->tabSurface.themePending = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            ReadTabSurface(hwnd);
        }
        return 0;
    }
    if (message == WM_MOVE || message == WM_SIZE || (message == WM_SHOWWINDOW && wParam))
        ScheduleTabSurface(hwnd);
    if (message == WM_SIZE) {
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    if (message == WM_DPICHANGED) {
        g_state->tabIcons.clear();
        PositionTabBar();
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    if (message == WM_PAINT) {
        PaintTabBar(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}
