bool IsExplorer(HWND hwnd) {
    wchar_t className[64]{};
    return hwnd != nullptr && IsWindow(hwnd) &&
        GetClassNameW(hwnd, className, ARRAYSIZE(className)) > 0 &&
        (lstrcmpW(className, L"CabinetWClass") == 0 || lstrcmpW(className, L"ExploreWClass") == 0);
}

bool IsDesktopWindow(HWND hwnd) {
    wchar_t className[64]{};
    if (hwnd == nullptr || GetClassNameW(hwnd, className, ARRAYSIZE(className)) <= 0) return false;
    return lstrcmpW(className, L"Progman") == 0 || lstrcmpW(className, L"WorkerW") == 0 ||
        lstrcmpW(className, L"SHELLDLL_DefView") == 0 || lstrcmpW(className, L"SysListView32") == 0;
}

void StopDesktopEnterHook() {
    if (g_state->desktopEnterHook) {
        UnhookWindowsHookEx(g_state->desktopEnterHook);
        g_state->desktopEnterHook = nullptr;
    }
}

void RecordDesktopLaunchInput() {
    StopDesktopEnterHook();
    g_state->desktopAfterRun = nullptr;
    g_state->runDialogForeground = false;
    g_state->desktopLaunchTokenUntil = GetTickCount64() + 5000;
    g_state->desktopReuseTokenUntil = g_state->desktopLaunchTokenUntil;
}

// Watch for an explicit keyboard activation only while the Run-returned desktop
// owns the foreground. Mouse activation is recorded by the existing desktop hook.
LRESULT CALLBACK DesktopEnterProc(int code, WPARAM message, LPARAM data) {
    if (code == HC_ACTION && message == WM_KEYDOWN && data && g_state && g_state->desktopAfterRun &&
        reinterpret_cast<const KBDLLHOOKSTRUCT*>(data)->vkCode == VK_RETURN &&
        GetForegroundWindow() == g_state->desktopAfterRun)
        RecordDesktopLaunchInput();
    return CallNextHookEx(nullptr, code, message, data);
}

// Closing Run can foreground a Static window and then the desktop before Explorer.
// That passive desktop activation carries no shortcut launch until a new input.
void ObserveRunForeground(HWND hwnd) {
    wchar_t name[64]{};
    GetClassNameW(hwnd, name, ARRAYSIZE(name));
    if (IsDesktopWindow(hwnd)) {
        if (g_state->lastForeground != hwnd) {
            const bool passive = g_state->runDialogForeground ||
                (g_state->desktopAfterRun && g_state->desktopAfterRun == g_state->lastForeground);
            g_state->desktopAfterRun = passive ? hwnd : nullptr;
            if (passive && !g_state->desktopEnterHook && GetForegroundWindow() == hwnd)
                g_state->desktopEnterHook = SetWindowsHookExW(WH_KEYBOARD_LL, DesktopEnterProc, GetModuleHandleW(nullptr), 0);
        }
        g_state->runDialogForeground = false;
        return;
    }
    StopDesktopEnterHook();
    if (lstrcmpW(name, L"Static") == 0) return;
    g_state->runDialogForeground = false;
    if (lstrcmpW(name, L"#32770") != 0) return;
    DWORD shellPid = 0, dialogPid = 0;
    GetWindowThreadProcessId(GetShellWindow(), &shellPid);
    GetWindowThreadProcessId(hwnd, &dialogPid);
    HWND combo = FindWindowExW(hwnd, nullptr, L"ComboBox", nullptr);
    g_state->runDialogForeground = shellPid && shellPid == dialogPid && combo &&
        FindWindowExW(combo, nullptr, L"Edit", nullptr) && GetDlgItem(hwnd, IDOK);
}

bool IsDesktopLaunchForeground(HWND hwnd) {
    return IsDesktopWindow(hwnd) && hwnd != g_state->desktopAfterRun;
}

bool IsTaskbarClass(const wchar_t* name) {
    return lstrcmpW(name, L"Shell_TrayWnd") == 0 || lstrcmpW(name, L"Shell_SecondaryTrayWnd") == 0;
}

void UpdateDesktopLaunchOrigin(HWND hwnd, HWND previousForeground, ULONGLONG now) {
    // Only an Explorer transition carries desktop origin across delayed CREATE/SHOW.
    // Already captured candidates keep their own origin when another app gains focus.
    if (IsDesktopLaunchForeground(previousForeground) && IsExplorer(hwnd)) {
        g_state->desktopLaunchTokenUntil = now + 5000;
        g_state->desktopReuseTokenUntil = g_state->desktopLaunchTokenUntil;
    } else if (!IsExplorer(hwnd)) {
        // Desktop launches can cross these Shell windows before Explorer's
        // CREATE/SHOW. Preserve an existing bounded token; do not arm one.
        wchar_t foregroundClass[64]{};
        GetClassNameW(hwnd, foregroundClass, ARRAYSIZE(foregroundClass));
        if (lstrcmpW(foregroundClass, L"ApplicationManager_DesktopShellWindow") != 0 &&
            lstrcmpW(foregroundClass, L"ShellTabWindowClass") != 0) {
            g_state->desktopLaunchTokenUntil = 0;
            g_state->desktopReuseTokenUntil = 0;
            if (!IsTaskbarClass(foregroundClass)) g_state->taskbarClickUntil = 0;
        }
    }
    g_state->lastForeground = hwnd;
}

