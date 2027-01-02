#include "WideFormat.h"
#include "WideText.h"
#include "DiagnosticLog.h"
#include <windows.h>
#include <optional>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "comctl32.lib")
#include <shellapi.h>
#include <exdisp.h>
#include <shldisp.h>
#include <servprov.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cwctype>
#include <winreg.h>
#include <sddl.h>
#include <map>
#include <set>
#include <memory>
#include <deque>
#include <list>
#include <cstdarg>
#include <cstddef>
#include <cstring>
#include <atomic>
#include <wrl/wrappers/corewrappers.h>
#include <new>
#include <winver.h>
#include <dwmapi.h>
#pragma comment(lib, "version.lib")
#pragma comment(lib, "dwmapi.lib")

#include "ShellExplorer.h"
#include "TabState.h"
#include "SharedArray.h"
#include "UserDataPath.h"
#include "NativeSettings.h"
#include "resource.h"
#include "NativeUi.h"
#include "DroppedData.h"
#include "DroppedFileOperations.h"
#include "AsyncDrop.h"
#include "WinEventRelay.h"

namespace {
constexpr wchar_t kClassName[] = L"NativeTabBar.NativeShell";
constexpr wchar_t kBarClassName[] = L"NativeTabBar.NativeTabBar";
constexpr wchar_t kMutexName[] = L"NativeTabBar_Application_Mutex";
constexpr wchar_t kStartupValueName[] = L"NativeTabBar";
constexpr wchar_t kInstallArgument[] = L"--native-setup-install";
constexpr wchar_t kUninstallArgument[] = L"--native-setup-uninstall";
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kPollTimer = 1;
constexpr UINT kTransitionTimer = 2;
constexpr ULONGLONG kHostLaunchTimeoutMs = 30000;
constexpr UINT kProcessExplorerMessage = WM_APP + 2;
constexpr UINT kPositionExplorerMessage = WM_APP + 3;
using native_tabbar::kWinEventMessage;
constexpr UINT kFolderRemovedMessage = WM_APP + 5;
constexpr UINT kTabSaveMessage = WM_APP + 6;
constexpr int kBaseTabBarHeight = 36;
constexpr int kFolderDropZoneWidth = 92;
constexpr int kAbsorbZoneWidth = 96;
constexpr int kAddButtonWidth = 42;
constexpr int kHiddenWindowCoordinate = -32000;

int ScaleForDpi(int value, int dpi) { return MulDiv(value, dpi > 0 ? dpi : USER_DEFAULT_SCREEN_DPI, USER_DEFAULT_SCREEN_DPI); }

RECT AbsorbZoneRect(int width, int height, int dpi) {
    return RECT{ max(0, width - ScaleForDpi(kAbsorbZoneWidth, dpi)), 4, width - 4, height - 4 };
}

int TabLimit(int width, int dpi = USER_DEFAULT_SCREEN_DPI) {
    return max(ScaleForDpi(8, dpi), width - ScaleForDpi(kFolderDropZoneWidth + kAbsorbZoneWidth + kAddButtonWidth + 4, dpi));
}

using TitleText = native_tabbar::SharedTextBuffer<wchar_t>;
using TitleList = native_tabbar::SharedArray<TitleText>;
using WidthList = native_tabbar::SharedArray<int>;

struct TabLayout final {
    native_tabbar::SharedArray<RECT> rects;
    TitleList titles;
    int rows = 1;
    int rowHeight = kBaseTabBarHeight;
};

int TabRowHeight(int dpi);
bool LayoutTitles(size_t count, TitleList& result);
bool MeasuredTabWidths(const TitleList& titles, int dpi, WidthList& measured);

TabLayout LayoutTabs(int width, size_t count, int dpi = USER_DEFAULT_SCREEN_DPI) {
    TabLayout layout;
    layout.rowHeight = TabRowHeight(dpi);
    if (count == 0) return layout;
    WidthList preferred;
    if (!LayoutTitles(count, layout.titles) || !MeasuredTabWidths(layout.titles, dpi, preferred) ||
        !layout.rects.Allocate(count)) return layout;
    const int gap = ScaleForDpi(4, dpi), margin = ScaleForDpi(8, dpi), inset = ScaleForDpi(2, dpi);
    const int available = max(1, TabLimit(width, dpi) - margin);
    int left = margin, row = 0;
    for (size_t i = 0; i < count; ++i) {
        const int tabWidth = min(available, preferred[i]);
        if (left > margin && left + tabWidth > margin + available) { ++row; left = margin; }
        layout.rects[i] = RECT{left, row * layout.rowHeight + inset, left + tabWidth, (row + 1) * layout.rowHeight - inset};
        left += tabWidth + gap;
    }
    layout.rows = row + 1;
    return layout;
}

RECT AddButtonRect(const TabLayout& layout, int dpi) {
    const int left = layout.rects.empty() ? ScaleForDpi(8, dpi) : layout.rects.back().right + ScaleForDpi(4, dpi);
    const int top = layout.rects.empty() ? ScaleForDpi(2, dpi) : layout.rects.back().top;
    return RECT{ left, top, left + ScaleForDpi(kAddButtonWidth, dpi), top + layout.rowHeight - ScaleForDpi(4, dpi) };
}
#ifdef NATIVE_TABBAR_TESTS
RECT AddButtonRect(int width, size_t count, int dpi) {
    return AddButtonRect(LayoutTabs(width, count, dpi), dpi);
}
#endif
RECT TabCloseRect(const RECT& tab, int dpi) {
    if (tab.right - tab.left < ScaleForDpi(48, dpi)) return RECT{};
    return RECT{tab.right - ScaleForDpi(22, dpi), tab.top, tab.right, tab.bottom};
}
int TabBarHeightFor(int width, size_t count, int dpi) {
    TabLayout layout = LayoutTabs(width, count, dpi);
    return layout.rowHeight * layout.rows;
}

size_t HitTestTab(const TabLayout& layout, POINT point) {
    for (size_t i = 0; i < layout.rects.size(); ++i) {
        if (PtInRect(&layout.rects[i], point)) return i;
    }
    return static_cast<size_t>(-1);
}

bool IsFolderDropZone(HWND hwnd, POINT clientPoint);

using native_tabbar::DropOperation;
using native_tabbar::DroppedPaths;
using native_tabbar::DropComRelease;
using native_tabbar::DropMedium;
using native_tabbar::DropTaskFree;
using native_tabbar::ReadDroppedData;
using native_tabbar::ReadDroppedFiles;
using native_tabbar::CopyDroppedFiles;
using native_tabbar::DropInput;
using native_tabbar::AsyncDrop;

#include "RuntimeState.inl"

State* g_state = nullptr;

const native_tabbar::TabState::PathSnapshot& DisplayedTabPaths() {
    // A shell location may launch another app instead of becoming an Explorer
    // view. Publish new headings only after navigation has been confirmed.
    return g_state->tabState.Paths();
}

bool HasPendingTabAddition() {
    return g_state && g_state->pendingTabs && !g_state->historyRestore.active && !g_state->restoringHost &&
        g_state->pendingTabs->Paths().size() > g_state->pendingOriginalPaths.size();
}

ULONGLONG NavigationTimeoutMs() {
    // A successful ShellExecute only accepts the launch; creating/registering
    // its Explorer frame can take longer than navigation in an existing frame.
    return !g_state->openingControlPanel.empty() || !g_state->openingNormal.empty()
        ? kHostLaunchTimeoutMs : 5000;
}

// Modal APIs dispatch timers and close requests on the same UI thread.
// Count nested scopes and resume deferred shutdown only after the outer scope.
class ScopedModalGuard final {
public:
    ScopedModalGuard() : state_(g_state) { if (state_) ++state_->modalDepth; }
    ~ScopedModalGuard() {
        if (!state_ || --state_->modalDepth != 0) return;
        if (state_->closeAfterFileJobs && !state_->pollingDrops && !state_->pollingFileJobs &&
            state_->fileJobs.empty() && state_->asyncDrops.empty())
            PostMessageW(state_->messageWindow, WM_CLOSE, 0, 0);
    }
    ScopedModalGuard(const ScopedModalGuard&) = delete;
    ScopedModalGuard& operator=(const ScopedModalGuard&) = delete;
private:
    State* state_;
};

// Synchronous OLE drops have no deadline. Session saves share one absolute deadline.
bool WaitForUiCompletion(HANDLE event, ULONGLONG deadline = 0) {
    const bool endingSession = deadline != 0;
    const DWORD mask = endingSession ? QS_PAINT | QS_SENDMESSAGE : QS_ALLINPUT;
    const UINT filter = endingSession ? WM_PAINT : 0;
    std::optional<int> quit;
    DWORD result = WAIT_TIMEOUT;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        if (endingSession && now >= deadline) {
            result = WaitForSingleObject(event, 0);
            break;
        }
        const DWORD remaining = endingSession ? static_cast<DWORD>(deadline - now) : INFINITE;
        result = MsgWaitForMultipleObjectsEx(1, &event, remaining, mask, MWMO_INPUTAVAILABLE);
        if (result != WAIT_OBJECT_0 + 1) break;
        MSG message{};
        if (!PeekMessageW(&message, nullptr, filter, filter, PM_REMOVE)) continue;
        if (message.message == WM_QUIT) quit = static_cast<int>(message.wParam);
        else {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (quit) PostQuitMessage(*quit);
    return result == WAIT_OBJECT_0;
}

int ModalMessageBox(HWND owner, LPCWSTR text, LPCWSTR title, UINT flags) {
    ScopedModalGuard modal;
    return MessageBoxW(owner, text, title, flags);
}

BOOL ModalPopupMenu(HMENU menu, UINT flags, int x, int y, HWND owner) {
    ScopedModalGuard modal;
    return TrackPopupMenu(menu, flags, x, y, 0, owner, nullptr);
}

LOGFONTW TabFont(const native_tabbar::NativeSettings& settings, int dpi) {
    LOGFONTW font{};
    font.lfHeight = FontHeightPixels(settings.fontSize, dpi);
    font.lfWeight = settings.bold ? FW_BOLD : FW_NORMAL;
    font.lfItalic = settings.italic ? TRUE : FALSE;
    if (!lstrcpynW(font.lfFaceName, settings.FontFamily().data(), LF_FACESIZE))
        font.lfFaceName[0] = L'\0';
    return font;
}

LOGFONTW TabFont(int dpi) {
    if (g_state) return TabFont(g_state->settings, dpi);
    return TabFont(native_tabbar::NativeSettings{}, dpi);
}

int TabRowHeight(int dpi) {
    const int baseline = max(24, ScaleForDpi(kBaseTabBarHeight, dpi));
    const LOGFONTW requested = TabFont(dpi);
    static LOGFONTW cached{};
    static int measured = 0;
    if (!measured || memcmp(&cached, &requested, sizeof(requested)) != 0) {
        HDC dc = GetDC(nullptr);
        HFONT font = CreateFontIndirectW(&requested);
        HGDIOBJ previous = dc && font ? SelectObject(dc, font) : nullptr;
        TEXTMETRICW metrics{};
        const bool ok = previous && previous != HGDI_ERROR && GetTextMetricsW(dc, &metrics);
        if (previous && previous != HGDI_ERROR) SelectObject(dc, previous);
        if (font) DeleteObject(font);
        if (dc) ReleaseDC(nullptr, dc);
        if (!ok) return baseline;
        cached = requested;
        measured = metrics.tmHeight;
    }
    return max(baseline, measured + ScaleForDpi(4, dpi));
}

bool NavigateTabLocation(std::wstring_view location, bool deferHostPresentation = false);
template<class Proposed>
bool BeginTabChange(Proposed&& proposed, bool closeMissing = false, bool historyOperation = false, bool afterClose = false);
bool SaveTabs();
void PositionTabBar();
std::optional<bool> IsControlPanelChildLocation(std::wstring_view location);
bool IsControlPanelRootLocation(std::wstring_view location);
bool SwitchExplorerHost(HWND target);
bool AdoptControlPanelHost(HWND target);
bool TryAbsorbControlPanelExplorer(HWND candidate);
bool ParseShellLocationPidl(std::wstring_view location, PIDLIST_ABSOLUTE& pidl);
void ReleaseUnusedControlPanelHost();
void CancelHostLaunches();

void ControlPanelTrace(const wchar_t* format, ...) {
    native_tabbar::DiagnosticErrorGuard errorGuard;
    if (!native_tabbar::DiagnosticsEnabled()) return;
    wchar_t message[2048]{};
    va_list args;
    va_start(args, format);
    native_tabbar::FormatWideV(message, ARRAYSIZE(message), format, args);
    va_end(args);
    OutputDebugStringW(message);
    OutputDebugStringW(L"\n");

    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t line[2200]{};
    native_tabbar::FormatWide(line,
        L"%04u-%02u-%02u %02u:%02u:%02u.%03u pid=%lu tid=%lu tick=%llu %s\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
        now.wMilliseconds, GetCurrentProcessId(), GetCurrentThreadId(), GetTickCount64(), message);
    native_tabbar::AppendDiagnosticLog(L"NativeTabBar.cp-tabs.log", line);
}

// Observe both the placement flags and actual bounds; they can disagree during SHOW.
void TraceWindowPlacement(const wchar_t* phase, HWND window) {
    native_tabbar::DiagnosticErrorGuard errorGuard;
    if (!native_tabbar::DiagnosticsEnabled()) return;
    WINDOWPLACEMENT placement{ sizeof(WINDOWPLACEMENT) };
    RECT rect{};
    const BOOL known = GetWindowPlacement(window, &placement);
    const BOOL rectKnown = GetWindowRect(window, &rect);
    ControlPanelTrace(L"WindowPlacement phase=%s hwnd=%p known=%d show=%u flags=%u zoomed=%d iconic=%d visible=%d rectKnown=%d rect=%ld,%ld,%ld,%ld normal=%ld,%ld,%ld,%ld savedKnown=%d savedShow=%u savedFlags=%u",
        phase, window, known, placement.showCmd, placement.flags, IsZoomed(window), IsIconic(window),
        IsWindowVisible(window), rectKnown, rect.left, rect.top, rect.right, rect.bottom,
        placement.rcNormalPosition.left, placement.rcNormalPosition.top,
        placement.rcNormalPosition.right, placement.rcNormalPosition.bottom,
        g_state && g_state->lastHostPlacementValid,
        g_state ? g_state->lastHostPlacement.showCmd : 0,
        g_state ? g_state->lastHostPlacement.flags : 0);
}

// No Shell calls or paths: safe even while navigation or Explorer is stalled.
void TraceTabTransition(const wchar_t* phase) {
    native_tabbar::DiagnosticErrorGuard errorGuard;
    if (!native_tabbar::DiagnosticsEnabled() || !g_state) return;
    ControlPanelTrace(L"TabTransition phase=%s count=%llu active=%llu host=%p valid=%d visible=%d zoomed=%d normal=%p normalValid=%d normalVisible=%d control=%p controlValid=%d switch=%p close=%llu tabsPending=%d source=%p navigating=%d availability=%d targetSet=%d started=%llu elapsedMs=%llu timeoutMs=%llu openingNormal=%d openingControl=%d modal=%llu",
        phase, static_cast<unsigned long long>(g_state->tabState.Paths().size()),
        static_cast<unsigned long long>(g_state->tabState.ActiveIndex()), g_state->explorer,
        IsWindow(g_state->explorer), IsWindowVisible(g_state->explorer), IsZoomed(g_state->explorer),
        g_state->normalExplorer, IsWindow(g_state->normalExplorer), IsWindowVisible(g_state->normalExplorer),
        g_state->controlPanelExplorer, IsWindow(g_state->controlPanelExplorer), g_state->pendingHostSwitch,
        static_cast<unsigned long long>(g_state->pendingCloseIndex), g_state->pendingTabs != nullptr,
        g_state->pendingSource, g_state->navigating, g_state->pendingAvailability,
        !g_state->navigationTarget.empty(), g_state->navigationStarted,
        g_state->navigationTarget.empty() ? 0 : GetTickCount64() - g_state->navigationStarted,
        NavigationTimeoutMs(), !g_state->openingNormal.empty(), !g_state->openingControlPanel.empty(),
        static_cast<unsigned long long>(g_state->modalDepth));
}

class UiDiagnosticDuration {
public:
    explicit UiDiagnosticDuration(const wchar_t* phase, UINT message = 0)
        : phase_(phase), message_(message) {
        const DWORD error = GetLastError();
        enabled_ = native_tabbar::DiagnosticsEnabled();
        started_ = enabled_ ? GetTickCount64() : 0;
        SetLastError(error);
    }
    ~UiDiagnosticDuration() {
        if (!enabled_) return;
        const DWORD error = GetLastError();
        const ULONGLONG elapsed = GetTickCount64() - started_;
        if (elapsed >= 100) ControlPanelTrace(L"UiDuration phase=%s message=%u started=%llu elapsedMs=%llu thread=%lu",
            phase_, message_, started_, elapsed, GetCurrentThreadId());
        SetLastError(error);
    }
private:
    const wchar_t* phase_;
    UINT message_;
    bool enabled_;
    ULONGLONG started_;
};

bool CanAcceptBackgroundDrop(HWND bar, HWND source = nullptr, const POINT* screenPoint = nullptr) {
    if (!g_state || bar != g_state->tabBar || !IsWindowVisible(bar) ||
        !IsWindowVisible(g_state->explorer) || IsIconic(g_state->explorer)) return false;
    // With a drop point, only obstruction at that point on the bar matters.
    for (HWND target : {bar, g_state->explorer}) {
        if (screenPoint && target != bar) continue;
        RECT targetRect{};
        if (!GetWindowRect(target, &targetRect)) return false;
        if (screenPoint && !PtInRect(&targetRect, *screenPoint)) return false;
        for (HWND above = GetWindow(target, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV)) {
            if (above == bar || above == g_state->explorer || above == source ||
                !IsWindowVisible(above) || IsIconic(above)) continue;
            const LONG_PTR extendedStyle = GetWindowLongPtrW(above, GWL_EXSTYLE);
            const LONG_PTR cursorOverlayStyle = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
            if ((extendedStyle & cursorOverlayStyle) == cursorOverlayStyle) {
                // This per-pixel cursor visual is not an application covering the host.
                // Do not exempt other layered or input-transparent application windows.
                wchar_t className[80]{};
                if (GetClassNameW(above, className, ARRAYSIZE(className)) &&
                    native_tabbar::EqualWideText(className, L"CodexComputerUseCursorOverlay")) continue;
            }
            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(above, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) continue;
            COLORREF key = 0;
            BYTE alpha = 255;
            DWORD flags = 0;
            if ((extendedStyle & WS_EX_LAYERED) &&
                GetLayeredWindowAttributes(above, &key, &alpha, &flags) &&
                (flags & LWA_ALPHA) && alpha == 0) continue;
            RECT rect{}, overlap{};
            if (GetWindowRect(above, &rect) && (screenPoint ? PtInRect(&rect, *screenPoint) :
                IntersectRect(&overlap, &targetRect, &rect))) return false;
        }
    }
    return true;
}

bool CanAcceptFolderDrop(HWND bar, POINT clientPoint) {
    if (!ClientToScreen(bar, &clientPoint)) return false;
    return CanAcceptBackgroundDrop(bar, nullptr, &clientPoint);
}

bool IsDropZone(HWND hwnd, POINT clientPoint, bool folderZone) {
    if (folderZone) return IsFolderDropZone(hwnd, clientPoint);
    if (hwnd == nullptr) return false;
    RECT client{};
    if (!GetClientRect(hwnd, &client) || !PtInRect(&client, clientPoint)) return false;
    const size_t count = g_state != nullptr ? DisplayedTabPaths().size() : 0;
    return g_state && HitTestTab(LayoutTabs(client.right, count, GetDpiForWindow(hwnd)), clientPoint) < g_state->tabState.Paths().size();
}

bool IsFolderDropZone(HWND hwnd, POINT clientPoint) {
    if (hwnd == nullptr) return false;
    RECT client{};
    if (!GetClientRect(hwnd, &client) || !PtInRect(&client, clientPoint)) return false;
    const size_t count = g_state != nullptr ? DisplayedTabPaths().size() : 0;
    const TabLayout layout = LayoutTabs(client.right, count, GetDpiForWindow(hwnd));
    if (layout.rects.size() != count) return false;
    if (HitTestTab(layout, clientPoint) != static_cast<size_t>(-1)) return false;
    const RECT add = AddButtonRect(layout, GetDpiForWindow(hwnd));
    return clientPoint.x >= ScaleForDpi(8, GetDpiForWindow(hwnd)) && clientPoint.x < client.right - ScaleForDpi(kAbsorbZoneWidth, GetDpiForWindow(hwnd)) &&
        !PtInRect(&add, clientPoint);
}
size_t TabReorderTarget(HWND hwnd, POINT point, size_t source) {
    RECT client{};
    if (!GetClientRect(hwnd, &client) || !PtInRect(&client, point)) return static_cast<size_t>(-1);
    const size_t count = g_state->tabState.Paths().size();
    if (source >= count) return static_cast<size_t>(-1);
    const TabLayout layout = LayoutTabs(client.right, count, GetDpiForWindow(hwnd));
    if (layout.rects.size() != count) return static_cast<size_t>(-1);
    const size_t hit = HitTestTab(layout, point);
    if (hit < count) return hit;
    if (!IsFolderDropZone(hwnd, point)) return static_cast<size_t>(-1);
    // Blank space after a row inserts after its last tab. Account for removal
    // of the source when converting the insertion slot to TabState::Move's index.
    for (size_t i = count; i-- > 0;) {
        const RECT& tab = layout.rects[i];
        if (i + 1 < count && layout.rects[i + 1].top == tab.top) continue;
        if (point.y / layout.rowHeight == tab.top / layout.rowHeight && point.x >= tab.right)
            return i + (source > i ? 1 : 0);
    }
    return static_cast<size_t>(-1);
}

bool ModulePath(TitleText& result) {
    constexpr DWORD capacity = 32768;
    std::unique_ptr<wchar_t[]> path(new (std::nothrow_t{}) wchar_t[capacity]);
    if (!path) return false;
    DWORD length = GetModuleFileNameW(nullptr, path.get(), capacity);
    return length && length < capacity && result.Assign({path.get(), length});
}

template<size_t N>
void TrayTooltip(wchar_t (&tip)[N]) {
    if (!lstrcpynW(tip, L"NativeTabBar", N)) tip[0] = L'\0';
    TitleText module;
    if (!ModulePath(module)) return;
    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeW(module.c_str(), &unused);
    if (!size) return;
    std::unique_ptr<BYTE[]> buffer(new (std::nothrow_t{}) BYTE[size]);
    if (!buffer || !GetFileVersionInfoW(module.c_str(), 0, size, buffer.get())) return;
    VS_FIXEDFILEINFO* info = nullptr;
    UINT infoSize = 0;
    if (!VerQueryValueW(buffer.get(), L"\\", reinterpret_cast<void**>(&info), &infoSize) ||
        infoSize < sizeof(VS_FIXEDFILEINFO) || info->dwSignature != 0xFEEF04BD) return;
    native_tabbar::FormatWide(tip, L"NativeTabBar v%u.%u.%u.%u", unsigned(HIWORD(info->dwFileVersionMS)),
        unsigned(LOWORD(info->dwFileVersionMS)), unsigned(HIWORD(info->dwFileVersionLS)), unsigned(LOWORD(info->dwFileVersionLS)));
}

void InitializeTrayIcon(State& state, HINSTANCE instance) {
    state.tray.cbSize = sizeof(state.tray);
    state.tray.hWnd = state.messageWindow;
    state.tray.uID = 1;
    state.icon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_NATIVE_TABBAR));
    state.tray.hIcon = state.icon;
    state.tray.uFlags = NIF_MESSAGE | NIF_TIP | NIF_ICON;
    state.tray.uCallbackMessage = kTrayMessage;
    TrayTooltip(state.tray.szTip);
    Shell_NotifyIconW(NIM_ADD, &state.tray);
}