// Foreground changes are not emitted for every desktop click during absorption.
// Record the input itself without doing Shell work or I/O inside the hook.
bool RecordDesktopMouseDown(HWND hit) {
    if (!g_state) return false;
    g_state->taskbarClickUntil = 0;
    if (!hit) return false;
    HWND root = GetAncestor(hit, GA_ROOT);
    wchar_t className[64]{};
    if (!root || !GetClassNameW(root, className, ARRAYSIZE(className))) return false;
    if (IsTaskbarClass(className) && !g_state->initialHostDiscovery && !IsWindow(g_state->explorer) &&
        !IsWindow(g_state->replacementCandidate)) {
        g_state->taskbarClickUntil = GetTickCount64() + 1500;
        g_state->desktopLaunchTokenUntil = g_state->desktopReuseTokenUntil = 0;
        return false;
    }
    if (lstrcmpW(className, L"Progman") != 0 && lstrcmpW(className, L"WorkerW") != 0) return false;
    RecordDesktopLaunchInput();
    return true;
}

void FlushMouseHookTimings() {
    if (!g_state || !g_state->mouseTiming.count) return;
    auto& timing = g_state->mouseTiming;
    const DWORD error = GetLastError();
    MouseHookTiming samples[16]{};
    const size_t count = timing.count;
    std::copy_n(timing.samples, count, samples);
    const unsigned dropped = timing.dropped;
    timing.count = 0;
    timing.dropped = 0;
    for (size_t i = 0; i < count; ++i)
        ControlPanelTrace(L"MouseHookTiming message=%u started=%llu localMs=%llu nextHookMs=%llu dropped=%u",
            samples[i].message, samples[i].started, samples[i].localMs, samples[i].nextHookMs, dropped);
    SetLastError(error);
}

LRESULT CALLBACK DesktopMouseProc(int code, WPARAM message, LPARAM data) {
    // Record only event kinds during the bounded restore interval; no hook I/O,
    // cursor coordinates, key contents or unrelated idle input are retained.
    if (code == HC_ACTION && data && g_state && g_state->desktopMaximizeRestore.armedAt) {
        auto& restore = g_state->desktopMaximizeRestore;
        const MSLLHOOKSTRUCT* input = reinterpret_cast<const MSLLHOOKSTRUCT*>(data);
        restore.lastMouseMessage = static_cast<UINT>(message);
        restore.lastMouseTime = input->time;
        if (message == WM_MOUSEMOVE) ++restore.mouseMoves;
        if (message == WM_LBUTTONUP || message == WM_RBUTTONUP || message == WM_MBUTTONUP || message == WM_XBUTTONUP)
            ++restore.mouseReleases;
        if (message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN || message == WM_MBUTTONDOWN || message == WM_XBUTTONDOWN)
            ++restore.mousePresses;
    }
    const bool recordTiming = g_state && g_state->mouseTiming.enabled;
    const ULONGLONG started = recordTiming ? GetTickCount64() : 0;
    if (code == HC_ACTION && message == WM_LBUTTONDOWN && data) {
        const MSLLHOOKSTRUCT* input = reinterpret_cast<const MSLLHOOKSTRUCT*>(data);
        RecordDesktopMouseDown(WindowFromPoint(input->pt));
    } else if (code == HC_ACTION && g_state && (message == WM_RBUTTONDOWN || message == WM_MBUTTONDOWN ||
        message == WM_XBUTTONDOWN)) {
        g_state->taskbarClickUntil = 0;
    }
    const ULONGLONG localDone = recordTiming ? GetTickCount64() : 0;
    const LRESULT result = CallNextHookEx(nullptr, code, message, data);
    const DWORD error = GetLastError();
    if (recordTiming && g_state) {
        auto& timing = g_state->mouseTiming;
        const ULONGLONG finished = GetTickCount64();
        if (finished - started >= 100) {
            if (timing.count < ARRAYSIZE(timing.samples))
                timing.samples[timing.count++] = {started, localDone - started,
                    finished - localDone, static_cast<UINT>(message)};
            else ++timing.dropped;
        }
    }
    SetLastError(error);
    return result;
}