bool ReadRegistryString(const wchar_t* value, DWORD bytes, size_t capacity, std::wstring_view& result) {
    result = {};
    if (!value || bytes < sizeof(wchar_t) || bytes % sizeof(wchar_t) || bytes / sizeof(wchar_t) > capacity) return false;
    size_t count = bytes / sizeof(wchar_t);
    if (value[count - 1] != L'\0') return false;
    for (size_t i = 0; i + 1 < count; ++i) if (value[i] == L'\0') return false;
    result = {value, count - 1};
    return true;
}

std::wstring_view StartupExecutable(std::wstring_view command) {
    if (command.empty()) return {};
    if (command.front() != L'"') {
        const size_t end = command.find_first_of(L" \t");
        return {command.data(), end == command.npos ? command.size() : end};
    }
    const size_t end = command.find(L'"', 1);
    if (end == command.npos ||
        (end + 1 < command.size() && command[end + 1] != L' ' && command[end + 1] != L'\t')) return {};
    return {command.data() + 1, end - 1};
}

bool UpdateStartupRegistration(bool install, const wchar_t* userSid = nullptr) {
    HKEY userKey = HKEY_CURRENT_USER;
    if (userSid) {
        // Deferred MSI EXEs must not infer the installing user from their token.
        PSID sid = nullptr;
        if (!ConvertStringSidToSidW(userSid, &sid)) return false;
        LPWSTR canonical = nullptr;
        const bool valid = IsValidSid(sid) && ConvertSidToStringSidW(sid, &canonical) &&
            native_tabbar::EqualWideText(userSid, canonical);
        if (canonical) LocalFree(canonical);
        LocalFree(sid);
        if (!valid) return false;
        const LSTATUS opened = RegOpenKeyExW(HKEY_USERS, userSid, 0, KEY_READ | KEY_WRITE, &userKey);
        if (opened != ERROR_SUCCESS) return false;
    }
    HKEY key = nullptr;
    LSTATUS status = RegCreateKeyExW(userKey,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0,
        KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &key, nullptr);
    if (userSid) RegCloseKey(userKey);
    if (status != ERROR_SUCCESS) return false;

    if (!install) {
        wchar_t registered[4096]{};
        DWORD type = 0;
        DWORD size = sizeof(registered);
        status = RegQueryValueExW(key, kStartupValueName, nullptr, &type,
            reinterpret_cast<BYTE*>(registered), &size);
        // Never parse a partial value or delete an entry we cannot identify.
        if (status == ERROR_MORE_DATA && size > sizeof(registered)) { RegCloseKey(key); return true; }
        bool matches = false;
        std::wstring_view command;
        if (status == ERROR_SUCCESS && type == REG_SZ && ReadRegistryString(registered, size, ARRAYSIZE(registered), command)) {
            // Leave unparseable entries alone: they cannot establish ownership.
            const auto executable = StartupExecutable(command);
            if (executable.empty()) { RegCloseKey(key); return true; }
            TitleText module, registeredModule;
            if (!ModulePath(module) || !registeredModule.Assign(executable)) { RegCloseKey(key); return false; }
            wchar_t registeredFull[MAX_PATH * 4]{};
            wchar_t moduleFull[MAX_PATH * 4]{};
            DWORD registeredLength = GetFullPathNameW(registeredModule.c_str(), ARRAYSIZE(registeredFull), registeredFull, nullptr);
            DWORD moduleLength = GetFullPathNameW(module.c_str(), ARRAYSIZE(moduleFull), moduleFull, nullptr);
            if (registeredLength >= ARRAYSIZE(registeredFull)) { RegCloseKey(key); return true; }
            if (moduleLength >= ARRAYSIZE(moduleFull)) {
                RegCloseKey(key);
                return false;
            }
            matches = registeredLength > 0 && moduleLength > 0 && native_tabbar::EqualWideTextIgnoreAsciiCase(registeredFull, moduleFull);
            if (!matches) {
                HANDLE registeredFile = CreateFileW(registeredFull[0] != L'\0' ? registeredFull : registeredModule.c_str(),
                    FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                HANDLE moduleFile = CreateFileW(moduleFull[0] != L'\0' ? moduleFull : module.c_str(),
                    FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                BY_HANDLE_FILE_INFORMATION registeredInfo{};
                BY_HANDLE_FILE_INFORMATION moduleInfo{};
                if (registeredFile != INVALID_HANDLE_VALUE && moduleFile != INVALID_HANDLE_VALUE &&
                    GetFileInformationByHandle(registeredFile, &registeredInfo) != FALSE &&
                    GetFileInformationByHandle(moduleFile, &moduleInfo) != FALSE) {
                    matches = registeredInfo.dwVolumeSerialNumber == moduleInfo.dwVolumeSerialNumber &&
                        registeredInfo.nFileIndexHigh == moduleInfo.nFileIndexHigh &&
                        registeredInfo.nFileIndexLow == moduleInfo.nFileIndexLow;
                }
                if (registeredFile != INVALID_HANDLE_VALUE) CloseHandle(registeredFile);
                if (moduleFile != INVALID_HANDLE_VALUE) CloseHandle(moduleFile);
            }
        }
        if (matches) status = RegDeleteValueW(key, kStartupValueName);
        RegCloseKey(key);
        return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
    }

    TitleText module, command;
    if (!ModulePath(module) || !command.AssignParts({L"\"", module.View(), L"\" --background"})) {
        RegCloseKey(key);
        return false;
    }
    status = RegSetValueExW(key, kStartupValueName, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(command.c_str()),
        static_cast<DWORD>((command.View().size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool CopyToClipboard(std::wstring_view text) {
    HWND owner = g_state ? g_state->tabBar : nullptr;
    if (!IsWindow(owner)) return false;
    const SIZE_T bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory) return false;
    void* target = GlobalLock(memory);
    if (!target) {
        GlobalFree(memory);
        return false;
    }
    if (!text.empty()) CopyMemory(target, text.data(), bytes - sizeof(wchar_t));
    static_cast<wchar_t*>(target)[text.size()] = 0;
    GlobalUnlock(memory);
    if (!OpenClipboard(owner)) {
        GlobalFree(memory);
        return false;
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        GlobalFree(memory);
        return false;
    }
    if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr) {
        GlobalFree(memory);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

#include "TabDropTarget.inl"

bool DetectDarkMode() {
    HKEY key = nullptr;
    DWORD value = 1;
    DWORD size = sizeof(value);
    LSTATUS status = RegOpenKeyExW(HKEY_CURRENT_USER,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", 0, KEY_READ, &key);
    if (status == ERROR_SUCCESS) {
        RegQueryValueExW(key, L"AppsUseLightTheme", nullptr, nullptr, reinterpret_cast<BYTE*>(&value), &size);
        RegCloseKey(key);
    }
    return value == 0;
}

int CALLBACK FolderPickerCallback(HWND dialog, UINT message, LPARAM, LPARAM initialFolder) {
    if (message == BFFM_INITIALIZED && initialFolder != 0)
        SendMessageW(dialog, BFFM_SETSELECTIONW, FALSE, initialFolder);
    return 0;
}

bool PickFolder(HWND owner, TitleText& path) {
    ScopedModalGuard modal;
    path = {};
    PIDLIST_ABSOLUTE initial = nullptr;
    if (g_state && g_state->tabState.ActiveIndex() < g_state->tabState.Paths().size())
        ParseShellLocationPidl(g_state->tabState.Paths()[g_state->tabState.ActiveIndex()], initial);
    wchar_t displayName[MAX_PATH]{};
    BROWSEINFOW options{};
    options.hwndOwner = owner;
    options.pszDisplayName = displayName;
    options.lpszTitle = UiText(L"タブに追加するフォルダーを選択してください。", L"Select a folder to add as a tab.");
    // Do not restrict the picker to filesystem/storage items: Control Panel,
    // This PC and other virtual folders must be selectable as PIDLs too.
    options.ulFlags = BIF_NEWDIALOGSTYLE | BIF_EDITBOX | BIF_NONEWFOLDERBUTTON;
    options.lpfn = FolderPickerCallback;
    options.lParam = reinterpret_cast<LPARAM>(initial);
    PIDLIST_ABSOLUTE selected = SHBrowseForFolderW(&options);
    CoTaskMemFree(initial);
    if (!selected) return false;
    PWSTR parsingName = nullptr;
    HRESULT hr = SHGetNameFromIDList(selected, SIGDN_DESKTOPABSOLUTEPARSING, &parsingName);
    if (SUCCEEDED(hr) && parsingName) {
        if (!native_tabbar::ShellExplorer::NormalizeLocation(parsingName, path)) hr = E_OUTOFMEMORY;
        CoTaskMemFree(parsingName);
    }
    CoTaskMemFree(selected);
    return SUCCEEDED(hr) && path.HasValue();
}
#include "DesktopInput.inl"

bool ParseShellLocationPidl(std::wstring_view rawLocation, PIDLIST_ABSOLUTE& pidl) {
    return native_tabbar::ParseShellLocation(rawLocation, pidl);
}
bool ShellLaunchLocation(std::wstring_view raw, TitleText& result) {
    native_tabbar::DiagnosticDuration duration(L"launch-location-ms");
    TitleText text;
    if (!native_tabbar::ShellExplorer::NormalizeLocation(raw, text)) return false;
    if (IsControlPanelRootLocation(text.View()))
        return result.Assign(L"shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0");
    if (text.View().rfind(L"::", 0) == 0 || text.View().rfind(L"shell:", 0) == 0) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (ParseShellLocationPidl(text.View(), pidl)) {
            PWSTR name = nullptr;
            bool ok = true;
            if (SUCCEEDED(SHGetNameFromIDList(pidl, SIGDN_DESKTOPABSOLUTEPARSING, &name)) && name && *name)
                ok = text.Assign(name);
            CoTaskMemFree(name);
            CoTaskMemFree(pidl);
            if (!ok) return false;
        }
        if (text.View().rfind(L"::", 0) == 0) return result.AssignParts({L"shell:", text.View()});
    }
    result = std::move(text);
    return true;
}

bool ExplorerArguments(std::wstring_view path, TitleText& arguments) {
    TitleText location;
    return ShellLaunchLocation(path, location) && arguments.AssignParts({L"/n,\"", location.View(), L"\""});
}

bool ExplorerWindows(CheckedList<HWND>& windows) {
    return EnumWindows([](HWND window, LPARAM data) -> BOOL {
        auto& list = *reinterpret_cast<CheckedList<HWND>*>(data);
        return !IsExplorer(window) || list.push_back(window).slot;
    }, reinterpret_cast<LPARAM>(&windows)) != FALSE;
}

void CALLBACK ExplorerLaunch::Task::Run(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
    Microsoft::WRL::ComPtr<Task> work;
    work.Attach(static_cast<Task*>(context));
    CallbackMayRunLong(instance);
    bool opened = false;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(initialized)) {
        const ULONGLONG started = GetTickCount64();
        TitleText arguments;
        if (!work->cancelled && ExplorerArguments(work->location.View(), arguments) && !work->cancelled) {
            opened = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", L"explorer.exe",
                arguments.c_str(), nullptr, work->show)) > 32;
        }
        CoUninitialize();
        if (work->show != SW_SHOWNORMAL)
            native_tabbar::DiagnosticEvent(work->show == SW_HIDE ? L"control-host-launch-ms" : L"normal-host-launch-ms",
                static_cast<DWORD>(GetTickCount64() - started));
    }
    work->publisher.publish(opened);
}

DWORD ExplorerLaunch::start(TitleText location, int show) {
    Microsoft::WRL::ComPtr<Task> work;
    work.Attach(new (std::nothrow_t{}) Task);
    if (!work) return ERROR_OUTOFMEMORY;
    work->location = std::move(location);
    work->show = show;
    native_tabbar::WorkerResult<bool> pending;
    const DWORD error = work->publisher.open(pending);
    if (error != ERROR_SUCCESS) return error;
    work->AddRef(); // Transferred to Run if submission succeeds.
    if (!native_tabbar::submitWorkerCallback(Task::Run, work.Get(), nullptr)) {
        const DWORD failure = GetLastError();
        work->Release();
        return failure;
    }
    task = std::move(work);
    result = std::move(pending);
    return ERROR_SUCCESS;
}

void ReportIndependentLaunchFailure(HWND owner) {
    ModalMessageBox(owner, UiText(L"新しいエクスプローラーを開けませんでした。", L"Could not open a new Explorer window."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
}

bool OpenIndependentExplorer(HWND owner, std::wstring_view path, bool present = false) {
    if (!g_state || path.empty() || g_state->closeAfterFileJobs || g_state->detachedPresentationPending || g_state->detachedLaunch.valid()) return false;
    TitleText destination;
    if (!destination.Assign(path)) return false;
    CheckedList<HWND> windows;
    if (present && !ExplorerWindows(windows)) return false;
    g_state->detachedSourceIndex = static_cast<size_t>(-1);
    g_state->detachedSourcePaths.clear();
    g_state->detachedPresentationPending = present;
    g_state->detachedPresentedWindow = nullptr;
    g_state->detachedExistingWindows.swap(windows);
    g_state->detachedDragLocation = destination;
    // A new Explorer needs the same registration/retry budget as a new host.
    g_state->detachedDragTokenUntil = GetTickCount64() + kHostLaunchTimeoutMs;
    if (g_state->detachedLaunch.start(std::move(destination), SW_SHOWNORMAL) == ERROR_SUCCESS) return true;
    g_state->detachedPresentationPending = false;
    g_state->detachedExistingWindows.clear();
    g_state->detachedDragLocation.clear();
    g_state->detachedDragTokenUntil = 0;
    ReportIndependentLaunchFailure(owner);
    return false;
}

#include "TabTitles.inl"

#include "TabChanges.inl"

#include "TabBarCommands.inl"

#include "TabBarWindow.inl"

#include "ExplorerHosts.inl"

void CancelPendingAbsorption();
void ProcessPendingAbsorption();
bool IsCursorInAbsorbZone(HWND source = nullptr);
std::optional<bool> SameLocation(std::wstring_view a, std::wstring_view b);
#include "DesktopLaunch.inl"

#include "ExplorerPolling.inl"

#include "ExplorerNavigation.inl"

#include "ExplorerAbsorption.inl"

#include "ExplorerWinEvents.inl"

#include "FileJobs.inl"

// Display the oldest outstanding operation, including reads from asynchronous drop sources.
_Success_(return)
bool FormatExitWait(_Out_writes_z_(128) wchar_t (&text)[128]) {
    if (!g_state->closeAfterFileJobs) return false;
    const wchar_t* name = nullptr;
    ULONGLONG started = 0;
    const auto consider = [&](const wchar_t* label, ULONGLONG tick) {
        if (!name || tick < started) { name = label; started = tick; }
    };
    const auto file = [&](const native_tabbar::DroppedFileJob& job) {
        switch (job.kind) {
        case DropOperation::Copy: consider(UiText(L"コピー", L"copy"), job.startedAt); break;
        case DropOperation::Move: consider(UiText(L"移動", L"move"), job.startedAt); break;
        case DropOperation::Shortcut: consider(UiText(L"ショートカット作成", L"shortcut"), job.startedAt); break;
        case DropOperation::SymbolicLink: consider(UiText(L"シンボリックリンク作成", L"symbolic link"), job.startedAt); break;
        }
    };
    for (const auto& job : g_state->fileJobs) file(job);
    for (const auto& drop : g_state->asyncDrops) {
        if (drop->operation.valid()) file(drop->operation);
        else consider(UiText(L"ドロップデータ取得", L"reading dropped data"), drop->startedAt);
    }
    return name && native_tabbar::FormatWide(text, UiText(L"終了待ち：%s（%llu 秒）", L"Waiting to exit: %s (%llu s)"),
        name, (GetTickCount64() - started) / 1000);
}

void UpdateExitWaitTip() {
    wchar_t text[128]{};
    if (!g_state->tray.hWnd || !FormatExitWait(text) || lstrcmpW(text, g_state->tray.szTip) == 0) return;
    static_assert(sizeof(text) == sizeof(g_state->tray.szTip));
    memcpy(g_state->tray.szTip, text, sizeof(text));
    auto tip = g_state->tray;
    tip.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &tip);
}

void ShowTrayMenu(HWND owner) {
    HMENU menu = CreatePopupMenu();
    wchar_t wait[128];
    if (FormatExitWait(wait)) AppendMenuW(menu, MF_GRAYED, 0, wait);
    AppendMenuW(menu, MF_STRING, 1, UiText(L"終了", L"Exit"));
    POINT point{};
    GetCursorPos(&point);
    SetForegroundWindow(owner);
    UINT command = ModalPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, owner);
    DestroyMenu(menu);
    if (command == 1) PostMessageW(owner, WM_CLOSE, 0, 0);
}

ULONG RegisterFolderRemovalNotifications(HWND window) {
    SHChangeNotifyEntry desktopTree{nullptr, TRUE};
    return SHChangeNotifyRegister(window, SHCNRF_ShellLevel | SHCNRF_NewDelivery,
        SHCNE_RMDIR, kFolderRemovedMessage, 1, &desktopTree);
}

bool RecordFolderRemoval(const wchar_t* path) {
    const auto& tabs = g_state->tabState;
    if (tabs.Paths().empty()) return false;
    const auto active = tabs.Paths()[tabs.ActiveIndex()];
    auto spelling = [](std::wstring_view value) {
        if (native_tabbar::IsExtendedDrivePath(value)) value.remove_prefix(4);
        return value;
    };
    if (!native_tabbar::SameNormalizedLocation(spelling(path), spelling(active))) return false;
    // Polling checks the original tab spelling and verifies deletion before closing it.
    g_state->reportedRemoval = tabs.Paths().OwnedPath(tabs.ActiveIndex());
    return true;
}

LRESULT CALLBACK MessageProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (!g_state) return DefWindowProcW(hwnd, message, wParam, lParam);
    UiDiagnosticDuration duration(L"MessageProc", message);
    FlushMouseHookTimings();
    if (message == kWinEventMessage) {
        QueuedWinEvent item{};
        if (g_state && g_state->eventRelay && g_state->eventRelay->Take(item)) {
            if (IsExplorer(item.window))
                ControlPanelTrace(L"WinEventRelay event=%lu hwnd=%p receiveAgeMs=%lu dispatchAgeMs=%llu",
                    item.event, item.window, item.receiptDelay(), GetTickCount64() - item.received);
            WinEventProc(nullptr, item.event, item.window, item.object, item.child, item.thread, item.time);
        }
        return 0;
    }
    if (g_state && g_state->taskbarCreated && message == g_state->taskbarCreated && g_state->tray.hWnd) {
        Shell_NotifyIconW(NIM_ADD, &g_state->tray);
        return 0;
    }
    if (message == kTrayMessage && lParam == WM_RBUTTONUP) {
        ShowTrayMenu(hwnd);
        return 0;
    }
    if (message == kPositionExplorerMessage) {
        if (g_state) {
            g_state->positionUpdatePending = false;
            PositionTabBar(); // Re-read the current host, location, width and DPI.
            if (g_state->desktopLaunchNewTab) PostMessageW(hwnd, kProcessExplorerMessage, 0, 0);
        }
        return 0;
    }
    if (message == kFolderRemovedMessage && g_state) {
        PIDLIST_ABSOLUTE* items = nullptr;
        LONG event = 0;
        HANDLE lock = SHChangeNotification_Lock(reinterpret_cast<HANDLE>(wParam), static_cast<DWORD>(lParam), &items, &event);
        if (lock) {
            PWSTR path = nullptr;
            if ((event & SHCNE_RMDIR) && items && items[0] &&
                SUCCEEDED(SHGetNameFromIDList(items[0], SIGDN_FILESYSPATH, &path)) && path &&
                RecordFolderRemoval(path)) {
                PostMessageW(hwnd, kProcessExplorerMessage, 0, 0);
            }
            CoTaskMemFree(path);
            SHChangeNotification_Unlock(lock);
        }
        return 0;
    }
    if (message == kTabSaveMessage) {
        PollTabSave();
        if (g_state && g_state->closeAfterFileJobs && !g_state->tabSave.valid() &&
            g_state->fileJobs.empty() && g_state->asyncDrops.empty()) PostMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
    }
    if (message == kProcessExplorerMessage) {
        // PollActiveExplorerLocation invalidates the bar when the observed location changes.
        if (wParam != native_tabbar::kLocationQueryCompleted && g_state && IsWindow(g_state->tabBar))
            InvalidateRect(g_state->tabBar, nullptr, FALSE);
        PollExplorer();
        // Refresh a stationary hover when an asynchronous Shell title arrives.
        if (g_state && IsWindowVisible(g_state->tabBar) && !g_state->tooltipText.View().empty()) {
            POINT point{};
            if (GetCursorPos(&point) && ScreenToClient(g_state->tabBar, &point))
                UpdateTabTooltip(g_state->tabBar, point);
        }
        return 0;
    }
    if (message == WM_TIMER && wParam == kPollTimer) {
        if (g_state && !g_state->modalDepth) {
            PollSettingsWork();
            PollTabTransfer();
        }
        PollFileJobs();
        if (g_state && g_state->closeAfterFileJobs) UpdateExitWaitTip();
        PollExplorer();
        if (g_state && !g_state->modalDepth && !g_state->closeAfterFileJobs &&
            IsWindowVisible(g_state->explorer)) CreateTabBarWindow();
        return 0;
    }
    if (message == WM_TIMER && wParam == kTransitionTimer) {
        KillTimer(hwnd, kTransitionTimer);
        if (g_state) g_state->transitionTimerArmed = false;
        PollFileJobs();
        PollExplorer();
        return 0;
    }
    if (message == WM_ENDSESSION && wParam && g_state) {
        if (g_state->endingSession) return 0;
        ScopedModalGuard modal;
        g_state->endingSession = true;
        const ULONGLONG deadline = GetTickCount64() + 5000;
        PollSettingsWork(deadline);
        PollTabTransfer(true);
        FlushTabSaves(deadline);
        g_state->endingSession = false;
        return 0;
    }
    if (message == WM_CLOSE) {
        if (g_state) {
            g_state->closeAfterFileJobs = true;
            g_state->cancelSettingsRead = true;
            if (g_state->linkShutdown.Get()) SetEvent(g_state->linkShutdown.Get());
            for (auto& job : g_state->hostLaunches) job.worker.cancel();
            g_state->hostLaunches.clear();
            g_state->detachedLaunch.cancel();
            g_state->detachedLaunch = {};
            if (g_state->synchronousDropRead) g_state->synchronousDropRead->CancelRead();
            // Started filesystem jobs keep their completion contract.
            for (const auto& job : g_state->asyncDrops)
                if (job->read.valid() && job->marshal) job->marshal->CancelRead();
        }
        if (g_state && (!g_state->fileJobs.empty() || !g_state->asyncDrops.empty() || g_state->pollingDrops ||
            g_state->pollingFileJobs || g_state->modalDepth || SettingsBusy() || g_state->transfer.valid())) {
            UpdateExitWaitTip();
            return 0;
        }
        if (g_state && g_state->tabSave.valid()) {
            // Shutdown has stopped navigation. Discard its unconfirmed proposal
            // before polling so WM_DESTROY never has to join the pending save.
            g_state->pendingTabs.reset();
            PollTabSave();
            if (g_state->tabSave.valid()) return 0;
        }
        DestroyWindow(hwnd);
        return 0;
    }
    if (message == WM_DESTROY) {
        if (g_state->eventRelay) { g_state->eventRelay->Stop(); g_state->eventRelay = nullptr; }
        RestoreStartupPlacement();
        if (g_state->desktopCandidate) RestoreDesktopCandidate(g_state->desktopCandidate);
        if (g_state->pendingSource && g_state->pendingSource != g_state->explorer &&
            g_state->pendingSource != g_state->normalExplorer && g_state->pendingSource != g_state->controlPanelExplorer) {
            if (g_state->pendingSourceWasDesktopCandidate) RestoreDesktopCandidate(g_state->pendingSource);
            else ShowWindow(g_state->pendingSource, SW_SHOWNOACTIVATE);
        }
        RestoreAllDesktopCandidates();
        g_state->pendingTabs.reset();
        FlushTabSaves();
        // Hidden hosts are internal tab-switch caches, not independent windows to reveal.
        const HWND hosts[] = { g_state->normalExplorer, g_state->controlPanelExplorer };
        for (HWND host : hosts) {
            if (!IsExplorer(host)) continue;
            RemovePropW(host, kNormalHostProperty);
            RemovePropW(host, kControlPanelHostProperty);
            if (host != g_state->explorer && !IsWindowVisible(host))
                PostMessageW(host, WM_CLOSE, 0, 0);
        }
        if (g_state->pendingTabBar) DestroyWindow(g_state->pendingTabBar);
        KillTimer(hwnd, kPollTimer);
        KillTimer(hwnd, kTransitionTimer);
        if (g_state->tray.hWnd) Shell_NotifyIconW(NIM_DELETE, &g_state->tray);
        if (IsWindow(g_state->tabBar)) {
            RevokeDragDrop(g_state->tabBar);
            DestroyWindow(g_state->tabBar);
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool RegisterClasses(HINSTANCE instance) {
    WNDCLASSW messageClass{};
    messageClass.lpfnWndProc = MessageProc;
    messageClass.hInstance = instance;
    messageClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_NATIVE_TABBAR));
    messageClass.lpszClassName = kClassName;
    if (!RegisterClassW(&messageClass)) return false;
    WNDCLASSW barClass{};
    barClass.lpfnWndProc = TabBarProc;
    barClass.hInstance = instance;
    barClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    barClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_NATIVE_TABBAR));
    barClass.lpszClassName = kBarClassName;
    return RegisterClassW(&barClass) != 0;
}
}

bool IsElevatedProcess(bool* known = nullptr) {
    if (known) *known = false;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return true;
    TOKEN_ELEVATION elevation{}; DWORD length = 0;
    bool queried = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &length) != FALSE;
    if (known) *known = queried;
    bool elevated = !queried || elevation.TokenIsElevated != 0;
    CloseHandle(token);
    return elevated;
}

bool IsMatchingApplicationWindow(HWND window) {
    wchar_t className[80]{};
    if (!GetClassNameW(window, className, ARRAYSIZE(className)) || !native_tabbar::EqualWideText(className, kClassName)) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid || pid == GetCurrentProcessId()) return false;
    TitleText module;
    if (!ModulePath(module)) return false;
    DWORD length = 32768;
    std::unique_ptr<wchar_t[]> path(new (std::nothrow_t{}) wchar_t[length]);
    if (!path) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    bool matches = QueryFullProcessImageNameW(process, 0, path.get(), &length) &&
        native_tabbar::EqualWideTextIgnoreAsciiCase(path.get(), module.c_str());
    CloseHandle(process);
    return matches;
}

BOOL CALLBACK CloseMatchingWindow(HWND window, LPARAM) {
    if (IsMatchingApplicationWindow(window)) PostMessageW(window, WM_CLOSE, 0, 0);
    return TRUE;
}

int CloseMatchingApplication() {
    EnumWindows(CloseMatchingWindow, 0);
    for (HWND window = FindWindowExW(HWND_MESSAGE, nullptr, kClassName, nullptr); window;
         window = FindWindowExW(HWND_MESSAGE, window, kClassName, nullptr)) CloseMatchingWindow(window, 0);
    return 0;
}

#pragma push_macro("ShellExecuteW")
#undef ShellExecuteW
bool RelaunchThroughExplorer() {
    TitleText module;
    if (!ModulePath(module)) return false;
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return false;
    IShellWindows* windows = nullptr;
    IDispatch* desktop = nullptr;
    IServiceProvider* provider = nullptr;
    IShellBrowser* browser = nullptr;
    IShellView* view = nullptr;
    IDispatch* background = nullptr;
    IShellFolderViewDual* folderView = nullptr;
    IDispatch* application = nullptr;
    IShellDispatch2* shell = nullptr;
    VARIANT empty; VariantInit(&empty);
    long handle = 0;
    bool ok = SUCCEEDED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows))) && windows &&
        SUCCEEDED(windows->FindWindowSW(&empty, &empty, SWC_DESKTOP, &handle, SWFO_NEEDDISPATCH, &desktop)) && desktop &&
        SUCCEEDED(desktop->QueryInterface(IID_PPV_ARGS(&provider))) &&
        SUCCEEDED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) &&
        SUCCEEDED(browser->QueryActiveShellView(&view)) &&
        SUCCEEDED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background))) &&
        SUCCEEDED(background->QueryInterface(IID_PPV_ARGS(&folderView))) &&
        SUCCEEDED(folderView->get_Application(&application)) &&
        SUCCEEDED(application->QueryInterface(IID_PPV_ARGS(&shell)));
    if (ok) {
        BSTR executable = SysAllocString(module.c_str());
        VARIANT arguments; VariantInit(&arguments); arguments.vt = VT_BSTR;
        arguments.bstrVal = SysAllocString(L"--nativetabbar-shell");
        ok = executable && arguments.bstrVal && SUCCEEDED(shell->ShellExecute(executable, arguments, empty, empty, empty));
        VariantClear(&arguments); SysFreeString(executable);
    }
    if (shell) shell->Release(); if (application) application->Release(); if (folderView) folderView->Release();
    if (background) background->Release(); if (view) view->Release(); if (browser) browser->Release();
    if (provider) provider->Release(); if (desktop) desktop->Release(); if (windows) windows->Release();
    CoUninitialize();
    return ok;
}

#pragma pop_macro("ShellExecuteW")

static bool StartPollTimer(HWND window) {
    if (SetTimer(window, kPollTimer, 1000, nullptr)) return true;
    native_tabbar::DiagnosticEvent(L"poll-timer-start", GetLastError());
    DestroyWindow(window);
    return false;
}

static int RunSingleInstance(HINSTANCE instance, const wchar_t* mutexName);

_Use_decl_annotations_
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    native_tabbar::ShellProcessSession shellProcesses;
    int argumentCount = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (arguments != nullptr && argumentCount > 1) {
        if (lstrcmpW(arguments[1], native_tabbar::kLinkWorkerArgument) == 0) {
            const int result = (argumentCount == 4 || argumentCount == 5) ? static_cast<int>(native_tabbar::RunSymbolicLinkWorker(arguments[2], arguments[3], argumentCount == 5 ? arguments[4] : nullptr)) : ERROR_INVALID_PARAMETER;
            LocalFree(arguments);
            return result;
        }
        if (lstrcmpW(arguments[1], L"--native-setup-close") == 0) {
            LocalFree(arguments);
            return CloseMatchingApplication();
        }
        if (argumentCount == 5 && lstrcmpW(arguments[1], L"--native-shell-operation") == 0) {
            int result = native_tabbar::RunShellOperation(arguments[2], arguments[3], arguments[4]);
            LocalFree(arguments);
            return result;
        }
        if (lstrcmpW(arguments[1], L"--native-query-location") == 0) {
            const int result = native_tabbar::RunLocationQuery(argumentCount == 3 ? arguments[2] : nullptr);
            LocalFree(arguments);
            return result;
        }
        if (lstrcmpiW(arguments[1], L"--native-setup-launch") == 0) {
            LocalFree(arguments);
            // Return to MSI immediately after handing launch to Explorer.
            return RelaunchThroughExplorer() ? 0 : 1;
        }
        if (lstrcmpiW(arguments[1], kInstallArgument) == 0) {
            const bool registered = argumentCount <= 3 && UpdateStartupRegistration(true, argumentCount == 3 ? arguments[2] : nullptr);
            LocalFree(arguments);
            return registered ? 0 : 1;
        }
        if (lstrcmpiW(arguments[1], kUninstallArgument) == 0) {
            const bool registered = argumentCount <= 3 && UpdateStartupRegistration(false, argumentCount == 3 ? arguments[2] : nullptr);
            LocalFree(arguments);
            return registered ? 0 : 1;
        }
    }
    bool shellRetry = false;
    for (int index = 1; arguments && index < argumentCount; ++index)
        if (lstrcmpW(arguments[index], L"--nativetabbar-shell") == 0) shellRetry = true;
    if (arguments != nullptr) LocalFree(arguments);
    bool elevationKnown = false;
    bool elevated = IsElevatedProcess(&elevationKnown);
    if (!elevationKnown) return 1;
    if (elevated) return !shellRetry && RelaunchThroughExplorer() ? 0 : 1;
    return RunSingleInstance(instance, kMutexName);
}

static std::optional<native_tabbar::NativeSettings> ParseStartupSettings(native_tabbar::SharedTextBuffer<char> xml) noexcept {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) {
        native_tabbar::DiagnosticEvent(L"settings-com-init", initialized);
        return std::nullopt;
    }
    native_tabbar::NativeSettings settings;
    const bool loaded = settings.LoadXml(std::move(xml));
    CoUninitialize();
    if (!loaded) return std::nullopt;
    return settings;
}

static DWORD StartSettingsLoad(State& state) {
    return state.settingsLoad.tryStart([&cancelled = state.cancelSettingsRead]() noexcept -> std::optional<native_tabbar::NativeSettings> {
        native_tabbar::DiagnosticDuration duration(L"settings-load-ms");
        // Preserve the original XML for the same conflict check as a local Load().
        auto reply = native_tabbar::RunShellProcess(L"read-settings", nullptr, {}, &cancelled);
        native_tabbar::SharedTextBuffer<char> xml;
        if (!reply.first || cancelled || !xml.Assign({reply.second.data(), reply.second.size()})) return std::nullopt;
        return ParseStartupSettings(std::move(xml));
    });
}

static int RunSingleInstance(HINSTANCE instance, const wchar_t* mutexName) {
    HANDLE mutex = CreateMutexW(nullptr, TRUE, mutexName);
    if (!mutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }

    struct MutexCleanup { HANDLE handle; ~MutexCleanup() { CloseHandle(handle); } } mutexCleanup{mutex};
    HRESULT oleResult = OleInitialize(nullptr);
    if (FAILED(oleResult)) return 1;
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } oleCleanup;
    INITCOMMONCONTROLSEX commonControls{ sizeof(commonControls), ICC_BAR_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&commonControls);
    std::unique_ptr<State> owner(new (std::nothrow_t{}) State());
    if (!owner) return 1;
    State& state = *owner;
    g_state = &state;
    ControlPanelTrace(L"DiagnosticSession started");
    state.lastForeground = GetForegroundWindow();
    struct StatePointerCleanup { ~StatePointerCleanup() { g_state = nullptr; } } statePointerCleanup;
    const DWORD loadError = StartSettingsLoad(state);
    if (loadError != ERROR_SUCCESS) return 1;
    state.darkMode = DetectDarkMode();
    state.tabState.BlockSaving(); // Keep saving blocked until the isolated restore completes.
    if (!RegisterClasses(instance)) {
        return 1;
    }
    state.messageWindow = CreateWindowExW(0, kClassName, L"NativeTabBar", 0,
        0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    if (!state.messageWindow) {
        return 1;
    }

    if (!StartPollTimer(state.messageWindow)) return 1;
    state.shellExplorer.SetQueryNotification(state.messageWindow, kProcessExplorerMessage);
    const DWORD restoreError = native_tabbar::ShellExplorer::LoadStartupState(state.messageWindow, kProcessExplorerMessage, state.startupWorker, state.startupState);
    if (restoreError != ERROR_SUCCESS) {
        native_tabbar::DiagnosticEvent(L"startup-restore-start-exception", restoreError);
        state.tabState.BlockSaving();
    }
    InitializeTrayIcon(state, instance);
    state.mouseTiming.enabled = native_tabbar::DiagnosticsEnabled();
    state.desktopMouseHook = SetWindowsHookExW(WH_MOUSE_LL, DesktopMouseProc, instance, 0);
    if (!state.desktopMouseHook) native_tabbar::DiagnosticEvent(L"desktop-mouse-hook", GetLastError());
    WinEventRelay eventRelay;
    if (!eventRelay.Start(state.messageWindow)) {
        native_tabbar::DiagnosticEvent(L"win-event-relay-start", ERROR_GEN_FAILURE);
        if (state.desktopMouseHook) UnhookWindowsHookEx(state.desktopMouseHook);
        DestroyWindow(state.messageWindow);
        return 1;
    }
    state.eventRelay = &eventRelay;
    state.removalProbe.SetQueryNotification(state.messageWindow, kProcessExplorerMessage);
    const ULONG removalRegistration = RegisterFolderRemovalNotifications(state.messageWindow);
    PollExplorer();
    state.initialHostDiscovery = state.startupState.valid() || state.replacementCandidate != nullptr;

    ControlPanelTrace(L"DiagnosticSession ready");
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        FlushMouseHookTimings();
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (removalRegistration) SHChangeNotifyDeregister(removalRegistration);
    StopDesktopEnterHook();
    if (state.desktopMouseHook) UnhookWindowsHookEx(state.desktopMouseHook);
    eventRelay.Stop();
    state.eventRelay = nullptr;
    return static_cast<int>(message.wParam);
}
