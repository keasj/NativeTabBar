#include <cmath>
#include <future>
#include <windows.h>
#include <commdlg.h>
#include <atomic>
#include <functional>
#include <dwmapi.h>
#include <shellapi.h>
#include <stdexcept>
#include <iostream>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl/implements.h>
#include <vector>
#include <string>
#include <cstdlib>
#include <fstream>
#include <new>

// One-shot, thread-local allocation failure; production and other workers are unaffected.
static thread_local int allocationFailureCountdown = -1;
static thread_local size_t allocationCount = 0;
bool AllowTestAllocation() {
    ++allocationCount;
    return allocationFailureCountdown < 0 || allocationFailureCountdown-- != 0;
}
// Standard containers used by test fixtures obey the throwing-new contract.
void* operator new(size_t size) {
    if (void* memory = ::operator new(size, std::nothrow_t{})) return memory;
    throw std::bad_alloc();
}

struct AllocationFailure {
    explicit AllocationFailure(int after = 0) { allocationFailureCountdown = after; }
    ~AllocationFailure() { allocationFailureCountdown = -1; }
};

static HWND dpiTestHost = nullptr, dpiTestBar = nullptr;
static int dpiFlipsRemaining = 0;
static UINT dpiTestHostValue = 96, dpiTestBarValue = 120, dpiAfterPosition = 0;
static UINT WINAPI TestWindowDpi(HWND window) {
    if (window && window == dpiTestHost) return dpiTestHostValue;
    if (window && window == dpiTestBar) return dpiTestBarValue;
    return ::GetDpiForWindow(window);
}
#define GetDpiForWindow TestWindowDpi
static HWND fakeForeground = nullptr;
static auto realForeground = ::GetForegroundWindow;
static HWND WINAPI TestForeground() { return fakeForeground ? fakeForeground : realForeground(); }
#define GetForegroundWindow TestForeground
static bool rejectForeground = false;
static int foregroundRequests = 0;
static HWND transferSource = nullptr;
static HWND transferDestination = nullptr;
static bool destinationInputAttached = false;
static bool transferAttached = false, denyTransfer = false;
static int transferAttaches = 0, transferDetaches = 0, unattachedForegroundCalls = 0;
static auto realWindowThread = ::GetWindowThreadProcessId;
static DWORD WINAPI TestWindowThread(HWND window, LPDWORD process) {
    if (window == transferSource && transferSource && !process) return GetCurrentThreadId() + 1;
    if (window == transferDestination && transferDestination && !process) return GetCurrentThreadId() + 2;
    return realWindowThread(window, process);
}
#define GetWindowThreadProcessId TestWindowThread
static auto realAttachInput = ::AttachThreadInput;
static BOOL WINAPI TestAttachInput(DWORD from, DWORD to, BOOL attach) {
    if (!transferSource) return realAttachInput(from, to, attach);
    if (transferDestination && to == GetCurrentThreadId() + 2) {
        destinationInputAttached = attach != FALSE;
        if (attach) {
            ++transferAttaches;
            // Reproduce shared activation state without matching Z-order.
            fakeForeground = transferDestination;
        } else {
            ++transferDetaches;
            SetWindowPos(transferSource, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return TRUE;
    }
    if (attach) { ++transferAttaches; transferAttached = !denyTransfer; return transferAttached; }
    ++transferDetaches; transferAttached = false; return TRUE;
}
#define AttachThreadInput TestAttachInput
static auto realSetForeground = ::SetForegroundWindow;
static BOOL WINAPI TestSetForeground(HWND window) {
    ++foregroundRequests;
    if (transferDestination && !destinationInputAttached) return FALSE;
    if (transferSource && transferAttached) { fakeForeground = window; return TRUE; }
    if (transferSource) ++unattachedForegroundCalls;
    return rejectForeground ? FALSE : realSetForeground(window);
}
#define SetForegroundWindow TestSetForeground
static std::atomic<int> launches{0};
static std::atomic<DWORD> launchThread{0};
static int lastLaunchShow = -1;
static std::atomic<bool> acceptTestLaunch{false};
static HWND stalledLaunchCloseWindow = nullptr;
static std::atomic<bool> holdTestLaunch{false};
static bool launchNextLiveExplorer = false;
static std::wstring lastLaunchArguments;
static HINSTANCE WINAPI TestShellExecute(HWND, LPCWSTR, LPCWSTR, LPCWSTR arguments, LPCWSTR, INT show) {
    if (stalledLaunchCloseWindow) {
        PostMessageW(stalledLaunchCloseWindow, WM_CLOSE, 0, 0);
        Sleep(INFINITE);
    }
    launchThread = GetCurrentThreadId();
    ++launches;
    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (holdTestLaunch && GetTickCount64() < deadline) Sleep(1);
    lastLaunchShow = show;
    lastLaunchArguments = arguments ? arguments : L"";
    if (launchNextLiveExplorer) {
        launchNextLiveExplorer = false;
        return ::ShellExecuteW(nullptr, L"open", L"explorer.exe", arguments, nullptr, show);
    }
    return reinterpret_cast<HINSTANCE>(static_cast<INT_PTR>(acceptTestLaunch ? 33 : 31)); // Default failure preserves the source tab.
}
static int regionUpdates = 0;
static auto realSetWindowRgn = ::SetWindowRgn;
static bool useTestCursor = false;
static POINT testCursor{};
static auto realGetCursorPos = ::GetCursorPos;
static BOOL WINAPI TestGetCursorPos(LPPOINT point) {
    if (!useTestCursor) return realGetCursorPos(point);
    *point = testCursor;
    return TRUE;
}
#define GetCursorPos TestGetCursorPos
static int WINAPI CountSetWindowRgn(HWND window, HRGN region, BOOL redraw) {
    ++regionUpdates;
    return realSetWindowRgn(window, region, redraw);
}
#define SetWindowRgn CountSetWindowRgn
static HWND watchedHiddenHost = nullptr;
static HWND watchedShownHost = nullptr;
static HWND watchedOccluder = nullptr;
static bool coveredBeforeHide = false;
static bool presentedBeforeHide = false;
static HWND transitionProbeWindow = nullptr;
static std::vector<BOOL> transitionProbeValues;
static bool transitionProtectedShow = false;
static auto realDwmSetWindowAttribute = ::DwmSetWindowAttribute;
static HRESULT WINAPI ObserveDwmSetWindowAttribute(HWND window, DWORD attribute, LPCVOID value, DWORD bytes) {
    const HRESULT result = realDwmSetWindowAttribute(window, attribute, value, bytes);
    if (window == transitionProbeWindow && attribute == DWMWA_TRANSITIONS_FORCEDISABLED &&
        bytes == sizeof(BOOL) && SUCCEEDED(result))
        transitionProbeValues.push_back(*static_cast<const BOOL*>(value));
    return result;
}
#define DwmSetWindowAttribute ObserveDwmSetWindowAttribute
static auto realDwmFlush = ::DwmFlush;
static HRESULT WINAPI ObserveDwmFlush() {
    const HRESULT result = realDwmFlush();
    if (watchedHiddenHost && IsWindowVisible(watchedHiddenHost) && IsWindowVisible(watchedShownHost))
        presentedBeforeHide = SUCCEEDED(result);
    return result;
}
#define DwmFlush ObserveDwmFlush
static HWND paintObservationPrevious = nullptr, paintObservationTarget = nullptr;
struct PaintObservation { unsigned children = 0; unsigned pendingChildren = 0; };
static BOOL CALLBACK ObserveChildPaint(HWND child, LPARAM data) {
    PaintObservation& observation = *reinterpret_cast<PaintObservation*>(data);
    if (IsWindowVisible(child)) {
        ++observation.children;
        if (GetUpdateRect(child, nullptr, FALSE)) ++observation.pendingChildren;
    }
    return TRUE;
}
static auto realShowWindow = ::ShowWindow;
static BOOL WINAPI ObserveShowWindow(HWND window, int command) {
    if (window == paintObservationPrevious && command == SW_HIDE && paintObservationTarget) {
        const DWORD error = GetLastError();
        PaintObservation observation;
        EnumChildWindows(paintObservationTarget, ObserveChildPaint, reinterpret_cast<LPARAM>(&observation));
        std::cout << "OBSERVATION live before-hide: targetPaintPending="
            << (GetUpdateRect(paintObservationTarget, nullptr, FALSE) != FALSE)
            << " visibleChildren=" << observation.children
            << " pendingChildren=" << observation.pendingChildren << '\n';
        SetLastError(error);
    }
    if (window == watchedHiddenHost && command == SW_HIDE) {
        coveredBeforeHide = presentedBeforeHide && IsWindowVisible(watchedShownHost) != FALSE;
        HWND above = GetWindow(watchedShownHost, GW_HWNDPREV);
        for (int count = 0; above && count < 256; ++count, above = GetWindow(above, GW_HWNDPREV))
            if (above == watchedOccluder) coveredBeforeHide = false;
    }
    return realShowWindow(window, command);
}
#define ShowWindow ObserveShowWindow
static bool interceptFileOperation = false;
static int fileOperations = 0;
static int fileOperationResult = 0;
static bool fileOperationAborted = false;
static FILEOP_FLAGS observedFileFlags = 0;
static std::vector<std::wstring> observedFileSources;
static HANDLE fileWorkerStarted = nullptr, releaseFileWorker = nullptr;
static DWORD fileWorkerThread = 0;
static APTTYPE fileWorkerApartment = APTTYPE_CURRENT;
static UINT fileOperationKind = 0;
static std::wstring fileOperationDestination;
static bool doubleTerminatedDestination = false;
// Exercise UNC resolution without requiring a network share in the unit suite.
class TestUncItem final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IShellItem> {
public:
    std::wstring path;
    HRESULT STDMETHODCALLTYPE GetDisplayName(SIGDN kind, PWSTR* name) override {
        if (kind != SIGDN_FILESYSPATH) return E_INVALIDARG;
        return SHStrDupW(path.c_str(), name);
    }
    HRESULT STDMETHODCALLTYPE BindToHandler(IBindCtx*, REFGUID, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetParent(IShellItem**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAttributes(SFGAOF, SFGAOF*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Compare(IShellItem*, SICHINTF, int*) override { return E_NOTIMPL; }
};
enum class UncParse { Real, Missing, Truncated, WrongParent, WrongLeaf, Denied };
static thread_local UncParse uncParse = UncParse::Real;
static thread_local int uncSteps = 0;
static HRESULT MakeTestUncItem(const std::wstring& path, REFIID iid, void** item) {
    auto result = Microsoft::WRL::Make<TestUncItem>();
    if (!result) return E_OUTOFMEMORY;
    result->path = path;
    return result.CopyTo(iid, item);
}
static HRESULT WINAPI TestRelativeDropItem(IShellItem* parent, PCWSTR name, IBindCtx* context, REFIID iid, void** item) {
    if (uncParse == UncParse::Real) return SHCreateItemFromRelativeName(parent, name, context, iid, item);
    const auto& path = static_cast<TestUncItem*>(parent)->path;
    if (wcspbrk(name, L"\\/") || !*name) return E_INVALIDARG;
    ++uncSteps;
    const bool mismatch = (uncParse == UncParse::WrongParent && uncSteps == 1) ||
        (uncParse == UncParse::WrongLeaf && uncSteps == 2);
    return MakeTestUncItem(mismatch ? path : path + L"\\" + name, iid, item);
}
// Simulate successful Shell parsing that silently drops the last UNC component.
static thread_local const wchar_t* shellParent = nullptr;
static HRESULT WINAPI TestParseDropItem(PCWSTR path, IBindCtx* context, REFIID iid, void** item) {
    if (uncParse != UncParse::Real) {
        if (wcscmp(path, LR"(\\server\share)") == 0) return MakeTestUncItem(path, iid, item);
        if (uncParse == UncParse::Denied) return E_ACCESSDENIED;
        if (uncParse == UncParse::Missing) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        return MakeTestUncItem(std::wstring(path, wcsrchr(path, L'\\')), iid, item);
    }
    if (shellParent && wcsncmp(path, LR"(\\server\share)", 14) == 0) path = shellParent;
    return SHCreateItemFromParsingName(path, context, iid, item);
}
static auto realFileOperation = ::SHFileOperationW;
static int WINAPI TestFileOperation(LPSHFILEOPSTRUCTW operation) {
    if (!interceptFileOperation) return realFileOperation(operation);
    fileWorkerThread = GetCurrentThreadId();
    APTTYPEQUALIFIER qualifier{}; CoGetApartmentType(&fileWorkerApartment, &qualifier);
    if (fileWorkerStarted) SetEvent(fileWorkerStarted);
    if (releaseFileWorker) WaitForSingleObject(releaseFileWorker, 10000);
    ++fileOperations;
    fileOperationKind = operation->wFunc;
    observedFileFlags = operation->fFlags;
    observedFileSources.clear();
    for (const wchar_t* item = operation->pFrom; *item; item += wcslen(item) + 1) observedFileSources.emplace_back(item);
    fileOperationDestination = operation->pTo;
    doubleTerminatedDestination = operation->pTo[fileOperationDestination.size() + 1] == L'\0';
    operation->fAnyOperationsAborted = fileOperationAborted;
    return fileOperationResult;
}
static std::function<void()> modalTestCallback;
static bool inModalTestCallback = false;
static void InvokeModalTestCallback() {
    if (!modalTestCallback || inModalTestCallback) return;
    inModalTestCallback = true;
    struct Reset { ~Reset() { inModalTestCallback = false; } } reset;
    modalTestCallback();
}
static bool interceptPicker = false;
static auto realPicker = ::SHBrowseForFolderW;
static PIDLIST_ABSOLUTE WINAPI TestPicker(LPBROWSEINFOW info) {
    if (!interceptPicker) return realPicker(info);
    InvokeModalTestCallback();
    PIDLIST_ABSOLUTE pidl = nullptr;
    SHParseDisplayName(LR"(C:\Windows)", nullptr, &pidl, 0, nullptr);
    return pidl;
}
static std::wstring fakeModulePath;
static auto realModulePath = ::GetModuleFileNameW;
static DWORD WINAPI TestModulePath(HMODULE module, LPWSTR buffer, DWORD capacity) {
    if (fakeModulePath.empty()) return realModulePath(module, buffer, capacity);
    const size_t count = min(fakeModulePath.size(), static_cast<size_t>(capacity - 1));
    memcpy(buffer, fakeModulePath.data(), count * sizeof(wchar_t)); buffer[count] = 0;
    return fakeModulePath.size() >= capacity ? capacity : static_cast<DWORD>(count);
}
static int testWarnings = 0;
static std::wstring lastTestWarning;
static int WINAPI TestMessageBox(HWND, LPCWSTR text, LPCWSTR, UINT) { ++testWarnings; lastTestWarning = text; InvokeModalTestCallback(); return IDOK; }
#define SHCreateItemFromRelativeName TestRelativeDropItem
#define SHCreateItemFromParsingName TestParseDropItem
#define SHFileOperationW TestFileOperation
#define SHBrowseForFolderW TestPicker
#define MessageBoxW TestMessageBox
#define GetModuleFileNameW TestModulePath
static bool observeShortcutNotification = false;
static int shortcutNotifications = 0;
static std::wstring notifiedShortcut;
static bool shortcutNotificationValid = false;
static void WINAPI TestChangeNotify(LONG event, UINT flags, LPCVOID first, LPCVOID second) {
    if (!observeShortcutNotification) { ::SHChangeNotify(event, flags, first, second); return; }
    ++shortcutNotifications;
    notifiedShortcut = first ? static_cast<LPCWSTR>(first) : L"";
    WIN32_FILE_ATTRIBUTE_DATA data{};
    shortcutNotificationValid = event == SHCNE_CREATE && flags == (SHCNF_PATHW | SHCNF_FLUSHNOWAIT) &&
        second == nullptr && GetFileAttributesExW(notifiedShortcut.c_str(), GetFileExInfoStandard, &data) &&
        (data.nFileSizeLow != 0 || data.nFileSizeHigh != 0);
}
#define SHChangeNotify TestChangeNotify
static bool injectShortcutRace = false;
static auto realMoveFileEx = ::MoveFileExW;
static BOOL WINAPI TestMoveFileEx(LPCWSTR source, LPCWSTR target, DWORD flags) {
    if (injectShortcutRace) {
        injectShortcutRace = false;
        HANDLE file = CreateFileW(target, GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) { DWORD written = 0; WriteFile(file, "winner", 6, &written, nullptr); CloseHandle(file); }
    }
    return realMoveFileEx(source, target, flags);
}
#define MoveFileExW TestMoveFileEx
static SHORT testKeyStates[256]{};
static SHORT WINAPI TestGetKeyState(int key) { return key >= 0 && key < 256 ? testKeyStates[key] : 0; }
#define GetKeyState TestGetKeyState
#define ShellExecuteW TestShellExecute

static bool interceptSymbolicLink = false;
static auto realSymbolicLink = ::CreateSymbolicLinkW;
static std::vector<DWORD> linkErrors;
static std::vector<std::wstring> linkTargets;
static std::vector<DWORD> linkFlags;
static BOOLEAN WINAPI TestSymbolicLink(LPCWSTR target, LPCWSTR source, DWORD flags) {
    if (!interceptSymbolicLink) return realSymbolicLink(target, source, flags);
    const size_t index = linkTargets.size();
    linkTargets.push_back(target); linkFlags.push_back(flags);
    const DWORD error = index < linkErrors.size() ? linkErrors[index] : ERROR_SUCCESS;
    SetLastError(error);
    return error == ERROR_SUCCESS;
}
static auto realShellExecuteEx = ::ShellExecuteExW;
static bool interceptElevationLaunch = false;
static std::wstring elevationVerb, elevationParameters, elevationModule;
static ULONG elevationMask = 0;
static BOOL WINAPI TestShellExecuteEx(SHELLEXECUTEINFOW* info) {
    if (!interceptElevationLaunch) return realShellExecuteEx(info);
    elevationVerb = info->lpVerb; elevationParameters = info->lpParameters; elevationModule = info->lpFile; elevationMask = info->fMask;
    SetLastError(ERROR_CANCELLED); return FALSE;
}
#define ShellExecuteExW TestShellExecuteEx
#define CreateSymbolicLinkW TestSymbolicLink
static bool denyShortcutReservation = false;
static auto realCreateFile = ::CreateFileW;
static HANDLE WINAPI TestCreateFile(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD disposition, DWORD attributes, HANDLE templateFile) {
    const std::wstring_view path(name);
    if (denyShortcutReservation && disposition == CREATE_NEW && path.size() >= 8 && path.compare(path.size() - 8, 8, L".tmp.lnk") == 0) {
        denyShortcutReservation = false;
        SetLastError(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE;
    }
    return realCreateFile(name, access, share, security, disposition, attributes, templateFile);
}
#define CreateFileW TestCreateFile

static HWND showBeforePlacement = nullptr;
static HWND maximizeBeforePosition = nullptr;
static bool overrideLastInput = false;
static DWORD testLastInputTime = 1;
static BOOL WINAPI TestLastInputInfo(PLASTINPUTINFO input) {
    if (!overrideLastInput) return ::GetLastInputInfo(input);
    input->dwTime = testLastInputTime;
    return TRUE;
}
#define GetLastInputInfo TestLastInputInfo
static HWND failureWindow = nullptr;
static bool failWindowRect = false, failWindowPlacement = false, failWindowPosition = false;
static bool failWindowOwner = false;
static BOOL WINAPI FailGetWindowRect(HWND window, LPRECT rect) {
    if (window == failureWindow && failWindowRect) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    return ::GetWindowRect(window, rect);
}
static BOOL WINAPI FailSetWindowPlacement(HWND window, const WINDOWPLACEMENT* placement) {
    if (window == showBeforePlacement) {
        showBeforePlacement = nullptr;
        ::ShowWindow(window, SW_SHOWNOACTIVATE);
    }
    if (window == failureWindow && failWindowPlacement) {
        failWindowPlacement = false; SetLastError(ERROR_ACCESS_DENIED); return FALSE;
    }
    return ::SetWindowPlacement(window, placement);
}
static BOOL WINAPI FailSetWindowPos(HWND window, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (window == maximizeBeforePosition) {
        maximizeBeforePosition = nullptr;
        ::ShowWindow(window, SW_SHOWMAXIMIZED);
    }
    if (window == showBeforePlacement) {
        showBeforePlacement = nullptr;
        ::ShowWindow(window, SW_SHOWNOACTIVATE);
    }
    if (window == failureWindow && failWindowPosition) {
        failWindowPosition = false; SetLastError(ERROR_ACCESS_DENIED); return FALSE;
    }
    if (window == dpiTestBar && dpiFlipsRemaining > 0) {
        --dpiFlipsRemaining;
        dpiAfterPosition = dpiTestBarValue == 96 ? 120 : 96;
    }
    if (window == dpiTestBar && dpiAfterPosition) {
        dpiTestBarValue = dpiAfterPosition;
        dpiAfterPosition = 0;
        SendMessageW(window, WM_DPICHANGED, MAKELONG(dpiTestBarValue, dpiTestBarValue), 0);
    }
    return ::SetWindowPos(window, after, x, y, cx, cy, flags);
}
static LONG_PTR WINAPI FailSetWindowLongPtr(HWND window, int index, LONG_PTR value) {
    if (window == transitionProbeWindow && index == GWL_EXSTYLE && (value & WS_EX_LAYERED)) {
        // Observed interleaving: Explorer SHOW occurs while its style is being changed.
        transitionProtectedShow = !transitionProbeValues.empty() && transitionProbeValues.back();
        ::ShowWindow(window, SW_SHOWNOACTIVATE);
    }
    if (failWindowOwner && index == GWLP_HWNDPARENT) {
        failWindowOwner = false; SetLastError(ERROR_ACCESS_DENIED); return 0;
    }
    return ::SetWindowLongPtrW(window, index, value);
}
static std::wstring watchedDrawText;
static UINT watchedDrawFlags = 0;
static int WINAPI ObserveDrawText(HDC dc, LPCWSTR text, int length, LPRECT rect, UINT flags) {
    if (text && std::wstring(text, length < 0 ? wcslen(text) : length) == watchedDrawText) watchedDrawFlags = flags;
    return ::DrawTextW(dc, text, length, rect, flags);
}
#define GetWindowRect FailGetWindowRect
#define SetWindowPlacement FailSetWindowPlacement
#define SetWindowPos FailSetWindowPos
#pragma push_macro("SetWindowLongPtrW")
#undef SetWindowLongPtrW
#define SetWindowLongPtrW FailSetWindowLongPtr
#define DrawTextW ObserveDrawText
static bool failBarCreation = false;
static HWND WINAPI TestCreateWindowEx(DWORD ex, LPCWSTR name, LPCWSTR title, DWORD style,
    int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID parameter) {
    if (failBarCreation && name && !IS_INTRESOURCE(name) && wcscmp(name, L"NativeTabBar.NativeTabBar") == 0) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY); return nullptr;
    }
    return ::CreateWindowExW(ex, name, title, style, x, y, width, height, parent, menu, instance, parameter);
}
static bool failDropRead = false;
static thread_local unsigned indexedDropQueries = 0;
[[maybe_unused]] static UINT WINAPI TestDragQueryFile(HDROP drop, UINT index, LPWSTR path, UINT size) {
    if (index != UINT_MAX) ++indexedDropQueries;
    return ::DragQueryFileW(drop, index, path, size);
}
static bool failCidaSize = false;
static int cidaItemToFail = -1;
static PIDLIST_ABSOLUTE WINAPI TestDropCombine(PCIDLIST_ABSOLUTE parent, PCUIDLIST_RELATIVE child) {
    if (cidaItemToFail >= 0 && cidaItemToFail-- == 0) return nullptr;
    return ::ILCombine(parent, child);
}
static int dropUnlockCalls = 0;
static SIZE_T WINAPI TestDropGlobalSize(HGLOBAL memory) {
    if (failDropRead || failCidaSize) { SetLastError(ERROR_OUTOFMEMORY); return 0; }
    return ::GlobalSize(memory);
}
static BOOL WINAPI TestDropGlobalUnlock(HGLOBAL memory) {
    if (failCidaSize) ++dropUnlockCalls;
    return ::GlobalUnlock(memory);
}
static IShellItemArray* dropArrayFixture = nullptr;
static HRESULT WINAPI TestShellDataArray(IDataObject* data, REFIID iid, void** result) {
    if (dropArrayFixture) return dropArrayFixture->QueryInterface(iid, result);
    if (failCidaSize || cidaItemToFail >= 0) { *result = nullptr; return E_FAIL; }
    return ::SHCreateShellItemArrayFromDataObject(data, iid, result);
}
#define ILCombine TestDropCombine
#define GlobalSize TestDropGlobalSize
#define GlobalUnlock TestDropGlobalUnlock
#define SHCreateShellItemArrayFromDataObject TestShellDataArray
#define CreateWindowExW TestCreateWindowEx
#define DragQueryFileW TestDragQueryFile
static bool interceptDropMenu = false;
static UINT dropMenuCommand = 0;
static auto realDropMenu = ::TrackPopupMenu;
static BOOL WINAPI TestDropMenu(HMENU menu, UINT flags, int x, int y, int reserved, HWND owner, const RECT* rect) {
    if (!interceptDropMenu) return realDropMenu(menu, flags, x, y, reserved, owner, rect);
    InvokeModalTestCallback();
    return dropMenuCommand;
}
static bool failDropMarshal = false;
static auto realDropMarshal = ::CoMarshalInterThreadInterfaceInStream;
static HRESULT WINAPI TestDropMarshal(REFIID iid, LPUNKNOWN object, LPSTREAM* stream) {
    if (failDropMarshal) { *stream = nullptr; return E_OUTOFMEMORY; }
    return realDropMarshal(iid, object, stream);
}
#define CoMarshalInterThreadInterfaceInStream TestDropMarshal
static std::atomic<bool> failDropUnmarshal{false};
static HRESULT TestDropUnmarshal(IStream* stream, REFIID iid, void** object) {
    if (failDropUnmarshal.load()) { *object = nullptr; return E_FAIL; }
    return ::CoUnmarshalInterface(stream, iid, object);
}
#define CoUnmarshalInterface TestDropUnmarshal
static HMENU rejectedHistory = nullptr;
static BOOL WINAPI TestAppendMenu(HMENU menu, UINT flags, UINT_PTR id, LPCWSTR text) {
    if (!menu && (flags & MF_POPUP)) {
        rejectedHistory = reinterpret_cast<HMENU>(id);
        return FALSE;
    }
    return ::AppendMenuW(menu, flags, id, text);
}
#define AppendMenuW TestAppendMenu
#define TrackPopupMenu TestDropMenu
static int createdReviewIcons = 0, destroyedReviewIcons = 0;
static HICON WINAPI CreateReviewIcon(PBYTE bytes, DWORD size, BOOL icon, DWORD version, int width, int height, UINT flags) {
    HICON result = ::CreateIconFromResourceEx(bytes, size, icon, version, width, height, flags);
    if (result) ++createdReviewIcons;
    return result;
}
static BOOL WINAPI DestroyReviewIcon(HICON icon) {
    const BOOL result = ::DestroyIcon(icon);
    if (result) ++destroyedReviewIcons;
    return result;
}
#define CreateIconFromResourceEx CreateReviewIcon
#define DestroyIcon DestroyReviewIcon
static bool interceptModalDialogs = false, modalDialogActive = false, modalDialogAccepted = false;
static std::wstring modalDialogPath;
static BOOL TestTransferDialog(LPOPENFILENAMEW dialog) {
    modalDialogActive = true;
    struct Reset { ~Reset() { modalDialogActive = false; } } reset;
    InvokeModalTestCallback();
    if (modalDialogAccepted) lstrcpynW(dialog->lpstrFile, modalDialogPath.c_str(), dialog->nMaxFile);
    return modalDialogAccepted ? TRUE : FALSE;
}
static BOOL WINAPI TestOpenFileDialog(LPOPENFILENAMEW dialog) {
    return interceptModalDialogs ? TestTransferDialog(dialog) : ::GetOpenFileNameW(dialog);
}
static BOOL WINAPI TestSaveFileDialog(LPOPENFILENAMEW dialog) {
    return interceptModalDialogs ? TestTransferDialog(dialog) : ::GetSaveFileNameW(dialog);
}
static INT_PTR WINAPI TestSettingsDialog(HINSTANCE instance, LPCWSTR name, HWND owner, DLGPROC proc, LPARAM data) {
    if (!interceptModalDialogs) return ::DialogBoxParamW(instance, name, owner, proc, data);
    modalDialogActive = true;
    struct Reset { ~Reset() { modalDialogActive = false; } } reset;
    InvokeModalTestCallback();
    return modalDialogAccepted ? IDOK : IDCANCEL;
}
#define GetOpenFileNameW TestOpenFileDialog
#define GetSaveFileNameW TestSaveFileDialog
#define DialogBoxParamW TestSettingsDialog
static bool rejectPollTimer = false;
static UINT_PTR WINAPI TestSetTimer(HWND window, UINT_PTR id, UINT interval, TIMERPROC callback) {
    if (rejectPollTimer) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return 0; }
    return ::SetTimer(window, id, interval, callback);
}
#define SetTimer TestSetTimer
// Only the startup-registration fixture uses this key. Never open the user's Run key.
static HKEY startupTestKey;
static LSTATUS startupQueryStatus = ERROR_SUCCESS;
static std::wstring startupTestCommand;
static unsigned startupDeleteCalls;
static LSTATUS WINAPI TestOpenStartupKey(HKEY, LPCWSTR, DWORD, LPWSTR, DWORD, REGSAM,
    const SECURITY_ATTRIBUTES*, PHKEY key, LPDWORD) {
    const LSTATUS status = RegOpenCurrentUser(KEY_READ, key);
    if (status == ERROR_SUCCESS) startupTestKey = *key;
    return status;
}
static int testLightTheme = -1;
static LSTATUS WINAPI TestQueryStartupValue(HKEY key, LPCWSTR name, LPDWORD reserved, LPDWORD type,
    LPBYTE data, LPDWORD size) {
    if (testLightTheme >= 0 && name && !wcscmp(name, L"AppsUseLightTheme") && data && size && *size >= sizeof(DWORD)) {
        const DWORD value = static_cast<DWORD>(testLightTheme);
        memcpy(data, &value, sizeof(value));
        *size = sizeof(value);
        return ERROR_SUCCESS;
    }
    if (key != startupTestKey) return RegQueryValueExW(key, name, reserved, type, data, size);
    if (startupQueryStatus != ERROR_SUCCESS) return startupQueryStatus;
    const DWORD bytes = static_cast<DWORD>((startupTestCommand.size() + 1) * sizeof(wchar_t));
    if (*size < bytes) { *size = bytes; *type = REG_SZ; return ERROR_MORE_DATA; }
    memcpy(data, startupTestCommand.c_str(), bytes);
    *size = bytes; *type = REG_SZ;
    return ERROR_SUCCESS;
}
static LSTATUS WINAPI TestDeleteStartupValue(HKEY, LPCWSTR) {
    ++startupDeleteCalls;
    return ERROR_SUCCESS;
}
#define RegCreateKeyExW TestOpenStartupKey
#define RegQueryValueExW TestQueryStartupValue
#define RegDeleteValueW TestDeleteStartupValue
#include "../NativeTabBar/NativeTabBar.cpp"
#undef RegCreateKeyExW
#undef RegQueryValueExW
#undef RegDeleteValueW
#undef SetTimer
#undef DialogBoxParamW
#undef GetSaveFileNameW
#undef GetOpenFileNameW
#undef CreateIconFromResourceEx
#undef DestroyIcon
#undef AppendMenuW
#undef TrackPopupMenu
#undef CoMarshalInterThreadInterfaceInStream
#undef CoUnmarshalInterface
#undef CreateWindowExW
#undef DragQueryFileW
#undef GlobalSize
#undef GlobalUnlock
#undef ILCombine
#undef SHCreateShellItemArrayFromDataObject
#undef GetWindowRect
#undef SetWindowPlacement
#undef SetWindowPos
#pragma pop_macro("SetWindowLongPtrW")
#undef DrawTextW
#undef CreateFileW
#undef CreateSymbolicLinkW
#undef ShellExecuteExW
#undef GetKeyState
#undef ShellExecuteW
#undef GetForegroundWindow
#undef MoveFileExW
#undef SHCreateItemFromRelativeName
#undef SHCreateItemFromParsingName
#undef SHFileOperationW
#undef SHBrowseForFolderW
#undef MessageBoxW
#undef GetModuleFileNameW
#undef ShowWindow
#undef DwmFlush
#undef SetWindowRgn
#undef GetCursorPos

class TabStateFileBackup final {
public:
    TabStateFileBackup() {
        const std::wstring directory = native_tabbar::UserDataDirectory();
        if (directory.empty()) throw std::runtime_error("test storage unavailable");
        const wchar_t* names[] = { L"tabs.txt", L"tabs.active.txt", L"tabs.snapshot.txt" };
        for (const wchar_t* name : names) {
            Entry entry;
            entry.path = directory + L"\\" + name;
            entry.backup = entry.path + L".runtime-test-backup-" + std::to_wstring(GetCurrentProcessId());
            entry.existed = GetFileAttributesW(entry.path.c_str()) != INVALID_FILE_ATTRIBUTES;
            if (entry.existed && !CopyFileW(entry.path.c_str(), entry.backup.c_str(), FALSE))
                throw std::runtime_error("test backup failed");
            entries_.push_back(entry);
        }
    }
    ~TabStateFileBackup() {
        for (const Entry& entry : entries_) {
            if (entry.existed && !CopyFileW(entry.backup.c_str(), entry.path.c_str(), FALSE)) continue;
            if (!entry.existed) DeleteFileW(entry.path.c_str());
            DeleteFileW(entry.backup.c_str());
        }
    }
private:
    struct Entry {
        std::wstring path;
        std::wstring backup;
        bool existed = false;
    };
    std::vector<Entry> entries_;
};

bool CreateShellShortcut(const std::wstring& source, const std::wstring& target) {
    native_tabbar::DiagnosticDuration duration(L"shortcut-ms");
    return native_tabbar::SaveShellShortcut(source, target) == ERROR_SUCCESS;
}

static void Require(bool result, const char* message) {
    if (!result) throw std::runtime_error(message);
}

static std::vector<std::wstring> TestTitleStrings(const TitleList& titles) {
    std::vector<std::wstring> values;
    for (const auto& title : titles) values.emplace_back(title.View());
    return values;
}

static std::wstring ShellLaunchLocation(std::wstring_view input) {
    TitleText text;
    Require(ShellLaunchLocation(input, text), "launch location allocation");
    return std::wstring(text.View());
}
static bool PickFolder(HWND hwnd, std::wstring& path) {
    TitleText text;
    const bool ok = PickFolder(hwnd, text);
    path.assign(text.View());
    return ok;
}
static std::wstring TabTitle(std::wstring_view path) {
    TitleText title;
    Require(TabTitle(path, title), "title allocation");
    return std::wstring(title.View());
}
static std::wstring DeeperTabTitle(std::wstring_view path, std::wstring_view original) {
    TitleText title;
    Require(title.Assign(original) && DeeperTabTitle(path, title), "expanded title allocation");
    return std::wstring(title.View());
}
static std::wstring ShortenTabTitle(std::wstring_view original) {
    TitleText title;
    Require(title.Assign(original) && ShortenTabTitle(title), "short title allocation");
    return std::wstring(title.View());
}
static std::wstring TitleKey(std::wstring_view input) {
    TitleText key;
    Require(TitleKey(input, key), "title key allocation");
    return std::wstring(key.View());
}
template<class Paths = std::vector<std::wstring>>
static std::vector<std::wstring> TabTitles(const Paths& paths, TitleCache* cache = nullptr) {
    TitleList titles;
    Require(TabTitles(paths, cache ? cache : g_state ? &g_state->titleCache : nullptr, titles), "title list allocation");
    return TestTitleStrings(titles);
}
static std::vector<std::wstring> LayoutTitles(size_t count) {
    TitleList titles;
    Require(LayoutTitles(count, titles), "layout title allocation");
    return TestTitleStrings(titles);
}

template<class Worker, class Function>
static Worker StartTestWorker(Function&& function) {
    Worker worker;
    Require(worker.tryStart(std::forward<Function>(function)) == ERROR_SUCCESS, "could not start test worker");
    return worker;
}

template<class T>
static native_tabbar::WorkerResult<T> OpenTestResult(native_tabbar::ResultPublisher<T>& publisher) {
    native_tabbar::WorkerResult<T> result;
    Require(publisher.open(result) == ERROR_SUCCESS, "could not open test worker result");
    return result;
}

static native_tabbar::WorkerResult<native_tabbar::SharedTextBuffer<wchar_t>> LoadTestStartupState(HWND window, UINT message,
    native_tabbar::BackgroundWorker& worker) {
    native_tabbar::WorkerResult<native_tabbar::SharedTextBuffer<wchar_t>> result;
    Require(native_tabbar::ShellExplorer::LoadStartupState(window, message, worker, result) == ERROR_SUCCESS,
        "could not start state restore worker");
    return result;
}

void TestShellIdListBounds();

static std::wstring WaitTabTitle(const std::wstring& path) {
    ULONGLONG deadline = GetTickCount64() + 5000;
    std::wstring title;
    do { title = TabTitle(path); if (title != L"Folder" && title != L"フォルダー") break; Sleep(10); } while (GetTickCount64() < deadline);
    return title;
}

static void CheckTabThemeChange() {
    State state{};
    g_state = &state;
    HWND bar = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP,
        0, 0, 400, 36, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    struct Reset {
        HWND bar;
        ~Reset() { if (bar) DestroyWindow(bar); testLightTheme = -1; g_state = nullptr; }
    } reset{bar};
    Require(bar != nullptr, "theme fixture bar");
    state.tabBar = bar;
    for (UINT message : { WM_SETTINGCHANGE, WM_THEMECHANGED }) {
        for (bool dark : { true, false }) {
            testLightTheme = dark ? 0 : 1;
            state.darkMode = !dark;
            state.tabSurface.owner = bar;
            state.tabSurface.colors.fill(dark ? 0xffceddebu : 0xff181818u);
            TabBarProc(bar, message, 0, 0);
            Require(state.darkMode == dark && !state.tabSurface.owner,
                "theme notification left text or cached surface on the previous theme");
            if (GetWindowLongPtrW(bar, GWLP_USERDATA)) {
                DWM_SYSTEMBACKDROP_TYPE type{};
                if (SUCCEEDED(DwmGetWindowAttribute(bar, DWMWA_SYSTEMBACKDROP_TYPE, &type, sizeof(type))))
                    Require(type == DWMSBT_AUTO || type == DWMSBT_NONE, "DWM backdrop extends outside the bar region");
                Require(state.tabSurface.themePending, "missing temporary theme fill");
                const DWORD fill = dark ? 0x262626u : 0xfafafau;
                const DWORD text = dark ? 0xebebebu : 0x202020u;
                DWORD pixels[]{ fill, text };
                CompositeTabBackdrop(pixels, 2, 1, fill, &state.tabSurface);
                Require(pixels[0] == (0xff000000u | fill) && pixels[1] == (0xff000000u | text),
                    "temporary background must match the new text theme");
                TabBarProc(bar, WM_TIMER, kTabSurfaceTimer, 0);
                Require(!state.tabSurface.themePending, "inactive bar kept its temporary fill");
            }
        }
    }
    SetWindowLongPtrW(bar, GWLP_USERDATA, TRUE);
    ScheduleTabSurface(bar);
    SetWindowLongPtrW(bar, GWLP_USERDATA, FALSE);
    ScheduleTabSurface(bar);
    Require(!KillTimer(bar, kTabSurfaceTimer), "disabled backdrop retained its sampling timer");
    // A queued timer from the old bar must not clear another bar's pending theme.
    state.tabSurface.themePending = true;
    TabBarProc(bar, WM_TIMER, kTabSurfaceTimer, 0);
    Require(state.tabSurface.themePending, "disabled backdrop consumed a stale timer");
    SetWindowLongPtrW(bar, GWLP_USERDATA, TRUE);
    ScheduleTabSurface(bar);
    TabBarProc(bar, WM_TIMER, kTabSurfaceTimer, 0);
    Require(!state.tabSurface.themePending, "sampling did not resume");
    TabSurface previous{}, current{};
    previous.owner = current.owner = bar;
    previous.colors[2] = previous.colors[3] = 0xff111111u;
    current.colors[2] = 0xff222222u;
    current.colors[7] = 0xff777777u;
    ResolveTabSurface(current, previous);
    Require(current.colors[2] == 0xff222222u && current.colors[3] == 0xff111111u &&
        current.nearby[4] == 0xff222222u && current.nearby[5] == 0xff777777u,
        "nearest fallback must use fresh samples only");
    TabSurface next{};
    next.owner = bar;
    ResolveTabSurface(next, current);
    Require(!next.colors[4] && !next.nearby[4] && next.colors[3] == 0xff111111u,
        "estimated colors must not become sample history");
    std::cout << "PASS tab text and cached surface switch themes together\n";
}

void RunRuntimeTests() {
    CheckTabThemeChange();
    TestShellIdListBounds();
    HRESULT hr = OleInitialize(nullptr);
    Require(SUCCEEDED(hr), "OLE initialization failed");
    TabStateFileBackup persistenceBackup;
    State state{};
    g_state = &state;
    WNDCLASSW explorerClass{};
    explorerClass.lpfnWndProc = DefWindowProcW;
    explorerClass.hInstance = GetModuleHandleW(nullptr);
    explorerClass.lpszClassName = L"CabinetWClass";
    Require(RegisterClassW(&explorerClass) != 0, "Explorer test class registration failed");
    // Exercise the actual shutdown handler with test-owned Explorer windows.
    for (int scenario = 0; scenario < 4; ++scenario) {
        State shutdownState{};
        HWND active = CreateWindowExW(0, explorerClass.lpszClassName, L"exit active", WS_POPUP,
            0, 0, 200, 100, nullptr, nullptr, explorerClass.hInstance, nullptr);
        HWND cached = CreateWindowExW(0, explorerClass.lpszClassName, L"exit cached", WS_POPUP,
            0, 0, 200, 100, nullptr, nullptr, explorerClass.hInstance, nullptr);
        Require(active && cached, "shutdown host creation failed");
        ShowWindow(active, scenario == 3 ? SW_SHOWMINNOACTIVE : SW_SHOWNOACTIVATE);
        if (scenario == 2) ShowWindow(cached, SW_SHOWNOACTIVATE);
        shutdownState.explorer = active;
        shutdownState.normalExplorer = scenario == 1 ? cached : active;
        shutdownState.controlPanelExplorer = scenario == 1 ? active : cached;
        g_state = &shutdownState;
        RememberExplorerHosts();
        MessageProc(nullptr, WM_DESTROY, 0, 0);
        MSG exitMessage{};
        PeekMessageW(&exitMessage, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
        const bool activePreserved = IsWindowVisible(active) &&
            (scenario != 3 || IsIconic(active)) &&
            !PeekMessageW(&exitMessage, active, WM_CLOSE, WM_CLOSE, PM_REMOVE);
        const bool cachedVisible = IsWindowVisible(cached) != FALSE;
        const bool cachedClosed = PeekMessageW(&exitMessage, cached, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE;
        DestroyWindow(active);
        DestroyWindow(cached);
        g_state = &state;
        Require(activePreserved, "exit must preserve the active Explorer and its minimized state");
        Require(cachedVisible == (scenario == 2), "exit must not reveal a hidden cached Explorer");
        Require(cachedClosed == (scenario != 2), "exit must close only hidden inactive Explorer hosts");
    }
    std::cout << "PASS shutdown preserves visible/minimized Explorer and closes hidden cached hosts\n";
    HWND initialHost = CreateWindowExW(0, explorerClass.lpszClassName, L"initial host", WS_POPUP,
        0, 0, 800, 600, nullptr, nullptr, explorerClass.hInstance, nullptr);
    Require(initialHost != nullptr, "initial host creation failed");
    HWND cachedNormal = CreateWindowExW(0, explorerClass.lpszClassName, L"cached normal", WS_POPUP,
        0, 0, 800, 600, nullptr, nullptr, explorerClass.hInstance, nullptr);
    Require(cachedNormal != nullptr, "cached host creation failed");
    state.normalExplorer = cachedNormal;
    state.controlPanelExplorer = initialHost;
    RememberExplorerHosts();
    // Simulate loss of all process-local handles on debugger termination.
    state.normalExplorer = nullptr;
    state.controlPanelExplorer = initialHost;
    RestoreExplorerHosts(initialHost, true);
    Require(state.normalExplorer == cachedNormal && !IsWindowVisible(cachedNormal),
        "debugger restart must recover the hidden normal host without showing it");
    state.explorer = initialHost;
    const int launchesBeforeRestartSwitch = launches;
    NavigateTabLocation(L"C:\\Windows");
    Require(launches == launchesBeforeRestartSwitch && state.openingNormal.empty(),
        "first normal-tab switch after restart must not launch another Explorer");
    state.explorer = nullptr;
    state.controlPanelExplorer = nullptr;
    RestoreExplorerHosts(cachedNormal, false);
    Require(state.controlPanelExplorer == initialHost,
        "restart on a normal tab must recover the hidden Control Panel host");
    RemovePropW(cachedNormal, kControlPanelHostProperty);
    state.normalExplorer = nullptr;
    RestoreExplorerHosts(initialHost, true);
    Require(state.normalExplorer == nullptr, "nonreciprocal host must not be recovered");
    state.normalExplorer = cachedNormal;
    RememberExplorerHosts();
    ShowWindow(cachedNormal, SW_SHOWNOACTIVATE);
    state.normalExplorer = nullptr;
    RestoreExplorerHosts(initialHost, true);
    Require(state.normalExplorer == nullptr, "visible independent host must not be recovered");
    DestroyWindow(cachedNormal);
    RestoreExplorerHosts(initialHost, true);
    Require(state.normalExplorer == nullptr, "destroyed host must not be recovered");
    state.controlPanelExplorer = nullptr;
    state.hostEstablished = true;
    state.initialHostDiscovery = false;
    state.tabState.AddNew(L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}");
    PrepareStartupPlacement(initialHost);
    RECT startupRect{};
    GetWindowRect(initialHost, &startupRect);
    Require(state.restoringStartupHost == initialHost && startupRect.left == -32000 &&
        startupRect.top == -32000 && startupRect.right - startupRect.left == 800,
        "special-tab startup must wait offscreen without resizing the normal host");
    PrepareStartupPlacement(initialHost);
    RestoreStartupPlacement();
    GetWindowRect(initialHost, &startupRect);
    Require(state.restoringStartupHost == nullptr && startupRect.left == 0 && startupRect.top == 0,
        "startup fallback must restore the original position even after repeated preparation");
    Require((GetWindowLongPtrW(initialHost, GWL_EXSTYLE) & WS_EX_LAYERED) == 0,
        "startup fallback retained temporary transparency");
    // The Control Panel root uses a separate host too; Home must stay offscreen.
    for (const wchar_t* root : { L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}",
        L"shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0" }) {
        state.tabState.UpdateActiveLocation(root);
        state.lastForeground = nullptr;
        state.desktopLaunchTokenUntil = 0;
        WinEventProc(nullptr, EVENT_OBJECT_CREATE, initialHost, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        GetWindowRect(initialHost, &startupRect);
        Require(state.restoringStartupHost == initialHost && startupRect.left == -32000 &&
            startupRect.top == -32000,
            "Control Panel root reopen must park Home before Shell registration");
        RestoreStartupPlacement();
        GetWindowRect(initialHost, &startupRect);
        Require(state.restoringStartupHost == nullptr && startupRect.left == 0 && startupRect.top == 0,
            "Control Panel root startup fallback must restore the original position");
    }
    // Taskbar reopening can report CREATE before the click is bound to the frame.
    state.lastHostPlacement.rcNormalPosition = RECT{ 100, 200, 900, 800 };
    state.lastHostPlacement.showCmd = SW_SHOWNORMAL;
    state.lastHostPlacementValid = true;
    for (const wchar_t* path : { L"::{F02C1A0D-BE21-4350-88B0-7367FC96EF3C}",
        L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", L"C:\\Users\\user\\Desktop",
        L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}" }) {
        state.tabState.UpdateActiveLocation(path);
        ShowWindow(initialHost, SW_HIDE);
        SetWindowPos(initialHost, nullptr, 150, 187, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        state.taskbarClickUntil = GetTickCount64() + 1500;
        PrepareStartupPlacement(initialHost);
        GetWindowRect(initialHost, &startupRect);
        Require(startupRect.left == 100 && startupRect.top == 200 && !IsWindowVisible(initialHost),
            "taskbar reopen must settle the saved bounds before Explorer shows its first frame");
        state.taskbarClickUntil = 0;
        state.replacementCandidate = initialHost;
        state.taskbarReopen = TaskbarReopen::Observing;
        ShowWindow(initialHost, SW_SHOWNOACTIVATE);
        PrepareStartupPlacement(initialHost);
        GetWindowRect(initialHost, &startupRect);
        Require(!state.restoringStartupHost && IsWindowVisible(initialHost) &&
            startupRect.left == 100 && startupRect.top == 200,
            "taskbar reopen must keep the first frame on screen while the saved tab loads");
        state.replacementCandidate = nullptr;
        state.taskbarReopen = TaskbarReopen::None;
    }
    // Explicit desktop launches keep their own destination and settle placement immediately.
    state.tabState.UpdateActiveLocation(L"C:\\Windows");
    state.lastHostPlacement.rcNormalPosition = RECT{ 100, 200, 900, 800 };
    state.lastHostPlacement.showCmd = SW_SHOWNORMAL;
    state.lastHostPlacementValid = true;
    ShowWindow(initialHost, SW_HIDE);
    SetWindowPos(initialHost, nullptr, 126, 226, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    state.lastForeground = nullptr;
    state.desktopLaunchTokenUntil = 0;
    PrepareStartupPlacement(initialHost, false);
    GetWindowRect(initialHost, &startupRect);
    Require(startupRect.left == 100 && startupRect.top == 200 && !IsWindowVisible(initialHost),
        "desktop reopen must restore position before SHOW without exposing the window");
    Require(state.restoringStartupHost == nullptr,
        "explicit desktop launch must not wait for saved-tab restoration");
    state.tabState.UpdateActiveLocation(L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}");
    // Explorer SHOW can race the visibility snapshot taken before placement.
    ShowWindow(initialHost, SW_HIDE);
    showBeforePlacement = initialHost;
    PrepareStartupPlacement(initialHost, false);
    Require(IsWindowVisible(initialHost),
        "desktop placement cancelled Explorer SHOW after the visibility snapshot");
    ShowWindow(initialHost, SW_HIDE);
    // Explorer can cascade the reopened frame beside a retained hidden host.
    state.lastHostPlacement.rcNormalPosition = RECT{ 100, 200, 900, 800 };
    state.lastHostPlacement.showCmd = SW_SHOWNORMAL;
    state.lastHostPlacementValid = true;
    SetWindowPos(initialHost, nullptr, 126, 226, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    PrepareStartupPlacement(initialHost);
    Require(state.restoringStartupPlacement.rcNormalPosition.left == 100 && state.restoringStartupPlacement.rcNormalPosition.top == 200 &&
        state.restoringStartupPlacement.rcNormalPosition.right == 900 && state.restoringStartupPlacement.rcNormalPosition.bottom == 800,
        "special-tab reopen must transfer the last settled position without resizing");
    PrepareStartupPlacement(initialHost);
    RestoreStartupPlacement();
    GetWindowRect(initialHost, &startupRect);
    Require(startupRect.left == 100 && startupRect.top == 200,
        "special-tab fallback must not retain the cascaded position");
    // Explorer may maximize itself after CREATE has parked the startup frame.
    PrepareStartupPlacement(initialHost);
    ShowWindow(initialHost, SW_SHOWMAXIMIZED);
    WinEventProc(nullptr, EVENT_OBJECT_LOCATIONCHANGE, initialHost, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    GetWindowRect(initialHost, &startupRect);
    Require(startupRect.left == kHiddenWindowCoordinate && startupRect.top == kHiddenWindowCoordinate,
        "startup frame escaped parking when Explorer maximized it");
    Require(state.restoringStartupPlacement.showCmd == SW_SHOWNORMAL,
        "native startup maximization overwrote the saved normal state");
    RestoreStartupPlacement();
    Require(!IsZoomed(initialHost), "startup fallback lost the saved normal state");
    state.lastHostPlacement.showCmd = SW_SHOWMAXIMIZED;
    ShowWindow(initialHost, SW_SHOWNOACTIVATE);
    PrepareStartupPlacement(initialHost);
    RestoreStartupPlacement();
    Require(IsZoomed(initialHost), "reopened host lost saved maximized state");
    WINDOWPLACEMENT restoredPlacement{ sizeof(WINDOWPLACEMENT) };
    GetWindowPlacement(initialHost, &restoredPlacement);
    Require(restoredPlacement.rcNormalPosition.left == 100 && restoredPlacement.rcNormalPosition.top == 200,
        "maximized restoration lost the normal restore position");
    ShowWindow(initialHost, SW_RESTORE);
    // A desktop reopen can already have WS_MAXIMIZE before its first SHOW.
    // Pre-SHOW placement must not leave normal bounds with a maximized flag.
    ShowWindow(initialHost, SW_SHOWMAXIMIZED);
    RECT expectedMaximized{};
    GetWindowRect(initialHost, &expectedMaximized);
    ShowWindow(initialHost, SW_HIDE);
    PrepareStartupPlacement(initialHost, false);
    ShowWindow(initialHost, SW_SHOW);
    PrepareStartupPlacement(initialHost, false);
    GetWindowRect(initialHost, &startupRect);
    Require(IsZoomed(initialHost) && EqualRect(&startupRect, &expectedMaximized),
        "desktop reopen retained normal bounds with a maximized flag");
    ShowWindow(initialHost, SW_RESTORE);
    Require(!IsZoomed(initialHost), "desktop reopen cannot return to normal state");
    // Explorer can maximize between our hidden-state check and SetWindowPos.
    ShowWindow(initialHost, SW_HIDE);
    maximizeBeforePosition = initialHost;
    PrepareStartupPlacement(initialHost, false);
    // If placement was deferred, deliver Explorer's SHOW without a resize.
    if (maximizeBeforePosition) {
        maximizeBeforePosition = nullptr;
        ShowWindow(initialHost, SW_SHOWMAXIMIZED);
    }
    PrepareStartupPlacement(initialHost, false);
    GetWindowRect(initialHost, &startupRect);
    Require(IsZoomed(initialHost) && EqualRect(&startupRect, &expectedMaximized),
        "desktop maximize during hidden placement left normal bounds with a maximized flag");
    ShowWindow(initialHost, SW_RESTORE);
    state.lastHostPlacement.showCmd = SW_SHOWNORMAL;
    ShowWindow(initialHost, SW_SHOWMAXIMIZED);
    ShowWindow(initialHost, SW_HIDE);
    PrepareStartupPlacement(initialHost, false);
    Require(!IsWindowVisible(initialHost), "maximized pre-SHOW placement exposed the frame");
    ShowWindow(initialHost, SW_SHOW);
    PrepareStartupPlacement(initialHost, false);
    GetWindowRect(initialHost, &startupRect);
    Require(!IsZoomed(initialHost) && startupRect.left == 100 && startupRect.top == 200 &&
        startupRect.right == 900 && startupRect.bottom == 800,
        "desktop reopen did not restore saved normal state from native maximization");
    state.lastHostPlacementValid = false;
    state.tabState.RemoveAt(state.tabState.ActiveIndex());
    state.hostEstablished = false;
    state.initialHostDiscovery = true;
    state.normalExplorer = initialHost;
    WNDCLASSW barClass = explorerClass;
    barClass.lpszClassName = kBarClassName;
    Require(RegisterClassW(&barClass) != 0, "bar test class registration failed" );
    WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, initialHost, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Require(state.explorer == nullptr && state.replacementCandidate == initialHost,
        "initial host must await its location before restoring tabs");
    HWND earlyBar = state.pendingTabBar;
    Require(earlyBar && GetWindow(earlyBar, GW_OWNER) == initialHost && !IsWindowVisible(earlyBar) &&
        !IsWindowEnabled(earlyBar), "first host displayed an empty bar while awaiting its location");
    // The fixture registers the bar class with a stub procedure, so apply
    // the same backdrop initialization as TabBarProc's WM_CREATE.
    UpdateTabBackdrop(earlyBar);
    DWM_SYSTEMBACKDROP_TYPE backdrop{};
    HIGHCONTRASTW contrast{ sizeof(contrast) };
    if (SUCCEEDED(DwmGetWindowAttribute(earlyBar, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop))) &&
        SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
        !(contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        Require((backdrop == DWMSBT_AUTO || backdrop == DWMSBT_NONE) && GetWindowLongPtrW(earlyBar, GWLP_USERDATA),
            "tab bar must sample Explorer without casting a backdrop shadow");
        std::cout << "PASS tab bar DWM backdrop type=" << static_cast<int>(backdrop) << '\n';
    }
    state.replacementCandidateStarted = GetTickCount64() - 5001;
    EnsureTabBar(initialHost, false);
    Require(state.tabBar == earlyBar && IsWindowEnabled(earlyBar), "confirmed host must activate the existing bar");
    Require(state.normalExplorer == initialHost,
        "newly discovered normal Explorer must replace the previous session host" );
    DestroyTabBar();
    DestroyWindow(initialHost);
    HWND reopened = CreateWindowExW(0, explorerClass.lpszClassName, L"reopen", WS_POPUP | WS_VISIBLE,
        100, 200, 800, 600, nullptr, nullptr, explorerClass.hInstance, nullptr);
    state.explorer = nullptr;
    state.shellExplorer.SetTestLocation(reopened, L"");
    EnsureTabBar(reopened, false);
    HWND reopenedBar = state.pendingTabBar;
    Require(reopenedBar && GetWindow(reopenedBar, GW_OWNER) == reopened && !IsWindowVisible(reopenedBar) &&
        !IsWindowEnabled(reopenedBar), "reopened host displayed an empty bar before registration");
    state.tabState.AddNew(L"C:\\Windows");
    state.lastHostPlacementValid = GetWindowPlacement(reopened, &state.lastHostPlacement) != FALSE;
    Require(state.lastHostPlacementValid, "could not capture previous placement");
    EnsureTabBar(reopened, false);
    Require(IsWindowVisible(reopenedBar), "pending bar must be visible before moving the host");
    Require(SetWindowPos(reopened, nullptr, 325, 310, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE),
        "could not move pending host");
    RECT moved{}, actual{};
    GetWindowRect(reopened, &moved);
    EnsureTabBar(reopened, false);
    Require(GetWindowRect(reopened, &actual) && EqualRect(&moved, &actual),
        "registration retry moved the visible host back to its previous placement");
    state.shellExplorer.SetTestLocation(reopened, L"C:\\Windows");
    EnsureTabBar(reopened, false);
    Require(GetWindowRect(reopened, &actual) && EqualRect(&moved, &actual),
        "registration completion moved the visible host back to its previous placement");
    Require(state.tabBar == reopenedBar && IsWindowEnabled(reopenedBar), "reopened host recreated its bar");
    DestroyTabBar();
    DestroyWindow(reopened);
    state.tabState.RemoveAt(state.tabState.ActiveIndex());
    UnregisterClassW(kBarClassName, explorerClass.hInstance);
    UnregisterClassW(explorerClass.lpszClassName, explorerClass.hInstance);
    HWND host = CreateWindowExW(0, L"STATIC", L"test host", WS_POPUP, 100, 200, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND bar = CreateWindowExW(0, L"STATIC", L"test bar", WS_POPUP, 100, 164, 800, 36, host, nullptr, GetModuleHandleW(nullptr), nullptr);
    // A completed worker must wake the UI without waiting for its idle timer.
    const UINT queryReady = WM_APP + 99;
    native_tabbar::ShellExplorer queryProbe;
    queryProbe.SetQueryNotification(bar, queryReady);
    std::wstring probeLocation;
    Require(!queryProbe.GetLocation(host, probeLocation), "fake host unexpectedly has a shell location");
    MSG readyMessage{};
    const ULONGLONG queryStarted = GetTickCount64();
    bool notified = false;
    while (GetTickCount64() - queryStarted < 6000) {
        if (PeekMessageW(&readyMessage, bar, queryReady, queryReady, PM_REMOVE)) {
            notified = true;
            break;
        }
        Sleep(10);
    }
    Require(notified, "location query completion did not notify the UI");
    Require(!queryProbe.GetLocation(host, probeLocation), "failed query returned a location");
    std::cout << "PASS location completion wakes UI independently of idle polling\n";
    for (bool dark : { false, true }) {
        for (bool active : { false, true }) {
            const DWORD fill = dark ? 0x262626u : 0xfafafau;
            DWORD pixels[]{ fill, 0xff000000u | fill, 0xffffff, 0x202020 };
            TabSurface surface{};
            surface.colors.fill(0xffceddebu);
            CompositeTabBackdrop(pixels, 4, 1, fill, active ? &surface : nullptr);
            Require(pixels[0] == (active ? 0xffceddebu : 0u) &&
                pixels[1] == pixels[0] &&
                pixels[2] == 0xffffffffu && pixels[3] == 0xff202020u,
                "Explorer activation should change only the bar and inactive tab surfaces");
        }
    }
    {
        TabSurface surface{};
        for (int i = 0; i <= TabSurface::segments; ++i) surface.colors[i] = 0xff101010u + i * 0x010101u;
        for (const int width : {255, 256, 257, 513}) {
            std::vector<DWORD> pixels(width * 3, 0x222222u);
            pixels[width + 1] = 0x123456u;
            CompositeTabBackdrop(pixels.data(), width, 3, 0x222222u, &surface);
            for (int y = 0; y < 3; ++y) {
                for (int x = 0; x < width; ++x) {
                    const DWORD expected = y == 1 && x == 1 ? 0xff123456u :
                        TabSurfaceColor(surface, x, width, 0xff222222u);
                    Require(pixels[y * width + x] == expected, "backdrop gradient or foreground changed across blocks");
                }
            }
        }
    }
    std::cout << "PASS tab backdrop follows Explorer activation in both themes\n";
    state.explorer = host;
    state.tabBar = bar;
    state.tabState.AddOrActivate(L"C:\\test-folder");
    try {
        InvalidateRect(bar, nullptr, FALSE);
        TabBarProc(bar, WM_PAINT, 0, 0);
        const ULONGLONG paintIconDeadline = GetTickCount64() + 5000;
        while (!TabIcon(L"C:\\test-folder") && GetTickCount64() < paintIconDeadline) Sleep(10);
        Require(TabIcon(L"C:\\test-folder") != nullptr, "paint icon warmup failed");
        // Metadata readiness alone does not warm the completed-icon paint path.
        // Measure steady painting only after that path has actually executed.
        InvalidateRect(bar, nullptr, FALSE);
        TabBarProc(bar, WM_PAINT, 0, 0);
        GdiFlush();
        const DWORD paintResources = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
        for (int i = 0; i < 40; ++i) {
            InvalidateRect(bar, nullptr, FALSE);
            TabBarProc(bar, WM_PAINT, 0, 0);
        }
        GdiFlush();
        const DWORD afterPaintResources = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
        if (afterPaintResources > paintResources) {
            std::cerr << "Paint GDI before=" << paintResources << " after=" << afterPaintResources
                << " icons=" << state.tabIcons.size() << " paths=" << state.tabState.Paths().size() << '\n';
        }
        Require(afterPaintResources <= paintResources, "repeated buffered painting leaked GDI objects");
        std::cout << "PASS repeated buffered painting releases GDI objects\n";
        // Shell namespace icons may offer LINK only; COPY is not a legal response.
        PIDLIST_ABSOLUTE pc = nullptr;
        Require(SUCCEEDED(SHParseDisplayName(L"shell:MyComputerFolder", nullptr, &pc, 0, nullptr)), "PC PIDL failed");
        Microsoft::WRL::ComPtr<IDataObject> shellData;
        PCUITEMID_CHILD child = pc;
        IShellFolder* desktop = nullptr;
        Require(SUCCEEDED(SHGetDesktopFolder(&desktop)), "Desktop Shell folder failed");
        HRESULT dataResult = desktop->GetUIObjectOf(nullptr, 1, &child, IID_IDataObject, nullptr, reinterpret_cast<void**>(shellData.GetAddressOf()));
        desktop->Release();
        CoTaskMemFree(pc);
        Require(SUCCEEDED(dataResult) && shellData != nullptr, "Shell drag data creation failed");
        auto parsed = ReadDroppedData(shellData.Get());
        std::cout << "Shell paths=" << parsed.size() << "\n";
        for (const auto& path : parsed) std::wcout << L"Parsed=" << path << L"\n";
        Require(parsed.size() == 1 && IsFolderPath(std::wstring(*parsed.begin())), "Shell drag data lost PC folder");
        SetWindowPos(host, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SetWindowPos(bar, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        Microsoft::WRL::ComPtr<TabDropTarget> target;
        target.Attach(new TabDropTarget(bar));
        const int barDpi = GetDpiForWindow(bar);
        const RECT addButton = AddButtonRect(800, state.tabState.Paths().size(), barDpi);
        const RECT absorb = AbsorbZoneRect(800, 36, barDpi);
        POINT background{(addButton.right + absorb.left) / 2, 10};
        Require(IsFolderDropZone(bar, background), "background drop point is not accepted");
        ClientToScreen(bar, &background);
        DWORD effect = DROPEFFECT_LINK;
        HRESULT entered = target->DragEnter(shellData.Get(), MK_LBUTTON, POINTL{background.x, background.y}, &effect);
        target.Reset();
        shellData.Reset();
        Require(SUCCEEDED(entered) && effect == DROPEFFECT_LINK, "LINK-only special-folder drag rejected by COPY response");
        std::cout << "PASS LINK-only Shell folder drag\n";
        wchar_t tempDirectory[MAX_PATH]{};
        Require(GetTempPathW(ARRAYSIZE(tempDirectory), tempDirectory) != 0, "Temp path failed");
        std::wstring shortcutPath = std::wstring(tempDirectory) + L"NativeTabBar-folder-drop-test.lnk";
        DeleteFileW(shortcutPath.c_str());
        Require(CreateShellShortcut(L"C:\\Windows", shortcutPath), "Folder shortcut creation failed");
        std::wstring resolvedShortcut;
        Require(ResolveDroppedFolderPath(shortcutPath, resolvedShortcut) && IsFolderPath(resolvedShortcut),
            "Folder shortcut was not resolved to its target");
        DeleteFileW(shortcutPath.c_str());
        std::cout << "PASS filesystem folder shortcut resolution\n";
        std::wstring pcTitle = WaitTabTitle(L"shell:MyComputerFolder");
        Require(!pcTitle.empty() && pcTitle != L"フォルダー" && pcTitle.find(L"shell:") == std::wstring::npos, "PC title was not resolved by Shell");
        Require(SameLocation(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", L"shell:MyComputerFolder").value_or(false), "canonical PC PIDL was not equivalent to shell alias");
        std::wstring canonicalPcTitle = WaitTabTitle(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
        Require(!canonicalPcTitle.empty() && canonicalPcTitle != L"Folder", "canonical PC title was not resolved by Shell");
        const std::wstring allControlPanel = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"shell:ControlPanelFolder") == allControlPanel, "Control Panel shell alias was not normalized to all items");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"::{26EE0668-A00A-44D7-9371-BEB064C98683}") == allControlPanel, "Control Panel category path was not normalized to all items");
        const std::wstring controlPanelCommand = L"::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}";
        Require(native_tabbar::ShellExplorer::NormalizeLocation(controlPanelCommand) == allControlPanel,
            "desktop Control Panel command must navigate to all items instead of launching another window");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"shell:" + controlPanelCommand) == allControlPanel,
            "shell-prefixed desktop Control Panel command was not normalized");
        Require(IsControlPanelRootLocation(controlPanelCommand) && IsControlPanelChildLocation(controlPanelCommand) == false,
            "desktop Control Panel command must use the normal root host");
        const std::wstring applet = L"\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
        for (const wchar_t* category : {L"::{26EE0668-A00A-44D7-9371-BEB064C98683}",
            L"::{26ee0668-a00a-44d7-9371-beb064c98683}", L"::{26Ee0668-A00a-44d7-9371-bEb064c98683}"}) {
            Require(IsControlPanelChildLocation(category + applet) == true, "Control Panel category GUID is case insensitive");
        }
        Require(IsControlPanelChildLocation(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}" + applet) == false,
            "a child of another namespace must not select the Control Panel host");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"C:\\123") == L"C:\\123", "numeric filesystem folder was incorrectly stripped");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"shell:Personal\\2026") == L"shell:Personal\\2026",
            "numeric Shell child was incorrectly stripped");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"shell:Personal\\2026\\01") == L"shell:Personal\\2026\\01",
            "nested numeric Shell child was incorrectly stripped");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\2026") ==
            L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\2026", "numeric namespace child was incorrectly stripped");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(L"shell:ControlPanelFolder\\0") == allControlPanel,
            "Control Panel view state was not removed");
        Require(native_tabbar::ShellExplorer::NormalizeLocation(allControlPanel + L"\\0") == allControlPanel,
            "Control Panel GUID view state was not removed");
        Require(SameLocation(L"shell:ControlPanelFolder", allControlPanel).value_or(false), "Control Panel aliases were not treated as the same location");
        std::wstring homeTitle = WaitTabTitle(L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}");
        Require(!homeTitle.empty() && homeTitle.find(L"::{") == std::wstring::npos, "Home GUID leaked into title");
        std::vector<std::wstring> duplicatePaths{ L"C:\\alpha\\same", L"C:\\beta\\same" };
        std::wstring firstDuplicate = TabTitles(duplicatePaths)[0];
        std::wstring secondDuplicate = TabTitles(duplicatePaths)[1];
        Require(firstDuplicate == L"alpha\\same" && secondDuplicate == L"beta\\same", "different paths must use parent folder titles");
        Require(TabTitles({LR"(C:\one\A\a...b)", LR"(C:\one\B\a...b)"}) ==
            std::vector<std::wstring>{LR"(A\a...b)", LR"(B\a...b)"}, "literal dots were mistaken for an abbreviated title");
        Require(TabTitles({L"C:\\alpha\\same", L"C:\\alpha\\same"}) ==
            std::vector<std::wstring>{L"(1)same", L"(2)same"}, "same path duplicates must not gain parents");
        Require(TabTitles({L"C:\\a\\parent\\same", L"C:\\b\\parent\\same"}) ==
            std::vector<std::wstring>{L"a\\parent\\same", L"b\\parent\\same"}, "deeper parent disambiguation failed");
        Require(TabTitles({L"C:\\alpha\\same", L"D:\\alpha\\same"}) ==
            std::vector<std::wstring>{L"C:\\alpha\\same", L"D:\\alpha\\same"}, "drive roots did not disambiguate");
        Require(TabTitles({L"\\\\serverA\\share\\same", L"\\\\serverB\\share\\same"}) ==
            std::vector<std::wstring>{L"\\\\serverA\\share\\same", L"\\\\serverB\\share\\same"}, "UNC server prefix lost");
        Require(TabTitles({L"C:\\alpha\\same", L"C:\\alpha\\same", L"C:\\beta\\same"}) ==
            std::vector<std::wstring>{L"(1)C:\\alpha\\same", L"(2)C:\\alpha\\same", L"beta\\same"},
            "mixed identical and different paths did not match the expected title fallback");
        Require(TabTitles({L"C:\\alpha\\same"}) == std::vector<std::wstring>{L"same"},
            "removing collision did not restore leaf title");
        Require(TabTitles({L"C:\\alpha\\Same", L"C:\\beta\\same"}) ==
            std::vector<std::wstring>{L"alpha\\Same", L"beta\\same"}, "case insensitive collision was missed");
        Require(ShortenTabTitle(L"C:\\a very long parent folder name\\leaf") == L"C:\\...\\leaf",
            "drive root and leaf were not preserved when shortening");
        Require(ShortenTabTitle(L"\\\\server\\a very long share folder\\leaf") == L"\\\\server\\...\\leaf",
            "UNC root and leaf were not preserved when shortening");
        Require(DeeperTabTitle(L"shell:Personal", L"Documents") == L"Documents" &&
            DeeperTabTitle(L"::{GUID}", L"Home") == L"Home", "Shell names gained lexical path prefixes");
        Require(TabTitles({L"C:\\alpha\\same\\", L"C:\\beta\\same\\"}) ==
            std::vector<std::wstring>{L"alpha\\same", L"beta\\same"}, "trailing separators affected parent titles");
        Require(TabTitles({L"D:\\", L"D:\\"}) == std::vector<std::wstring>{L"(1)D:\\", L"(2)D:\\"},
            "duplicate drive roots changed");
        const std::wstring longA = L"abcdefghij" + std::wstring(12, L'a') + L"12345678901234567";
        const std::wstring longB = L"abcdefghij" + std::wstring(12, L'b') + L"12345678901234567";
        const auto shortened = TabTitles({L"C:\\" + longA, L"C:\\" + longB});
        Require(shortened == std::vector<std::wstring>{L"(1)abcdefghij...12345678901234567", L"(2)abcdefghij...12345678901234567"},
            "post abbreviation collisions require visible numbering");
        Require(state.tabState.AddNew(L"C:\\test-folder"), "drop did not add a duplicate folder tab");
        Require(state.tabState.Paths().size() == 2, "duplicate folder drop was collapsed");
        Require(LayoutTabs(800, 1).rects[0].right - LayoutTabs(800, 1).rects[0].left >= 96, "minimum tab width violated");
        TabLayout wrapped = LayoutTabs(800, 10, USER_DEFAULT_SCREEN_DPI);
        Require(wrapped.rows >= 2 && !wrapped.rects.empty(), "tab layout did not wrap into multiple rows");
        for (const RECT& tab : wrapped.rects) Require(tab.right <= TabLimit(800), "tab content overlaps reserved drop zones");
        std::cout << "PASS Shell display names, duplicate tabs, and tab widths\n";
        const int dragStartX = LayoutTabs(800, 2, barDpi).rects[0].left + 2;
        TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(dragStartX, 10));
        TabBarProc(bar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(dragStartX, 100));
        TabBarProc(bar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(dragStartX, 120));
        Require(launches == 0, "drag movement launched Explorer before release");
        Require(state.dragging, "vertical drag did not start");
        TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(dragStartX, 120));
        Require(launches == 0, "drop inside host detached a tab");
        std::cout << "PASS vertical drag and inside-host drop\n";
        TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(dragStartX, 10));
        TabBarProc(bar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(900, 100));
        Require(launches == 0, "outside movement launched Explorer");
        TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(900, 100));
        TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(900, 100));
        Require(state.detachedLaunch.ready(5000), "detach worker did not finish");
        PresentDetachedExplorer();
        Require(launches == 1, "outside release did not launch exactly once");
        Require(state.tabState.Paths().size() == 2, "failed launch removed source tab");
        std::cout << "PASS release-only detach and failed-launch retention\n";
    } catch (...) {
        DestroyWindow(bar); DestroyWindow(host); g_state = nullptr; OleUninitialize(); throw;
    }
    DestroyWindow(bar); DestroyWindow(host); g_state = nullptr; OleUninitialize();
}

void RunFeedbackTests() {
    TabStateFileBackup persistenceBackup;
    Require(SUCCEEDED(OleInitialize(nullptr)), "OLE init failed");
    State state{};
    g_state = &state;
    HWND host = CreateWindowExW(0, L"STATIC", L"feedback host", WS_POPUP, 100, 200, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND bar = CreateWindowExW(0, L"STATIC", L"feedback bar", WS_POPUP, 100, 164, 800, 36, host, nullptr, GetModuleHandleW(nullptr), nullptr);
    state.explorer = host; state.tabBar = bar;
    int failures = 0;
    auto check = [&](bool ok, const char* label) {
        std::cout << (ok ? "PASS " : "FAIL ") << label << '\n';
        if (!ok) ++failures;
    };
    state.tabState.AddObservedLocation(L"C:\\stable");
    state.tabState.BlockSaving();
    state.shellExplorer.SetTestLocation(host, L"C:\\stable");
    state.shellExplorer.SetTestTitle(L"C:\\stable", L"stable");
    ShowWindow(host, SW_SHOWNOACTIVATE);
    MessageProc(host, kProcessExplorerMessage, native_tabbar::kLocationQueryCompleted, 0);
    ValidateRect(bar, nullptr);
    MessageProc(host, kProcessExplorerMessage, native_tabbar::kLocationQueryCompleted, 0);
    check(!GetUpdateRect(bar, nullptr, FALSE), "unchanged location leaves the bar paint region empty");
    state.shellExplorer.SetTestLocation(host, L"C:\\next");
    MessageProc(host, kProcessExplorerMessage, native_tabbar::kLocationQueryCompleted, 0);
    check(GetUpdateRect(bar, nullptr, FALSE) && state.tabState.Paths()[0] == L"C:\\next",
        "changed location updates the tab and invalidates the bar");
    ValidateRect(bar, nullptr);
    MessageProc(host, kProcessExplorerMessage, 0, 0);
    check(GetUpdateRect(bar, nullptr, FALSE) != FALSE, "metadata notification still invalidates the bar");
    ShowWindow(host, SW_HIDE);
    state.tabState = native_tabbar::TabState();
    state.tabState.AddNew(L"C:\\A");
    state.tabState.AddNew(L"C:\\B");
    state.tabState.AddNew(L"C:\\C");
    state.tabState.SetActiveIndex(1);
    state.pendingCloseIndex = 1;
    Require(state.pendingCloseDestination.Assign(L"C:\\C"), "location fixture allocation");
    state.pendingClosePaths = state.tabState.Paths();
    CompletePendingTabClose();
    state.tabState.UpdateActiveLocation(L"C:\\C");
    check(state.tabState.Paths().size() == 2 &&
        state.tabState.Paths()[0] == L"C:\\A" && state.tabState.Paths()[1] == L"C:\\C" &&
        state.tabState.ActiveIndex() == 1,
        "closing middle tab preserves right neighbor and selects navigation destination");
    state.tabState = native_tabbar::TabState();
    state.tabState.AddNew(L"C:\\A");
    state.tabState.AddNew(L"C:\\B");
    state.tabState.AddNew(L"C:\\C");
    state.tabState.SetActiveIndex(1);
    state.pendingCloseIndex = 1;
    state.pendingClosePaths = state.tabState.Paths();
    state.tabState.RemoveAt(0);
    check(!CompletePendingTabClose() && state.tabState.Paths().size() == 2 &&
        state.tabState.Paths()[0] == L"C:\\B" && state.tabState.Paths()[1] == L"C:\\C",
        "changed tab indices cancel deferred close without deleting another tab");
    state.tabState = native_tabbar::TabState();
    state.pendingCloseIndex = static_cast<size_t>(-1);
    state.pendingCloseDestination.clear();
    const std::vector<std::wstring> paths{L"C:\\one", L"C:\\two", L"C:\\three", L"C:\\four", L"C:\\alpha\\same", L"C:\\beta\\same"};
    check(TabTitles(paths)[4] == L"alpha\\same" && TabTitles(paths)[5] == L"beta\\same", "duplicate titles use parent folders before numbering");
    state.tabState.AddNew(L"C:\\first"); state.tabState.AddNew(L"C:\\second");
    {
        INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_WIN95_CLASSES};
        InitCommonControlsEx(&controls);
        state.tooltip = CreateWindowExW(0, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP,
            0, 0, 0, 0, bar, nullptr, GetModuleHandleW(nullptr), nullptr);
        Require(state.tooltip != nullptr, "hover tooltip creation failed");
        TOOLINFOW info{};
        info.cbSize = TTTOOLINFOW_V2_SIZE; info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        info.hwnd = bar; info.uId = reinterpret_cast<UINT_PTR>(bar);
        info.lpszText = const_cast<LPWSTR>(L"");
        check(SendMessageW(state.tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info)) != FALSE, "tooltip tool registration succeeds");
        const TabLayout layout = LayoutTabs(800, 2, GetDpiForWindow(bar));
        const RECT close = TabCloseRect(layout.rects[0], GetDpiForWindow(bar));
        TabBarProc(bar, WM_MOUSEMOVE, 0, MAKELPARAM(close.left + 1, close.top + 1));
        wchar_t registeredText[256]{};
        info.lpszText = registeredText;
        check(SendMessageW(state.tooltip, TTM_GETTOOLINFOW, 0, reinterpret_cast<LPARAM>(&info)) != FALSE &&
            std::wstring(registeredText) == L"C:\\first", "tooltip control receives full path");
        check(state.hoveredClose == 0 && state.tooltipText.View() == L"C:\\first",
            "close hover selects button and full path");
        TabBarProc(bar, WM_MOUSEMOVE, 0, MAKELPARAM(layout.rects[1].left + 2, layout.rects[1].top + 2));
        check(state.hoveredClose == static_cast<size_t>(-1) && state.tooltipText.View() == L"C:\\second",
            "moving to another tab clears close highlight and changes path");
        TabBarProc(bar, WM_MOUSELEAVE, 0, 0);
        check(state.tooltipText.View().empty() && state.hoveredClose == static_cast<size_t>(-1),
            "leaving bar clears hover feedback");
        check(state.tabState.Paths().size() == 2, "hover does not close tabs");
        const auto originalTabs = state.tabState;
        const POINT firstTab{layout.rects[0].left + 2, layout.rects[0].top + 2};
        for (const auto& entry : std::vector<std::pair<std::wstring, std::wstring>>{
            {L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", L"PC"},
            {L"shell:RecycleBinFolder", L"ごみ箱"}}) {
            state.tabState = native_tabbar::TabState();
            state.tabState.AddNew(entry.first);
            state.shellExplorer.SetTestTitle(entry.first, entry.second);
            UpdateTabTooltip(bar, firstTab);
            check(state.tooltipText.View() == entry.second, "special folder tooltip uses display name");
            info.lpszText = registeredText;
            check(SendMessageW(state.tooltip, TTM_GETTOOLINFOW, 0, reinterpret_cast<LPARAM>(&info)) != FALSE &&
                std::wstring(registeredText) == entry.second, "tooltip control receives special folder name");
        }
        state.tabState = originalTabs;
        UpdateTabTooltip(bar, firstTab);
        check(state.tooltipText.View() == L"C:\\first", "normal folder tooltip retains full path");
        DestroyWindow(state.tooltip);
        state.tooltip = nullptr;
    }
    TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(20, 12));
    const RECT dragDestination = LayoutTabs(800, 2, GetDpiForWindow(bar)).rects[1];
    const int dragX = dragDestination.left + 20;
    testCursor = POINT{dragX, 12}; ClientToScreen(bar, &testCursor); useTestCursor = true;
    TabBarProc(bar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(dragX, 12));
    useTestCursor = false;
    check(state.tabState.Paths()[0] == L"C:\\first", "drag movement does not reorder tabs");
    TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(dragX, 12));
    check(state.tabState.Paths()[0] == L"C:\\second", "drop reorders tabs once");
    TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(dragX, 12));
    check(state.tabState.Paths()[0] == L"C:\\second", "repeated release does not reorder again");
    ShowWindow(host, SW_SHOWNOACTIVATE);
    PositionTabBar();
    int before = regionUpdates;
    PositionTabBar(); PositionTabBar();
    check(regionUpdates == before, "unchanged position does not reset the window region");
    HWND candidate = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"candidate", WS_POPUP,
        140, 220, 500, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(candidate != nullptr, "candidate window creation failed");
    ShowWindow(candidate, SW_SHOWNOACTIVATE);
    RECT beforeCandidate{};
    RECT parkedCandidate{};
    RECT afterCandidate{};
    Require(GetWindowRect(candidate, &beforeCandidate), "candidate initial rect failed");
    transitionProbeWindow = candidate;
    transitionProbeValues.clear();
    transitionProtectedShow = false;
    ShowWindow(candidate, SW_HIDE);
    ParkDesktopCandidate(candidate);
    check(transitionProtectedShow, "Explorer SHOW during transparency setup started an unsuppressed animation");
    check(transitionProbeValues == std::vector<BOOL>{TRUE},
        "parked source can still animate before absorption");
    Require(GetWindowRect(candidate, &parkedCandidate), "candidate parked rect failed");
    check(IsWindowVisible(candidate) &&
        parkedCandidate.left == -32000 && parkedCandidate.top == -32000 &&
        parkedCandidate.right - parkedCandidate.left == beforeCandidate.right - beforeCandidate.left &&
        parkedCandidate.bottom - parkedCandidate.top == beforeCandidate.bottom - beforeCandidate.top,
        "candidate was not parked offscreen");
    RestoreDesktopCandidate(candidate);
    check(transitionProbeValues == std::vector<BOOL>({TRUE, FALSE}),
        "restored source retained suppressed transitions");
    transitionProbeWindow = nullptr;
    Require(GetWindowRect(candidate, &afterCandidate), "candidate restored rect failed");
    check(IsWindowVisible(candidate) &&
        afterCandidate.left == beforeCandidate.left && afterCandidate.top == beforeCandidate.top &&
        afterCandidate.right == beforeCandidate.right && afterCandidate.bottom == beforeCandidate.bottom,
        "candidate restore changed Explorer placement");
    HWND occluder = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"overlapping app", WS_POPUP,
        140, 220, 500, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(occluder != nullptr, "occluder creation failed");
    ShowWindow(candidate, SW_HIDE);
    SetWindowPos(candidate, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(occluder, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowPos(host, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    watchedHiddenHost = host;
    watchedShownHost = candidate;
    watchedOccluder = occluder;
    coveredBeforeHide = false;
    presentedBeforeHide = false;
    state.normalExplorer = host;
    check(SwitchExplorerHost(candidate) && IsWindow(host) && !IsWindowVisible(host) &&
        IsWindowVisible(candidate) && GetWindow(bar, GW_OWNER) == candidate,
        "Control Panel host switch retains the original Explorer and transfers bar ownership");
    check(coveredBeforeHide, "destination is presented and covers overlapping apps before old host is hidden");
    watchedHiddenHost = watchedShownHost = watchedOccluder = nullptr;
    DestroyWindow(occluder);
    NavigateTabLocation(L"C:\\test-hidden-host");
    ULONGLONG failedDeadline = GetTickCount64() + 5000;
    while (!state.shellExplorer.NavigationFailed(host) && GetTickCount64() < failedDeadline) Sleep(10);
    const bool navigationFailed = state.shellExplorer.NavigationFailed(host);
    state.pendingTabs.reset();
    PollExplorer();
    check(navigationFailed && !state.shellExplorer.NavigationFailed(host) && state.explorer == candidate &&
        IsWindowVisible(candidate) && !IsWindowVisible(host) && state.pendingHostSwitch == nullptr,
        "failed hidden-host navigation does not reveal its previous folder");
    check(SwitchExplorerHost(host) && IsWindowVisible(host) && !IsWindowVisible(candidate) &&
        GetWindow(bar, GW_OWNER) == host,
        "returning to normal tab restores original Explorer and bar ownership");
    state.controlPanelExplorer = candidate;
    const auto absorptionPaths = state.tabState.Paths();
    for (HWND internalHost : { host, candidate }) {
        state.desktopCandidate = internalHost;
        state.desktopCandidateStarted = GetTickCount64();
        state.absorbCandidate = internalHost;
        state.absorbCandidateStarted = GetTickCount64();
        state.pendingSource = internalHost;
        Require(state.pendingLocation.Assign(L"C:\\internal-host"), "location fixture allocation");
        state.pendingSelectedItems.Assign({L"item\0", 5});
        state.pendingSelectionKnown = true;
        state.pendingStarted = GetTickCount64();
        state.pendingReuseExisting = true;
        state.pendingSourceWasDesktopCandidate = true;
        state.pendingHostSwitch = candidate;
        ProcessPendingAbsorption();
        MSG internalClose{};
        check(!state.desktopCandidate && !state.absorbCandidate && !state.pendingSource &&
            state.pendingLocation.empty() && state.pendingSelectedItems.View().empty() &&
            !state.pendingSelectionKnown && !state.pendingReuseExisting && !state.pendingSourceWasDesktopCandidate &&
            state.pendingHostSwitch == candidate &&
            state.explorer == host && IsWindowVisible(host) && !IsWindowVisible(candidate) &&
            state.tabState.Paths() == absorptionPaths &&
            !PeekMessageW(&internalClose, internalHost, WM_CLOSE, WM_CLOSE, PM_REMOVE),
            "stale absorption of current or cached host is discarded without closing or revealing it");
        state.pendingHostSwitch = nullptr;
    }
    state.desktopCandidate = state.absorbCandidate = state.pendingSource = nullptr;
    state.pendingSelectedItems = {};
    state.pendingLocation.clear();
    state.pendingReuseExisting = state.pendingSourceWasDesktopCandidate = false;
    auto failedHostLaunch = [&](std::wstring_view location) {
        if (!NavigateTabLocation(location)) return false;
        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (!state.classificationTarget.empty() && GetTickCount64() < deadline) {
            PollPendingNavigation();
            Sleep(5);
        }
        if (state.hostLaunches.empty()) return false;
        Require(state.hostLaunches.back().worker.ready(5000), "host worker timeout");
        PollPendingNavigation();
        return launchThread != GetCurrentThreadId() && state.navigationTarget.empty();
    };
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    state.controlPanelExplorer = nullptr;
    lastLaunchShow = -1;
    check(failedHostLaunch(power) && lastLaunchShow == SW_HIDE && state.openingControlPanel.empty(),
        "initial applet launch is hidden and failed launch clears its pending request");
    const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
    lastLaunchShow = -1;
    check(failedHostLaunch(root) && lastLaunchShow == SW_HIDE && state.openingControlPanel.empty(),
        "Control Panel root must launch in the classic host to retain child navigation history");
    check(lastLaunchArguments == LR"(/n,"shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0")",
        "new Control Panel host must use the category context, not the modern all-items namespace");
    for (const std::wstring& alias : {root, std::wstring(L"shell:ControlPanelFolder"),
        std::wstring(L"::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}")}) {
        check(ShellLaunchLocation(alias) == LR"(shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0)",
            "dragged Control Panel aliases must launch the classic all-items frame");
    }
    state.normalExplorer = nullptr;
    state.controlPanelExplorer = host;
    lastLaunchShow = -1;
    check(failedHostLaunch(L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}") &&
        lastLaunchShow == SW_SHOWNOACTIVATE && state.openingNormal.empty() && state.explorer == host,
        "new normal host must initialize visibly without activation and retain the host on launch failure");
    state.normalExplorer = host;
    state.controlPanelExplorer = candidate;
    state.tabState.AddNew(power);
    ReleaseUnusedControlPanelHost();
    check(state.controlPanelExplorer == candidate, "special host retained while a Control Panel tab exists");
    state.tabState.UpdateActiveLocation(root);
    ReleaseUnusedControlPanelHost();
    check(state.controlPanelExplorer == candidate, "Control Panel root retains its classic host between tab selections");
    check(NavigateTabLocation(root) && state.pendingHostSwitch == candidate,
        "Control Panel root selection must navigate the classic host rather than the normal host");
    state.navigationTarget.clear();
    state.pendingHostSwitch = nullptr;
    state.tabState.RemoveAt(state.tabState.ActiveIndex());
    ReleaseUnusedControlPanelHost();
    MSG closeMessage{};
    check(state.controlPanelExplorer == nullptr &&
        PeekMessageW(&closeMessage, candidate, WM_CLOSE, WM_CLOSE, PM_REMOVE),
        "closing the final Control Panel tab releases its hidden host");
    HWND replacement = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"replacement", WS_POPUP,
        140, 220, 500, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    state.controlPanelExplorer = candidate;
    check(AdoptControlPanelHost(replacement) && state.controlPanelExplorer == replacement &&
        PeekMessageW(&closeMessage, candidate, WM_CLOSE, WM_CLOSE, PM_REMOVE),
        "replacing an applet host closes the previous hidden host");
    SwitchExplorerHost(host);
    state.controlPanelExplorer = nullptr;
    DestroyWindow(replacement);
    // Geometry uses a synthetic cursor; keep unrelated desktop windows out of this fixture.
    // A visible window can extend past the virtual screen edge into the fixture.
    LONG rightEdge = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    EnumWindows([](HWND window, LPARAM data) -> BOOL {
        RECT bounds{};
        if (IsWindowVisible(window) && !IsIconic(window) && GetWindowRect(window, &bounds) &&
            bounds.top < 800 && bounds.bottom > 164) {
            LONG& edge = *reinterpret_cast<LONG*>(data);
            if (bounds.right > edge) edge = bounds.right;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&rightEdge));
    const int fixtureX = rightEdge + 100;
    SetWindowPos(host, HWND_TOPMOST, fixtureX, 200, 800, 600, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowPos(bar, HWND_TOPMOST, fixtureX, 164, 800, 36, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(candidate, SW_HIDE);
    Require(state.explorer == host, "absorption fixture retained a different host");
    if (!CanAcceptBackgroundDrop(bar)) {
        std::cerr << "Fixture hostVisible=" << IsWindowVisible(host) << " barVisible=" << IsWindowVisible(bar)
            << " iconic=" << IsIconic(host) << "\n";
        for (HWND target : {bar, host}) {
            RECT targetRect{}; GetWindowRect(target, &targetRect);
            std::cerr << "Fixture target=" << target << " rect=" << targetRect.left << "," << targetRect.top
                << "," << targetRect.right << "," << targetRect.bottom << "\n";
            for (HWND above = GetWindow(target, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV)) {
                RECT rect{}, overlap{};
                if (above == bar || above == host || !IsWindowVisible(above) || IsIconic(above) ||
                    !GetWindowRect(above, &rect) || !IntersectRect(&overlap, &targetRect, &rect)) continue;
                wchar_t cls[80]{}; GetClassNameW(above, cls, ARRAYSIZE(cls));
                std::wcerr << L"Fixture overlap=" << above << L" class=" << cls << L" rect=" << rect.left << L"," << rect.top
                    << L"," << rect.right << L"," << rect.bottom << L"\n";
            }
        }
    }
    Require(CanAcceptBackgroundDrop(bar), "absorption fixture is not unobstructed");
    RECT absorbBar{};
    GetWindowRect(bar, &absorbBar);
    testCursor = POINT{absorbBar.left + 20, absorbBar.top + 12};
    useTestCursor = true;
    check(!IsCursorInAbsorbZone(), "window absorption rejects the tab and blank area");
    RECT absorbClient{};
    GetClientRect(bar, &absorbClient);
    const RECT absorbZone = AbsorbZoneRect(absorbClient.right, absorbClient.bottom, GetDpiForWindow(bar));
    for (POINT point : {POINT{absorbZone.left, absorbZone.top},
        POINT{absorbZone.right - 1, absorbZone.bottom - 1}}) {
        ClientToScreen(bar, &point);
        testCursor = point;
        check(IsCursorInAbsorbZone(), "window absorption accepts the displayed zone");
    }
    const RECT addZone = AddButtonRect(absorbClient.right, state.tabState.Paths().size(), GetDpiForWindow(bar));
    for (POINT point : {POINT{absorbZone.left - 1, absorbZone.top},
        POINT{absorbZone.right, absorbZone.top}, POINT{absorbZone.left, absorbZone.top - 1},
        POINT{absorbZone.left, absorbZone.bottom}, POINT{addZone.left, addZone.top}}) {
        ClientToScreen(bar, &point);
        testCursor = point;
        check(!IsCursorInAbsorbZone(), "window absorption rejects blank space, plus, and zone margins");
    }
    for (int dpi : {96, 144, 192}) {
        for (int rows : {1, 3}) {
            const int width = ScaleForDpi(800, dpi), height = ScaleForDpi(36 * rows, dpi);
            const RECT zone = AbsorbZoneRect(width, height, dpi);
            check(zone.left == width - ScaleForDpi(96, dpi) && zone.right == width - 4 &&
                zone.top == 4 && zone.bottom == height - 4, "absorption geometry follows DPI and wrapped bar height");
        }
    }
    testCursor.y = absorbBar.bottom + 1;
    check(!IsCursorInAbsorbZone(), "window absorption rejects points outside the tab bar");
    useTestCursor = false;
    ShowWindow(host, SW_MAXIMIZE);
    check(SwitchExplorerHost(candidate) && IsZoomed(candidate),
        "host switch preserves maximized state");
    ShowWindow(candidate, SW_RESTORE);
    check(SwitchExplorerHost(host) && !IsZoomed(host),
        "host switch clears stale maximized state when source is restored");
    for (bool maximized : {false, true}) {
        ShowWindow(host, maximized ? SW_MAXIMIZE : SW_RESTORE);
        ShowWindow(host, SW_MINIMIZE);
        WINDOWPLACEMENT minimized{ sizeof(WINDOWPLACEMENT) };
        check(GetWindowPlacement(host, &minimized) && IsIconic(host) &&
            ((minimized.flags & WPF_RESTORETOMAXIMIZED) != 0) == maximized,
            "minimized host fixture preserves its restore state");
        check(SwitchExplorerHost(candidate) && !IsIconic(candidate) &&
            (IsZoomed(candidate) != FALSE) == maximized,
            "host switch restores minimized source to its previous show state");
        ShowWindow(candidate, SW_RESTORE);
        check(SwitchExplorerHost(host) && !IsZoomed(host) && !IsIconic(host),
            "restored source overrides stale maximize restore flags");
    }
    // Reproduce Shell's second normal-show without clearing its restore flag.
    overrideLastInput = true;
    for (int scenario = 0; scenario < 8; ++scenario) {
        const bool wasMaximized = scenario != 1;
        ShowWindow(host, SW_RESTORE);
        if (wasMaximized) ShowWindow(host, SW_MAXIMIZE);
        ShowWindow(host, SW_MINIMIZE);
        ObserveDesktopMaximizeRestore(EVENT_OBJECT_LOCATIONCHANGE, host);
        if (scenario != 2) ArmDesktopMaximizeRestore(host);
        if (scenario == 3) state.desktopMaximizeRestore.armedAt = GetTickCount64() - 1001;
        WINDOWPLACEMENT original{ sizeof(WINDOWPLACEMENT) };
        GetWindowPlacement(host, &original);
        ShowWindow(host, SW_RESTORE);
        if (scenario == 4) {
            ++testLastInputTime; // New keyboard/mouse input before the normal restore.
            ShowWindow(host, SW_RESTORE);
        } else {
            SetWindowLongPtrW(host, GWL_STYLE, GetWindowLongPtrW(host, GWL_STYLE) & ~WS_MAXIMIZE);
            const RECT& normal = original.rcNormalPosition;
            SetWindowPos(host, nullptr, normal.left, normal.top,
                normal.right - normal.left, normal.bottom - normal.top,
                SWP_NOACTIVATE | SWP_NOZORDER | SWP_FRAMECHANGED);
        }
        if (scenario >= 5) {
            MSLLHOOKSTRUCT input{};
            input.time = ++testLastInputTime;
            DesktopMouseProc(HC_ACTION, scenario == 6 ? WM_MOUSEMOVE : WM_LBUTTONUP,
                reinterpret_cast<LPARAM>(&input));
            if (scenario == 7) ++testLastInputTime; // A separate input after releasing.
        }
        WINDOWPLACEMENT shown{ sizeof(WINDOWPLACEMENT) };
        GetWindowPlacement(host, &shown);
        check(shown.showCmd == SW_SHOWNORMAL &&
            (scenario != 0 || (shown.flags & WPF_RESTORETOMAXIMIZED)),
            "desktop normal-show fixture matches observed restore flags");
        ObserveDesktopMaximizeRestore(EVENT_OBJECT_LOCATIONCHANGE, host);
        check((IsZoomed(host) != FALSE) == (scenario == 0 || scenario == 5),
            "desktop reopen corrects only recent armed maximized restores");
        ShowWindow(host, SW_RESTORE);
        ObserveDesktopMaximizeRestore(EVENT_OBJECT_LOCATIONCHANGE, host);
        check(!IsZoomed(host) && !state.desktopMaximizeRestore.host,
            "desktop restore correction is consumed and respects later normal restore");
    }
    overrideLastInput = false;
    state.normalExplorer = candidate;
    state.controlPanelExplorer = host;
    ShowWindow(candidate, SW_HIDE);
    CloseOrphanedNormalHost();
    check(!PeekMessageW(&closeMessage, candidate, WM_CLOSE, WM_CLOSE, PM_REMOVE),
        "hidden normal host remains available while its special host is alive");
    DestroyWindow(host);
    CloseOrphanedNormalHost();
    check(state.normalExplorer == nullptr &&
        PeekMessageW(&closeMessage, candidate, WM_CLOSE, WM_CLOSE, PM_REMOVE),
        "closing the special host releases its hidden normal host before reopening");
    DestroyWindow(candidate);
    DestroyWindow(bar); DestroyWindow(host); g_state = nullptr;
    OleUninitialize();
    Require(failures == 0, "feedback regressions failed");
}

// OLE delegate used to exercise the Shell handoff without opening a modal menu.
static constexpr UINT kTestShellMenuCallback = WM_APP + 99;
static LRESULT CALLBACK TestShellMenuSubclass(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == kTestShellMenuCallback) { InvokeModalTestCallback(); return 0; }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

static const char* delayShellCall = nullptr;
static DWORD delayedShellThread = 0;
static void DelayShellCall(const char* name) {
    if (delayShellCall && strcmp(delayShellCall, name) == 0) {
        delayedShellThread = GetCurrentThreadId();
        Sleep(3100);
    }
}

class RecordingFolderTarget final : public IDropTarget {
public:
    ULONG refs = 1;
    IDataObject* entered = nullptr;
    std::wstring path;
    DWORD choice = DROPEFFECT_NONE;
    POINTL droppedAt{};
    int drops = 0, leaves = 0;
    bool failLeave = false;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != IID_IDropTarget) return E_NOINTERFACE;
        *out = static_cast<IDropTarget*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL, DWORD* effect) override {
        DelayShellCall("DragEnter");
        Require(!entered && data && (keys & MK_RBUTTON), "invalid Shell right-drag entry");
        entered = data;
        *effect = (*effect & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : (*effect & DROPEFFECT_COPY);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        DelayShellCall("DragOver");
        Require(entered != nullptr, "Shell hover before entry");
        *effect &= DROPEFFECT_MOVE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        DelayShellCall("DragLeave");
        ++leaves;
        entered = nullptr;
        if (failLeave) {
            failLeave = false;
            return E_FAIL;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD, POINTL point, DWORD* effect) override {
        DelayShellCall("Drop");
        Require(entered == data && g_state->modalDepth, "Shell drop lost source or modal guard");
        entered = nullptr;
        ++drops;
        droppedAt = point;
        if (modalTestCallback) SendMessageW(g_state->messageWindow, kTestShellMenuCallback, 0, 0);
        *effect &= choice;
        return S_OK;
    }
};
static RecordingFolderTarget recordingFolder;
static HRESULT BindRecordingFolder(HWND owner, const wchar_t* path, IDropTarget** out) {
    DelayShellCall("bind");
    Require(owner == g_state->tabBar && recordingFolder.refs == 1, "wrong Shell menu owner or leaked delegate");
    recordingFolder.path = path;
    recordingFolder.AddRef();
    *out = &recordingFolder;
    return S_OK;
}

class ReviewDropData : public IDataObject {
public:
 ReviewDropData() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "drop source apartment");
    Require(SUCCEEDED(CoCreateFreeThreadedMarshaler(this, &marshaler)), "drop source marshaler");
 }
 ~ReviewDropData() { marshaler->Release(); OleUninitialize(); }
 HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** p) override {
    if (!p) return E_POINTER;
    *p = nullptr;
    if (iid == IID_IMarshal) return marshaler->QueryInterface(iid, p);
    if (iid != IID_IUnknown && iid != IID_IDataObject) return E_NOINTERFACE;
    *p = static_cast<IDataObject*>(this); AddRef(); return S_OK;
 }
 private:
 IUnknown* marshaler = nullptr;
 public:
 ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
 ULONG STDMETHODCALLTYPE Release() override { return 1; }
 HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* m) override {
    if (format->cfFormat != CF_HDROP) return DV_E_FORMATETC;
    const wchar_t paths[]=L"C:\\review-source.txt\0";
    HGLOBAL memory=GlobalAlloc(GMEM_MOVEABLE|GMEM_ZEROINIT,sizeof(DROPFILES)+sizeof(paths));
    DROPFILES* drop=static_cast<DROPFILES*>(GlobalLock(memory));
    drop->pFiles=sizeof(DROPFILES); drop->fWide=TRUE;
    memcpy(reinterpret_cast<BYTE*>(drop)+sizeof(DROPFILES),paths,sizeof(paths));
    GlobalUnlock(memory); m->tymed=TYMED_HGLOBAL; m->hGlobal=memory; m->pUnkForRelease=nullptr; return S_OK;
 }
 HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*,STGMEDIUM*) override { return E_NOTIMPL; }
 HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* f) override { return f->cfFormat==CF_HDROP?S_OK:DV_E_FORMATETC; }
 HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*,FORMATETC*) override { return E_NOTIMPL; }
 HRESULT STDMETHODCALLTYPE SetData(FORMATETC*,STGMEDIUM*,BOOL) override { return E_NOTIMPL; }
 HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD,IEnumFORMATETC**) override { return E_NOTIMPL; }
 HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*,DWORD,IAdviseSink*,DWORD*) override { return E_NOTIMPL; }
 HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return E_NOTIMPL; }
 HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return E_NOTIMPL; }
};

void RunReviewRuntimeTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "review OLE initialization");
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    State state{}; g_state = &state;
    HWND host = CreateWindowExW(0, L"STATIC", L"review host", WS_POPUP, 100, 200, 800, 600, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND bar = CreateWindowExW(0, L"STATIC", L"review bar", WS_POPUP, 100, 164, 800, 36, host, nullptr, GetModuleHandleW(nullptr), nullptr);
    HWND candidate = nullptr;
    struct Cleanup {
        HWND host, bar; HWND& candidate;
        ~Cleanup() {
            if (g_state) for (auto& job : g_state->fileJobs) if (job.valid()) job.wait();
            interceptFileOperation = false; interceptPicker = false; interceptDropMenu = false;
            for (SHORT& key : testKeyStates) key = 0;
            if (IsWindow(candidate)) DestroyWindow(candidate);
            if (IsWindow(bar)) DestroyWindow(bar);
            if (IsWindow(host)) DestroyWindow(host);
            MSG quit{}; PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
            g_state = nullptr;
        }
    } cleanup{host, bar, candidate};
    state.explorer = state.normalExplorer = host; state.tabBar = bar;
    state.tabState.AddNew(LR"(C:\review-A)"); state.tabState.AddNew(LR"(C:\review-B)"); state.tabState.SetActiveIndex(0);
    ULONGLONG iconDeadline = GetTickCount64() + 5000;
    HICON asyncIcon = nullptr;
    while (!asyncIcon && GetTickCount64() < iconDeadline) { asyncIcon = TabIcon(LR"(C:\Windows)"); Sleep(10); }
    Require(asyncIcon != nullptr && TabIcon(LR"(C:\Windows)") == asyncIcon, "asynchronous icon conversion/cache failed");
    interceptFileOperation = true;
    ReviewDropData data; TabDropTarget target(bar, BindRecordingFolder);
    POINT second{200, 10}; ClientToScreen(bar, &second);
    DWORD effect = DROPEFFECT_COPY;
    fileOperations = 0;
    testKeyStates[VK_MENU] = static_cast<SHORT>(0x8000);
    target.Drop(&data, MK_CONTROL, POINTL{second.x, second.y}, &effect);
    Require(fileOperations == 0 && effect == DROPEFFECT_NONE,
        "Alt must reject COPY-only source without executing a file operation");
    testKeyStates[VK_MENU] = 0;
    effect = DROPEFFECT_COPY;
    target.Drop(&data, MK_CONTROL, POINTL{second.x, second.y}, &effect);
    for (auto& job : state.fileJobs) job.wait();
    PollFileJobs();
    if (fileOperations != 1 || fileOperationDestination != LR"(C:\review-B\)" ||
        fileOperationKind != FO_COPY || effect != DROPEFFECT_COPY || !doubleTerminatedDestination)
        std::cerr << "drop details: calls=" << fileOperations << " kind=" << fileOperationKind
            << " effect=" << effect << " doubleNul=" << doubleTerminatedDestination
            << " dpi=" << GetDpiForWindow(bar) << "\n";
    Require(fileOperations == 1 && fileOperationDestination == LR"(C:\review-B\)" &&
        fileOperationKind == FO_COPY && effect == DROPEFFECT_COPY && doubleTerminatedDestination,
        "drop target, result or double termination mismatch");
    struct ReorderingSource : ReviewDropData {
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** value) override {
            // This source mutates UI state and must receive GetData in the UI apartment.
            if (iid == IID_IMarshal) { *value = nullptr; return E_NOINTERFACE; }
            return ReviewDropData::QueryInterface(iid, value);
        }
        HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
            g_state->tabState.Move(0, 1);
            return ReviewDropData::GetData(format, medium);
        }
    } reorderingSource;
    effect = DROPEFFECT_COPY;
    target.Drop(&reorderingSource, MK_CONTROL, POINTL{second.x, second.y}, &effect);
    for (auto& job : state.fileJobs) job.wait();
    PollFileJobs();
    Require(effect == DROPEFFECT_COPY && fileOperations == 2 && fileOperationDestination == LR"(C:\review-B\)",
        "synchronous drop changed destination during GetData");
    state.tabState.Move(1, 0);
    fileOperations = 0; effect = DROPEFFECT_COPY;
    target.Drop(&data, 0, POINTL{second.x, second.y}, &effect);
    for (auto& job : state.fileJobs) job.wait();
    PollFileJobs();
    Require(fileOperations == 1 && fileOperationKind == FO_COPY && effect == DROPEFFECT_COPY, "default drop ignored COPY-only source");
    Require(SelectDropEffect(DROPEFFECT_COPY, MK_SHIFT) == DROPEFFECT_NONE &&
        SelectDropEffect(DROPEFFECT_COPY | DROPEFFECT_LINK, 0, true) == DROPEFFECT_LINK,
        "drag feedback advertises forbidden operation");
    fileOperations = 0; effect = DROPEFFECT_COPY;
    target.Drop(&data, MK_SHIFT, POINTL{second.x, second.y}, &effect);
    Require(fileOperations == 0 && effect == DROPEFFECT_NONE, "forbidden move executed");
    effect = DROPEFFECT_NONE;
    target.Drop(&data, MK_SHIFT, POINTL{second.x, second.y}, &effect);
    Require(fileOperations == 0 && effect == DROPEFFECT_NONE, "NONE drop executed");
    const DWORD allEffects = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    const int leaves = recordingFolder.leaves, drops = recordingFolder.drops;
    POINT first{20, 10}; ClientToScreen(bar, &first);
    effect = allEffects;
    target.DragEnter(&data, MK_RBUTTON, {first.x, first.y}, &effect);
    effect = allEffects;
    target.DragOver(MK_RBUTTON, {second.x, second.y}, &effect);
    Require(recordingFolder.leaves == leaves + 1 && recordingFolder.path == state.tabState.Paths()[1],
        "right-drag did not switch Shell destination");
    effect = allEffects;
    recordingFolder.choice = DROPEFFECT_NONE;
    target.Drop(&data, 0, {second.x, second.y}, &effect);
    Require(recordingFolder.drops == drops + 1 && recordingFolder.refs == 1 && effect == DROPEFFECT_NONE &&
        fileOperations == 0 && state.fileJobs.empty(), "cancelled Shell drop started file work");
    interceptDropMenu = true;
    dropMenuCommand = 1; // Copy must override the held Shift key.
    effect = DROPEFFECT_COPY;
    target.DragEnter(&data, MK_RBUTTON, {second.x, second.y}, &effect);
    effect = DROPEFFECT_COPY;
    target.DragOver(MK_RBUTTON | MK_SHIFT, {second.x, second.y}, &effect);
    Require(effect == DROPEFFECT_COPY && !recordingFolder.entered, "Shift did not switch to the legacy menu");
    target.Drop(&data, MK_SHIFT, {second.x, second.y}, &effect);
    for (auto& job : state.fileJobs) job.wait();
    PollFileJobs();
    Require(effect == DROPEFFECT_COPY && fileOperations == 1 && fileOperationKind == FO_COPY &&
        recordingFolder.drops == drops + 1, "Shift-right-drop did not execute only the chosen operation");
    fileOperations = 0;
    effect = allEffects;
    target.DragEnter(&data, MK_RBUTTON | MK_SHIFT, {second.x, second.y}, &effect);
    effect = allEffects;
    target.Drop(&data, 0, {second.x, second.y}, &effect);
    Require(recordingFolder.drops == drops + 2 && !fileOperations, "releasing Shift did not restore the Shell menu");
    interceptDropMenu = false;
    effect = DROPEFFECT_MOVE;
    target.Drop(&data, MK_SHIFT, POINTL{second.x, second.y}, &effect);
    for (auto& job : state.fileJobs) job.wait();
    PollFileJobs();
    Require(fileOperations == 1 && fileOperationKind == FO_MOVE && effect == DROPEFFECT_NONE,
        "target-owned move must not request source-side deletion");
    FORMATETC legacyFormat{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    auto deliverLegacy = [&]() {
        STGMEDIUM medium{}; Require(SUCCEEDED(data.GetData(&legacyFormat, &medium)), "legacy drop fixture");
        auto drop = static_cast<DROPFILES*>(GlobalLock(medium.hGlobal));
        drop->pt = POINT{200, 10}; GlobalUnlock(medium.hGlobal);
        TabBarProc(bar, WM_DROPFILES, reinterpret_cast<WPARAM>(medium.hGlobal), 0);
        for (auto& job : state.fileJobs) job.wait();
        PollFileJobs(); // WM_DROPFILES owns and frees HDROP.
    };
    deliverLegacy();
    Require(fileOperations == 1, "OLE move followed by legacy notification executed twice");
    DragAcceptFiles(bar, TRUE);
    deliverLegacy();
    Require(fileOperations == 2, "legacy fallback stopped accepting files");
    DragAcceptFiles(bar, FALSE);
    Require(CopyDroppedFiles({LR"(C:\review-file)"}, LR"(\\server\share)", DropOperation::Copy), "UNC destination rejected");
    interceptFileOperation = false;
    state.tabState = native_tabbar::TabState(); state.tabState.AddNew(LR"(C:\Windows)");
    interceptPicker = true;
    RECT add = AddButtonRect(800, 1, GetDpiForWindow(bar));
    TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(add.left + 2, add.top + 2));
    interceptPicker = false;
    Require(state.pendingTabs && state.pendingTabs->Paths().size() == 2 && state.tabState.Paths().size() == 1,
        "plus collapsed duplicate or published before navigation");
    Require(CompletePendingTabChange() && state.tabState.Paths().size() == 2, "confirmed duplicate not committed");
    state.navigationTarget.clear(); state.pendingHostSwitch = nullptr;
    state.tabState.AddNew(LR"(C:\Windows\System32)");
    state.tabState.AddNew(LR"(C:\Windows)");
    Require(CloseTabRange(1, 4) && state.pendingTabs && state.pendingTabs->Paths().size() == 1 &&
        state.tabState.Paths().size() == 4, "batch close partially published");
    Require(CompletePendingTabChange() && state.tabState.Paths().size() == 1, "batch close left tabs behind");
    native_tabbar::TabState before = state.tabState;
    native_tabbar::TabState proposed = before; proposed.AddNew(LR"(C:\Windows\System32)");
    state.pendingOriginalPaths = before.Paths(); state.pendingOriginalActive = before.ActiveIndex();
    state.pendingTabs = std::make_unique<native_tabbar::TabState>(proposed);
    state.tabState.AddNew(LR"(C:\Windows)");
    Require(!CompletePendingTabChange() && state.tabState.Paths().size() == 2, "stale completion overwrote tab changes");
    Require(state.navigationTarget.Assign(LR"(C:\missing-review-folder)"), "location fixture allocation");
    state.navigationStarted = GetTickCount64() - 6000;
    state.pendingCloseIndex = 0;
    ShowWindow(host, SW_SHOWNOACTIVATE);
    PollExplorer();
    Require(state.pendingCloseIndex == static_cast<size_t>(-1) && state.navigationTarget.empty(), "timeout requires a successful location query");
    candidate = CreateWindowExW(0, L"STATIC", L"review candidate", WS_POPUP, 120, 230, 300, 200, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    state.desktopCandidate = candidate; ParkDesktopCandidate(candidate); ParkDesktopCandidate(candidate);
    MessageProc(nullptr, WM_DESTROY, 0, 0);
    RECT position{}; GetWindowRect(candidate, &position);
    Require(position.left == 120 && position.top == 230, "shutdown failed to restore candidate original position");
    MSG quit{}; PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
    state.pendingTabs = std::make_unique<native_tabbar::TabState>(state.tabState);
    DestroyTabBar();
    Require(!state.pendingTabs && state.navigationTarget.empty(), "host destruction stranded a pending operation");
    // Scoped cleanup also runs if any assertion throws.
    std::cout << "PASS drop permissions/destination, transactional plus/batch, stale completion, timeout, shutdown\n";
}

void RunSecondReviewTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "second review OLE initialization");
    State state{}; g_state = &state;
    WNDCLASSW timingClass{}; timingClass.lpfnWndProc = DefWindowProcW;
    timingClass.hInstance = GetModuleHandleW(nullptr); timingClass.lpszClassName = L"CabinetWClass";
    const ATOM timingRegistered = RegisterClassW(&timingClass);
    HWND host = CreateWindowExW(0, L"CabinetWClass", L"review timing", WS_POPUP, 100, 200, 800, 600,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(host != nullptr, "review timing host");
    ShowWindow(host, SW_SHOWNOACTIVATE);
    state.explorer = state.normalExplorer = host;
    state.tabState.AddNew(LR"(C:\Windows\System32)");
    state.restoringHost = true;
    Require(state.navigationTarget.Assign(LR"(C:\Windows\System32)"), "location fixture allocation");
    state.navigationStarted = GetTickCount64() - 6000;
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    PollExplorer();
    Require(state.retainTabLocation && state.tabState.Paths()[0] == LR"(C:\Windows\System32)", "restore timeout lost saved tab");
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)"); PollExplorer();
    Require(state.tabState.Paths()[0] == LR"(C:\Windows\System32)", "post-timeout polling overwrote saved tab");
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows\System32)"); PollExplorer();
    Require(!state.retainTabLocation, "late confirmed arrival remained blocked");

    state.tabState = native_tabbar::TabState(); state.tabState.AddNew(L"shell:MyComputerFolder");
    state.shellExplorer.SetTestLocation(host, L"shell:MyComputerFolder");
    state.desktopLaunchTokenUntil = GetTickCount64() + 5000;
    state.desktopReuseTokenUntil = state.desktopLaunchTokenUntil;
    WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, host, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    state.shellExplorer.SetTestLocation(host, L"shell:MyComputerFolder"); PollExplorer();
    Require(state.desktopLaunchNewTab && state.tabState.Paths().size() == 1, "desktop launch consumed stale location");
    const ULONGLONG desktopDeadline = GetTickCount64() + 6000;
    do {
        state.shellExplorer.SetTestLocation(host, L"shell:RecycleBinFolder"); PollExplorer();
        if (!state.desktopLaunchNewTab) break;
        Sleep(5);
    } while (GetTickCount64() < desktopDeadline);
    Require(state.tabState.Paths().size() == 2 && state.tabState.Paths()[0] == L"shell:MyComputerFolder",
        "desktop reuse lost previous tab");
    state.shellExplorer.SetTestLocation(host, L"shell:NetworkPlacesFolder"); PollExplorer();
    Require(state.tabState.Paths().size() == 2, "ordinary navigation duplicated tab");

    std::wstring_view command;
    const wchar_t valid[] = L"abc";
    Require(StartupExecutable(L"\"C:\\Program Files\\NativeTabBar.exe\" --background") ==
        L"C:\\Program Files\\NativeTabBar.exe", "quoted startup executable");
    Require(StartupExecutable(L"C:\\Tools\\NativeTabBar.exe --background") ==
        L"C:\\Tools\\NativeTabBar.exe", "unquoted startup executable");
    Require(StartupExecutable(L"C:\\Tools\\Launcher.exe \"C:\\NativeTabBar.exe\"") ==
        L"C:\\Tools\\Launcher.exe", "argument mistaken for startup executable");
    Require(StartupExecutable(L"\"unterminated").empty(), "malformed startup executable accepted");
    Require(ReadRegistryString(valid, sizeof(valid), ARRAYSIZE(valid), command) && command == L"abc", "valid registry command rejected");
    Require(!ReadRegistryString(valid, sizeof(valid) - 2, ARRAYSIZE(valid), command), "unterminated command accepted");
    Require(!ReadRegistryString(valid, sizeof(valid) - 1, ARRAYSIZE(valid), command), "odd registry bytes accepted");
    Require(!ReadRegistryString(valid, sizeof(valid) + 2, ARRAYSIZE(valid), command), "oversized registry command accepted");
    const wchar_t embedded[] = {L'a', 0, L'b', 0};
    Require(!ReadRegistryString(embedded, sizeof(embedded), ARRAYSIZE(embedded), command), "embedded registry NUL accepted");
    TitleText modulePath;
    Require(ModulePath(modulePath) && modulePath.View().find(L"NativeTabBar.Tests.exe") != std::wstring::npos, "module path invalid");
    fakeModulePath = L"C:\\" + std::wstring(600, L'a') + L"\\NativeTabBar.exe";
    const bool completeModule = ModulePath(modulePath) && modulePath.View() == fakeModulePath; fakeModulePath.clear();
    Require(completeModule, "long module path truncated");
    {
        const TitleText original = modulePath;
        AllocationFailure fail;
        Require(!ModulePath(modulePath) && modulePath.View() == original.View(), "failed module path replaced output");
    }
    Require(SelectDropEffect(DROPEFFECT_COPY | DROPEFFECT_MOVE, 0, false,
        DefaultDropEffect({LR"(C:\from)"}, LR"(C:\to)")) == DROPEFFECT_MOVE, "same-drive feedback is not move");
    Require(SelectDropEffect(DROPEFFECT_COPY | DROPEFFECT_MOVE, 0, false,
        DefaultDropEffect({LR"(D:\from)"}, LR"(C:\to)")) == DROPEFFECT_COPY, "different-drive feedback is not copy");
    const int warnings = testWarnings;
    Require(OpenIndependentExplorer(nullptr, L"shell:MyComputerFolder") && state.detachedLaunch.ready(5000),
        "independent launch did not finish");
    PresentDetachedExplorer();
    Require(state.detachedDragTokenUntil == 0 && testWarnings == warnings + 1, "failed independent launch not reported/cleared");
    DestroyWindow(host);
    if (timingRegistered) UnregisterClassW(timingClass.lpszClassName, timingClass.hInstance);
    g_state = nullptr; OleUninitialize();
}

void RunAvailabilityTests() {
    {
        State state; g_state = &state;
        struct Reset { ~Reset() { g_state = nullptr; } } reset;
        const auto active = LR"(\\?\C:\Folder\)";
        Require(state.tabState.AddObservedLocation(active) && !RecordFolderRemoval(L"C:\\Other") &&
            RecordFolderRemoval(L"C:\\folder") && state.reportedRemoval.View() == active,
            "removal did not retain the active extended spelling");
    }
    Require(SUCCEEDED(OleInitialize(nullptr)), "availability OLE");
    State state{}; g_state = &state;
    HWND host = CreateWindowExW(0, L"STATIC", L"availability host", WS_POPUP, 0, 0, 300, 200,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(host != nullptr, "availability host creation");
    state.explorer = state.normalExplorer = host;
    const std::wstring missing = native_tabbar::UserDataDirectory() + L"\\confirmed-missing";
    auto pollAvailability = [&](const std::wstring& path) {
        const ULONGLONG deadline = GetTickCount64() + 6000;
        int status = 0;
        while (status == 0 && GetTickCount64() < deadline) { status = state.shellExplorer.CheckAvailability(host, path); Sleep(5); }
        return status;
    };
    Require(pollAvailability(LR"(C:\Windows)") == 1, "existing folder unavailable");
    Require(pollAvailability(missing) == 2, "deleted local folder not distinguished");
    Require(pollAvailability(LR"(C:\Windows\System32\notepad.exe)") == -1, "file accepted as folder");
    Require(pollAvailability(L"shell:RecycleBinFolder") == 1, "virtual folder availability rejected");
    DWORD drives = GetLogicalDrives();
    std::wstring offline;
    for (int drive = 25; drive >= 3; --drive) if (!(drives & (1UL << drive))) { offline = std::wstring(1, static_cast<wchar_t>(L'A' + drive)) + L":\\offline-folder"; break; }
    if (!offline.empty()) {
        Require(pollAvailability(offline) == -1, "absent drive mistaken for deleted folder");
        state.tabState.AddNew(LR"(C:\Windows)"); state.tabState.AddNew(offline);
        Require(state.tabState.Save(), "offline fixture save");
        native_tabbar::TabState loaded; Require(loaded.Load() && loaded.Paths().size() == 2, "offline saved tab discarded");
    }
    state.tabState = native_tabbar::TabState(); state.tabState.AddNew(LR"(C:\Windows)"); state.tabState.AddNew(missing); state.tabState.SetActiveIndex(0);
    native_tabbar::TabState selected = state.tabState; selected.SetActiveIndex(1);
    Require(BeginTabChange(selected, true), "missing selection not queued");
    ULONGLONG deadline = GetTickCount64() + 6000;
    while (state.pendingAvailability && GetTickCount64() < deadline) { PollExplorer(); Sleep(5); }
    Require(state.tabState.Paths().size() == 1 && state.tabState.HasClosedTabs(), "confirmed missing inactive tab not closed with history");
    Require(BeginHistoryRestore(), "unavailable history not queued");
    ContinueHistoryRestore();
    Require(state.pendingTabs != nullptr, "unavailable history not checked");
    deadline = GetTickCount64() + 6000;
    while (state.pendingAvailability && GetTickCount64() < deadline) { PollExplorer(); Sleep(5); }
    Require(!state.pendingTabs && state.tabState.HasClosedTabs() && state.tabState.Paths().size() == 1, "failed reopen consumed history");
    state.tabState.AddNew(missing); state.tabState.SetActiveIndex(0);
    selected = state.tabState; selected.SetActiveIndex(1); BeginTabChange(selected, true); PollExplorer();
    selected = state.tabState; selected.SetActiveIndex(0); Require(BeginTabChange(selected, true), "latest selection rejected while checking");
    deadline = GetTickCount64() + 6000;
    while (state.pendingAvailability && GetTickCount64() < deadline) { PollExplorer(); Sleep(5); }
    Require(state.tabState.Paths().size() == 2, "stale missing result deleted a tab");
    DestroyTabBar(); DestroyWindow(host); g_state = nullptr; OleUninitialize();
}

void RunThirdReviewTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "third review OLE");
    State state; g_state = &state;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    const ATOM registered = RegisterClassW(&wc);
    HWND host = CreateWindowExW(0, wc.lpszClassName, L"host", WS_POPUP, 100, 200, 800, 600, nullptr, nullptr, wc.hInstance, nullptr);
    HWND candidate = CreateWindowExW(0, wc.lpszClassName, L"independent", WS_POPUP, 300, 300, 500, 400, nullptr, nullptr, wc.hInstance, nullptr);
    HWND desktop = CreateWindowExW(0, L"SysListView32", L"desktop fixture", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, wc.hInstance, nullptr);
    HWND bar = CreateWindowExW(0, L"STATIC", L"bar", WS_POPUP, 100, 164, 800, 36, host, nullptr, wc.hInstance, nullptr);
    Require(host && candidate && desktop && bar, "third review windows");
    ShowWindow(host, SW_SHOWNOACTIVATE); ShowWindow(candidate, SW_SHOWNOACTIVATE);
    state.explorer = state.normalExplorer = host; state.tabBar = bar;
    state.initialHostDiscovery = false; state.hostEstablished = true;
    state.tabState.AddNew(LR"(C:\Windows)"); state.lastForeground = desktop;
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    state.shellExplorer.SetTestLocation(candidate, L"shell:MyComputerFolder");
    WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, candidate, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    RECT rect{}; GetWindowRect(candidate, &rect);
    const bool existingPreserved = !state.desktopCandidate && rect.left == 300 && rect.top == 300;
    WinEventProc(nullptr, EVENT_OBJECT_CREATE, candidate, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    const bool newCaptured = state.desktopCandidate == candidate;
    RestoreDesktopCandidate(candidate); state.desktopCandidate = nullptr; state.desktopLaunchTokenUntil = 0;
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    state.pendingTabs = std::make_unique<native_tabbar::TabState>(state.tabState); state.pendingTabs->AddNew(power);
    state.pendingOriginalPaths = state.tabState.Paths(); state.pendingOriginalActive = 0;
    Require(state.navigationTarget.Assign(power), "location fixture allocation"); state.navigationStarted = GetTickCount64() - 31000;
    Require(state.openingControlPanel.Assign(power), "location fixture allocation"); state.openingControlPanelStarted = GetTickCount64() - 31000;
    PollExplorer();
    const bool cancelled = !state.pendingTabs && state.openingControlPanel.empty() && state.openingNormal.empty();
    // Even a Control Panel root must not adopt an expired internal request.
    state.shellExplorer.SetTestLocation(host, L"shell:ControlPanelFolder");
    state.shellExplorer.SetTestLocation(candidate, power);
    const bool lateRejected = !TryAbsorbControlPanelExplorer(candidate) && state.tabState.Paths()[0] == LR"(C:\Windows)";
    QueueDesktopCandidate(candidate);
    ProcessPendingAbsorption();
    Require(!state.desktopCandidate && !state.pendingSource && state.tabState.Paths()[0] == LR"(C:\Windows)",
        "external queue absorbed a late cancelled internal host");
    Require(state.openingControlPanel.Assign(power), "location fixture allocation"); state.openingControlPanelStarted = GetTickCount64();
    CancelHostLaunches();
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    NavigateTabLocation(power); // A new explicit request may retry the cancelled destination.
    const bool retryAllowed = state.cancelledHostLaunches.find(native_tabbar::ShellExplorer::NormalizeLocation(power)) == state.cancelledHostLaunches.end();
    DestroyWindow(bar); DestroyWindow(host); DestroyWindow(candidate); DestroyWindow(desktop);
    g_state = nullptr; if (registered) UnregisterClassW(wc.lpszClassName, wc.hInstance); OleUninitialize();
    Require(existingPreserved, "existing independent window was parked after foreground change");
    Require(newCaptured, "new desktop window was not captured");
    Require(cancelled && lateRejected, "late cancelled host overwrote logical tabs");
    Require(retryAllowed, "explicit retry blocked by cancelled request");
}
void RunRestoreDpiShortcutTests() {
    for (const int dpi : {96, 144, 192}) {
        const int width = ScaleForDpi(800, dpi);
        const TabLayout layout = LayoutTabs(width, 12, dpi);
        Require(layout.rows >= 2 && layout.rowHeight == ScaleForDpi(36, dpi), "DPI wrapping changed logical layout");
        for (size_t i = 0; i < layout.rects.size(); ++i) {
            const RECT& rect = layout.rects[i];
            Require(rect.right <= TabLimit(width, dpi), "scaled tabs overlap drop zones");
            Require(HitTestTab(layout, POINT{rect.left + 1, rect.top + 1}) == i, "scaled hit test disagrees with paint");
        }
        const RECT add = AddButtonRect(width, 12, dpi);
        Require(add.left > layout.rects.back().right && add.right <= width - ScaleForDpi(kFolderDropZoneWidth + kAbsorbZoneWidth, dpi), "scaled plus overlaps zones");
    }
    native_tabbar::TabState source;
    source.AddNew(L"shell:MyComputerFolder"); source.AddNew(L"shell:MyComputerFolder"); source.AddNew(L"shell:RecycleBinFolder");
    source.RemoveAt(1); source.SetActiveIndex(1);
    native_tabbar::TabState restored;
    Require(restored.ImportRestoreState(source.ExportRestoreState()) && restored.Paths() == source.Paths() &&
        restored.ActiveIndex() == source.ActiveIndex() && restored.ClosedPaths() == source.ClosedPaths(), "worker restore changed state");
    Require(restored.ReopenClosed(0) && restored.Paths().size() == 3 && restored.ActiveIndex() == 1, "worker history lost original position");
    const auto retained = restored.Paths();
    Require(!restored.ImportRestoreState(L"blocked") && restored.IsSaveBlocked() && restored.Paths() == retained, "failed worker restore changed data");
    Require(!restored.ImportRestoreState(L"ready\nv9\nactive=0") && restored.IsSaveBlocked(), "unknown worker schema accepted");
    const auto beforeRestore = restored.Paths();
    const auto beforeHistory = restored.ClosedPaths();
    const size_t beforeIndex = restored.ActiveIndex();
    const std::wstring snapshot = source.ExportRestoreState();
    for (int failure = 0; ; ++failure) {
        bool imported;
        {
            AllocationFailure inject(failure);
            imported = restored.ImportRestoreState(snapshot);
        }
        if (imported) break;
        Require(restored.IsSaveBlocked() && restored.Paths() == beforeRestore &&
            restored.ClosedPaths() == beforeHistory && restored.ActiveIndex() == beforeIndex,
            "allocation failure committed a partial restore");
    }
    Require(restored.Paths() == source.Paths() && restored.ClosedPaths() == source.ClosedPaths() &&
        restored.ActiveIndex() == source.ActiveIndex(), "retry did not restore all tabs");
    native_tabbar::BackgroundWorker startupWorker;
    auto startup = LoadTestStartupState(nullptr, 0, startupWorker);
    Require(startup.ready(6000), "startup worker did not terminate");
    native_tabbar::TabState childState;
    Require(childState.ImportRestoreState(startup.take().value().View()), "startup child transport failed");
    Require(SUCCEEDED(OleInitialize(nullptr)), "shortcut race OLE");
    wchar_t desktopPath[MAX_PATH]{};
    Require(SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, SHGFP_TYPE_CURRENT, desktopPath)), "desktop fixture path");
    HWND queryWindow = CreateWindowExW(0, L"STATIC", L"desktop query", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(queryWindow != nullptr, "desktop query window");
    native_tabbar::ShellExplorer desktopQuery;
    const std::wstring childPath = std::wstring(desktopPath) + L"\\review-child";
    const ULONGLONG started = GetTickCount64();
    desktopQuery.CheckDesktopTarget(queryWindow, desktopPath);
    desktopQuery.CheckDesktopTarget(queryWindow, childPath);
    const bool responsive = GetTickCount64() - started < 1000;
    int eligible = 0;
    while (eligible == 0 && GetTickCount64() - started < 6000) {
        eligible = desktopQuery.CheckDesktopTarget(queryWindow, childPath);
        if (eligible == 0) Sleep(10);
    }
    const ULONGLONG rootStarted = GetTickCount64();
    int rootEligible = 0;
    while (rootEligible == 0 && GetTickCount64() - rootStarted < 6000) {
        rootEligible = desktopQuery.CheckDesktopTarget(queryWindow, desktopPath);
        if (rootEligible == 0) Sleep(10);
    }
    DestroyWindow(queryWindow);
    Require(responsive && eligible == 1 && rootEligible == -1, "desktop worker changed pending, child, or root semantics");
    const std::wstring target = native_tabbar::UserDataFile(L"review-race.lnk");
    CreateDirectoryW(native_tabbar::UserDataDirectory().c_str(), nullptr); DeleteFileW(target.c_str());
    injectShortcutRace = true;
    const bool saved = CreateShellShortcut(LR"(C:\Windows)", target);
    injectShortcutRace = false;
    HANDLE file = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    char bytes[7]{}; DWORD read = 0;
    if (file != INVALID_HANDLE_VALUE) { ReadFile(file, bytes, 6, &read, nullptr); CloseHandle(file); }
    DeleteFileW(target.c_str()); OleUninitialize();
    Require(!saved && read == 6 && memcmp(bytes, "winner", 6) == 0, "concurrent shortcut target overwritten");
}
void RunTransitionPerformanceTests() {
    HWND host = CreateWindowExW(0, L"STATIC", L"transition timing", WS_POPUP,
        0, 0, 100, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(host != nullptr, "performance host creation");
    struct Cleanup { HWND window; ~Cleanup() { DestroyWindow(window); } } cleanup{host};
    const UINT ready = WM_APP + 101;
    native_tabbar::ShellExplorer operations;
    operations.SetQueryNotification(host, ready);
    for (int iteration = 0; iteration < 32; ++iteration) {
        Require(operations.CheckAvailability(host, LR"(C:\Windows)") == 0, "availability must start asynchronously");
        MSG message{};
        bool notified = false;
        const ULONGLONG started = GetTickCount64();
        while (GetTickCount64() - started < 6000) {
            if (PeekMessageW(&message, host, ready, ready, PM_REMOVE)) { notified = true; break; }
            Sleep(1);
        }
        Require(notified, "availability completion notification missing");
        Require(operations.CheckAvailability(host, LR"(C:\Windows)") == 1,
            "notification arrived before its result was ready");
    }
    // Use a non-Shell window so a fresh query invalidates the seeded old location.
    // Exercise the real subprocess and notification path without navigating user windows.
    auto measureCache = [&](ULONGLONG age) {
        native_tabbar::ShellExplorer query;
        query.SetQueryNotification(host, ready);
        query.SetTestLocation(host, LR"(C:\old-location)");
        const ULONGLONG started = GetTickCount64();
        std::wstring location;
        Require(query.GetLocation(host, location, age) && location == LR"(C:\old-location)",
            "unexpired location cache changed");
        MSG message{};
        while (GetTickCount64() - started < 6000) {
            query.GetLocation(host, location, age);
            if (PeekMessageW(&message, host, ready, ready, PM_REMOVE)) {
                Require(!query.GetLocation(host, location, age), "fresh query retained stale location");
                return GetTickCount64() - started;
            }
            Sleep(1);
        }
        throw std::runtime_error("location refresh did not complete");
    };
    const ULONGLONG idle = measureCache(250);
    const ULONGLONG transition = measureCache(50);
    Require(idle >= 250 && transition >= 50, "location cache expired prematurely");
    std::cout << "Location refresh measured ms: idle=" << idle << ", transition=" << transition << '\n';
    // Correctness assertions do not assume wall-clock speed on a loaded machine.
    std::cout << "PASS result published before wake and bounded transition refresh\n";
}

namespace native_tabbar { bool DesktopDirectoryTarget(std::wstring_view, std::wstring_view); bool DesktopAbsorptionTarget(std::wstring_view); }
void RunFullReviewRegressions() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "full review OLE");
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    const ATOM registered = RegisterClassW(&wc);
    HWND host = CreateWindowExW(0, wc.lpszClassName, L"review host", WS_POPUP,100,200,800,600,nullptr,nullptr,wc.hInstance,nullptr);
    HWND candidate = CreateWindowExW(0,wc.lpszClassName,L"review candidate",WS_POPUP,100,200,800,600,nullptr,nullptr,wc.hInstance,nullptr);
    HWND bar = CreateWindowExW(0,L"STATIC",L"review bar",WS_POPUP,100,164,800,36,host,nullptr,wc.hInstance,nullptr);
    Require(host && candidate && bar, "full review windows");
    {
        State state; g_state = &state; state.explorer = state.normalExplorer = host; state.tabBar = bar;
        const std::wstring power=L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
        state.tabState.AddNew(power); state.tabState.AddNew(L"C:\\Windows");
        state.pendingCloseIndex=1; state.pendingClosePaths=state.tabState.Paths(); Require(state.pendingCloseDestination.Assign(power), "location fixture allocation");
        Require(state.openingControlPanel.Assign(power), "location fixture allocation"); state.openingControlPanelStarted=GetTickCount64();
        Require(state.navigationTarget.Assign(power), "location fixture allocation"); state.navigationStarted=GetTickCount64();
        state.shellExplorer.SetTestLocation(host,L"C:\\Windows"); state.shellExplorer.SetTestLocation(candidate,power);
        Require(TryAbsorbControlPanelExplorer(candidate), "requested close destination not adopted");
        Require(state.tabState.Paths()==state.pendingClosePaths, "host arrival overwrote pending close source");
        Require(CompletePendingTabClose() && state.tabState.Paths().size()==1 &&
            state.tabState.Paths()[0]==power && state.tabState.ClosedPaths().back()==L"C:\\Windows", "special-host close lost source history");
        g_state=nullptr;
    }
    {
        State state; g_state=&state; state.explorer=state.normalExplorer=host; state.tabBar=bar;
        ShowWindow(host,SW_SHOWNOACTIVATE); ShowWindow(candidate,SW_SHOWNOACTIVATE);
        state.tabState.AddNew(L"shell:MyComputerFolder");
        useTestCursor=true;
        for (POINT point : {POINT{110,170}, POINT{700,180}}) {
            testCursor=point;
            WinEventProc(nullptr,EVENT_SYSTEM_MOVESIZEEND,candidate,OBJID_WINDOW,CHILDID_SELF,0,0);
            Require(!state.absorbCandidate && IsWindow(candidate), "tab or blank drop absorbed external window");
        }
        SetWindowPos(host, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SetWindowPos(bar, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        testCursor=POINT{880,180};
        WinEventProc(nullptr,EVENT_SYSTEM_MOVESIZEEND,candidate,OBJID_WINDOW,CHILDID_SELF,0,0);
        Require(state.absorbCandidate==candidate, "valid drop not captured");
        testCursor=POINT{0,0};
        state.absorbCandidateStarted=GetTickCount64()-2000;
        ProcessPendingAbsorption();
        Require(state.absorbCandidate==candidate, "drop cancelled after cursor moved or 1.5 seconds elapsed");
        WinEventProc(nullptr,EVENT_SYSTEM_MOVESIZEEND,candidate,OBJID_WINDOW,CHILDID_SELF,0,0);
        Require(!state.absorbCandidate, "outside drop queued");
        useTestCursor=false;
        const std::wstring iconPath=LR"(C:\Windows)";
        ULONGLONG deadline=GetTickCount64()+6000;
        HICON first=nullptr;
        while(!(first=TabIcon(iconPath)) && GetTickCount64()<deadline) Sleep(5);
        Require(first!=nullptr, "icon initial load");
        std::wstring resource(state.tabIcons.find(iconPath)->resource.View());
        Require(resource.size()*sizeof(wchar_t)>sizeof(BITMAPINFOHEADER)+4,"icon fixture");
        reinterpret_cast<BYTE*>(resource.data())[sizeof(BITMAPINFOHEADER)] ^= 0xff;
        state.shellExplorer.SetTestIconResource(iconPath,resource,GetTickCount64());
        Require(TabIcon(iconPath)==first,"unexpired icon was replaced");
        state.tabIcons.find(iconPath)->completed=GetTickCount64()-31000;
        HICON refreshed=TabIcon(iconPath);
        Require(refreshed && refreshed!=first && state.tabIcons.find(iconPath)->resource.View()==resource,"expired icon not refreshed");
        DWORD resources=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
        for(int i=0;i<40;++i) { state.tabIcons.find(iconPath)->completed=GetTickCount64()-31000; Require(TabIcon(iconPath)==refreshed,"identical resource replaced"); }
        Require(GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS)<=resources,"icon refresh leaked GDI objects");
        state.shellExplorer.SetTestIconResource(iconPath,{},GetTickCount64()); state.tabIcons.find(iconPath)->completed=GetTickCount64()-31000;
        Require(TabIcon(iconPath)==refreshed,"failed refresh discarded old icon");
        g_state=nullptr;
    }
    {
        State state; g_state=&state; state.explorer=state.normalExplorer=host; state.tabBar=bar;
        state.tabState.AddNew(L"shell:MyComputerFolder");
        state.tabState.AddNew(L"shell:RecycleBinFolder");
        state.tabState.AddNew(L"shell:NetworkPlacesFolder");
        state.tabState.AddNew(L"shell:ControlPanelFolder");
        state.tabState.RemoveRange(1,4);
        Require(BeginHistoryRestore(),"batch restore not accepted");
        ContinueHistoryRestore();
        Require(state.pendingTabs && state.pendingTabs->Paths()[1]==L"shell:RecycleBinFolder","batch order changed");
        Require(CompletePendingTabChange(),"first history commit failed");
        ContinueHistoryRestore();
        Require(state.pendingTabs && state.pendingTabs->Paths().back()==L"shell:NetworkPlacesFolder","second history item lost");
        // Navigation/availability rejection discards only the uncommitted proposal.
        state.pendingTabs.reset(); state.pendingAvailability=false; state.availability.clear();
        ContinueHistoryRestore();
        Require(state.pendingTabs && state.pendingTabs->Paths().back()==L"shell:ControlPanelFolder","failure stopped remaining history");
        Require(CompletePendingTabChange(),"last history commit failed");
        ContinueHistoryRestore();
        Require(state.pendingTabs && state.pendingTabs->ActiveIndex()==1,"first successful batch tab not selected");
        CompletePendingTabChange();
        Require(state.tabState.Paths().size()==3 && state.tabState.ClosedPaths()==std::vector<std::wstring>{L"shell:NetworkPlacesFolder"},"partial restore consumed failed history");
        Require(BeginHistoryRestore(0),"retry of failed item unavailable"); ContinueHistoryRestore();
        native_tabbar::TabState explicitSelection=state.tabState; explicitSelection.SetActiveIndex(0);
        Require(BeginTabChange(explicitSelection,true) && !state.historyRestore.active,"explicit user selection did not cancel batch");
        g_state=nullptr;
    }
    const std::wstring desktop=native_tabbar::UserDataDirectory()+L"\\shared-desktop";
    CreateDirectoryW(desktop.c_str(),nullptr);
    const std::wstring shortcut=desktop+L"\\folder.lnk";
    Require(CreateShellShortcut(LR"(C:\Windows)",shortcut),"shared desktop shortcut fixture");
    Require(native_tabbar::DesktopDirectoryTarget(LR"(C:\Windows)",desktop),"desktop shortcut not matched");
    Require(!native_tabbar::DesktopDirectoryTarget(desktop,desktop),"desktop root absorbed");
    Require(native_tabbar::DesktopDirectoryTarget(desktop+L"\\child",desktop),"desktop child rejected");
    DeleteFileW(shortcut.c_str()); RemoveDirectoryW(desktop.c_str());
    wchar_t profile[MAX_PATH]{};
    Require(SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, profile)),
        "profile folder lookup failed");
    Require(native_tabbar::DesktopAbsorptionTarget(profile),
        "desktop user folder with a filesystem parsing path was rejected");
    wchar_t common[MAX_PATH]{};
    if(SUCCEEDED(SHGetFolderPathW(nullptr,CSIDL_COMMON_DESKTOPDIRECTORY,nullptr,SHGFP_TYPE_CURRENT,common))) {
        native_tabbar::ShellExplorer shell;
        int eligible=0; ULONGLONG deadline=GetTickCount64()+6000;
        while(eligible==0 && GetTickCount64()<deadline) { eligible=shell.CheckDesktopTarget(host,std::wstring(common)+L"\\review-child"); Sleep(5); }
        Require(eligible==1,"common desktop was not included by worker");
    }
    DestroyWindow(bar); DestroyWindow(candidate); DestroyWindow(host);
    if(registered) UnregisterClassW(wc.lpszClassName,wc.hInstance);
    OleUninitialize();
}

struct ReviewWindows {
    std::vector<HWND> windows;
    ~ReviewWindows() {
        g_state = nullptr;
        for (HWND window : windows) if (IsWindow(window)) DestroyWindow(window);
    }
    HWND Add(const wchar_t* className = L"STATIC", HWND owner = nullptr) {
        HWND window = CreateWindowExW(0, className, L"review regression", WS_POPUP,
            100, 200, 800, 600, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
        Require(window != nullptr, "review window creation");
        windows.push_back(window);
        return window;
    }
};

void RunDesktopOriginForegroundTests() {
    WNDCLASSW type{};
    type.lpfnWndProc = DefWindowProcW;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"CabinetWClass";
    const ATOM registered = RegisterClassW(&type);
    struct Unregister {
        ATOM registered; HINSTANCE instance;
        ~Unregister() { if (registered) UnregisterClassW(L"CabinetWClass", instance); }
    } unregister{registered, type.hInstance};
    ReviewWindows windows;
    const HWND host = windows.Add(L"CabinetWClass");
    const HWND candidate = windows.Add(L"CabinetWClass");
    const HWND desktop = windows.Add(L"SysListView32");
    const HWND other = windows.Add();
    State state; g_state = &state;
    struct Restore { ~Restore() { RestoreAllDesktopCandidates(); g_state = nullptr; } } restore;
    state.explorer = state.normalExplorer = host;
    state.initialHostDiscovery = false;
    state.tabState.AddNew(L"C:\\Windows");
    state.shellExplorer.SetTestLocation(host, L"C:\\Windows");
    state.shellExplorer.SetTestLocation(candidate, L"shell:MyComputerFolder");
    const auto foreground = [](HWND window) {
        WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    };
    const auto create = [&]() {
        WinEventProc(nullptr, EVENT_OBJECT_CREATE, candidate, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    };
    const auto resetCandidate = [&]() {
        RestoreAllDesktopCandidates();
        state.desktopCandidate = nullptr;
        state.desktopLaunchTokenUntil = 0;
        state.newExplorerWindows.clear();
        state.shownOutsideDesktopLaunch.clear();
        state.desktopLaunchNewTab = false;
    };
    // Run dismissal can briefly activate Static and the desktop before CREATE or FOREGROUND.
    overrideLastInput = true;
    for (bool foregroundFirst : {false, true}) {
        resetCandidate();
        state.runDialogForeground = true;
        foreground(windows.Add(L"Static"));
        foreground(desktop);
        ++testLastInputTime; // An incidental input between the desktop and the Explorer frame.
        if (foregroundFirst) foreground(candidate);
        create();
        if (!foregroundFirst) foreground(candidate);
        Require(!state.desktopCandidate && !state.desktopLaunchTokenUntil,
            "passive desktop activation after Run captured an external Explorer");
    }
    KBDLLHOOKSTRUCT enter{};
    enter.vkCode = VK_RETURN;
    fakeForeground = desktop;
    DesktopEnterProc(HC_ACTION, WM_KEYUP, reinterpret_cast<LPARAM>(&enter));
    Require(!IsDesktopLaunchForeground(desktop), "releasing Run's Enter key armed a desktop launch");
    DesktopEnterProc(HC_ACTION, WM_KEYDOWN, reinterpret_cast<LPARAM>(&enter));
    fakeForeground = nullptr;
    Require(IsDesktopLaunchForeground(desktop) && state.desktopLaunchTokenUntil,
        "explicit desktop Enter after Run was ignored");
    overrideLastInput = false;
    resetCandidate();
    // Explicit independent launches must survive either Explorer event order.
    for (const wchar_t* originClass : {L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"CabinetWClass"}) {
        WNDCLASSW originType{};
        originType.lpfnWndProc = DefWindowProcW;
        originType.hInstance = GetModuleHandleW(nullptr);
        originType.lpszClassName = originClass;
        const ATOM originRegistered = RegisterClassW(&originType);
        const HWND origin = windows.Add(originClass);
        for (bool foregroundFirst : {false, true}) {
            resetCandidate();
            ShowWindow(candidate, SW_HIDE);
            state.lastForeground = origin;
            if (foregroundFirst) foreground(candidate);
            create();
            ShowWindow(candidate, SW_SHOWNOACTIVATE);
            WinEventProc(nullptr, EVENT_OBJECT_SHOW, candidate, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            if (!foregroundFirst) foreground(candidate);
            ProcessPendingAbsorption();
            Require(!state.desktopCandidate && state.desktopCandidates.empty() && !state.pendingSource &&
                state.parkedCandidates.empty() && IsWindowVisible(candidate) &&
                state.tabState.Paths() == std::vector<std::wstring>{L"C:\\Windows"},
                "taskbar or Explorer new window was automatically absorbed");
            // Later desktop focus must not recapture an already independent window.
            state.lastForeground = desktop;
            foreground(candidate);
            Require(!state.desktopCandidate, "independent window recaptured on later foreground");
        }
        DestroyWindow(origin);
        if (originRegistered) UnregisterClassW(originClass, GetModuleHandleW(nullptr));
    }
    resetCandidate();
    ShowWindow(candidate, SW_HIDE);
    // Switching to another app is not evidence that it will launch a desktop item.
    state.lastForeground = desktop;
    foreground(other);
    create();
    RECT position{}; GetWindowRect(candidate, &position);
    Require(!state.desktopCandidate && state.parkedCandidates.empty() && position.left == 100,
        "desktop -> other app -> new Explorer was parked as a desktop launch");
    resetCandidate();
    // A later app switch must also revoke an already armed origin token.
    state.lastForeground = desktop;
    foreground(host);
    foreground(other);
    create();
    Require(!state.desktopCandidate, "other app inherited an earlier desktop origin token");
    resetCandidate();
    // Observed: an active desktop launch crosses this Shell foreground window
    // just before the next Explorer CREATE (well before the token expires).
    WNDCLASSW shellType{};
    shellType.lpfnWndProc = DefWindowProcW;
    shellType.hInstance = GetModuleHandleW(nullptr);
    shellType.lpszClassName = L"ApplicationManager_DesktopShellWindow";
    const ATOM shellRegistered = RegisterClassW(&shellType);
    const HWND shellTransition = windows.Add(shellType.lpszClassName);
    state.lastForeground = desktop;
    foreground(host);
    foreground(shellTransition);
    create();
    Require(state.desktopCandidate == candidate, "Shell foreground transition cancelled desktop launch");
    resetCandidate();
    state.lastForeground = other;
    foreground(shellTransition);
    create();
    Require(!state.desktopCandidate, "Shell foreground transition invented desktop origin");
    state.lastForeground = desktop;
    foreground(host);
    foreground(shellTransition);
    foreground(other);
    create();
    Require(!state.desktopCandidate, "other app inherited desktop origin across Shell transition");
    DestroyWindow(shellTransition);
    if (shellRegistered) UnregisterClassW(shellType.lpszClassName, shellType.hInstance);
    resetCandidate();
    // Observed: desktop click -> ShellTabWindowClass -> hidden Explorer
    // FOREGROUND -> SHOW, before CREATE. Preserve only the existing token.
    shellType.lpszClassName = L"ShellTabWindowClass";
    const ATOM tabRegistered = RegisterClassW(&shellType);
    const HWND tabTransition = windows.Add(shellType.lpszClassName);
    ShowWindow(candidate, SW_HIDE);
    Require(!IsWindowVisible(candidate), "Shell tab foreground fixture must be hidden");
    state.lastForeground = desktop;
    state.desktopLaunchTokenUntil = GetTickCount64() + 5000;
    state.desktopReuseTokenUntil = state.desktopLaunchTokenUntil;
    const ULONGLONG originalToken = state.desktopLaunchTokenUntil;
    foreground(tabTransition);
    Require(state.desktopLaunchTokenUntil == originalToken && state.desktopReuseTokenUntil == originalToken,
        "Shell tab transition cancelled or extended desktop launch token");
    foreground(candidate);
    Require(state.desktopCandidate == candidate, "Shell tab transition lost hidden desktop Explorer");
    resetCandidate();
    state.desktopReuseTokenUntil = 0;
    state.lastForeground = desktop;
    foreground(tabTransition);
    foreground(candidate);
    Require(!state.desktopCandidate && !state.desktopLaunchTokenUntil && !state.desktopReuseTokenUntil,
        "Shell tab transition invented desktop origin without a click token");
    resetCandidate();
    state.desktopLaunchTokenUntil = GetTickCount64() + 5000;
    foreground(tabTransition);
    foreground(other);
    create();
    Require(!state.desktopCandidate, "other app inherited desktop origin across Shell tab transition");
    DestroyWindow(tabTransition);
    if (tabRegistered) UnregisterClassW(shellType.lpszClassName, shellType.hInstance);
    resetCandidate();
    // A separate Explorer already shown without desktop origin must not be
    // captured by a later desktop launch while its 16-second age is still fresh.
    state.lastForeground = other;
    foreground(candidate);
    create();
    ShowWindow(candidate, SW_SHOWNOACTIVATE);
    WinEventProc(nullptr, EVENT_OBJECT_SHOW, candidate, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    state.lastForeground = desktop;
    foreground(host);
    foreground(candidate);
    Require(!state.desktopCandidate, "already shown non-desktop Explorer inherited a later launch");
    resetCandidate();
    // Repeated minimize/reopen must not wait for the previous five-second query.
    for (int repeat = 0; repeat < 2; ++repeat) {
        ShowWindow(host, SW_MAXIMIZE);
        ShowWindow(host, SW_MINIMIZE);
        WinEventProc(nullptr, EVENT_OBJECT_LOCATIONCHANGE, host, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        ShowWindow(host, SW_RESTORE);
        state.lastForeground = desktop;
        const ULONGLONG previousStarted = state.desktopLaunchStarted;
        foreground(host);
        Require(state.desktopMaximizeRestore.host == host && state.desktopMaximizeRestore.armedAt,
            "repeated desktop restore was blocked by the previous location query");
        Require(state.desktopLaunchNewTab && (!repeat || state.desktopLaunchStarted == previousStarted),
            "repeated maximize restore restarted the pending desktop location query");
        state.desktopMaximizeRestore = {};
    }
    resetCandidate();
    // CREATE can precede FOREGROUND; keep the candidate even when another app gains focus.
    state.lastForeground = desktop;
    create();
    Require(state.desktopCandidate == candidate, "direct desktop CREATE was not captured");
    foreground(other);
    Require(state.desktopCandidate == candidate && CheckDesktopCandidateTarget(candidate, L"shell:MyComputerFolder") == 1,
        "focus change discarded a captured desktop candidate");
    resetCandidate();
    // FOREGROUND can arrive before CREATE; retain the bounded Explorer transition token.
    ShowWindow(candidate, SW_HIDE);
    Require(!IsWindowVisible(candidate), "hidden foreground fixture must be hidden");
    state.lastForeground = desktop;
    foreground(candidate);
    RECT beforeShow{}; GetWindowRect(candidate, &beforeShow);
    Require(state.desktopCandidate == candidate && beforeShow.left == kHiddenWindowCoordinate,
        "hidden desktop Explorer was not parked before delayed CREATE/SHOW");
    create();
    Require(state.desktopCandidate == candidate, "desktop Explorer transition lost its delayed CREATE");
    resetCandidate();
    state.lastForeground = desktop;
    foreground(host);
    Require(state.desktopLaunchNewTab && state.desktopReuseOriginalLocation == L"C:\\Windows",
        "desktop navigation reusing the current host was not armed");
    resetCandidate();
    // The observed desktop burst outlived its token without another foreground
    // notification. A fresh desktop click must admit the next launch.
    WNDCLASSW desktopType{};
    desktopType.lpfnWndProc = DefWindowProcW;
    desktopType.hInstance = GetModuleHandleW(nullptr);
    desktopType.lpszClassName = L"Progman";
    const ATOM desktopRegistered = RegisterClassW(&desktopType);
    const HWND desktopRoot = windows.Add(L"Progman");
    const HWND desktopChild = CreateWindowExW(0, L"STATIC", L"", WS_CHILD,
        0, 0, 20, 20, desktopRoot, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(desktopChild != nullptr, "desktop input child fixture");
    state.lastForeground = host;
    state.desktopLaunchTokenUntil = GetTickCount64() - 1;
    create();
    Require(!state.desktopCandidate, "expired token unexpectedly accepted a launch");
    Require(!RecordDesktopMouseDown(other) && !RecordDesktopMouseDown(desktop),
        "ordinary window/list view click was treated as desktop input");
    Require(RecordDesktopMouseDown(desktopChild), "desktop input was not recorded");
    create();
    Require(state.desktopCandidate == candidate, "desktop click without foreground change was dropped");
    resetCandidate();
    Require(RecordDesktopMouseDown(desktopChild), "second desktop input was not recorded");
    foreground(other);
    create();
    Require(!state.desktopCandidate, "other app inherited desktop mouse input");
    DestroyWindow(desktopRoot);
    if (desktopRegistered) UnregisterClassW(L"Progman", GetModuleHandleW(nullptr));
    resetCandidate();
    const HWND pending = windows.Add(L"CabinetWClass");
    const HWND third = windows.Add(L"CabinetWClass");
    const HWND fourth = windows.Add(L"CabinetWClass");
    state.pendingSource = pending;
    state.lastForeground = desktop;
    create();
    Require(state.desktopCandidate == candidate, "pending absorption dropped later CREATE");
    const ULONGLONG captured = state.desktopCandidateStarted;
    WinEventProc(nullptr, EVENT_OBJECT_CREATE, third, OBJID_CLIENT, CHILDID_SELF, 0, 0);
    WinEventProc(nullptr, EVENT_OBJECT_CREATE, third, OBJID_WINDOW, 1, 0, 0);
    Require(!state.newExplorerWindows.count(third) && state.desktopCandidates.empty(),
        "child CREATE registered an Explorer desktop launch");
    WinEventProc(nullptr, EVENT_OBJECT_CREATE, third, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    WinEventProc(nullptr, EVENT_OBJECT_SHOW, candidate, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    foreground(pending);
    Require(state.desktopCandidate == candidate && state.desktopCandidateStarted == captured &&
        state.desktopCandidates.size() == 1 && state.desktopCandidates.front().first == third,
        "repeated events replaced/reordered a pending desktop launch");
    WinEventProc(nullptr, EVENT_OBJECT_CREATE, fourth, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Require(state.desktopCandidates.size() == 2, "third desktop launch was overwritten");
    WinEventProc(nullptr, EVENT_OBJECT_DESTROY, third, OBJID_CLIENT, CHILDID_SELF, 0, 0);
    WinEventProc(nullptr, EVENT_OBJECT_DESTROY, third, OBJID_WINDOW, 1, 0, 0);
    Require(state.newExplorerWindows.count(third) && state.desktopCandidates.size() == 2 &&
        state.desktopCandidates.front().first == third, "child DESTROY discarded the queued Explorer");
    WinEventProc(nullptr, EVENT_OBJECT_DESTROY, third, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Require(state.desktopCandidates.size() == 1 && state.desktopCandidates.front().first == fourth,
        "destroyed queued candidate was retained");
    RestoreDesktopCandidate(candidate);
    state.desktopCandidate = nullptr;
    state.pendingSource = nullptr;
    state.pendingTabs = std::make_unique<native_tabbar::TabState>(state.tabState);
    state.desktopLaunchTokenUntil = 0;
    ProcessPendingAbsorption();
    Require(state.desktopCandidate == fourth && state.desktopCandidates.empty(),
        "queued launch was lost when the earlier launch token was consumed");
    state.pendingTabs.reset();
    state.desktopCandidateStarted = GetTickCount64() - 17000;
    ProcessPendingAbsorption();
    RECT restored{}; GetWindowRect(fourth, &restored);
    Require(!state.desktopCandidate && restored.left == 100 && restored.top == 200,
        "expired queued candidate was not restored");
    Require(!IsWindowVisible(fourth), "expired unshown Explorer was made visible and became ineligible for later desktop reuse");
    // The earlier DESTROY was an injected event, so use a fresh live window for shutdown.
    const HWND shutdownQueued = windows.Add(L"CabinetWClass");
    QueueDesktopCandidate(candidate);
    QueueDesktopCandidate(shutdownQueued);
    RestoreAllDesktopCandidates();
    RECT firstPosition{}, queuedPosition{};
    GetWindowRect(candidate, &firstPosition); GetWindowRect(shutdownQueued, &queuedPosition);
    Require(state.desktopCandidates.empty() && firstPosition.left == 100 && queuedPosition.left == 100,
        "shutdown restoration stranded a queued desktop window");
    state.desktopCandidate = nullptr;
    QueueDesktopCandidate(candidate);
    QueueDesktopCandidate(fourth);
    RestoreDesktopCandidate(candidate);
    state.desktopCandidate = nullptr;
    state.controlPanelExplorer = fourth;
    state.pendingTabs = std::make_unique<native_tabbar::TabState>(state.tabState);
    ProcessPendingAbsorption();
    Require(!state.desktopCandidate && state.desktopCandidates.empty() &&
        state.parkedCandidates.count(fourth) == 0, "queued internal host remained an absorption source");
    state.pendingTabs.reset();
    state.controlPanelExplorer = nullptr;
    resetCandidate();
    state.shellExplorer.SetTestLocation(candidate, L"");
    state.shellExplorer.SetTestLocation(fourth, L"shell:ControlPanelFolder");
    QueueDesktopCandidate(candidate);
    QueueDesktopCandidate(fourth);
    // Distinguish deadlines even when both launches share a clock tick.
    state.desktopCandidateStarted -= 1000;
    const ULONGLONG slowStarted = state.desktopCandidateStarted;
    const ULONGLONG laterStarted = state.desktopCandidates.front().second;
    {
        AllocationFailure fail;
        RotateDesktopCandidate();
    }
    Require(state.desktopCandidate == candidate && state.desktopCandidateStarted == slowStarted &&
        state.desktopCandidates.size() == 1 && state.desktopCandidates.front().first == fourth &&
        state.desktopCandidates.front().second == laterStarted,
        "failed rotation changed desktop candidates or their deadlines");
    ProcessPendingAbsorption();
    Require(state.desktopCandidate == fourth && state.desktopCandidateStarted == laterStarted &&
        state.desktopCandidates.size() == 1 && state.desktopCandidates.front().first == candidate &&
        state.desktopCandidates.front().second == slowStarted,
        "unregistered Explorer blocked a later desktop launch or reset its deadline");
}

static bool WaitReviewMessage(HWND window, UINT ready, DWORD timeout = 6000) {
    const ULONGLONG deadline = GetTickCount64() + timeout;
    MSG message{};
    while (GetTickCount64() < deadline) {
        if (PeekMessageW(&message, window, ready, ready, PM_REMOVE)) return true;
        Sleep(1);
    }
    return false;
}

void RunLocationCapacityTests() {
    ReviewWindows windows;
    HWND notify = windows.Add();
    native_tabbar::ShellExplorer shell;
    const UINT ready = WM_APP + 121;
    shell.SetQueryNotification(notify, ready);
    std::wstring location;
    for (int i = 0; i < 8; ++i) {
        HWND candidate = windows.Add();
        shell.GetLocation(candidate, location); // Never poll these candidates again.
    }
    for (int i = 0; i < 8; ++i) Require(WaitReviewMessage(notify, ready), "candidate query did not finish");
    HWND ninth = windows.Add();
    const ULONGLONG deadline = GetTickCount64() + 6000;
    bool completed = false;
    MSG message{};
    while (GetTickCount64() < deadline) {
        shell.GetLocation(ninth, location);
        if (PeekMessageW(&message, notify, ready, ready, PM_REMOVE)) { completed = true; break; }
        Sleep(1);
    }
    Require(completed, "unconsumed completed candidates exhausted all location slots");
    shell.SetTestLocation(ninth, L"C:\\retained");
    Require(shell.GetLocation(ninth, location) && location == L"C:\\retained", "current location cache was not preserved");
}

void RunMetadataNotificationTests() {
    ReviewWindows windows;
    HWND notify = windows.Add();
    const UINT ready = WM_APP + 122;
    native_tabbar::BackgroundWorker worker;
    auto startup = LoadTestStartupState(notify, ready, worker);
    Require(WaitReviewMessage(notify, ready), "restore completion notification missing");
    Require(startup.ready(),
        "restore notification preceded publication");
    Require(startup.take().has_value(), "startup worker did not publish a result");
    for (int iteration = 0; iteration < 8; ++iteration) {
        native_tabbar::ShellExplorer shell;
        shell.SetQueryNotification(notify, ready);
        Require(shell.GetIconResource(L"folder").empty(), "new icon request was not asynchronous");
        Require(WaitReviewMessage(notify, ready), "icon completion notification missing");
        Require(!shell.GetIconResource(L"folder").empty(), "icon notification preceded publication");
        MSG message{};
        while (PeekMessageW(&message, notify, ready, ready, PM_REMOVE)) {}
    }
}

void RunFontBoundsTests() {
    ReviewWindows cleanup;
    State state;
    g_state = &state;
    for (int dpi : {96, 144, 192}) {
        state.settings.fontSize = 11.5;
        Require(LayoutTabs(800 * dpi / 96, 5, dpi).rowHeight == ScaleForDpi(36, dpi),
            "default font changed the existing row height");
        for (double size : {8.0, 24.0, 32.0}) {
            state.settings.fontSize = size;
            LOGFONTW requested = TabFont(dpi);
            HFONT font = CreateFontIndirectW(&requested);
            HDC dc = GetDC(nullptr);
            HGDIOBJ old = SelectObject(dc, font);
            TEXTMETRICW metrics{};
            const bool measured = GetTextMetricsW(dc, &metrics) != FALSE;
            SelectObject(dc, old); DeleteObject(font); ReleaseDC(nullptr, dc);
            Require(measured, "font measurement failed");
            const auto layout = LayoutTabs(800 * dpi / 96, 5, dpi);
            for (size_t i = 0; i < layout.rects.size(); ++i) {
                const RECT& rect = layout.rects[i];
                Require(rect.bottom - rect.top >= metrics.tmHeight, "configured font exceeds the text rectangle");
                Require(HitTestTab(layout, POINT{rect.left + 1, rect.bottom - 1}) == i, "grown row hit test changed");
            }
            const RECT plus = AddButtonRect(800 * dpi / 96, 5, dpi);
            Require(plus.top == layout.rects.back().top, "plus no longer follows the last row");
            Require(TabBarHeightFor(800 * dpi / 96, 5, dpi) >= layout.rects.back().bottom, "bar clips the final row");
        }
    }
    state.settings.fontSize = 11.5;
    Require(TabRowHeight(96) == 36, "restoring default font did not shrink the row");
    struct ResetState { ~ResetState() { g_state = nullptr; } } reset;
    for (const auto& name : {std::wstring(L"PC"), std::wstring(L"新しいフォルダー"),
        std::wstring(L"新しいフォルダー (2)"), std::wstring(30, L'長'), std::wstring(31, L'長')})
        state.tabState.AddObservedLocation(L"C:\\" + name);
    state.tabState.AddObservedLocation(L"C:\\alpha\\same");
    state.tabState.AddObservedLocation(L"C:\\beta\\same");
    const std::wstring duplicateLongName(31, L'複');
    state.tabState.AddObservedLocation(L"C:\\" + duplicateLongName);
    state.tabState.AddObservedLocation(L"C:\\" + duplicateLongName);
    const auto paths = state.tabState.Paths();
    for (int dpi : {96, 144, 192}) {
        for (double size : {8.0, 11.5, 24.0, 32.0}) {
            state.settings.fontSize = size;
            state.settings.bold = size == 24.0;
            state.settings.italic = size == 32.0;
            const auto wide = LayoutTabs(ScaleForDpi(4000, dpi), paths.size(), dpi);
            Require(wide.titles[2].View() == L"新しいフォルダー (2)" && wide.titles[3].View().size() == 30,
                "short title or numeric suffix was shortened");
            Require(wide.titles[4].View().size() == 30 && wide.titles[4].View().substr(10, 3) == L"...",
                "long title middle abbreviation changed");
            Require(wide.rects[0].right - wide.rects[0].left < wide.rects[2].right - wide.rects[2].left,
                "tab widths do not follow title lengths");
            LOGFONTW requested = TabFont(dpi);
            HDC dc = GetDC(nullptr); HFONT font = CreateFontIndirectW(&requested);
            HGDIOBJ old = SelectObject(dc, font);
            bool fits = true;
            for (size_t i = 0; i < paths.size(); ++i) {
                SIZE extent{};
                fits = GetTextExtentPoint32W(dc, wide.titles[i].View().data(), static_cast<int>(wide.titles[i].View().size()), &extent) &&
                    extent.cx <= wide.rects[i].right - wide.rects[i].left - ScaleForDpi(52, dpi) && fits;
            }
            SelectObject(dc, old); DeleteObject(font); ReleaseDC(nullptr, dc);
            Require(fits, "title unnecessarily clipped despite sufficient window width");
            const int width = ScaleForDpi(800, dpi);
            const auto wrapped = LayoutTabs(width, paths.size(), dpi);
            for (size_t i = 0; i < paths.size(); ++i) {
                const RECT& r = wrapped.rects[i];
                Require(r.right <= TabLimit(width, dpi) && HitTestTab(wrapped, POINT{r.left + 1, r.top + 1}) == i,
                    "variable width hit test or reserved region mismatch");
                const RECT close = TabCloseRect(r, dpi);
                Require(close.right == r.right, "variable width close button moved outside tab");
                if (i && r.top == wrapped.rects[i - 1].top)
                    Require(r.left > wrapped.rects[i - 1].right, "variable tabs overlap");
            }
            const RECT plus = AddButtonRect(width, paths.size(), dpi);
            Require(plus.left > wrapped.rects.back().right && plus.top == wrapped.rects.back().top,
                "plus does not follow final variable width tab");
        }
    }
    state.settings.fontSize = 11.5; state.settings.bold = false; state.settings.italic = false;
    const auto before = LayoutTabs(4000, paths.size(), 96);
    state.tabState.UpdateActiveLocation(L"C:\\A much longer observed folder name");
    const auto after = LayoutTabs(4000, paths.size(), 96);
    Require(!SameTitles(before.titles, after.titles), "title update did not invalidate layout cache");
}

void RunAdoptionHistoryTests() {
    const std::wstring original = L"shell:MyComputerFolder";
    const std::wstring destination = L"C:\\" + std::wstring(200, L'D');
    for (int failure = 0; ; ++failure) {
        native_tabbar::TabState tabs;
        tabs.AddObservedLocation(original);
        bool updated;
        {
            AllocationFailure inject(failure);
            updated = tabs.UpdateObservedLocation(destination, true);
        }
        if (!updated) {
            Require(tabs.Paths().front() == original && tabs.ClosedPaths().empty(),
                "failed location update changed the tab or its history");
            continue;
        }
        Require(tabs.Paths().front() == destination && tabs.ClosedPaths().size() == 1 &&
            tabs.ClosedPaths().front() == original, "location update did not preserve previous path");
        break;
    }
    Require(SUCCEEDED(OleInitialize(nullptr)), "adoption OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    HWND host = windows.Add(wc.lpszClassName);
    HWND candidate = windows.Add(wc.lpszClassName);
    HWND bar = windows.Add(L"STATIC", host);
    const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    // Category navigation reports \2\..., whereas the all-items view reports \0\....
    // Both must retain and navigate the classic host, never the modern browser.
    for (const wchar_t* category : {L"0", L"2"}) {
        State state; g_state = &state;
        struct ResetState { ~ResetState() { g_state = nullptr; } } reset;
        const std::wstring path = std::wstring(L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\") +
            category + L"\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
        state.explorer = state.normalExplorer = host;
        state.controlPanelExplorer = candidate; state.tabBar = bar;
        state.tabState.AddObservedLocation(path);
        ReleaseUnusedControlPanelHost();
        MSG close{};
        Require(state.controlPanelExplorer == candidate &&
            !PeekMessageW(&close, candidate, WM_CLOSE, WM_CLOSE, PM_REMOVE),
            "category applet released its retained classic host");
        state.shellExplorer.SetTestOperation(0, candidate, L"1" + path, true);
        Require(NavigateTabLocation(path) && state.pendingHostSwitch == candidate &&
            state.explorer == host && state.navigationTarget == path,
            "category applet navigation targeted the modern browser");
    }
    for (bool requested : {false, true}) {
        State state; g_state = &state;
        state.explorer = state.normalExplorer = host; state.tabBar = bar;
        state.tabState.AddNew(root);
        state.shellExplorer.SetTestLocation(host, root);
        state.shellExplorer.SetTestLocation(candidate, power);
        *state.newExplorerWindows.GetOrAdd(candidate) = GetTickCount64();
        if (requested) { Require(state.openingControlPanel.Assign(power), "location fixture allocation"); state.openingControlPanelStarted = GetTickCount64(); }
        Require(TryAbsorbControlPanelExplorer(candidate), "Control Panel host adoption failed");
        Require(state.tabState.Paths().size() == 1 && state.tabState.Paths()[0] == power, "adoption changed tab count or location");
        Require(state.tabState.ClosedPaths().size() == (requested ? 0 : 1), "adoption history does not distinguish user navigation from requested restore");
        if (!requested) {
            Require(state.tabState.ClosedPaths()[0] == root, "adoption remembered the wrong source");
            Require(!state.tabState.UpdateActiveLocation(power, true) && state.tabState.ClosedPaths().size() == 1,
                "same location observation duplicated history");
        }
        g_state = nullptr;
    }
    {
        State state; g_state = &state;
        state.explorer = state.normalExplorer = host; state.tabBar = bar;
        state.tabState.AddNew(root);
        state.shellExplorer.SetTestLocation(host, root);
        state.shellExplorer.SetTestLocation(candidate, root);
        *state.newExplorerWindows.GetOrAdd(candidate) = GetTickCount64();
        Require(!TryAbsorbControlPanelExplorer(candidate), "unrequested Control Panel root replaced the active host");
        Require(state.openingControlPanel.Assign(root), "location fixture allocation"); state.openingControlPanelStarted = GetTickCount64();
        Require(TryAbsorbControlPanelExplorer(candidate) && state.controlPanelExplorer == candidate &&
            state.openingControlPanel.empty() && state.tabState.Paths().size() == 1 && !state.tabState.HasClosedTabs(),
            "requested Control Panel root launch was not adopted without adding a tab or history");
        g_state = nullptr;
    }
    // Reopening a classic frame must seed its actual Back destination before
    // restoring the logical tab, without committing the intermediate location.
    for (const auto& pair : {std::make_pair(power, root), std::make_pair(root, power)}) {
        State state; g_state = &state;
        state.explorer = state.normalExplorer = host; state.tabBar = bar;
        state.tabState.AddObservedLocation(pair.first);
        state.restoringHost = true;
        Require(state.controlPanelBackTarget.Assign(pair.first), "location fixture allocation");
        Require(state.controlPanelBackLocation.Assign(pair.second), "location fixture allocation");
        state.shellExplorer.SetTestLocation(host, L"C:\\Windows");
        state.shellExplorer.SetTestLocation(candidate, pair.second);
        acceptTestLaunch = true;
        const bool launched = NavigateTabLocation(pair.first);
        Require(!state.hostLaunches.empty() && state.hostLaunches.back().worker.ready(5000), "restore launch timeout");
        acceptTestLaunch = false;
        Require(launched && state.openingControlPanel == pair.second &&
            state.controlPanelRestoreTarget == pair.first && state.navigationTarget == pair.first,
            "reopen did not seed the recorded Back destination");
        const int launchCount = launches;
        Require(NavigateTabLocation(pair.first) && launches == launchCount,
            "restore retry launched a duplicate classic frame");
        const auto paths = state.tabState.Paths();
        state.shellExplorer.SetTestOperation(0, candidate, L"1" + pair.first, true);
        Require(TryAbsorbControlPanelExplorer(candidate) && state.explorer == host &&
            state.pendingHostSwitch == candidate && state.navigationTarget == pair.first &&
            state.controlPanelRestoreTarget.empty() && state.tabState.Paths() == paths &&
            !state.tabState.HasClosedTabs(),
            "Back seed was revealed or committed instead of navigating to the saved tab");
        Require(state.controlPanelRestoreTarget.Assign(pair.first), "location fixture allocation");
        CancelHostLaunches();
        Require(state.controlPanelRestoreTarget.empty(), "cancel retained the two-step restore target");
        g_state = nullptr;
    }
    for (const std::wstring& dropped : {root, std::wstring(L"::{5399E694-6CE5-4D6C-8FCE-1D8870FDCBA0}")}) {
        State state; g_state = &state;
        state.explorer = state.normalExplorer = host; state.tabBar = bar;
        state.tabState.AddNew(L"shell:MyComputerFolder");
        state.shellExplorer.SetTestLocation(host, L"shell:MyComputerFolder");
        DWORD effect = DROPEFFECT_NONE;
        const int before = launches;
        Require(HandleDroppedFiles(bar, {dropped}, true, 0, {}, DROPEFFECT_LINK, &effect) &&
            effect == DROPEFFECT_LINK && state.pendingAvailability && state.pendingTabs,
            "Control Panel folder drop did not enter the tab navigation transaction");
        PollExplorer();
        // The first poll may already have consumed a fast launch result.
        if (!state.hostLaunches.empty()) {
            Require(state.hostLaunches.back().worker.ready(5000), "host launch timeout");
            PollPendingNavigation();
        }
        Require(launches == before + 1 && lastLaunchShow == SW_HIDE &&
            lastLaunchArguments == LR"(/n,"shell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\0")",
            "Control Panel drop without a cached host launched the wrong Explorer frame");
        Require(state.tabState.Paths().size() == 1 && !state.pendingTabs && state.openingControlPanel.empty(),
            "failed Control Panel drop launch committed a tab or retained its launch request");
        g_state = nullptr;
    }
}

void RunIconEvictionTests() {
    ReviewWindows windows;
    HWND bar = windows.Add();
    State state; g_state = &state; state.tabBar = bar;
    const ULONGLONG deadline = GetTickCount64() + 6000;
    HICON first = nullptr;
    while (!(first = TabIcon(L"C:\\Windows")) && GetTickCount64() < deadline) Sleep(5);
    Require(first != nullptr, "eviction icon fixture failed");
    const std::wstring resource(state.tabIcons.find(L"C:\\Windows")->resource.View());
    // Make one entry strictly older; all other handles must survive the 257th icon.
    state.tabIcons.find(L"C:\\Windows")->completed = GetTickCount64() - 1000;
    HICON retained = nullptr;
    for (int i = 0; i < 256; ++i) {
        const std::wstring path = L"C:\\review-icon-" + std::to_wstring(i);
        state.shellExplorer.SetTestIconResource(path, resource, GetTickCount64());
        HICON icon = TabIcon(path);
        Require(icon != nullptr, "seeded icon failed");
        if (i == 0) retained = icon;
    }
    Require(state.tabIcons.size() == 256,
        "icon caches exceeded their bound or were cleared wholesale");
    Require(state.tabIcons.find(L"C:\\Windows") == 0, "oldest icon not evicted");
    Require(state.tabIcons.find(L"C:\\review-icon-0")->icon == retained, "unrelated icon handle was replaced");
}


void RunOperationLifetimeTests() {
    ReviewWindows windows;
    native_tabbar::ShellExplorer shell;
    HWND host = windows.Add();
    shell.SetTestOperation(0, host, L"0shell:MyComputerFolder", false);
    Require(shell.NavigationFailed(host, L"shell:MyComputerFolder", true), "navigation failure lost");
    Require(shell.TestOperationCount() == 0, "consumed navigation retained");
    for (int i = 0; i < 8; ++i) shell.SetTestOperation(3, windows.Add(), L"old", true, L"available");
    Require(shell.CheckAvailability(host, LR"(C:\Windows)") == 0, "abandoned read results exhausted capacity");
    Require(shell.TestOperationCount() == 8, "operation capacity changed");
    native_tabbar::ShellExplorer retained;
    for (int i = 0; i < 8; ++i) retained.SetTestOperation(0, windows.Add(), L"0target", false);
    Require(retained.CheckAvailability(host, LR"(C:\Windows)") == -1 && retained.TestOperationCount() == 8,
        "capacity pressure discarded unconsumed navigation results");
    native_tabbar::ShellExplorer selection;
    const std::vector<std::wstring> items{L"one"};
    selection.SetTestOperation(2, host, std::wstring(L"one\0", 4), false);
    Require(!selection.SelectItems(host, items), "failed selection accepted");
    Require(selection.TestOperationCount() == 0, "failed selection cannot be retried");
    selection.SetTestOperation(2, host, std::wstring(L"one\0", 4), true);
    Require(selection.SelectItems(host, items) && selection.TestOperationCount() == 0, "selection success not consumed");
}

void RunBackgroundMoveTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    state.tabBar = windows.Add(); state.explorer = windows.Add();
    state.tabState.AddObservedLocation(L"C:\\Windows");
    HWND bar = state.tabBar;
    const int dpi = GetDpiForWindow(bar);
    const RECT add = AddButtonRect(800, state.tabState.Paths().size(), dpi);
    const POINT blank{add.right + 5, add.top + 2};
    Require(IsFolderDropZone(bar, blank), "move fixture must be in background drop zone");
    MSG message{};
    TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(blank.x, blank.y));
    Require(PeekMessageW(&message, state.explorer, WM_NCLBUTTONDOWN, WM_NCLBUTTONDOWN, PM_REMOVE) &&
        message.wParam == HTCAPTION, "background must initiate native host move");
    POINT screen = blank; ClientToScreen(bar, &screen);
    Require(GET_X_LPARAM(message.lParam) == screen.x && GET_Y_LPARAM(message.lParam) == screen.y,
        "host move must receive screen coordinates");
    Require(state.discardSelectionRelease && !state.dragging && GetCapture() != bar,
        "host move retained a tab gesture");
    TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(add.left + 2, add.top + 2));
    Require(!state.discardSelectionRelease && state.tabState.Paths().size() == 1 && !state.pendingTabs,
        "background release invoked add button");
    RECT client{}; GetClientRect(bar, &client);
    const RECT absorbZone = AbsorbZoneRect(client.right, client.bottom, dpi);
    const POINT absorb{absorbZone.left + 2, absorbZone.top + 2};
    TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(absorb.x, absorb.y));
    Require(PeekMessageW(&message, state.explorer, WM_NCLBUTTONDOWN, WM_NCLBUTTONDOWN, PM_REMOVE) &&
        message.wParam == HTCAPTION, "absorption area must initiate native host move");
    screen = absorb; ClientToScreen(bar, &screen);
    Require(GET_X_LPARAM(message.lParam) == screen.x && GET_Y_LPARAM(message.lParam) == screen.y &&
        state.discardSelectionRelease && !state.dragging && GetCapture() != bar,
        "absorption area move lost screen coordinates or retained a tab gesture");
    TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(add.left + 2, add.top + 2));
    Require(!state.discardSelectionRelease && state.tabState.Paths().size() == 1 && !state.pendingTabs,
        "absorption area release invoked add button");
    const auto layout = LayoutTabs(800, state.tabState.Paths().size(), dpi);
    for (POINT excluded : {POINT{layout.rects[0].left + 2, layout.rects[0].top + 2},
        POINT{add.left + 2, add.top + 2}, POINT{799, 10}}) {
        TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(excluded.x, excluded.y));
        Require(!PeekMessageW(&message, state.explorer, WM_NCLBUTTONDOWN, WM_NCLBUTTONDOWN, PM_REMOVE),
            "tab/add/outer margin initiated host move");
        if (GetCapture() == bar) ReleaseCapture();
        TabBarProc(bar, WM_CAPTURECHANGED, 0, 0);
    }
    state.pendingCloseIndex = 0;
    TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(blank.x, blank.y));
    Require(!PeekMessageW(&message, state.explorer, WM_NCLBUTTONDOWN, WM_NCLBUTTONDOWN, PM_REMOVE),
        "background bypassed pending transaction guard");
    TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(blank.x, blank.y));
    Require(IsFolderDropZone(bar, blank), "background move changed external folder drop eligibility");
    SetWindowPos(state.explorer, nullptr, 250, 350, 800, 600, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    PositionTabBar();
    RECT host{}, barRect{}; GetWindowRect(state.explorer, &host); GetWindowRect(bar, &barRect);
    Require(barRect.bottom == host.top, "bar failed to follow moved host");
}

void RunCaptureLossTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    HWND bar = windows.Add();
    state.tabState.AddNew(L"shell:MyComputerFolder");
    state.dragging = true; state.dragIndex = 0; state.dragTargetIndex = 0; state.closePressed = 0;
    TabBarProc(bar, WM_CAPTURECHANGED, 0, 0);
    const bool cleared = !state.dragging && state.dragIndex == state.tabState.Paths().size() &&
        state.dragTargetIndex == static_cast<size_t>(-1) && state.closePressed == static_cast<size_t>(-1);
    Require(cleared, "capture loss retained mouse action");
    state.tabBar = bar;
    state.messageWindow = windows.Add();
    state.tabState.AddObservedLocation(L"shell:Personal");
    state.shellExplorer.SetTestTitle(L"shell:MyComputerFolder", L"PC");
    state.shellExplorer.SetTestTitle(L"shell:Personal", L"Documents");
    const auto layout = LayoutTabs(800, 2, GetDpiForWindow(bar));
    const RECT tab = layout.rects[0];
    const LPARAM click = MAKELPARAM(tab.left + 5, tab.top + 5);
    const RECT close = TabCloseRect(tab, GetDpiForWindow(bar));
    for (LPARAM down : {click, MAKELPARAM(close.left + 1, close.top + 1)}) {
        TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, down);
        ReleaseCapture();
        TabBarProc(bar, WM_CAPTURECHANGED, 0, 0);
        TabBarProc(bar, WM_LBUTTONUP, 0, click);
        Require(!state.pendingTabs && state.queuedSelection == static_cast<size_t>(-1) &&
            state.tabState.Paths().size() == 2, "capture loss triggered selection or close on release");
    }
    TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, click);
    TabBarProc(bar, WM_LBUTTONUP, 0, click);
    Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 0, "next click was discarded");
    g_state = nullptr;
}

void RunDesktopControlPanelTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "desktop adoption OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    HWND host = windows.Add(wc.lpszClassName), candidate = windows.Add(wc.lpszClassName), bar = windows.Add(L"STATIC", host);
    const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    // A desktop launch after the previous host closed is not native frame replacement.
    for (const auto& location : {root, power}) for (bool delayed : {false, true}) {
        State reopened; g_state = &reopened;
        struct Reset { ~Reset() { DestroyTabBar(); g_state = nullptr; } } reset;
        reopened.hostEstablished = true;
        reopened.initialHostDiscovery = false;
        reopened.tabState.AddNew(L"C:\\Windows");
        reopened.tabState.AddNew(L"C:\\Users");
        reopened.tabState.SetActiveIndex(0);
        const auto saved = reopened.tabState.Paths();
        const HWND destination = windows.Add(wc.lpszClassName);
        reopened.lastHostPlacement.length = sizeof(WINDOWPLACEMENT);
        reopened.lastHostPlacement.rcNormalPosition = RECT{ 240, 260, 1040, 860 };
        reopened.lastHostPlacement.showCmd = SW_SHOWNORMAL;
        reopened.lastHostPlacementValid = true;
        reopened.lastForeground = windows.Add(L"SysListView32");
        WinEventProc(nullptr, EVENT_OBJECT_CREATE, destination, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        WINDOWPLACEMENT beforeShow{ sizeof(WINDOWPLACEMENT) };
        Require(GetWindowPlacement(destination, &beforeShow) &&
            EqualRect(&beforeShow.rcNormalPosition, &reopened.lastHostPlacement.rcNormalPosition) &&
            !IsWindowVisible(destination), "desktop reopen did not restore placement before SHOW");
        reopened.desktopLaunchTokenUntil = GetTickCount64() + 5000;
        ShowWindow(destination, SW_SHOWNOACTIVATE);
        if (delayed) {
            // Shell registration can finish after another window takes focus.
            reopened.shellExplorer.SetTestLocation(destination, L"");
            reopened.lastForeground = windows.Add(L"SysListView32");
            WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, destination, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            Require(!reopened.explorer && reopened.replacementCandidate == destination,
                "desktop host did not wait for Shell registration");
            WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, windows.Add(), OBJID_WINDOW, CHILDID_SELF, 0, 0);
            Require(reopened.desktopLaunchTokenUntil == 0, "focus change retained global desktop token");
        }
        const HWND later = windows.Add(wc.lpszClassName);
        if (!delayed) {
            // Both windows can be created before the first host finishes registration.
            WinEventProc(nullptr, EVENT_OBJECT_CREATE, later, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            reopened.shellExplorer.SetTestLocation(later, location);
        }
        reopened.shellExplorer.SetTestLocation(destination, location);
        if (delayed) EnsureTabBar(destination);
        else WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, destination, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        WINDOWPLACEMENT actualPlacement{ sizeof(WINDOWPLACEMENT) };
        Require(GetWindowPlacement(destination, &actualPlacement) &&
            EqualRect(&actualPlacement.rcNormalPosition, &reopened.lastHostPlacement.rcNormalPosition) &&
            actualPlacement.rcNormalPosition.left == 240 && actualPlacement.rcNormalPosition.top == 260,
            "desktop Control Panel reopen lost the saved host placement");
        Require(reopened.tabState.Paths() == saved && reopened.desktopLaunchNewTab,
            "desktop Control Panel reopen overwrote a saved tab before adoption");
        const ULONGLONG until = GetTickCount64() + 6000;
        while (reopened.desktopLaunchNewTab && GetTickCount64() < until) {
            reopened.shellExplorer.SetTestLocation(destination, location);
            PollExplorer();
            Sleep(5);
        }
        Require(reopened.tabState.Paths().size() == 3 &&
            reopened.tabState.Paths()[0] == saved[0] && reopened.tabState.Paths()[1] == saved[1] &&
            reopened.tabState.Paths()[2] == location && reopened.tabState.ActiveIndex() == 2,
            "desktop Control Panel reopen did not append and activate the rightmost tab");
        WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, destination, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        Require(!reopened.desktopLaunchNewTab && reopened.desktopReuseOriginalLocation.empty(),
            "completed desktop launch rearmed on a tab-close foreground event");
        if (!delayed) {
            WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, later, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            Require(reopened.desktopCandidate == later,
                "first host completion dropped a desktop launch created during registration");
            RestoreAllDesktopCandidates();
        }
    }
    {
        State closing; g_state = &closing;
        struct Reset { ~Reset() { acceptTestLaunch = false; g_state = nullptr; } } reset;
        const HWND control = windows.Add(wc.lpszClassName);
        const HWND normal = windows.Add(wc.lpszClassName);
        closing.explorer = closing.controlPanelExplorer = control;
        closing.tabBar = windows.Add(L"STATIC", control);
        closing.initialHostDiscovery = false;
        closing.hostEstablished = true;
        closing.tabState.AddNew(L"C:\\Windows");
        closing.tabState.AddNew(root);
        SetWindowPos(control, nullptr, 240, 260, 800, 600, SWP_NOZORDER | SWP_NOACTIVATE);
        ShowWindow(control, SW_SHOWNOACTIVATE);
        acceptTestLaunch = true;
        Require(CloseTab(1) && closing.pendingAvailability && closing.openingNormal.empty(),
            "special tab close did not check its neighbor before host launch");
        closing.shellExplorer.SetTestOperation(3, control, L"C:\\Windows", true, L"available");
        PollExplorer();
        Require(!closing.openingNormal.empty(), "closing special tab did not request normal host");
        WinEventProc(nullptr, EVENT_OBJECT_CREATE, normal, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        WINDOWPLACEMENT sourcePlacement{ sizeof(WINDOWPLACEMENT) }, targetPlacement{ sizeof(WINDOWPLACEMENT) };
        Require(GetWindowPlacement(control, &sourcePlacement) && GetWindowPlacement(normal, &targetPlacement) &&
            targetPlacement.rcNormalPosition.left == kHiddenWindowCoordinate &&
            !IsWindowVisible(normal) && closing.explorer == control && closing.tabState.Paths().size() == 1,
            "tab close exposed the new normal host at a different position before handoff");
    }
    State state; g_state = &state;
    state.explorer = state.normalExplorer = host; state.tabBar = bar;
    state.tabState.AddNew(root);
    state.shellExplorer.SetTestLocation(host, root); state.shellExplorer.SetTestLocation(candidate, power);
    *state.newExplorerWindows.GetOrAdd(candidate) = GetTickCount64(); state.desktopCandidate = candidate;
    state.parkedCandidates.GetOrAdd(candidate)->original = RECT{0, 0, 100, 100};
    bool replaced = TryAbsorbControlPanelExplorer(candidate);
    bool absorbed = false;
    const ULONGLONG deadline = GetTickCount64() + 6000;
    while (!replaced && !absorbed && GetTickCount64() < deadline) {
        state.shellExplorer.SetTestLocation(candidate, power);
        absorbed = AbsorbExplorer(candidate, true);
        if (!absorbed) Sleep(5);
    }
    bool kept = state.tabState.Paths().size() == 2 && state.tabState.Paths()[0] == root && state.parkedCandidates.empty();
    g_state = nullptr;
    Require(!replaced && absorbed && kept, "desktop applet replaced original tab or retained parking");
    for (bool existingRoot : {false, true}) {
        State pending; g_state = &pending;
        struct Reset { ~Reset() { acceptTestLaunch = false; g_state = nullptr; } } reset;
        HWND destination = windows.Add(wc.lpszClassName);
        HWND unrelated = windows.Add(wc.lpszClassName);
        const std::wstring pc = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
        pending.explorer = pending.normalExplorer = host; pending.tabBar = bar;
        pending.tabState.AddNew(pc);
        if (existingRoot) { pending.tabState.AddNew(root); pending.tabState.SetActiveIndex(0); }
        const auto original = pending.tabState.Paths();
        pending.desktopCandidate = candidate;
        pending.desktopCandidateStarted = GetTickCount64();
        pending.shellExplorer.SetTestLocation(host, pc);
        pending.shellExplorer.SetTestLocation(candidate, root);
        pending.shellExplorer.SetTestOperation(1, candidate, L"", true);
        acceptTestLaunch = true;
        Require(AbsorbExplorer(candidate, true) && pending.pendingSource == candidate &&
            pending.openingControlPanel == root, "desktop root did not request its missing destination host");
        pending.shellExplorer.SetTestLocation(candidate, root);
        pending.shellExplorer.SetTestLocation(destination, root);
        pending.shellExplorer.SetTestLocation(unrelated, power);
        *pending.newExplorerWindows.GetOrAdd(unrelated) = GetTickCount64();
        Require(!TryAbsorbControlPanelExplorer(candidate), "absorption source was adopted as its own destination");
        Require(!TryAbsorbControlPanelExplorer(unrelated), "unrequested applet interrupted pending desktop absorption");
        Require(TryAbsorbControlPanelExplorer(destination), "pending desktop absorption blocked its requested destination host");
        Require(pending.tabState.Paths() == original && pending.tabState.ActiveIndex() == 0 &&
            pending.pendingSource == candidate, "host adoption committed the desktop tab before source confirmation");
        pending.desktopCandidate = nullptr; // ProcessPendingAbsorption consumes the accepted candidate.
        pending.shellExplorer.SetTestOperation(2, destination, L"", true);
        const ULONGLONG completionDeadline = GetTickCount64() + 4000;
        do {
            pending.shellExplorer.SetTestLocation(destination, root);
            pending.shellExplorer.SetTestLocation(candidate, root);
            ProcessPendingAbsorption();
            if (pending.pendingSource) Sleep(5); // Shell identity comparisons complete asynchronously.
        } while (pending.pendingSource && GetTickCount64() < completionDeadline);
        MSG closed{};
        Require(!pending.pendingSource && pending.explorer == destination && pending.tabState.Paths().size() == 2 &&
            pending.tabState.Paths()[0] == pc && pending.tabState.Paths()[1] == root && pending.tabState.ActiveIndex() == 1 &&
            PeekMessageW(&closed, candidate, WM_CLOSE, WM_CLOSE, PM_REMOVE),
            "desktop root did not complete absorption and reuse the matching tab without changing the original tab");
    }
}

void RunDesktopBeforeHostReadyTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "early burst OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { RestoreAllDesktopCandidates(); DestroyTabBar(); g_state = nullptr; } } reset;
    state.initialHostDiscovery = false;
    state.hostEstablished = true;
    state.tabState.AddNew(L"C:\\Windows");
    state.lastForeground = windows.Add(L"SysListView32");
    const HWND first = windows.Add(wc.lpszClassName);
    const HWND second = windows.Add(wc.lpszClassName);
    const HWND third = windows.Add(wc.lpszClassName);
    for (HWND window : {first, second, third}) {
        state.shellExplorer.SetTestLocation(window, L"");
        WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        WinEventProc(nullptr, EVENT_OBJECT_CREATE, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        ShowWindow(window, SW_SHOWNOACTIVATE);
        WinEventProc(nullptr, EVENT_OBJECT_SHOW, window, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    }
    Require(!state.explorer, "early burst fixture did not delay registration");
    WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, windows.Add(), OBJID_WINDOW, CHILDID_SELF, 0, 0);
    state.shellExplorer.SetTestLocation(third, L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}");
    EnsureTabBar(third);
    Require(state.explorer == third && state.desktopLaunchNewTab, "early burst lost desktop origin");
    const ULONGLONG deadline = GetTickCount64() + 6000;
    while (state.desktopLaunchNewTab && GetTickCount64() < deadline) {
        state.shellExplorer.SetTestLocation(third, L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}");
        PollExplorer();
        Sleep(5);
    }
    Require(!state.desktopLaunchNewTab && state.tabState.Paths().size() == 2 &&
        state.tabState.Paths()[0] == L"C:\\Windows", "early burst overwrote the saved tab");
    const auto retained = [&state](HWND window) {
        if (state.desktopCandidate == window || state.pendingSource == window) return true;
        return std::any_of(state.desktopCandidates.begin(), state.desktopCandidates.end(),
            [window](const auto& candidate) { return candidate.first == window; });
    };
    Require(retained(first) && retained(second), "launches preceding first host readiness were dropped");
}

void RunExternalFolderFirstHostTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "external first host OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    for (bool existing : {false, true}) for (bool delayed : {false, true}) {
        ReviewWindows windows;
        State state; g_state = &state;
        struct Reset { ~Reset() { DestroyTabBar(); g_state = nullptr; } } reset;
        state.initialHostDiscovery = false;
        state.hostEstablished = true;
        state.tabState.AddNew(L"C:\\Windows");
        state.tabState.AddNew(L"C:\\Users");
        state.tabState.SetActiveIndex(1);
        const auto saved = state.tabState.Paths();
        const std::wstring requested = existing ? L"C:\\Windows" : L"C:\\Windows\\System32";
        HWND host = windows.Add(wc.lpszClassName);
        state.lastForeground = windows.Add();
        ShowWindow(host, SW_SHOWNOACTIVATE);
        if (delayed) {
            state.shellExplorer.SetTestLocation(host, L"");
            EnsureTabBar(host);
            Require(!state.explorer, "first host did not wait for Shell registration");
            state.shellExplorer.SetTestLocation(host, L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}");
            EnsureTabBar(host);
            Require(!state.explorer && state.navigationTarget.empty(), "temporary Home replaced explicit destination");
        }
        state.shellExplorer.SetTestLocation(host, requested);
        EnsureTabBar(host);
        Require(state.explorer == host && !state.restoringHost && state.navigationTarget.empty(),
            "external first host navigated to a saved tab");
        const ULONGLONG deadline = GetTickCount64() + 6000;
        do {
            state.shellExplorer.SetTestLocation(host, requested);
            PollExplorer(); Sleep(5);
        } while (state.desktopLaunchNewTab && GetTickCount64() < deadline);
        Require(!state.desktopLaunchNewTab && state.tabState.Paths().size() == (existing ? 2U : 3U) &&
            state.tabState.Paths()[0] == saved[0] && state.tabState.Paths()[1] == saved[1] &&
            state.tabState.Paths()[state.tabState.ActiveIndex()] == requested,
            "external first host failed to add or select destination while preserving tabs");
        HWND later = windows.Add(wc.lpszClassName);
        state.shellExplorer.SetTestLocation(later, L"C:\\Users");
        ShowWindow(later, SW_SHOWNOACTIVATE);
        const auto adopted = state.tabState.Paths();
        state.lastForeground = windows.Add();
        WinEventProc(nullptr, EVENT_OBJECT_SHOW, later, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        Require(state.explorer == host && state.tabState.Paths() == adopted && !state.pendingSource &&
            !state.desktopCandidate && IsWindowVisible(later), "later external folder was absorbed");
    }
    for (const wchar_t* location : {L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}",
        L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"}) {
        ReviewWindows windows;
        State state; g_state = &state;
        struct Reset { ~Reset() { DestroyTabBar(); g_state = nullptr; } } reset;
        state.initialHostDiscovery = false;
        state.tabState.AddNew(L"C:\\Windows");
        HWND host = windows.Add(wc.lpszClassName);
        state.shellExplorer.SetTestLocation(host, location);
        EnsureTabBar(host);
        Require(!state.explorer, "default launch must allow time for an explicit destination");
        state.replacementCandidateStarted = GetTickCount64() - 1500;
        const wchar_t* otherDefault = std::wstring(location) == L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}" ? L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}" :
            L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
        state.shellExplorer.SetTestLocation(host, otherDefault);
        EnsureTabBar(host);
        Require(!state.explorer && state.replacementDefaultLocation == otherDefault, "changed default view skipped observation");
        state.shellExplorer.SetTestLocation(host, location);
        EnsureTabBar(host);
        state.replacementDefaultSince = GetTickCount64() - 300;
        state.shellExplorer.SetTestOperation(7, host, location, true, L"busy");
        EnsureTabBar(host);
        Require(!state.explorer && GetTickCount64() - state.replacementDefaultSince < 250,
            "busy default view started restoration instead of being checked again");
        state.replacementDefaultSince = GetTickCount64() - 300;
        state.shellExplorer.SetTestOperation(7, host, location, true);
        state.shellExplorer.SetTestLocation(host, location);
        EnsureTabBar(host);
        Require(state.explorer == host && state.restoringHost && state.navigationTarget == L"C:\\Windows",
            "default launch no longer restores the saved tab");
    }
    {
        ReviewWindows windows; State state; g_state = &state;
        struct Reset { ~Reset() { DestroyTabBar(); g_state = nullptr; } } reset;
        state.initialHostDiscovery = false;
        state.tabState.AddNew(L"C:\\Windows");
        HWND host = windows.Add(wc.lpszClassName);
        const std::wstring home = L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
        state.shellExplorer.SetTestLocation(host, home);
        EnsureTabBar(host);
        state.replacementDefaultSince = GetTickCount64() - 300;
        state.shellExplorer.SetTestOperation(7, host, home, false);
        EnsureTabBar(host);
        Require(!state.explorer && state.navigationTarget.empty(), "unconfirmed default view started restoration");
        state.shellExplorer.SetTestLocation(host, L"C:\\Users");
        EnsureTabBar(host);
        Require(state.explorer == host && state.desktopLaunchNewTab && state.navigationTarget.empty(),
            "late external destination was replaced after the observation interval");
    }
}

void RunReopenedControlPanelWithoutForegroundTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "reopened CP OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { DestroyTabBar(); g_state = nullptr; } } reset;
    state.initialHostDiscovery = false; state.hostEstablished = true;
    state.tabState.AddNew(L"C:\\Windows"); state.tabState.AddNew(L"C:\\Users");
    const auto saved = state.tabState.Paths();
    state.lastForeground = windows.Add(); // No desktop foreground notification in the observed trace.
    HWND control = windows.Add(wc.lpszClassName);
    const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
    state.shellExplorer.SetTestLocation(control, root);
    ShowWindow(control, SW_SHOWNOACTIVATE);
    WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, control, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Require(state.tabState.Paths() == saved && state.desktopLaunchNewTab,
        "reopened CP without desktop foreground overwrote a saved tab");
    const ULONGLONG deadline = GetTickCount64() + 6000;
    while (state.desktopLaunchNewTab && GetTickCount64() < deadline) {
        state.shellExplorer.SetTestLocation(control, root); PollExplorer(); Sleep(5);
    }
    Require(state.tabState.Paths().size() == 3 && state.tabState.Paths()[0] == saved[0] &&
        state.tabState.Paths()[1] == saved[1] && state.tabState.Paths()[2] == root,
        "reopened CP did not append the rightmost tab");
}

void RunNormalHostForegroundBeforeCreateTests() {
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    const HWND control = windows.Add(wc.lpszClassName), normal = windows.Add(wc.lpszClassName);
    state.explorer = state.controlPanelExplorer = control;
    state.initialHostDiscovery = false;
    Require(state.openingNormal.Assign(L"C:\\Windows"), "location fixture allocation");
    state.openingNormalStarted = GetTickCount64();
    state.pendingCloseIndex = 1;
    state.tabState.AddNew(L"C:\\Windows");
    state.tabState.AddNew(L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}");
    SetWindowPos(control, nullptr, 240, 260, 800, 600, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(normal, nullptr, 266, 286, 800, 600, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(control, SW_SHOWNOACTIVATE);
    // Observed order: hidden FOREGROUND, visible SHOW, then CREATE 250 ms later.
    WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, normal, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    WINDOWPLACEMENT source{ sizeof(WINDOWPLACEMENT) }, target{ sizeof(WINDOWPLACEMENT) };
    Require(GetWindowPlacement(control, &source) && GetWindowPlacement(normal, &target) &&
        target.rcNormalPosition.left == kHiddenWindowCoordinate && !IsWindowVisible(normal),
        "normal host was not parked before SHOW preceding CREATE");
    ShowWindow(normal, SW_SHOWNOACTIVATE);
    WinEventProc(nullptr, EVENT_OBJECT_SHOW, normal, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    WinEventProc(nullptr, EVENT_OBJECT_CREATE, normal, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    RECT parked{}; GetWindowRect(normal, &parked);
    Require(parked.left == kHiddenWindowCoordinate && IsWindowVisible(normal),
        "unfinished normal host was presented before registration");
    CancelHostLaunches();
    GetWindowRect(normal, &parked);
    Require(parked.left == 266 && parked.top == 286 && state.parkedCandidates.empty(),
        "cancelled normal host was left offscreen");
}

void RunControlPanelOnlyHostTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "special host OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    HWND host = windows.Add(wc.lpszClassName), candidate = windows.Add(wc.lpszClassName), bar = windows.Add(L"STATIC", host);
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    State state; g_state = &state;
    state.explorer = state.controlPanelExplorer = host; state.tabBar = bar;
    state.shellExplorer.SetTestLocation(candidate, power);
    state.desktopCandidate = candidate;
    bool adopted = AbsorbExplorer(candidate, true);
    bool clean = state.normalExplorer == nullptr;
    MSG message{};
    bool closed = PeekMessageW(&message, host, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE;
    g_state = nullptr;
    Require(adopted && clean && closed, "special host polluted normal host or leaked previous host");
}


void RunCachedNormalDesktopReuseTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "cached normal reuse OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    for (int scenario : {0, 1, 2}) {
        const bool sameFolder = scenario == 1;
        const bool eligible = scenario != 2;
        State state; g_state = &state;
        struct Reset { ~Reset() { g_state = nullptr; } } reset;
        HWND normal = windows.Add(wc.lpszClassName), control = windows.Add(wc.lpszClassName);
        state.explorer = state.normalExplorer = normal;
        state.controlPanelExplorer = control;
        state.tabBar = windows.Add(L"STATIC", normal);
        state.initialHostDiscovery = false;
        state.tabState.AddNew(L"C:\\Windows");
        state.tabState.AddNew(L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}");
        const auto original = state.tabState.Paths();
        Require(state.explorerLocation.Assign(L"C:\\Windows"), "location fixture allocation");
        ShowWindow(normal, SW_SHOWNOACTIVATE);
        Require(SwitchExplorerHost(control) && !IsWindowVisible(normal), "cached normal fixture setup");
        state.lastForeground = windows.Add();
        ShowWindow(normal, SW_SHOWNOACTIVATE);
        WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, normal, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        Require(state.explorer == control, "non-desktop cached activation changed active host");
        // The real CP tab switch can leave a speculative same-host reuse probe
        // armed. A subsequent explicit cached-host launch must supersede it.
        state.desktopLaunchNewTab = true;
        Require(state.desktopReuseOriginalLocation.Assign(original[1]), "location fixture allocation");
        state.desktopLaunchStarted = GetTickCount64();
        state.lastForeground = windows.Add(L"SysListView32");
        const std::wstring destination = sameFolder ? L"C:\\Windows" : L"C:\\Users";
        state.shellExplorer.SetTestLocation(normal, destination);
        WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, normal, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        Require(state.explorer == normal && state.desktopLaunchNewTab && state.tabState.Paths() == original,
            "desktop reuse of cached normal host was ignored or overwrote the CP tab");
        state.shellExplorer.SetTestOperation(4, normal, destination, true, eligible ? L"1" : L"0");
        const ULONGLONG deadline = GetTickCount64() + 4000;
        while (state.desktopLaunchNewTab && GetTickCount64() < deadline) {
            state.shellExplorer.SetTestLocation(normal, destination); PollExplorer(); Sleep(5);
        }
        if (!eligible) {
            Require(state.tabState.Paths() == original && state.tabState.ActiveIndex() == 1,
                "rejected cached reuse overwrote the CP tab");
            continue;
        }
        Require(!state.desktopLaunchNewTab && state.tabState.Paths().size() == (sameFolder ? 2U : 3U) &&
            state.tabState.Paths()[0] == original[0] && state.tabState.Paths()[1] == original[1] &&
            state.tabState.Paths()[state.tabState.ActiveIndex()] == destination,
            "cached normal desktop reuse lost existing tabs or failed to select the target");
        MSG close{};
        Require(!PeekMessageW(&close, normal, WM_CLOSE, WM_CLOSE, PM_REMOVE), "cached normal host was closed as an absorption source");
    }
}

void RunForegroundReturnTests() {
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    HWND host = windows.Add(wc.lpszClassName), other = windows.Add(wc.lpszClassName), bar = windows.Add(L"STATIC", host);
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; fakeForeground = nullptr; } } reset;
    state.explorer = state.normalExplorer = host; state.tabBar = bar;
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    state.shellExplorer.SetTestLocation(other, LR"(C:\Windows)");
    ShowWindow(host, SW_SHOWNOACTIVATE);
    state.tabState.AddNew(L"C:\\Windows");
    fakeForeground = host; PositionTabBar();
    Require(state.barRaisedForExplorer, "initial foreground not raised");
    fakeForeground = other; WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, other, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Require(!state.barRaisedForExplorer, "independent Explorer did not clear foreground state");
    fakeForeground = host; WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, host, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Require(state.barRaisedForExplorer, "managed Explorer did not restore foreground state");
}

void RunAsyncComparisonTests() {
    native_tabbar::ShellExplorer shell;
    Require(shell.CompareLocations(L"shell:MyComputerFolder", L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}") == 1, "normalized alias equality changed");
    const ULONGLONG started = GetTickCount64();
    Require(shell.CompareLocations(LR"(C:\Windows)", LR"(C:\Windows\System32)") == 0, "PIDL comparison did not start asynchronously");
    Require(GetTickCount64() - started < 250, "comparison blocked UI");
    auto wait = [&](const std::wstring& first, const std::wstring& second) {
        int result = 0;
        const ULONGLONG deadline = GetTickCount64() + 6000;
        while (!(result = shell.CompareLocations(first, second)) && GetTickCount64() < deadline) Sleep(5);
        return result;
    };
    Require(wait(LR"(C:\Windows)", LR"(C:\Windows\System32)") == -1, "different folders became equal");
    Require(SUCCEEDED(OleInitialize(nullptr)), "comparison OLE");
    for (const std::wstring& alias : {std::wstring(L"shell:Windows"), std::wstring(LR"(C:\Windows\System32\..)" )}) {
        PIDLIST_ABSOLUTE first = nullptr, second = nullptr;
        const bool expected = native_tabbar::ParseShellLocation(alias, first) &&
            native_tabbar::ParseShellLocation(LR"(C:\Windows)", second) && ILIsEqual(first, second);
        CoTaskMemFree(first); CoTaskMemFree(second);
        Require(wait(alias, LR"(C:\Windows)") == (expected ? 1 : -1), "asynchronous PIDL comparison changed equivalence");
    }
    OleUninitialize();
    Require(wait(L"shell:ThisShellFolderDoesNotExist", LR"(C:\Windows)") == -1, "parse failure never completed");
}

void RunActiveSelectionReuseTests() {
    ReviewWindows windows;
    HWND host = windows.Add(), bar = windows.Add(L"STATIC", host);
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = host; state.tabBar = bar;
    state.tabState.AddNew(LR"(C:\Windows)");
    state.pendingTabs = std::make_unique<native_tabbar::TabState>(state.tabState);
    // A ready failure for the reuse request proves which request reached the worker.
    state.shellExplorer.SetTestOperation(0, host, LR"(1C:\Windows)", false);
    Require(!NavigateTabLocation(LR"(C:\Windows)"), "active selection did not request live view reuse");
}


static void SetQueuedFolders(State& state, std::initializer_list<std::wstring_view> paths) {
    state.queuedFolders.clear();
    for (auto path : paths) Require(state.queuedFolders.Append(path), "queue fixture allocation");
}

void RunQueuedFolderTimerTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    state.messageWindow = windows.Add(); state.menuOpen = true;
    state.queuedFolders.Append(L"shell:MyComputerFolder");
    PollExplorer();
    Sleep(150);
    MSG message{};
    const bool timely = PeekMessageW(&message, state.messageWindow, WM_TIMER, WM_TIMER, PM_REMOVE) && message.wParam == kTransitionTimer;
    KillTimer(state.messageWindow, kTransitionTimer);
    Require(timely, "queued folders fell back to idle timer");
    MessageProc(state.messageWindow, WM_TIMER, kTransitionTimer, 0);
    // Completion/metadata messages must not keep postponing a pending retry.
    bool fired = false;
    const ULONGLONG started = GetTickCount64();
    while (GetTickCount64() - started < 350) {
        PollExplorer();
        Sleep(20);
        if (PeekMessageW(&message, state.messageWindow, WM_TIMER, WM_TIMER, PM_REMOVE)) {
            fired = message.wParam == kTransitionTimer;
            break;
        }
    }
    std::cout << "Transition retry with repeated notifications ms: " << GetTickCount64() - started << '\n';
    Require(fired, "completion messages indefinitely postpone transition retry");
    Require(state.transitionTimerArmed, "queued folder retry lost its armed state");
    state.queuedFolders.clear();
    PollExplorer();
    Require(!state.transitionTimerArmed, "empty folder queue left the transition retry armed");
}

void RunPendingComparisonStateTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    state.explorer = windows.Add(); state.pendingSource = windows.Add();
    state.pendingStarted = GetTickCount64(); Require(state.pendingLocation.Assign(LR"(C:\Windows\System32)"), "location fixture allocation");
    state.shellExplorer.SetTestLocation(state.explorer, state.pendingLocation);
    state.shellExplorer.SetTestLocation(state.pendingSource, LR"(C:\Windows)");
    HWND source = state.pendingSource;
    ProcessPendingAbsorption();
    Require(state.pendingSource == source, "pending comparison cancelled absorption");
    const ULONGLONG deadline = GetTickCount64() + 6000;
    while (state.pendingSource && GetTickCount64() < deadline) {
        state.shellExplorer.SetTestLocation(state.explorer, state.pendingLocation);
        state.shellExplorer.SetTestLocation(source, LR"(C:\Windows)");
        ProcessPendingAbsorption(); Sleep(5);
    }
    Require(!state.pendingSource, "confirmed source change was not cancelled");
}

void RunDesktopShortcutIdentityTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "desktop shortcut OLE");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } ole;
    const std::wstring directory = native_tabbar::UserDataDirectory() + L"\\desktop-links";
    CreateDirectoryW(directory.c_str(), nullptr);
    const std::wstring shortcut = directory + L"\\windows.lnk";
    struct Cleanup { std::wstring file, directory; ~Cleanup() { DeleteFileW(file.c_str()); RemoveDirectoryW(directory.c_str()); } } cleanup{shortcut, directory};
    IShellLinkW* link = nullptr; IPersistFile* file = nullptr;
    Require(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))), "create link");
    HRESULT configured = link->SetPath(L"%windir%");
    HRESULT queried = link->QueryInterface(IID_PPV_ARGS(&file));
    HRESULT saved = file ? file->Save(shortcut.c_str(), TRUE) : E_FAIL;
    if (file) file->Release(); link->Release();
    Require(SUCCEEDED(configured) && SUCCEEDED(queried) && SUCCEEDED(saved), "save environment link");
    wchar_t windows[MAX_PATH]{}; GetWindowsDirectoryW(windows, ARRAYSIZE(windows));
    Require(native_tabbar::DesktopDirectoryTarget(windows, directory), "environment shortcut did not match");
    Require(!native_tabbar::DesktopDirectoryTarget(std::wstring(windows) + L"\\System32", directory), "unrelated folder matched shortcut");
    DeleteFileW(shortcut.c_str());
    Require(CreateShellShortcut(L"shell:MyComputerFolder", shortcut), "save PIDL link");
    Require(native_tabbar::DesktopDirectoryTarget(L"shell:MyComputerFolder", directory), "PIDL-only shortcut did not match");
}

void RunDesktopAliasReuseTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    HWND host = windows.Add();
    ShowWindow(host, SW_SHOWNOACTIVATE);
    state.explorer = state.normalExplorer = host;
    state.tabState.AddNew(L"shell:Windows");
    state.tabState.AddNew(L"shell:Windows");
    state.tabState.AddNew(L"shell:MyComputerFolder");
    state.desktopLaunchNewTab = true;
    Require(state.desktopLaunchObservedLocation.Assign(LR"(C:\Windows)"), "location fixture allocation");
    HWND occluder = windows.Add();
    ShowWindow(occluder, SW_SHOWNOACTIVATE);
    SetWindowPos(occluder, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    rejectForeground = true;
    struct ResetForeground { ~ResetForeground() { rejectForeground = false; g_state = nullptr; } } resetForeground;
    state.desktopLaunchStarted = GetTickCount64();
    const ULONGLONG deadline = GetTickCount64() + 6000;
    while (state.desktopLaunchNewTab && GetTickCount64() < deadline) {
        state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
        PollExplorer(); Sleep(5);
    }
    const bool reused = !state.desktopLaunchNewTab && state.tabState.Paths().size() == 3 && state.tabState.ActiveIndex() == 0;
    Require(reused, "equivalent desktop alias added a duplicate instead of selecting leftmost tab");
    for (HWND above = GetWindow(host, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV))
        Require(above != occluder, "reused desktop tab remained behind another application");
    // An unchanged desktop-reuse timeout is not evidence of an open request.
    SetWindowPos(occluder, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    state.desktopLaunchNewTab = true;
    Require(state.desktopReuseOriginalLocation.Assign(LR"(C:\Windows)"), "location fixture allocation");
    state.desktopLaunchStarted = GetTickCount64() - 5001;
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    const int requestsBeforeTimeout = foregroundRequests;
    PollExplorer();
    Require(!state.desktopLaunchNewTab && state.desktopReuseOriginalLocation.empty() &&
        state.tabState.Paths().size() == 3 && state.tabState.ActiveIndex() == 0,
        "unchanged desktop reuse did not clear pending state or changed tabs");
    Require(foregroundRequests == requestsBeforeTimeout, "unchanged desktop reuse requested foreground activation");
    bool behindAfterTimeout = false;
    for (HWND above = GetWindow(host, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV))
        if (above == occluder) behindAfterTimeout = true;
    Require(behindAfterTimeout, "unchanged desktop reuse raised Explorer above another application");
    // An ordinary idle poll must not bring the host above another application.
    SetWindowPos(occluder, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    PollExplorer();
    bool stillBehind = false;
    for (HWND above = GetWindow(host, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV))
        if (above == occluder) stillBehind = true;
    Require(stillBehind, "idle poll raised Explorer without an open request");
    state.tabState.SetActiveIndex(1);
    auto changed = AddOrActivateDesktopLocation(state.tabState, LR"(C:\Windows)");
    Require(changed == DesktopLocationResult::Changed && state.tabState.ActiveIndex() == 1 && state.tabState.Paths().size() == 3 &&
        !state.tabState.HasClosedTabs(), "active equivalent duplicate did not have priority or created history");
    state.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    PollExplorer();
    Require(!state.tabState.HasClosedTabs(), "alias spelling change was recorded as navigation history");
    native_tabbar::TabState duplicate = state.tabState;
    Require(duplicate.AddNew(LR"(C:\Windows)") && duplicate.Paths().size() == 4, "explicit duplicate was deduplicated");
    native_tabbar::TabState pending;
    pending.AddNew(L"shell:System");
    const auto before = pending.Paths();
    auto unresolved = AddOrActivateDesktopLocation(pending, LR"(C:\Windows\System32)");
    Require(unresolved == DesktopLocationResult::Pending && pending.Paths() == before, "pending comparison committed tab state");
    const ULONGLONG nextDeadline = GetTickCount64() + 6000;
    while (unresolved == DesktopLocationResult::Pending && GetTickCount64() < nextDeadline) {
        Sleep(5); unresolved = AddOrActivateDesktopLocation(pending, LR"(C:\Windows\System32)");
    }
    Require(unresolved == DesktopLocationResult::Changed && pending.Paths().size() == 1 && pending.ActiveIndex() == 0 && !pending.HasClosedTabs(),
        "deferred alias did not reuse active tab");
    g_state = nullptr;
}

void RunNarrowCloseTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    HWND bar = windows.Add();
    state.tabBar = bar;
    state.tabState.AddNew(L"shell:MyComputerFolder");
    const int dpi = GetDpiForWindow(bar);
    const int width = ScaleForDpi(260, dpi);
    SetWindowPos(bar, nullptr, 0, 0, width, ScaleForDpi(36, dpi), SWP_NOZORDER | SWP_NOACTIVATE);
    const RECT rect = LayoutTabs(width, 1, dpi).rects[0];
    TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(rect.left + 1, rect.top + 1));
    const bool close = state.closePressed != static_cast<size_t>(-1);
    ReleaseCapture(); g_state = nullptr;
    Require(!close, "invisible close button captured a tab selection");
    for (int testDpi : {96, 144, 192}) {
        for (int logicalWidth : {18, 22, 47, 48, 180}) {
            RECT tab{0, 0, ScaleForDpi(logicalWidth, testDpi), ScaleForDpi(36, testDpi)};
            const RECT closeArea = TabCloseRect(tab, testDpi);
            Require((IsRectEmpty(&closeArea) != FALSE) == (logicalWidth < 48), "close visibility boundary differs from hit testing");
            if (logicalWidth >= 48) Require(closeArea.left >= tab.left && closeArea.right <= tab.right, "close hit area exceeds tab");
        }
    }
}

void RunChildRestoreRoundTripTests() {
    TabStateFileBackup backup;
    native_tabbar::TabState source;
    source.AddNew(L"shell:MyComputerFolder");
    source.AddNew(L"shell:MyComputerFolder");
    source.AddNew(L"shell:RecycleBinFolder");
    source.RemoveAt(1); source.SetActiveIndex(1);
    Require(source.Save(), "child roundtrip fixture save");
    native_tabbar::BackgroundWorker worker;
    auto result = LoadTestStartupState(nullptr, 0, worker);
    Require(result.ready(6000), "child restore timeout");
    native_tabbar::TabState restored;
    Require(restored.ImportRestoreState(result.take().value().View()) && restored.ExportRestoreState() == source.ExportRestoreState(),
        "child restore did not read parent tabs, active selection and history");
    const std::wstring snapshot = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    native_tabbar::TabState second;
    Require(second.Load(), "second reader could not load");
    source.AddObservedLocation(L"shell:Desktop");
    Require(source.Save(), "first writer could not commit");
    for (auto* stale : {&restored, &second}) {
        stale->AddObservedLocation(L"shell:Downloads");
        Require(!stale->Save() && GetLastError() == ERROR_REVISION_MISMATCH &&
            stale->IsSaveBlocked() && stale->NeedsSave(), "stale writer replaced another commit");
    }
    Require(second.Load() && second.Paths() == source.Paths(), "conflict lost the first commit");
    second.AddObservedLocation(L"shell:Downloads");
    Require(second.Save(), "freshly reloaded writer could not commit");
    HANDLE corrupt = CreateFileW(snapshot.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(corrupt != INVALID_HANDLE_VALUE, "corrupt child fixture open");
    DWORD written = 0;
    const bool wrote = WriteFile(corrupt, "broken", 6, &written, nullptr) && written == 6;
    CloseHandle(corrupt);
    Require(wrote, "corrupt child fixture write");
    auto rejected = LoadTestStartupState(nullptr, 0, worker);
    native_tabbar::TabState blocked;
    Require(!blocked.ImportRestoreState(rejected.take().value().View()) && blocked.IsSaveBlocked() && !blocked.Save(),
        "child failed to propagate corrupt-snapshot write protection");
    for (const wchar_t* value : {L"0", L"1"}) {
        wchar_t previous[16]{};
        const DWORD length = GetEnvironmentVariableW(L"NATIVE_TABBAR_DIAGNOSTICS", previous, ARRAYSIZE(previous));
        SetEnvironmentVariableW(L"NATIVE_TABBAR_DIAGNOSTICS", value);
        SetLastError(ERROR_SHARING_VIOLATION);
        {
            native_tabbar::DiagnosticDuration timer(L"test-duration-ms");
            Require(GetLastError() == ERROR_SHARING_VIOLATION, "timing start changed error");
            if (*value == L'1') Sleep(110);
        }
        const DWORD error = GetLastError();
        SetEnvironmentVariableW(L"NATIVE_TABBAR_DIAGNOSTICS", length ? previous : nullptr);
        Require(error == ERROR_SHARING_VIOLATION, "timing finish changed error");
    }
}


void RunAccessDeniedPersistenceTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "access-denied OLE initialization");
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } oleGuard;
    TabStateFileBackup backup;
    native_tabbar::TabState committed;
    Require(committed.AddNew(L"shell:MyComputerFolder") && committed.Save(), "access-denied fixture save");
    const std::wstring expected = committed.ExportRestoreState();
    native_tabbar::TabState changed = committed;
    Require(changed.AddNew(L"shell:RecycleBinFolder"), "access-denied change");
    for (const wchar_t* name : {L"tabs.txt.tmp", L"tabs.snapshot.txt"}) {
        const std::wstring path = native_tabbar::UserDataFile(name);
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(file != INVALID_HANDLE_VALUE, "access-denied fixture open");
        CloseHandle(file);
        const DWORD attributes = GetFileAttributesW(path.c_str());
        Require(attributes != INVALID_FILE_ATTRIBUTES && SetFileAttributesW(path.c_str(), attributes | FILE_ATTRIBUTE_READONLY),
            "access-denied fixture attributes");
        struct RestoreAttributes {
            std::wstring path; DWORD attributes;
            ~RestoreAttributes() { SetFileAttributesW(path.c_str(), attributes); }
        } restore{path, attributes};
        const bool saved = changed.Save();
        const DWORD error = GetLastError();
        Require(!saved && error == ERROR_ACCESS_DENIED && changed.NeedsSave(), "access denied lost or dirty state cleared");
        native_tabbar::TabState loaded;
        Require(loaded.Load() && loaded.ExportRestoreState() == expected, "denied save replaced committed snapshot");
    }
    Require(changed.Save() && !changed.NeedsSave(), "access-denied retry failed");
    native_tabbar::TabState loaded;
    Require(loaded.Load() && loaded.ExportRestoreState() == changed.ExportRestoreState(), "access-denied retry did not commit");
}

void RunGdiLifecycleTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "GDI lifecycle OLE initialization");
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } oleGuard;
    ReviewWindows windows;
    HWND bar = windows.Add();
    SetWindowPos(bar, nullptr, 0, 0, 800, 36, SWP_NOZORDER | SWP_NOACTIVATE);
    const std::wstring path = L"shell:MyComputerFolder";
    std::wstring resource;
    {
        State source; g_state = &source; source.tabBar = bar;
        struct ClearState { ~ClearState() { g_state = nullptr; } } clear;
        const ULONGLONG deadline = GetTickCount64() + 6000;
        while (!TabIcon(path) && GetTickCount64() < deadline) Sleep(5);
        Require(TabIcon(path) != nullptr, "GDI lifecycle icon fixture");
        resource = source.tabIcons.find(path)->resource.View();
    }
    DWORD releasedBaseline = 0;
    for (int cycle = 0; cycle < 10; ++cycle) {
        {
            State state; g_state = &state; state.tabBar = bar;
            struct ClearState { ~ClearState() { g_state = nullptr; } } clear;
            Require(state.tabState.AddNew(path), "GDI lifecycle tab fixture");
            state.shellExplorer.SetTestIconResource(path, resource, GetTickCount64());
            Require(TabIcon(path) != nullptr, "GDI lifecycle icon construction");
            WaitTabTitle(path);
            InvalidateRect(bar, nullptr, FALSE); TabBarProc(bar, WM_PAINT, 0, 0); GdiFlush();
            const DWORD warm = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
            for (int draw = 0; draw < 200; ++draw) {
                // Exercise replacement, not just repeated access to the same handle.
                reinterpret_cast<BYTE*>(resource.data())[sizeof(BITMAPINFOHEADER)] ^= 0xff;
                state.shellExplorer.SetTestIconResource(path, resource, GetTickCount64());
                state.tabIcons.find(path)->completed = GetTickCount64() - 31000;
                Require(TabIcon(path) != nullptr, "GDI lifecycle icon refresh");
                InvalidateRect(bar, nullptr, FALSE); TabBarProc(bar, WM_PAINT, 0, 0);
            }
            GdiFlush();
            Require(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) <= warm, "painting/icon replacement leaked GDI objects");
        }
        GdiFlush();
        const DWORD released = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
        if (cycle == 0) releasedBaseline = released;
        else Require(released <= releasedBaseline, "repeated State destruction leaked GDI objects");
    }
    std::cout << "PASS 2000 paints/icon replacements and 10 State lifecycles\n";
}

void RunLegacyCommitFailureTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "legacy OLE" );
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    TabStateFileBackup backup;
    const std::wstring directory = native_tabbar::UserDataDirectory();
    CreateDirectoryW(directory.c_str(), nullptr);
    const std::wstring snapshot = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    DeleteFileW(snapshot.c_str());
    auto write = [](const std::wstring& path, const char* text) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(file != INVALID_HANDLE_VALUE, "legacy fixture create");
        DWORD written = 0;
        bool ok = WriteFile(file, text, static_cast<DWORD>(strlen(text)), &written, nullptr) && written == strlen(text);
        CloseHandle(file); Require(ok, "legacy fixture write");
    };
    write(native_tabbar::UserDataFile(L"tabs.txt"), "shell:MyComputerFolder\nshell:RecycleBinFolder");
    write(native_tabbar::UserDataFile(L"tabs.active.txt"), "index=1");
    native_tabbar::TabState original;
    Require(original.Load(), "legacy fixture load");
    // The application imports the helper's state before making changes.
    native_tabbar::TabState changed;
    Require(changed.ImportRestoreState(original.ExportRestoreState()), "legacy helper import");
    changed.RemoveAt(0);
    HANDLE lock = CreateFileW(native_tabbar::UserDataFile(L"tabs.active.txt").c_str(), GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    Require(lock != INVALID_HANDLE_VALUE, "legacy active lock");
    bool saved = changed.Save();
    CloseHandle(lock);
    native_tabbar::TabState restored;
    Require(!saved && changed.NeedsSave(), "legacy failure not reported");
    Require(restored.Load() && restored.ExportRestoreState() == original.ExportRestoreState(),
        "failed first v2 commit changed legacy state");
    Require(changed.Save(), "legacy migration retry");
    Require(restored.Load() && restored.ExportRestoreState() == changed.ExportRestoreState(), "legacy retry not committed");
}

void RunCloseAbsorptionSerializationTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "close absorption OLE");
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    ReviewWindows windows;
    HWND host = windows.Add(wc.lpszClassName), candidate = windows.Add(wc.lpszClassName), bar = windows.Add(L"STATIC", host);
    State state; g_state = &state;
    struct Clear { ~Clear() { g_state = nullptr; } } clear;
    const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    state.explorer = state.normalExplorer = host; state.tabBar = bar;
    state.tabState.AddNew(root); state.tabState.AddNew(L"shell:MyComputerFolder"); state.tabState.SetActiveIndex(0);
    state.pendingCloseIndex = 0; state.pendingClosePaths = state.tabState.Paths(); Require(state.pendingCloseDestination.Assign(L"shell:MyComputerFolder"), "location fixture allocation");
    state.desktopCandidate = candidate;
    state.shellExplorer.SetTestLocation(candidate, power);
    Require(!AbsorbExplorer(candidate, false) && state.tabState.Paths() == state.pendingClosePaths && state.explorer == host,
        "absorption changed a pending close transaction");
    Require(CompletePendingTabClose(), "serialized close did not complete");
    state.pendingCloseIndex = static_cast<size_t>(-1);
    state.shellExplorer.SetTestLocation(candidate, power);
    Require(AbsorbExplorer(candidate, false) && state.tabState.Paths().size() == 2,
        "candidate could not be absorbed after close");
}

void RunDetachSourceRetentionTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "detach retention OLE");
    struct Reset {
        ~Reset() { g_state = nullptr; acceptTestLaunch = false; OleUninitialize(); }
    } reset;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    for (int scenario = 0; scenario < 8; ++scenario) {
        ReviewWindows windows; TabStateFileBackup backup; State state; g_state = &state;
        HWND host = windows.Add(), bar = windows.Add(L"STATIC", host);
        state.explorer = state.normalExplorer = host; state.tabBar = bar;
        state.tabState.AddObservedLocation(L"C:\\Windows");
        if (scenario != 5) {
            state.tabState.AddObservedLocation(L"C:\\Windows\\System32");
            state.tabState.AddObservedLocation(scenario == 7 ? L"C:\\Windows\\Temp" : L"C:\\Windows\\System32");
            state.tabState.SetActiveIndex(0);
        }
        const size_t source = scenario == 4 || scenario == 5 ? 0 : 1;
        const auto original = state.tabState.Paths();
        const std::wstring target(original[source]);
        HWND existing = windows.Add(wc.lpszClassName);
        ShowWindow(existing, SW_SHOWNOACTIVATE);
        state.shellExplorer.SetTestLocation(existing, target);
        acceptTestLaunch = scenario != 7;
        holdTestLaunch = scenario == 7;
        struct ReleaseLaunch { ~ReleaseLaunch() { holdTestLaunch = false; } } releaseLaunch;
        const int launchesBefore = launches;
        state.dragging = true; state.dragIndex = source;
        TabBarProc(bar, WM_LBUTTONUP, 0, MAKELPARAM(30000, 30000));
        Require(state.tabState.Paths() == original && state.tabState.ClosedPaths().empty() &&
            !state.pendingTabs && state.pendingCloseIndex == static_cast<size_t>(-1),
            "accepted detach launch closed the source before destination confirmation");
        if (scenario == 7) {
            const ULONGLONG deadline = GetTickCount64() + 2000;
            while (launches == launchesBefore && GetTickCount64() < deadline) Sleep(1);
            Require(launches == launchesBefore + 1 && launchThread != GetCurrentThreadId() &&
                !state.detachedLaunch.ready(), "detach did not release the UI during ShellExecute");
            HWND unrelated = windows.Add(wc.lpszClassName);
            ShowWindow(unrelated, SW_SHOWNOACTIVATE);
            state.shellExplorer.SetTestLocation(unrelated, target);
            PresentDetachedExplorer();
            Require(!state.detachedPresentedWindow && state.tabState.Paths() == original,
                "unaccepted launch claimed a matching window");

            RECT client{};
            GetClientRect(bar, &client);
            const auto layout = LayoutTabs(client.right, original.size(), GetDpiForWindow(bar));
            const LPARAM click = MAKELPARAM(layout.rects[2].left + 4, layout.rects[2].top + 8);
            TabBarProc(bar, WM_LBUTTONDOWN, MK_LBUTTON, click);
            TabBarProc(bar, WM_LBUTTONUP, 0, click);
            Require(DisplayedActiveTab() == 2 && state.pendingTabs && !state.detachedLaunch.ready(),
                "tab click did not select another tab while the launch was blocked");
            const std::wstring selected(original[2]);
            state.shellExplorer.SetTestOperation(3, host, selected, true, L"available");
            state.shellExplorer.SetTestOperation(0, host, L"0" + selected, true);
            Require(PollTabAvailability() && PollPendingNavigation(), "selection did not navigate during launch");
            state.shellExplorer.SetTestLocation(host, selected);
            Require(PollActiveExplorerLocation() && !state.pendingTabs && state.tabState.ActiveIndex() == 2 &&
                !state.detachedLaunch.ready(), "selection did not commit while Explorer launch was blocked");
            const int warnings = testWarnings;
            holdTestLaunch = false;
            Require(state.detachedLaunch.ready(5000), "failed detach worker timeout");
            PresentDetachedExplorer();
            Require(!state.detachedPresentationPending && !state.detachedDragTokenUntil &&
                state.tabState.Paths() == original && state.tabState.ClosedPaths().empty() &&
                DisplayedActiveTab() == 2 && testWarnings == warnings + 1,
                "failed detach removed its source or disturbed the later selection");
            std::cout << "PASS tab click during blocked Explorer launch and source retention on failure\n";
            continue;
        }
        Require(state.detachedLaunch.ready(5000), "detach worker timeout");
        PresentDetachedExplorer();
        Require(state.tabState.Paths() == original && state.detachedPresentationPending,
            "existing same-location window confirmed detach");
        if (scenario == 1) {
            const int before = launches;
            Require(!OpenIndependentExplorer(bar, original[0]) &&
                !OpenIndependentExplorer(bar, original[0], true) && launches == before,
                "overlapping open or detach replaced the pending source");
        }
        if (scenario == 6) {
            // Explorer COM registration can recover after a timed-out 4-second query.
            // Model six elapsed seconds without sleeping or changing the system clock.
            Require(state.detachedDragTokenUntil > GetTickCount64() + 6000,
                "detach confirmation expires before a delayed Shell query can recover");
            state.detachedDragTokenUntil -= 6000;
            PresentDetachedExplorer();
            Require(state.detachedPresentationPending && state.tabState.Paths() == original,
                "delayed detach discarded its pending source");
        }
        if (scenario != 0) {
            HWND destination = windows.Add(wc.lpszClassName);
            ShowWindow(destination, SW_SHOWNOACTIVATE);
            if (scenario == 1) {
                state.shellExplorer.SetTestLocation(destination, L"");
                PresentDetachedExplorer();
                Require(state.tabState.Paths() == original && state.tabState.ClosedPaths().empty() &&
                    state.detachedPresentationPending && state.detachedPresentedWindow == nullptr,
                    "unconfirmed window was presented or source was closed");
            }
            state.shellExplorer.SetTestLocation(destination, scenario == 2 ? L"C:\\Windows\\Temp" : target);
            if (scenario == 3) state.tabState.Move(1, 0);
            const auto before = state.tabState.Paths();
            if (scenario == 4)
                state.shellExplorer.SetTestOperation(0, host, L"0" + std::wstring(original[1]), true);
            PresentDetachedExplorer();
            if (scenario == 1 || scenario == 6) {
                Require(state.tabState.Paths() == std::vector<std::wstring>{std::wstring(original[0]), std::wstring(original[2])} &&
                    state.tabState.ClosedPaths() == std::vector<std::wstring>{target},
                    "confirmed detach did not close exactly one duplicate source");
                PresentDetachedExplorer();
                Require(state.tabState.Paths().size() == 2 && state.tabState.ClosedPaths().size() == 1,
                    "confirmed detach closed its source twice");
            } else if (scenario == 2) {
                Require(!state.detachedPresentedWindow && state.tabState.Paths() == before &&
                    state.tabState.ClosedPaths().empty(), "unrelated Explorer was presented or source was closed");
            } else if (scenario == 4) {
                Require(state.pendingCloseIndex == source && state.tabState.Paths() == original &&
                    state.detachedPresentationPending, "active detach bypassed asynchronous close");
                Require(CompletePendingTabClose(), "confirmed active detach close failed");
                state.pendingCloseIndex = static_cast<size_t>(-1); state.navigationTarget.clear();
                PresentDetachedExplorer();
                Require(state.tabState.Paths().size() == 2 && !state.detachedPresentationPending,
                    "active detach did not finish presentation after close");
            } else if (scenario == 5) {
                MSG close{};
                Require(state.tabState.Paths().empty() && state.tabState.ClosedPaths() == original &&
                    PeekMessageW(&close, host, WM_CLOSE, WM_CLOSE, PM_REMOVE) && close.wParam == 0 && close.lParam == 0 &&
                    !PeekMessageW(&close, destination, WM_CLOSE, WM_CLOSE, PM_REMOVE) &&
                    !PeekMessageW(&close, destination, WM_SYSCOMMAND, WM_SYSCOMMAND, PM_REMOVE),
                    "last-tab detach must close only the original Explorer");
            } else Require(state.tabState.Paths() == before && state.tabState.ClosedPaths().empty(),
                "unconfirmed or stale detach closed a tab");
        }
        if (scenario == 0 || scenario == 2) {
            state.detachedDragTokenUntil = 0;
            PresentDetachedExplorer();
            Require(!state.detachedPresentationPending && state.tabState.Paths() == original &&
                state.tabState.ClosedPaths().empty(), "detach timeout did not retain the source");
        }
    }
}

void RunControlPanelDetachReabsorptionTests() {
    RunDetachSourceRetentionTests();
    Require(SUCCEEDED(OleInitialize(nullptr)), "detach reabsorption OLE");
    struct Ole { ~Ole() { OleUninitialize(); } } ole;
    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    for (const std::wstring& location : {root, power}) {
        ReviewWindows windows; State state; g_state = &state;
        struct Clear { ~Clear() { g_state = nullptr; } } clear;
        HWND host = windows.Add(wc.lpszClassName), candidate = windows.Add(wc.lpszClassName);
        HWND source = windows.Add(wc.lpszClassName);
        state.explorer = state.normalExplorer = host;
        state.tabBar = windows.Add(L"STATIC", host);
        state.tabState.AddObservedLocation(root);
        state.shellExplorer.SetTestLocation(host, root);
        state.shellExplorer.SetTestLocation(candidate, location);
        *state.newExplorerWindows.GetOrAdd(candidate) = GetTickCount64();
        Require(state.detachedDragLocation.Assign(location), "location fixture allocation");
        state.detachedDragTokenUntil = GetTickCount64() + 5000;
        Require(!TryAbsorbControlPanelExplorer(candidate) && state.explorer == host,
            "detached Control Panel was automatically reabsorbed");
        QueueDesktopCandidate(candidate);
        ProcessPendingAbsorption();
        Require(!state.desktopCandidate && !state.pendingSource, "detached external candidate was absorbed");
        state.detachedDragTokenUntil = GetTickCount64() - 1;
        QueueDesktopCandidate(candidate);
        Require(!state.desktopCandidate, "detached window was queued again after its launch token expired");
        state.detachedDragTokenUntil = GetTickCount64() + 5000;
        Require(state.openingControlPanel.Assign(location), "location fixture allocation");
        state.openingControlPanelStarted = GetTickCount64();
        Require(state.navigationTarget.Assign(location), "location fixture allocation");
        state.navigationStarted = GetTickCount64();
        state.pendingSource = source;
        Require(state.pendingLocation.Assign(location), "location fixture allocation");
        state.pendingStarted = GetTickCount64();
        const auto original = state.tabState.ExportRestoreState();
        Require(TryAbsorbControlPanelExplorer(candidate) && state.explorer == candidate &&
            state.controlPanelExplorer == candidate && state.openingControlPanel.empty(),
            "explicit Control Panel destination blocked by detach protection");
        Require(state.pendingSource == source && IsWindow(source) &&
            state.tabState.ExportRestoreState() == original,
            "host preparation prematurely committed absorption or closed its source");
        Require(state.detachedDragTokenUntil > GetTickCount64() && state.detachedDragLocation == location,
            "explicit destination removed automatic detach protection");
    }
}

void CollectAbsorptionSave(std::wstring_view sourceLocation = {}) {
    if (!g_state->absorptionSave) return;
    Require(g_state->tabSave.ready(10000), "absorption save timeout");
    const auto& save = *g_state->absorptionSave;
    g_state->shellExplorer.SetTestLocation(save.source, sourceLocation.empty() ? g_state->pendingLocation.View() : sourceLocation);
    g_state->shellExplorer.SetTestLocation(save.destination, save.arrived.View());
    PollTabSave();
}

void CollectTabWrites() {
    while (g_state->tabSave.valid()) {
        Require(g_state->tabSave.ready(10000), "tab save timeout");
        PollTabSave();
        Require(!g_state->pendingTabs && !g_state->absorptionSave, "tab save still awaiting tab transaction");
    }
}

void RunAbsorptionNavigationOutcomeTests() {
    // Arrival alone must not override a failed/expired navigation operation.
    for (bool desktop : {false, true}) for (int outcome : {0, 1, 2, 3, 4}) {
        ReviewWindows windows;
        TabStateFileBackup backup;
        State state; g_state = &state;
        struct Reset { ~Reset() { g_state = nullptr; fakeForeground = nullptr; rejectForeground = false; } } reset;
        const HWND host = windows.Add(), source = windows.Add();
        state.explorer = state.normalExplorer = host;
        state.messageWindow = windows.Add();
        ShowWindow(host, SW_SHOWNOACTIVATE);
        ShowWindow(source, SW_SHOWNOACTIVATE);
        fakeForeground = host; rejectForeground = true;
        const std::wstring original = LR"(C:\Windows)", target = LR"(C:\Windows\System32)";
        state.tabState.AddObservedLocation(original);
        Require(state.tabState.Save(), "absorption outcome baseline save");
        const std::wstring before = state.tabState.ExportRestoreState();
        Require(state.explorerLocation.Assign(original), "location fixture allocation");
        state.pendingSource = source;
        Require(state.navigationTarget.Assign(target), "navigation fixture allocation"); state.pendingLocation = state.navigationTarget;
        state.pendingStarted = state.navigationStarted = GetTickCount64();
        if (outcome == 2) state.navigationStarted -= 5001;
        state.pendingSourceWasDesktopCandidate = desktop;
        state.pendingReuseExisting = desktop;
        const ULONGLONG launchDeadline = GetTickCount64() + 5000;
        state.desktopLaunchTokenUntil = state.desktopReuseTokenUntil = launchDeadline;
        RECT originalRect{}; GetWindowRect(source, &originalRect);
        if (desktop) ParkDesktopCandidate(source);
        state.shellExplorer.SetTestTitle(original, L"Windows");
        state.shellExplorer.SetTestTitle(target, L"System32");
        state.shellExplorer.SetTestDeferredComparisons(true);
        state.shellExplorer.SetTestLocation(host, target);
        state.shellExplorer.SetTestLocation(source, target);
        state.shellExplorer.SetTestOperation(0, host, L"0" + target, outcome != 0);
        std::optional<native_tabbar::UserDataWriteLock> lock;
        if (outcome == 3) {
            lock.emplace(native_tabbar::UserDataFile(L"tabs.txt"));
            Require(static_cast<bool>(*lock), "lock absorption save");
        }
        PollExplorer();
        // Desktop identity comparisons can require a second poll.
        if (outcome != 0 && outcome != 2 && state.pendingSource && !state.absorptionSave) PollExplorer();
        if (outcome != 0 && outcome != 2) {
            MSG premature{};
            Require(state.absorptionSave && state.pendingSource == source && state.tabState.Paths().size() == 1 &&
                !PeekMessageW(&premature, source, WM_CLOSE, WM_CLOSE, PM_REMOVE), "source closed before save completion");
            CollectAbsorptionSave(outcome == 4 ? std::wstring_view(original) : std::wstring_view{});
            lock.reset();
            CollectTabWrites();
        }
        MSG message{};
        const bool closed = PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE;
        Require(state.desktopLaunchTokenUntil == launchDeadline &&
            state.desktopReuseTokenUntil == (desktop && outcome == 1 ? 0 : launchDeadline),
            "only successful desktop absorption should consume same-host reuse");
        if (outcome == 1) {
            Require(closed && !state.pendingSource && state.tabState.Paths().size() == 2 &&
                state.tabState.Paths().back() == target, "successful absorption did not commit and close source");
        } else {
            Require(!closed && !state.pendingSource && state.pendingLocation.empty() &&
                state.pendingSelectedItems.View().empty() && !state.pendingReuseExisting && !state.pendingSourceWasDesktopCandidate,
                "failed navigation retained absorption or closed source");
            Require(state.tabState.ExportRestoreState() == before && state.navigationTarget == original,
                "failed absorption changed tabs/history or did not request original location");
            native_tabbar::TabState restored;
            Require(restored.Load() && restored.ExportRestoreState() == before, "failed absorption changed persisted state");
            RECT restoredRect{}; GetWindowRect(source, &restoredRect);
            Require(IsWindowVisible(source) && EqualRect(&originalRect, &restoredRect) && state.parkedCandidates.empty(),
                "failed absorption did not restore source placement");
            state.shellExplorer.SetTestLocation(host, target);
            state.shellExplorer.SetTestLocation(source, target);
            ProcessPendingAbsorption();
            Require(state.tabState.ExportRestoreState() == before &&
                !PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE), "late arrival replayed cancelled absorption");
        }
    }
}

void RunEmptySelectionAbsorptionTests() {
    ReviewWindows windows;
    HWND host = windows.Add(), source = windows.Add();
    const std::wstring location = L"shell:MyComputerFolder";
    // A pending query, failed query and successful zero-item query are distinct.
    native_tabbar::ShellExplorer shell;
    std::vector<std::wstring> items{L"stale"};
    bool known = true;
    native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> query;
    shell.SetTestPendingOperation(1, source, L"", OpenTestResult(query));
    Require(!shell.GetSelectedItems(source, items, &known) && !known && items.empty(),
        "pending selection query retained stale success/data");
    query.publish(native_tabbar::ShellTextResult::ForTest(true, L""));
    Require(shell.GetSelectedItems(source, items, &known) && known && items.empty(),
        "successful empty selection was treated as unknown");
    shell.SetTestOperation(1, source, L"", true, std::wstring(L"one\0", 4));
    Require(shell.GetSelectedItems(source, items, &known) && known && items == std::vector<std::wstring>{L"one"},
        "successful nonempty selection lost its success state");
    shell.SetTestOperation(1, source, L"", false);
    Require(shell.GetSelectedItems(source, items, &known) && !known && items.empty(),
        "failed optional query was treated as a known empty selection");

    for (bool querySucceeded : {false, true}) for (bool selectionSucceeded : {false, true}) {
        State state; g_state = &state;
        struct Clear { ~Clear() { g_state = nullptr; } } clear;
        state.explorer = state.normalExplorer = host;
        state.tabState.AddNew(location);
        state.shellExplorer.SetTestOperation(1, source, L"", querySucceeded);
        Require(state.shellExplorer.GetSelectedItems(source, state.pendingSelectedItems, &state.pendingSelectionKnown),
            "optional selection query did not complete");
        state.pendingSource = source; Require(state.pendingLocation.Assign(location), "location fixture allocation"); state.pendingStarted = GetTickCount64();
        state.shellExplorer.SetTestLocation(host, location); state.shellExplorer.SetTestLocation(source, location);
        native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> selection;
        state.shellExplorer.SetTestPendingOperation(2, host, L"", OpenTestResult(selection));
        ProcessPendingAbsorption();
        MSG message{};
        if (querySucceeded) {
            Require(state.pendingSource == source && state.tabState.Paths().size() == 1 &&
                !PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE),
                "known empty selection committed before deselection completed");
            selection.publish(native_tabbar::ShellTextResult::ForTest(selectionSucceeded, L""));
            state.shellExplorer.SetTestLocation(host, location); state.shellExplorer.SetTestLocation(source, location);
            ProcessPendingAbsorption();
            CollectAbsorptionSave();
            Require(!state.pendingSource && !state.pendingSelectionKnown &&
                state.tabState.Paths().size() == (selectionSucceeded ? 2 : 1) &&
                (PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE) == selectionSucceeded,
                "empty selection failure/success did not cancel/commit absorption correctly");
        } else {
            CollectAbsorptionSave();
            Require(!state.pendingSource && !state.pendingSelectionKnown && state.tabState.Paths().size() == 2 &&
                PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE),
                "unavailable selection prevented absorption or issued deselection");
            // The seeded operation must be untouched when the query failed.
            selection.publish(native_tabbar::ShellTextResult::ForTest(false, L""));
            Require(state.shellExplorer.PollSelection(host, {}) == -1, "unknown selection consumed the deselection operation");
        }
    }
}

void RunSelectionFailureAbsorptionTests() {
    RunAbsorptionNavigationOutcomeTests();
    ReviewWindows windows;
    State state; g_state = &state;
    struct Clear { ~Clear() { g_state = nullptr; } } clear;
    HWND host = windows.Add(), source = windows.Add();
    const std::wstring location = L"shell:MyComputerFolder";
    state.explorer = state.normalExplorer = host;
    state.tabState.AddNew(location);
    state.pendingSource = source; Require(state.pendingLocation.Assign(location), "location fixture allocation"); state.pendingStarted = GetTickCount64();
    state.pendingSelectedItems.Assign({L"one\0", 4});
    state.pendingSelectionKnown = true;
    state.shellExplorer.SetTestLocation(host, location); state.shellExplorer.SetTestLocation(source, location);
    state.shellExplorer.SetTestOperation(2, host, std::wstring(L"one\0", 4), false);
    ProcessPendingAbsorption();
    Require(!state.pendingSource && state.pendingSelectedItems.View().empty() && state.tabState.Paths().size() == 1,
        "terminal selection failure remained pending and can replay");
    MSG message{};
    Require(!PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE), "failed absorption closed source");
    // A background caller can be denied foreground activation by Windows.
    HWND occluder = windows.Add();
    ShowWindow(host, SW_SHOWNOACTIVATE);
    ShowWindow(occluder, SW_SHOWNOACTIVATE);
    SetWindowPos(occluder, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    rejectForeground = true;
    struct ForegroundReset { ~ForegroundReset() { rejectForeground = false; } } foregroundReset;
    for (bool minimized : {false, true}) {
        if (minimized) ShowWindow(host, SW_MINIMIZE);
        state.pendingSource = source; Require(state.pendingLocation.Assign(location), "location fixture allocation"); state.pendingStarted = GetTickCount64();
        state.pendingSourceWasDesktopCandidate = true; state.desktopLaunchTokenUntil = GetTickCount64() + 5000;
        state.shellExplorer.SetTestLocation(host, location); state.shellExplorer.SetTestLocation(source, location);
        ProcessPendingAbsorption();
        CollectAbsorptionSave();
        Require(!state.pendingSource && PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE),
            "successful absorption did not close source");
        Require(IsWindowVisible(host) && !IsIconic(host), "absorbed destination remained minimized");
        Require(state.desktopLaunchTokenUntil > GetTickCount64(), "completed absorption discarded later desktop launches");
        for (HWND above = GetWindow(host, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV))
            Require(above != occluder, "absorbed destination remained behind another application");
        Require(!(GetWindowLongPtrW(host, GWL_EXSTYLE) & WS_EX_TOPMOST), "destination became globally topmost");
    }
    transferSource = source;
    struct TransferReset { ~TransferReset() {
        transferSource = transferDestination = nullptr; destinationInputAttached = false;
        transferAttached = denyTransfer = false; fakeForeground = nullptr;
    } } transferReset;
    transferAttaches = transferDetaches = unattachedForegroundCalls = 0;
    fakeForeground = source;
    PresentOpenedExplorer(source);
    Require(fakeForeground == host && transferAttaches == 1 && transferDetaches == 1 && !transferAttached,
        "foreground source was not transferred and detached");
    Require(unattachedForegroundCalls == 0, "foreground request preceded input attachment, triggering taskbar attention");
    fakeForeground = occluder;
    PresentOpenedExplorer(source);
    Require(fakeForeground == occluder && transferAttaches == 1,
        "input was attached to an unrelated foreground application");
    fakeForeground = source; denyTransfer = true;
    PresentOpenedExplorer(source);
    Require(fakeForeground == source && transferAttaches == 2 && transferDetaches == 1 && !transferAttached,
        "failed input attachment was treated as a successful transfer");

    transferDestination = host; denyTransfer = false; fakeForeground = source;
    transferAttaches = transferDetaches = 0;
    const int beforeSharedActivation = foregroundRequests;
    PresentOpenedExplorer(source);
    Require(transferAttaches == 2 && transferDetaches == 2 && !destinationInputAttached && !transferAttached,
        "destination and source input queues were not both connected and released");
    Require(foregroundRequests == beforeSharedActivation + 1 && fakeForeground == host,
        "shared foreground state skipped destination activation");
    for (HWND above = GetWindow(host, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV))
        Require(above != source, "input detachment restored the source above the destination");
    Require(!(GetWindowLongPtrW(host, GWL_EXSTYLE) & WS_EX_TOPMOST), "final stacking became permanently topmost");
    transferDestination = nullptr;

    WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"CabinetWClass";
    RegisterClassW(&wc);
    HWND existing = windows.Add(wc.lpszClassName);
    ShowWindow(existing, SW_SHOWNOACTIVATE);
    state.shellExplorer.SetTestLocation(existing, location);
    acceptTestLaunch = true;
    struct LaunchReset { ~LaunchReset() { acceptTestLaunch = false; } } launchReset;
    Require(OpenIndependentExplorer(host, location, true), "detach launch failed");
    Require(state.detachedLaunch.ready(5000), "detach worker timeout");
    transferSource = host; fakeForeground = host; denyTransfer = false;
    const int beforePresentation = foregroundRequests;
    PresentDetachedExplorer();
    Require(state.detachedPresentationPending && foregroundRequests == beforePresentation,
        "detach activated an existing same-location window");
    HWND detached = windows.Add(wc.lpszClassName);
    state.shellExplorer.SetTestLocation(detached, L"");
    ShowWindow(detached, SW_SHOWNOACTIVATE);
    SetWindowPos(occluder, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    // Match the destination before foreground transfer, even while source close is pending.
    transferSource = occluder; fakeForeground = occluder;
    const int beforeDetachedTransfer = transferAttaches;
    const auto sourcePaths = state.tabState.Paths();
    state.pendingCloseIndex = 0;
    PresentDetachedExplorer();
    Require(fakeForeground == occluder && foregroundRequests == beforePresentation,
        "unconfirmed detach took foreground");
    state.shellExplorer.SetTestLocation(detached, L"C:\\Unrelated");
    PresentDetachedExplorer();
    Require(fakeForeground == occluder && foregroundRequests == beforePresentation,
        "unrelated Explorer took foreground");
    state.shellExplorer.SetTestLocation(detached, location);
    PresentDetachedExplorer();
    Require(state.detachedPresentationPending && fakeForeground == detached &&
        foregroundRequests == beforePresentation + 1 && state.tabState.Paths() == sourcePaths,
        "confirmed detach waited for source close before presenting its new frame");
    Require(transferAttaches == beforeDetachedTransfer + 1 && !transferAttached,
        "detach did not transfer and release the current foreground input");
    state.pendingCloseIndex = static_cast<size_t>(-1);
    Require(state.navigationTarget.Assign(location), "location fixture allocation");
    PresentDetachedExplorer();
    Require(foregroundRequests == beforePresentation + 1, "detach repeatedly presented during source navigation");
    state.navigationTarget.clear();
    PresentDetachedExplorer();
    Require(!state.detachedPresentationPending && fakeForeground == detached && state.explorer == host,
        "detach did not finish after location confirmation");
    for (HWND above = GetWindow(detached, GW_HWNDPREV); above; above = GetWindow(above, GW_HWNDPREV))
        Require(above != occluder, "detached window remained behind another application");
    Require(!(GetWindowLongPtrW(detached, GWL_EXSTYLE) & WS_EX_TOPMOST), "detached window became permanently topmost");
    PresentDetachedExplorer();
    Require(foregroundRequests == beforePresentation + 1, "detach repeatedly stole foreground");
    Require(OpenIndependentExplorer(host, location, true), "second detach launch failed");
    Require(state.detachedLaunch.ready(5000), "second detach worker timeout");
    state.detachedDragTokenUntil = GetTickCount64();
    PresentDetachedExplorer();
    Require(!state.detachedPresentationPending && state.detachedExistingWindows.empty(), "expired detach retained presentation");
    acceptTestLaunch = false;
    Require(OpenIndependentExplorer(host, location, true) && state.detachedLaunch.ready(5000), "failure fixture launch");
    PresentDetachedExplorer();
    Require(!state.detachedPresentationPending &&
        state.detachedExistingWindows.empty(), "failed detach retained presentation");
}

void RunDesktopBatchPriorityTests() {
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    wchar_t windows[MAX_PATH]{};
    Require(GetWindowsDirectoryW(windows, ARRAYSIZE(windows)) > 0, "batch priority Windows path");
    const std::wstring target = windows;
    state.tabState.AddObservedLocation(L"shell:Windows");
    state.tabState.AddObservedLocation(target);
    state.tabState.AddObservedLocation(L"shell:Windows");
    state.tabState.AddObservedLocation(L"shell:System");
    const auto select = [&]() {
        DesktopLocationResult result = DesktopLocationResult::Pending;
        const ULONGLONG deadline = GetTickCount64() + 6000;
        do {
            result = AddOrActivateDesktopLocation(state.tabState, target);
            if (result == DesktopLocationResult::Pending) Sleep(1);
        } while (result == DesktopLocationResult::Pending && GetTickCount64() < deadline);
        Require(result == DesktopLocationResult::Changed, "batch priority comparison did not complete");
    };
    // An earlier Shell alias wins over a later literal match.
    select();
    Require(state.tabState.ActiveIndex() == 0 && state.tabState.Paths().size() == 4 &&
        state.tabState.Paths()[0] == target && !state.tabState.HasClosedTabs(), "literal match bypassed leftmost alias");
    // An active alias wins over that earlier exact match; duplicates remain.
    state.tabState.SetActiveIndex(2);
    select();
    Require(state.tabState.ActiveIndex() == 2 && state.tabState.Paths().size() == 4 &&
        state.tabState.Paths()[2] == target && !state.tabState.HasClosedTabs(), "active alias lost priority or duplicates");
    native_tabbar::ShellExplorer shell;
    std::vector<bool> matches;
    const auto waitBatch = [&](const std::vector<std::wstring>& paths) {
        int status = 0;
        const ULONGLONG deadline = GetTickCount64() + 6000;
        do {
            status = shell.CompareLocationBatch(paths, target, matches);
            if (!status) Sleep(1);
        } while (!status && GetTickCount64() < deadline);
        return status;
    };
    Require(waitBatch({target, L"shell:Windows", target}) == 1 && matches == std::vector<bool>({true, false, false}),
        "batch did not stop after its first equivalent candidate");
    // A changed list while the old request is pending must use its own snapshot.
    native_tabbar::ShellExplorer changing;
    const std::vector<std::wstring> oldPaths{L"shell:System", target};
    const std::vector<std::wstring> newPaths{target, L"shell:System"};
    Require(changing.CompareLocationBatch(oldPaths, target, matches) == 0, "old batch did not start asynchronously");
    int status = 0;
    const ULONGLONG deadline = GetTickCount64() + 6000;
    while (!status && GetTickCount64() < deadline) {
        status = changing.CompareLocationBatch(newPaths, target, matches);
        if (!status) Sleep(1);
    }
    Require(status == 1 && matches == std::vector<bool>({true, false}), "stale batch was applied to a changed list");
    Require(shell.CompareLocationBatch(std::vector<std::wstring>(256, target), target, matches) == -1 && matches.empty(),
        "oversized batch was accepted");
    const std::vector<std::wstring> oversized{std::wstring(4 * 1024 * 1024, L'A')};
    Require(waitBatch(oversized) == -1 && matches.empty(), "transport failure became a successful non-match");
    State fallback; g_state = &fallback;
    fallback.shellExplorer.SetTestDeferredComparisons(true);
    const std::wstring largeTarget = L"shell:" + std::wstring(2100000, L'A');
    fallback.tabState.AddObservedLocation(L"shell:System");
    fallback.tabState.AddObservedLocation(largeTarget);
    fallback.tabState.SetActiveIndex(0);
    const auto unchanged = fallback.tabState.Paths();
    DesktopLocationResult selected = DesktopLocationResult::Pending;
    for (int poll = 0; poll < 8 && selected == DesktopLocationResult::Pending; ++poll)
        selected = AddOrActivateDesktopLocation(fallback.tabState, largeTarget);
    Require(selected == DesktopLocationResult::Changed && fallback.tabState.ActiveIndex() == 1 && fallback.tabState.Paths() == unchanged &&
        !fallback.tabState.HasClosedTabs(), "oversized batch lost the compatible pair-query fallback");
}

void RunDesktopBatchDeadlineTests() {
    TabStateFileBackup backup;
    ReviewWindows windows;
    State state; g_state = &state;
    const std::wstring directory = native_tabbar::UserDataDirectory() + L"\\desktop-batch-deadline";
    CreateDirectoryW(native_tabbar::UserDataDirectory().c_str(), nullptr);
    Require(CreateDirectoryW(directory.c_str(), nullptr) != FALSE, "batch deadline directory");
    struct Folders {
        std::wstring root;
        std::vector<std::wstring> paths;
        ~Folders() { for (const auto& path : paths) RemoveDirectoryW(path.c_str()); RemoveDirectoryW(root.c_str()); }
    } folders{directory, {}};
    for (int i = 0; i < 200; ++i) {
        const std::wstring path = directory + L"\\item-" + std::to_wstring(i);
        Require(CreateDirectoryW(path.c_str(), nullptr) != FALSE, "batch deadline folder");
        folders.paths.push_back(path);
        Require(state.tabState.AddObservedLocation(path), "batch deadline tab");
    }
    state.tabState.SetActiveIndex(0);
    const auto original = state.tabState.Paths();
    const std::wstring target(original.back());
    state.explorer = state.normalExplorer = windows.Add();
    HWND source = windows.Add();
    state.pendingSource = source;
    Require(state.pendingLocation.Assign(target), "location fixture allocation");
    state.pendingReuseExisting = true;
    state.pendingStarted = GetTickCount64();
    const ULONGLONG started = state.pendingStarted;
    // Only live-window locations are injected. Identity comparisons use real
    // Shell helper processes and the actual absorption deadline, with cold caches.
    while (state.pendingSource && GetTickCount64() - started < 6000) {
        state.shellExplorer.SetTestLocation(state.explorer, target);
        state.shellExplorer.SetTestLocation(source, target);
        ProcessPendingAbsorption();
        Sleep(1);
    }
    std::cout << "Cold 200-tab desktop absorption ms: " << GetTickCount64() - started << '\n';
    Require(!state.pendingSource && state.tabState.ActiveIndex() == 199 && state.tabState.Paths() == original &&
        !state.tabState.HasClosedTabs(), "cold desktop search timed out before its existing last tab");
    MSG message{};
    Require(PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE,
        "successful batch absorption did not close the source");
}

void RunLargeDesktopComparisonTests() {
    State state; g_state = &state;
    struct Clear { ~Clear() { g_state = nullptr; } } clear;
    state.shellExplorer.SetTestDeferredComparisons(true);
    for (int i = 0; i < 254; ++i) state.tabState.AddObservedLocation(L"C:\\comparison-" + std::to_wstring(i));
    const auto original = state.tabState.Paths();
    DesktopLocationResult result = DesktopLocationResult::Pending;
    for (int poll = 0; poll < 700 && result == DesktopLocationResult::Pending; ++poll)
        result = AddOrActivateDesktopLocation(state.tabState, L"C:\\new-target");
    Require(result == DesktopLocationResult::Changed && state.tabState.Paths().size() == 255 &&
        state.tabState.Paths().back() == L"C:\\new-target", "bounded cache prevented desktop search from completing");
    Require(std::equal(original.begin(), original.end(), state.tabState.Paths().begin()), "large search reordered tabs");
    result = DesktopLocationResult::Pending;
    for (int poll = 0; poll < 700 && result == DesktopLocationResult::Pending; ++poll)
        result = AddOrActivateDesktopLocation(state.tabState, L"C:\\overflow");
    Require(result == DesktopLocationResult::Rejected && state.tabState.Paths().size() == 255 &&
        state.tabState.Paths().back() == L"C:\\new-target", "full desktop search replaced existing tab");
    result = AddOrActivateDesktopLocation(state.tabState, L"C:\\new-target");
    Require(result == DesktopLocationResult::Unchanged, "full desktop list cannot reuse existing tab");
    // Searching for a new tab must overlap navigation, without committing early.
    ReviewWindows windows;
    HWND host = windows.Add(), source = windows.Add();
    State pending; g_state = &pending;
    pending.shellExplorer.SetTestDeferredComparisons(true);
    pending.desktopCandidate = source;
    pending.shellExplorer.SetTestOperation(4, source, L"first", true, L"1");
    Require(CheckDesktopCandidateTarget(source, L"first") == 1 && pending.shellExplorer.TestOperationCount() == 0,
        "desktop eligibility fixture did not complete");
    Require(CheckDesktopCandidateTarget(source, L"first") == 1 && pending.shellExplorer.TestOperationCount() == 0,
        "same candidate restarted desktop eligibility while awaiting selection");
    pending.shellExplorer.SetTestOperation(4, source, L"second", true, L"0");
    Require(CheckDesktopCandidateTarget(source, L"second") == -1, "changed location reused desktop eligibility");
    pending.shellExplorer.SetTestOperation(4, source, L"first", true, L"1");
    Require(CheckDesktopCandidateTarget(source, L"first") == 1, "desktop eligibility retry failed");
    pending.shellExplorer.SetTestOperation(4, host, L"first", true, L"0");
    Require(CheckDesktopCandidateTarget(host, L"first") == -1, "different window reused desktop eligibility");
    pending.desktopCandidate = nullptr;
    pending.explorer = pending.normalExplorer = host;
    pending.tabState.AddObservedLocation(LR"(C:\Windows)");
    pending.pendingSource = source;
    Require(pending.pendingLocation.Assign(LR"(C:\Windows\System32)"), "location fixture allocation");
    pending.pendingReuseExisting = true;
    pending.pendingStarted = GetTickCount64();
    pending.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
    pending.shellExplorer.SetTestLocation(source, pending.pendingLocation);
    ProcessPendingAbsorption();
    Require(pending.desktopSearch.target == pending.pendingLocation,
        "desktop comparison did not start while navigation was pending");
    for (int poll = 0; poll < 8; ++poll) {
        pending.shellExplorer.SetTestLocation(host, LR"(C:\Windows)");
        pending.shellExplorer.SetTestLocation(source, pending.pendingLocation);
        ProcessPendingAbsorption();
    }
    MSG message{};
    Require(pending.pendingSource == source && pending.tabState.Paths().size() == 1 &&
        !PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE), "preflight committed before destination arrived");
    for (int poll = 0; poll < 8 && pending.pendingSource; ++poll) {
        pending.shellExplorer.SetTestLocation(host, pending.pendingLocation);
        pending.shellExplorer.SetTestLocation(source, pending.pendingLocation);
        ProcessPendingAbsorption();
    }
    CollectAbsorptionSave();
    Require(!pending.pendingSource && pending.tabState.Paths().size() == 2 &&
        pending.tabState.Paths().back() == LR"(C:\Windows\System32)" && pending.tabState.ActiveIndex() == 1 &&
        !pending.tabState.HasClosedTabs(), "preflight changed append, selection, or history semantics");
}

void RunTabLimitAbsorptionTests() {
    // A failed desktop search must not publish the arrival over the active tab.
    for (bool searchStarted : {false, true}) {
        TabStateFileBackup backup;
        ReviewWindows windows;
        State state; g_state = &state;
        state.explorer = state.normalExplorer = windows.Add();
        state.tabBar = windows.Add(); state.messageWindow = windows.Add();
        HWND source = windows.Add();
        Require(state.tabState.AddObservedLocation(L"C:\\Windows") && state.tabState.Save(), "absorption baseline");
        const auto original = state.tabState.ExportRestoreState();
        state.pendingSource = source;
        state.pendingReuseExisting = state.pendingSourceWasDesktopCandidate = true;
        Require(state.pendingLocation.Assign(L"C:\\Windows\\System32"), "absorption target");
        if (searchStarted) {
            // Skip the completed non-match so the next allocation is the new tab.
            state.desktopSearch.target = state.pendingLocation;
            state.desktopSearch.paths = state.tabState.Paths();
            state.desktopSearch.active = state.tabState.ActiveIndex();
            state.desktopSearch.activeChecked = true;
            state.desktopSearch.started = GetTickCount64();
        }
        state.pendingStarted = GetTickCount64();
        state.shellExplorer.SetTestLocation(state.explorer, state.pendingLocation);
        state.shellExplorer.SetTestLocation(source, state.pendingLocation);
        {
            AllocationFailure fail;
            ProcessPendingAbsorption();
        }
        MSG message{};
        native_tabbar::TabState saved;
        Require(!state.pendingSource && state.tabState.ExportRestoreState() == original &&
            !PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE) &&
            saved.Load() && saved.ExportRestoreState() == original, "allocation failure committed absorption or closed source");
    }
    ReviewWindows windows; State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(); state.messageWindow = windows.Add();
    HWND source = windows.Add();
    for (size_t i = 0; i < native_tabbar::TabState::kMaximumTabs; ++i)
        state.tabState.AddObservedLocation(L"C:\\Windows");
    const std::wstring original = state.tabState.ExportRestoreState();
    state.shellExplorer.SetTestDeferredComparisons(true);
    state.pendingSource = source;
    Require(state.pendingLocation.Assign(L"C:\\Windows\\System32"), "location fixture allocation");
    state.pendingReuseExisting = true;
    state.pendingStarted = GetTickCount64();
    for (int poll = 0; poll < 8 && state.pendingSource; ++poll) {
        state.shellExplorer.SetTestLocation(state.explorer, state.pendingLocation);
        state.shellExplorer.SetTestLocation(source, state.pendingLocation);
        ProcessPendingAbsorption();
    }
    MSG message{};
    Require(!state.pendingSource && state.tabState.ExportRestoreState() == original &&
        !PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE), "full absorption lost source or replaced tab");
}

void RunPublisherLockTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "publisher OLE");
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    TabStateFileBackup backup;
    native_tabbar::TabState original; original.AddNew(L"shell:MyComputerFolder");
    Require(original.Save(), "publisher baseline");
    auto changed = original; changed.AddNew(L"shell:RecycleBinFolder");
    {
        native_tabbar::UserDataWriteLock other(native_tabbar::UserDataFile(L"tabs.txt"));
        Require(static_cast<bool>(other), "publisher lock fixture");
        Require(!changed.Save() && changed.NeedsSave(), "concurrent publisher entered commit");
        native_tabbar::TabState restored;
        Require(restored.Load() && restored.ExportRestoreState() == original.ExportRestoreState(), "busy publisher changed saved state");
    }
    Require(changed.Save(), "publisher retry after release");
    native_tabbar::NativeSettings settings;
    {
        native_tabbar::UserDataWriteLock other(native_tabbar::UserDataFile(L"settings.xml"));
        Require(static_cast<bool>(other) && !settings.Save(), "settings publisher was not serialized");
    }
    Require(settings.Save(), "settings publisher retry");
}

void RunExtendedDriveRestoreTests() {
    TabStateFileBackup backup;
    const std::wstring directory = native_tabbar::UserDataDirectory();
    Require(directory.size() >= 3 && GetDriveTypeW(directory.substr(0, 3).c_str()) == DRIVE_FIXED,
        "restore fixture requires a fixed local drive");
    const std::wstring missing = directory + LR"(\absent)";
    const std::wstring extended = LR"(\\?\)" + directory;
    native_tabbar::TabState saved;
    Require(saved.AddObservedLocation(missing) && saved.AddObservedLocation(LR"(\\?\)" + missing) &&
        saved.AddObservedLocation(extended) && saved.Save(), "save extended drive fixture");
    native_tabbar::TabState restored;
    Require(restored.Load() && restored.Paths() == std::vector<std::wstring>{extended},
        "restore must keep the existing extended folder and discard both missing spellings");
}

void RunBoundedLegacyLoadTests() {
    const std::wstring directory = native_tabbar::UserDataDirectory();
    Require(CreateDirectoryW(directory.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS, "legacy fixture directory");
    TabStateFileBackup backup;
    DeleteFileW(native_tabbar::UserDataFile(L"tabs.snapshot.txt").c_str());
    const std::wstring file = native_tabbar::UserDataFile(L"tabs.txt");
    const std::string line = "C:\\legacy-folder\r\n";
    std::string prefix, tail;
    for (size_t i = 0; i < native_tabbar::TabState::kMaximumTabs; ++i) prefix += line;
    for (size_t i = 0; i < 1024; ++i) tail += line;
    const auto reject = [&](const std::string& suffix) {
        std::ofstream out(file, std::ios::binary);
        out << prefix << suffix;
        out.close();
        Require(!out.fail(), "write legacy limit fixture");
        native_tabbar::TabState state;
        const size_t start = allocationCount;
        const bool loaded = state.Load();
        const size_t allocations = allocationCount - start;
        Require(!loaded && state.IsSaveBlocked() && !state.Save(), "oversize legacy state was writable");
        return allocations;
    };
    const size_t oneExtra = reject(std::string(tail.size(), 'x'));
    Require(reject(tail) <= oneExtra + 2, "legacy restore allocated per excess line");
}

void RunBoundedTabListImportTests() {
    const std::wstring file = native_tabbar::UserDataFile(L"bounded-import.txt");
    struct Cleanup { const std::wstring& path; ~Cleanup() { DeleteFileW(path.c_str()); } } cleanup{file};
    const auto write = [&](const std::string& bytes) {
        std::ofstream out(file, std::ios::binary);
        out << bytes;
        out.close();
        Require(!out.fail(), "write bounded import fixture");
    };
    native_tabbar::TabState tabs;
    tabs.AddObservedLocation(L"shell:Desktop");
    tabs.RemoveAt(0);
    std::string full = "active=254\r\n";
    for (size_t i = 0; i < native_tabbar::TabState::kMaximumTabs; ++i)
        full += "C:\\folder-" + std::to_string(i) + "\r\n";
    write(full);
    Require(tabs.ImportTabList(file) && tabs.Paths().size() == 255 && tabs.ActiveIndex() == 254 &&
        tabs.Paths().back() == LR"(C:\folder-254)" && tabs.ClosedPaths().size() == 1, "255 tabs with final CRLF rejected");
    const std::wstring before = tabs.ExportRestoreState();
    const auto reject = [&](const std::string& tail) {
        write(full + tail);
        const size_t start = allocationCount;
        const bool accepted = tabs.ImportTabList(file);
        const size_t allocations = allocationCount - start;
        Require(!accepted && tabs.ExportRestoreState() == before && tabs.NeedsSave(), "overflow changed tabs or history");
        return allocations;
    };
    // Equal byte lengths isolate per-line allocations from reading and decoding the file.
    std::string manyLines;
    for (int i = 0; i < 1024; ++i) manyLines += "C:\\additional-folder\n";
    const size_t oneExtra = reject(std::string(manyLines.size(), 'x'));
    const size_t manyExtra = reject(manyLines);
    Require(manyExtra <= oneExtra + 2, "import allocated per line after the 255-tab limit");
}

void RunImportAfterHostLossTests() {
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddObservedLocation(L"C:\\Windows");
    native_tabbar::TabState imported;
    imported.AddObservedLocation(L"C:\\Windows\\System32");
    state.transferPaths = state.tabState.Paths();
    state.transferHistory = state.tabState.ClosedPaths();
    state.transferActive = state.tabState.ActiveIndex();
    Require(state.transfer.tryStart([imported]() noexcept {
        return State::TabTransfer{std::make_unique<native_tabbar::TabState>(imported)};
    }) == ERROR_SUCCESS && state.transfer.ready(5000), "host loss import fixture");
    state.explorer = nullptr;
    DestroyTabBar();
    PollTabTransfer();
    const bool selectedWithoutHost = state.pendingTabs || state.pendingAvailability;
    FlushTabSaves();
    native_tabbar::TabState saved;
    Require(saved.Load() && saved.Paths() == imported.Paths(), "host loss discarded import");
    Require(!selectedWithoutHost, "import started selection without a host");
}

void RunRepeatedSelectionTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.tabState.AddObservedLocation(L"C:\\Windows\\System32");
    state.tabState.SetActiveIndex(0);
    RequestTabSelection(1);
    auto* original = state.pendingTabs.get();
    RequestTabSelection(1);
    SupersedePendingSelection();
    Require(original && state.pendingTabs.get() == original, "repeat interrupted selection");
    const int warnings = testWarnings;
    state.shellExplorer.SetTestOperation(3, state.explorer, L"C:\\Windows\\System32", true, L"unknown");
    Require(!PollTabAvailability() && testWarnings == warnings + 1, "selection failure fixture");
    ContinueQueuedSelection();
    // As with canonical arrival, the second click is a distinct, serialized request.
    Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 1 && state.pendingAvailability &&
        state.queuedSelection == static_cast<size_t>(-1), "second click was lost or left queued");
    state.shellExplorer.SetTestOperation(3, state.explorer, L"C:\\Windows\\System32", true, L"unknown");
    Require(!PollTabAvailability() && testWarnings == warnings + 2, "second selection failure not reported");
    ContinueQueuedSelection();
    Require(!state.pendingTabs && state.tabState.ActiveIndex() == 0 && state.tabState.ClosedPaths().empty(),
        "two failed clicks changed the selection, changed history or triggered a third attempt");
}

void RunTabListImportTests() {
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddNew(L"C:\\Windows");
    native_tabbar::TabState imported;
    imported.AddObservedLocation(LR"(\\offline-provider\share\folder)");
    imported.AddObservedLocation(L"shell:MyComputerFolder");
    imported.AddObservedLocation(L"C:\\missing-imported-folder");
    imported.SetActiveIndex(1);
    Require(state.navigationTarget.Assign(L"C:\\Windows"), "location fixture allocation");
    Require(!ApplyImportedTabList(imported) && state.tabState.Paths().size() == 1,
        "import overwrote an in-flight navigation");
    state.navigationTarget.clear();
    state.transferPaths = state.tabState.Paths();
    state.transferHistory = state.tabState.ClosedPaths();
    state.transferActive = state.tabState.ActiveIndex();
    Require(state.transfer.tryStart([imported]() noexcept {
        return State::TabTransfer{std::make_unique<native_tabbar::TabState>(imported)};
    }) == ERROR_SUCCESS && state.transfer.ready(5000), "deferred import fixture");
    // A press has not changed the paths yet, but its release still targets the old list.
    const auto original = state.tabState.Paths();
    const int beforePress = testWarnings;
    SetCapture(state.tabBar);
    Require(GetCapture() == state.tabBar, "import capture fixture");
    state.closePressed = 0;
    PollTabTransfer();
    ReleaseCapture();
    state.closePressed = static_cast<size_t>(-1);
    Require(state.transfer.valid() && state.tabState.Paths() == original && testWarnings == beforePress,
        "import replaced tabs or warned while the close button was held");
    Require(state.tabState.AddObservedLocation(L"shell:Desktop"), "edit during import");
    const auto latest = state.tabState.ExportRestoreState();
    const int warnings = testWarnings;
    PollTabTransfer();
    Require(state.tabState.ExportRestoreState() == latest && testWarnings == warnings + 1,
        "completed import overwrote an intervening edit");
    Require(state.transfer.tryStart([]() noexcept {
        return State::TabTransfer{nullptr, native_tabbar::TabState::ImportLimit::Restore};
    }) == ERROR_SUCCESS && state.transfer.ready(5000), "restore limit fixture");
    PollTabTransfer();
    Require(testWarnings == warnings + 2 && state.tabState.ExportRestoreState() == latest &&
        lastTestWarning.find(UiText(L"閉じたタブ", L"closed tabs")) != std::wstring::npos,
        "transfer did not report the restore size limit");
    Require(ApplyImportedTabList(imported), "import replacement failed");
    Require(state.tabState.Paths() == imported.Paths() && state.tabState.ActiveIndex() == 1,
        "import did not immediately replace the list and selection");
    Require(state.pendingTabs && state.pendingAvailability && state.availability.size() == 1 &&
        state.pendingTabs->Paths()[state.availability.front()] == imported.Paths()[1] && state.closeMissingSelection,
        "import queried inactive locations or bypassed normal selection");
    Require(state.retainTabLocation, "old Explorer location can overwrite imported selection");
    state.pendingTabs.reset();
    state.pendingAvailability = false;
    state.availability.clear();
}

static void RunInactiveDropSessionTests() {
    ShellDropSession session(nullptr, BindRecordingFolder);
    using Action = ShellDropSession::Action;
    for (Action action : {Action::Over, Action::Drop, Action::Leave}) {
        DWORD effect = DROPEFFECT_MOVE;
        Require(session.Call(action, nullptr, nullptr, 0, {}, &effect) == E_UNEXPECTED &&
            effect == DROPEFFECT_NONE && !session.Active() && !session.Busy(),
            "inactive drop session did not reject a request before dispatch");
    }
}

void RunShellExtensionStallTests() {
    RunInactiveDropSessionTests();
    ReviewWindows windows;
    State state{};
    g_state = &state;
    state.explorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddObservedLocation(L"C:\\Windows");
    ReviewDropData data;
    TabDropTarget target(state.tabBar, BindRecordingFolder);
    POINT p{20,10};
    ClientToScreen(state.tabBar, &p);
    const POINTL point{p.x,p.y};
    DWORD effect = DROPEFFECT_MOVE;
    const DWORD uiThread = GetCurrentThreadId();
    delayShellCall = nullptr;
    struct Reset { ~Reset() { delayShellCall = nullptr; } } reset;
    auto measure = [&](const char* name, auto operation) {
        delayShellCall = name;
        delayedShellThread = 0;
        const auto start = std::chrono::steady_clock::now();
        auto observer = std::async(std::launch::async, [window = state.tabBar, start] {
            int answered = 0;
            for (int i = 0; i < 8; ++i) {
                std::this_thread::sleep_until(start + std::chrono::milliseconds(200 + i * 350));
                DWORD_PTR reply = 0;
                if (SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_BLOCK, 200, &reply)) ++answered;
            }
            return answered;
        });
        operation();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        const int replies = observer.get();
        std::cout << name << " elapsed ms=" << elapsed << " UI replies=" << replies << "/8\n";
        Require(elapsed >= 3000 && replies == 8, name);
        delayShellCall = nullptr;
    };
    auto enter = [&] {
        effect = DROPEFFECT_MOVE;
        Require(target.DragEnter(&data, MK_RBUTTON, point, &effect) == S_OK && effect == DROPEFFECT_MOVE, "right enter");
    };
    auto check = [&](const char* name, auto operation) {
        measure(name, operation);
        Require(delayedShellThread && delayedShellThread != uiThread, "Shell extension ran on UI thread");
    };
    check("bind", enter);
    target.DragLeave();
    check("DragEnter", enter);
    const DWORD apartment = delayedShellThread;
    check("DragOver", [&] { Require(target.DragOver(MK_RBUTTON,point,&effect) == S_OK && effect, "right over"); });
    Require(delayedShellThread == apartment, "DragOver left the destination apartment");
    check("DragLeave", [&] { Require(target.DragLeave() == S_OK, "right leave"); });
    Require(delayedShellThread == apartment, "DragLeave left the destination apartment");
    enter();
    recordingFolder.choice = DROPEFFECT_MOVE;
    check("Drop", [&] { Require(target.Drop(&data,MK_RBUTTON,point,&effect) == S_OK && effect == DROPEFFECT_MOVE, "right drop"); });
    Require(recordingFolder.refs == 1 && !recordingFolder.entered, "Shell drag leaked its destination");

    constexpr auto item = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
    PIDLIST_ABSOLUTE pidl = nullptr;
    const bool expected = SUCCEEDED(SHParseDisplayName(
        L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{20D04FE0-3AEA-1069-A2D8-08002B30309D}",
        nullptr, &pidl, 0, nullptr)) && pidl;
    CoTaskMemFree(pidl);
    Require(SetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_DELAY_CP_PARSE", L"1"), "enable delayed parser");
    struct ClearDelay { ~ClearDelay() { SetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_DELAY_CP_PARSE", nullptr); } } clear;
    measure("Control Panel parse", [&] {
        Require(!IsControlPanelChildLocation(item).has_value(), "cold classification must be pending");
        const ULONGLONG deadline = GetTickCount64() + 6000;
        std::optional<bool> value;
        do {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            value = IsControlPanelChildLocation(item);
            if (!value) Sleep(1);
        } while (!value && GetTickCount64() < deadline);
        Require(value && *value == expected, "delayed classification lost parser result");
    });
}

void RunUiStallRegressionTests() {
    ReviewWindows windows;
    State state{};
    g_state = &state;
    state.tabBar = windows.Add();
    const HWND bar = state.tabBar;
    const auto measureResponsiveWait = [bar](const char* name, auto operation) {
        auto observer = std::async(std::launch::async, [bar] {
            ULONGLONG longest = 0;
            for (int i = 0; i < 8; ++i) {
                Sleep(250);
                const ULONGLONG start = GetTickCount64();
                DWORD_PTR reply = 0;
                if (!SendMessageTimeoutW(bar, WM_NULL, 0, 0, SMTO_BLOCK, 600, &reply)) return ULONGLONG{10000};
                longest = (std::max)(longest, GetTickCount64() - start);
            }
            return longest;
        });
        const ULONGLONG start = GetTickCount64();
        operation();
        const ULONGLONG duration = GetTickCount64() - start;
        const ULONGLONG latency = observer.get();
        std::cout << name << " call ms=" << duration << " maximum UI reply ms=" << latency << '\n';
        Require(duration >= 3000 && latency < 600, name);
    };

    struct SlowSource : ReviewDropData {
        HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
            Sleep(3100);
            return ReviewDropData::QueryGetData(format);
        }
        HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
            Sleep(3100);
            return ReviewDropData::GetData(format, medium);
        }
    } source;
    state.tabState.AddObservedLocation(L"C:\\Windows");
    TabDropTarget target(bar);
    POINT point{20,10};
    ClientToScreen(bar, &point);
    DWORD effect = DROPEFFECT_COPY;
    ULONGLONG start = GetTickCount64();
    const HRESULT entered = target.DragEnter(&source, MK_CONTROL, {point.x,point.y}, &effect);
    ULONGLONG elapsed = GetTickCount64() - start;
    std::cout << "Slow drag source hover ms=" << elapsed << '\n';
    Require(entered == S_OK && effect == DROPEFFECT_COPY && elapsed < 600, "hover waited for delayed source");
    interceptFileOperation = true;
    struct Reset { ~Reset() { interceptFileOperation = false; } } reset;
    fileOperations = 0;
    Require(SetTimer(bar, 1, 150, [](HWND hwnd, UINT, UINT_PTR id, DWORD) {
        KillTimer(hwnd, id);
        testKeyStates[VK_SHIFT] = static_cast<SHORT>(0x8000);
    }) != 0, "drop input timer");
    measureResponsiveWait("Synchronous drop", [&] {
        Require(target.Drop(&source, MK_CONTROL, {point.x,point.y}, &effect) == S_OK, "slow drop rejected");
    });
    for (auto& job : state.fileJobs) job.wait();
    PollFileJobs();
    const bool shiftChanged = testKeyStates[VK_SHIFT] != 0;
    testKeyStates[VK_SHIFT] = 0;
    Require(shiftChanged && effect == DROPEFFECT_COPY && fileOperations == 1 && fileOperationKind == FO_COPY,
        "slow drop lost UI input or used modifiers changed after Drop");

    std::promise<HWND> created;
    auto owner = std::async(std::launch::async, [&] {
        HWND host = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 50, 50, 150, 100,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        created.set_value(host);
        if (!host) return false;
        Sleep(3100);
        const ULONGLONG deadline = GetTickCount64() + 2000;
        RECT bounds{};
        do {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            GetWindowRect(host, &bounds);
            if (bounds.left == kHiddenWindowCoordinate && bounds.top == kHiddenWindowCoordinate) break;
            Sleep(5);
        } while (GetTickCount64() < deadline);
        DestroyWindow(host);
        return bounds.left == kHiddenWindowCoordinate && bounds.top == kHiddenWindowCoordinate;
    });
    state.restoringStartupHost = created.get_future().get();
    Require(state.restoringStartupHost != nullptr, "slow Explorer fixture");
    start = GetTickCount64();
    PrepareStartupPlacement(state.restoringStartupHost);
    elapsed = GetTickCount64() - start;
    std::cout << "Slow restore host repark ms=" << elapsed << '\n';
    Require(owner.get() && elapsed < 600, "reparking waited for host or lost placement");
    state.restoringStartupHost = nullptr;

    // A restore requested while the owner is still busy must win over the queued repark.
    std::promise<HWND> restoreWindow;
    auto restoringOwner = std::async(std::launch::async, [&] {
        WNDCLASSW type{};
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"ExploreWClass";
        type.lpfnWndProc = DefWindowProcW;
        ATOM atom = RegisterClassW(&type);
        HWND host = CreateWindowExW(WS_EX_TOOLWINDOW, type.lpszClassName, L"", WS_POPUP,
            50, 50, 150, 100, nullptr, nullptr, type.hInstance, nullptr);
        restoreWindow.set_value(host);
        Sleep(3100);
        RECT bounds{};
        const ULONGLONG deadline = GetTickCount64() + 1500;
        do {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            GetWindowRect(host, &bounds);
            if (bounds.left == 200 && bounds.top == 200) break;
            Sleep(5);
        } while (GetTickCount64() < deadline);
        DestroyWindow(host);
        if (atom) UnregisterClassW(type.lpszClassName, type.hInstance);
        return bounds.left == 200 && bounds.top == 200;
    });
    state.restoringStartupHost = restoreWindow.get_future().get();
    Require(state.restoringStartupHost && GetWindowPlacement(state.restoringStartupHost, &state.restoringStartupPlacement),
        "queued placement fixture");
    state.restoringStartupPlacement.rcNormalPosition = {200,200,350,300};
    PrepareStartupPlacement(state.restoringStartupHost);
    RestoreStartupPlacement();
    Require(restoringOwner.get() && !state.restoringStartupHost, "late repark overwrote final placement");

    State ending{};
    g_state = &ending;
    using Publisher = native_tabbar::ResultPublisher<State::TabSave>;
    Require(Publisher::start(ending.tabSaveWorker, ending.tabSave, [](Publisher& publisher) {
        Sleep(3100);
        publisher.fail();
    }) == ERROR_SUCCESS, "slow session save fixture");
    measureResponsiveWait("Session end", [&] { MessageProc(bar, WM_ENDSESSION, TRUE, 0); });
    Require(!ending.tabSave.valid(), "session returned before collecting save");
    g_state = nullptr;
}

void RunSessionSaveDeadlineTests() {
    State state;
    g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    using Publisher = native_tabbar::ResultPublisher<State::TabSave>;
    Publisher stalled;
    Require(stalled.open(state.tabSave) == ERROR_SUCCESS, "session deadline save fixture");
    std::promise<void> release;
    auto writer = std::async(std::launch::async, [wait = release.get_future(), &stalled]() mutable {
        wait.wait_for(std::chrono::seconds(8)); // Safety release if the UI regresses to an infinite wait.
        stalled.fail();
    });
    Require(state.settingsWrite.tryStart([]() noexcept -> SettingsWriteResult {
        Sleep(1500);
        return {native_tabbar::NativeSettings{}, ERROR_SUCCESS};
    }) == ERROR_SUCCESS, "session deadline settings fixture");
    const ULONGLONG start = GetTickCount64();
    MessageProc(nullptr, WM_ENDSESSION, TRUE, 0);
    const ULONGLONG elapsed = GetTickCount64() - start;
    const bool pending = state.tabSave.valid() && !state.tabSave.ready();
    release.set_value();
    writer.get();
    std::cout << "session shared wait ms=" << elapsed << " pending=" << pending << std::endl;
    Require(elapsed >= 4900 && elapsed < 6000 && !state.settingsWrite.valid() && pending &&
        !state.endingSession && !state.modalDepth, "session saves exceeded the shared deadline or lost pending work");
    FinishTabSave(false, false);
    Require(!state.tabSave.valid(), "late save result could not be collected");

    Require(state.settingsWrite.tryStart([]() noexcept -> SettingsWriteResult {
        Sleep(500);
        return {native_tabbar::NativeSettings{}, ERROR_SUCCESS};
    }) == ERROR_SUCCESS, "stalled settings fixture");
    PollSettingsWork(GetTickCount64() + 100);
    Require(state.settingsWrite.valid() && !state.settingsWrite.ready(), "settings wait consumed an unfinished result");
    Require(state.settingsWrite.ready(5000), "late settings result missing");
    PollSettingsWork();
    Require(!state.settingsWrite.valid(), "late settings result not collected");
}

void RunSessionEndSettingsTests() {
    TabStateFileBackup backup;
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.tabBar = windows.Add();
    state.settings.fontSize = 14;
    Require(state.settings.Save(), "session settings fixture");
    auto& tabs = state.tabState;
    Require(tabs.AddObservedLocation(L"C:\\Windows") && tabs.AddObservedLocation(L"C:\\Users") &&
        SaveTabs() && state.tabSave.ready(5000), "session tabs fixture");

    // Leave both published results uncollected while the user makes further edits.
    const auto wheel = [&] { TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA), 0); };
    wheel();
    Require(state.settingsWrite.ready(5000), "first settings write");
    wheel();
    Require(state.settings.fontSize == 16 && tabs.Move(1, 0) && SaveTabs() && state.saveAgain,
        "queued edits missing");
    MessageProc(state.tabBar, WM_ENDSESSION, FALSE, ENDSESSION_LOGOFF);
    Require(state.settingsWrite.valid() && state.tabSave.valid() && state.saveAgain,
        "cancelled logoff consumed pending writes");
    MessageProc(state.tabBar, WM_ENDSESSION, TRUE, ENDSESSION_LOGOFF);
    native_tabbar::NativeSettings settings;
    native_tabbar::TabState restored;
    Require(!SettingsBusy() && !state.tabSave.valid() && !state.saveAgain && !state.endingSession &&
        settings.Load() && settings.fontSize == 16 && restored.Load() && restored.Paths() == tabs.Paths() &&
        restored.ActiveIndex() == tabs.ActiveIndex(), "session end lost queued settings or tab order");
}

void RunNetworkRecoveryTests() {
    TabStateFileBackup backup;
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    const HWND host = state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", host);
    const std::wstring share = LR"(\\localhost\NTB-test-share\folder)";
    auto& tabs = state.tabState;
    Require(tabs.AddObservedLocation(L"C:\\Windows") && tabs.AddObservedLocation(L"C:\\Users") &&
        tabs.RemoveAt(1) && tabs.AddObservedLocation(share) && tabs.SetActiveIndex(0), "UNC fixture");
    const auto paths = tabs.Paths();
    const auto history = tabs.ClosedPaths();
    const int warnings = testWarnings;
    // The helper can either report unknown availability or fail to return a result.
    for (bool replied : {true, false}) {
        RequestTabSelection(1);
        state.shellExplorer.SetTestOperation(3, host, share, replied, replied ? L"unknown" : L"");
        Require(!PollTabAvailability() && !state.pendingTabs && !state.pendingAvailability &&
            tabs.ActiveIndex() == 0 && tabs.Paths() == paths && tabs.ClosedPaths() == history,
            "unavailable share changed selection, tabs or history");
    }
    Require(testWarnings == warnings + 2, "network failures did not notify once per attempt");
    RequestTabSelection(1);
    state.shellExplorer.SetTestOperation(3, host, share, true, L"available");
    state.shellExplorer.SetTestOperation(0, host, L"0" + share, true);
    Require(PollTabAvailability() && PollPendingNavigation() && state.pendingTabs && tabs.ActiveIndex() == 0,
        "retry failed or committed before arrival");
    TitleText arrived;
    Require(arrived.Assign(share) && ConfirmNavigationArrival(arrived) && !state.pendingTabs &&
        tabs.ActiveIndex() == 1 && tabs.Paths() == paths && tabs.ClosedPaths() == history &&
        testWarnings == warnings + 2, "recovered share changed tabs or history");
    FlushTabSaves();
}

void RunImportDuringSaveTests() {
    using native_tabbar::TabState;
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    auto& tabs = state.tabState;
    Require(tabs.AddObservedLocation(L"C:\\Windows\\System32") && tabs.RemoveAt(0) &&
        tabs.AddObservedLocation(L"C:\\Windows") && SaveTabs() && state.tabSave.ready(10000),
        "initial save did not publish");
    const auto history = tabs.ClosedPaths();
    TabState imported;
    for (size_t i = 0; i < 255; ++i)
        Require(imported.AddObservedLocation(i % 2 ? L"C:\\Users" : L"C:\\Windows"), "large import fixture");
    Require(ApplyImportedTabList(imported) && state.saveAgain && state.pendingTabs,
        "import did not queue a follow-up save");
    PollTabSave();
    Require(state.tabSave.valid() && state.saveAgain, "consumed save during selection");
    // Abandon the selection proposal, then edit again before collecting the import save.
    state.pendingTabs.reset();
    state.pendingAvailability = false;
    state.availability.clear();
    PollTabSave();
    Require(state.tabSave.valid() && tabs.Move(0, 254) && SaveTabs(), "reorder during import save");
    FlushTabSaves();
    TabState restored;
    Require(imported.Move(0, 254) && restored.Load() && restored.Paths() == imported.Paths() &&
        restored.ActiveIndex() == imported.ActiveIndex() && history.size() == 1 && restored.ClosedPaths() == history,
        "older save replaced imported tabs, selection or history");
}

void RunSessionEndTransferTests() {
    using native_tabbar::TabState;
    TabStateFileBackup backup;
    State state;
    g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    auto& tabs = state.tabState;
    Require(tabs.AddObservedLocation(L"C:\\Windows") && tabs.AddObservedLocation(L"C:\\Windows\\System32") &&
        tabs.RemoveAt(1) && SaveTabs() && state.tabSave.ready(5000), "pending save fixture");
    TabState imported;
    Require(imported.AddObservedLocation(L"C:\\Users") && imported.AddObservedLocation(L"C:\\Windows"), "import fixture");
    state.transferPaths = tabs.Paths();
    state.transferActive = tabs.ActiveIndex();
    state.transferHistory = tabs.ClosedPaths();
    Require(state.transfer.tryStart([imported]() noexcept {
        return State::TabTransfer{std::make_unique<TabState>(imported)};
    }) == ERROR_SUCCESS && state.transfer.ready(5000), "completed import fixture");
    // Deliver only to the test window. A cancelled logoff must leave both results available.
    ReviewWindows windows;
    HWND target = windows.Add();
    const LONG_PTR previous = SetWindowLongPtrW(target, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(MessageProc));
    Require(previous != 0, "session message window procedure");
    struct RestoreProcedure {
        HWND window;
        LONG_PTR previous;
        ~RestoreProcedure() { SetWindowLongPtrW(window, GWLP_WNDPROC, previous); }
    } restore{target, previous};
    Require(SendMessageW(target, WM_QUERYENDSESSION, 0, ENDSESSION_LOGOFF) != 0, "logoff query rejected");
    SendMessageW(target, WM_ENDSESSION, FALSE, ENDSESSION_LOGOFF);
    Require(!state.endingSession && !state.closeAfterFileJobs && state.tabSave.valid() && state.transfer.valid() &&
        tabs.Paths() == state.transferPaths, "cancelled logoff changed tabs or consumed pending work");
    Require(SendMessageW(target, WM_QUERYENDSESSION, 0, 0) != 0, "shutdown query rejected after cancellation");
    SendMessageW(target, WM_ENDSESSION, TRUE, 0);
    TabState restored;
    Require(restored.Load() && restored.Paths() == imported.Paths() && restored.ActiveIndex() == 1 &&
        restored.ClosedPaths().size() == 1 && restored.ClosedPaths()[0] == L"C:\\Windows\\System32",
        "session end lost completed import or closed history");

    std::promise<void> release;
    state.exportingTabs = true;
    Require(state.transfer.tryStart([wait = release.get_future()]() mutable {
        wait.wait_for(std::chrono::seconds(3));
        return State::TabTransfer{std::unique_ptr<TabState>{}};
    }) == ERROR_SUCCESS, "pending export fixture");
    Require(tabs.UpdateObservedLocation(L"C:\\"), "confirmed edit fixture");
    tabs.MarkSavePending();
    MessageProc(nullptr, WM_ENDSESSION, TRUE, 0);
    const bool stillPending = state.transfer.valid() && !state.transfer.ready();
    release.set_value();
    Require(stillPending && restored.Load() && restored.Paths() == tabs.Paths(),
        "session end waited for the export or skipped the confirmed edit");

    std::promise<void> releaseSettings;
    Require(state.settingsLoad.tryStart([wait = releaseSettings.get_future()]() mutable {
        wait.wait_for(std::chrono::seconds(3));
        return std::optional<native_tabbar::NativeSettings>{};
    }) == ERROR_SUCCESS, "pending settings read fixture");
    Require(tabs.SetActiveIndex(0), "confirmed selection fixture");
    tabs.MarkSavePending();
    MessageProc(nullptr, WM_ENDSESSION, TRUE, 0);
    const bool readPending = state.settingsLoad.valid() && !state.settingsLoad.ready();
    releaseSettings.set_value();
    Require(readPending && restored.Load() && restored.ActiveIndex() == 0 && restored.Paths() == tabs.Paths(),
        "session end waited for settings input or skipped the confirmed selection");
}

void RunSelectionPreviewTests() {
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddNew(LR"(C:\Windows)");
    state.tabState.AddNew(LR"(C:\Windows\System32)");
    state.tabState.SetActiveIndex(0);
    const auto original = state.tabState.Paths();
    native_tabbar::TabState proposed = state.tabState;
    proposed.SetActiveIndex(1);
    {
        AllocationFailure fail;
        if (BeginTabChange(proposed)) throw std::runtime_error("accepted a tab change after allocation failure");
    }
    Require(!state.pendingTabs && !state.pendingAvailability && state.availability.empty() &&
        state.tabState.Paths() == original, "allocation failure changed the pending selection");
    Require(BeginTabChange(proposed), "selection preview request rejected");
    Require(DisplayedActiveTab() == 0, "unavailable selection was previewed");
    state.pendingAvailability = false;
    Require(DisplayedActiveTab() == 1 && state.tabState.ActiveIndex() == 0,
        "preview waited for arrival or prematurely committed state");
    Require(!SaveTabs(), "unconfirmed selection was saved");
    // Exercise the real timeout path, including rollback without changing history.
    Require(state.navigationTarget.Assign(original[1]), "location fixture allocation");
    state.navigationStarted = GetTickCount64() - 6000;
    const int selectionWarnings = testWarnings;
    PollExplorer();
    Require(testWarnings == selectionWarnings + 1, "existing tab selection lost its error notification");
    Require(!state.pendingTabs && DisplayedActiveTab() == 0 &&
        state.tabState.Paths() == original && state.tabState.ClosedPaths().empty(),
        "failed navigation did not restore selection and preserve tabs/history");
    Require(BeginTabChange(proposed), "retry rejected");
    state.pendingAvailability = false;
    Require(CompletePendingTabChange() && DisplayedActiveTab() == 1 &&
        state.tabState.ActiveIndex() == 1, "arrival did not commit preview");
    proposed = state.tabState;
    proposed.DuplicateAt(1);
    Require(BeginTabChange(proposed), "duplicate request rejected");
    state.pendingAvailability = false;
    Require(DisplayedActiveTab() == 1 && state.tabState.Paths().size() == 2,
        "preview published an unconfirmed structural change");
    state.pendingTabs.reset();
    // Neither shell launchers nor ordinary folders are headings until arrival.
    for (const auto& target : {std::wstring(L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{17CD9488-1228-4B2F-88CE-4298E93E0966}"),
        std::wstring(L"C:\\Windows\\System32")}) {
        proposed = state.tabState;
        proposed.AddObservedLocation(target);
        const auto committed = state.tabState.ExportRestoreState();
        const auto titles = LayoutTitles(DisplayedTabPaths().size());
        Require(BeginTabChange(proposed), "append request rejected");
        Require(HasPendingTabAddition(), "new addition was not classified");
        state.historyRestore.active = true;
        Require(!HasPendingTabAddition(), "history restore would suppress an error");
        state.historyRestore.active = false;
        Require(DisplayedTabPaths() == state.tabState.Paths() && state.pendingAvailability &&
            LayoutTitles(DisplayedTabPaths().size()) == titles,
            "unconfirmed append displayed a heading before availability");
        Require(state.tabState.ExportRestoreState() == committed && !SaveTabs(),
            "pending append changed committed state or persistence");
        state.pendingAvailability = false;
        Require(state.navigationTarget.Assign(target), "location fixture allocation");
        state.navigationStarted = GetTickCount64() - 6000;
        Require(DisplayedTabPaths() == state.tabState.Paths(), "unconfirmed navigation displayed a heading");
        const int warnings = testWarnings;
        PollExplorer();
        Require(!state.pendingTabs && DisplayedTabPaths() == state.tabState.Paths() &&
            state.tabState.ExportRestoreState() == committed && testWarnings == warnings,
            "failed append retained a heading, changed tabs/history, or displayed an error");
        PollExplorer();
        Require(testWarnings == warnings, "failed append displayed a delayed error");
        Require(BeginTabChange(proposed), "append retry rejected");
        state.pendingAvailability = false;
        Require(CompletePendingTabChange() && DisplayedTabPaths() == proposed.Paths() &&
            LayoutTitles(DisplayedTabPaths().size()) == TabTitles(proposed.Paths()),
            "confirmed append did not display its normal title");
    }
}
// Opt in on an unlocked desktop. Never change the user's monitor scale or move a real Explorer.
int RunLiveMonitorDpi() {
    const auto previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!previous) return 2;
    struct RestoreDpi {
        DPI_AWARENESS_CONTEXT value;
        ~RestoreDpi() { SetThreadDpiAwarenessContext(value); }
    } restore{previous};
    try {
        std::vector<HMONITOR> monitors;
        monitors.reserve(GetSystemMetrics(SM_CMONITORS));
        Require(EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
            auto& list = *reinterpret_cast<std::vector<HMONITOR>*>(data);
            if (list.size() == list.capacity()) return FALSE;
            list.push_back(monitor);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&monitors)) && !monitors.empty(), "monitor enumeration failed");

        State state;
        ReviewWindows windows;
        g_state = &state;
        state.explorer = windows.Add();
        state.tabBar = windows.Add(L"STATIC", state.explorer);
        Require(SetWindowLongPtrW(state.tabBar, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TabBarProc)) != 0,
            "install monitor test bar procedure");
        for (int i = 0; i < 4; ++i)
            Require(state.tabState.AddObservedLocation(L"C:\\Folder" + std::to_wstring(i)), "monitor test tabs");

        UINT firstDpi = 0;
        bool mixed = false;
        // Return to the original screen to catch stale scaling on the reverse move.
        for (size_t i = 0; i <= monitors.size(); ++i) {
            HMONITOR monitor = monitors[i % monitors.size()];
            MONITORINFO info{sizeof(info)};
            Require(GetMonitorInfoW(monitor, &info) != FALSE, "monitor disappeared");
            const RECT work = info.rcWork;
            const int width = (std::min)(800L, work.right - work.left);
            const int top = work.top + (work.bottom - work.top) * 2 / 3;
            Require(SetWindowPos(state.explorer, nullptr, work.left, top, width, 120,
                SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOZORDER) != FALSE, "move test host");
            PositionTabBar();
            RECT bar{}, host{}, client{};
            Require(GetWindowRect(state.tabBar, &bar) && GetWindowRect(state.explorer, &host) &&
                GetClientRect(state.tabBar, &client), "read monitor test geometry");
            const UINT dpi = GetDpiForWindow(state.tabBar);
            std::cout << "monitor=" << i % monitors.size() << " dpi=" << dpi << " width=" << client.right
                << " height=" << client.bottom << std::endl;
            Require(MonitorFromWindow(state.explorer, MONITOR_DEFAULTTONULL) == monitor &&
                MonitorFromWindow(state.tabBar, MONITOR_DEFAULTTONULL) == monitor, "bar did not follow host");
            Require(dpi && dpi == GetDpiForWindow(state.explorer) && bar.bottom == host.top &&
                bar.left == host.left && bar.right == host.right && client.bottom == TabBarHeightFor(width, 4, dpi) &&
                state.barRegionHeight == client.bottom, "monitor move left stale DPI or clipping");
            if (!firstDpi) firstDpi = dpi;
            if (dpi != firstDpi) mixed = true;
        }
        std::cout << (mixed ? "PASS mixed DPI monitor movement\n" : "SKIP mixed DPI: only one scale available\n");
        return mixed ? 0 : 2;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}

void RunMixedDpiHeightTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { dpiTestHost = dpiTestBar = nullptr; dpiAfterPosition = 0; dpiFlipsRemaining = 0; } } reset;
    state.explorer = dpiTestHost = windows.Add();
    state.tabBar = dpiTestBar = windows.Add(L"STATIC", state.explorer);
    SetWindowLongPtrW(state.tabBar, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TabBarProc));
    for (int i = 0; i < 4; ++i) state.tabState.AddObservedLocation(L"C:\\Folder" + std::to_wstring(i));
    int width = 0;
    for (int candidate = 400; candidate < 1600; ++candidate) {
        if (LayoutTabs(candidate, 4, 96).rows == 1 && LayoutTabs(candidate, 4, 120).rows == 2) {
            width = candidate; break;
        }
    }
    Require(width != 0, "mixed DPI fixture has no wrapping boundary");
    SetWindowPos(state.explorer, nullptr, 100, 450, width, 300, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    for (const UINT hostDpi : {96u, 120u, 144u, 192u}) {
        for (const UINT barDpi : {96u, 120u, 144u, 192u}) {
            dpiTestHostValue = hostDpi; dpiTestBarValue = barDpi;
            PositionTabBar();
            RECT client{}, bar{}, host{};
            GetClientRect(state.tabBar, &client); GetWindowRect(state.tabBar, &bar); GetWindowRect(state.explorer, &host);
            Require(client.bottom == TabBarHeightFor(client.right, 4, barDpi), "mixed DPI clips painted tab rows");
            Require(bar.bottom == host.top && state.barRegionHeight == client.bottom, "mixed DPI vertical anchor or region is stale");
        }
    }
    dpiTestHostValue = 120; dpiTestBarValue = 96; dpiAfterPosition = 120;
    SetWindowPos(state.tabBar, nullptr, 0, 0, 100, 20, SWP_NOZORDER | SWP_NOACTIVATE);
    PositionTabBar();
    RECT client{}, bar{}, host{};
    GetClientRect(state.tabBar, &client); GetWindowRect(state.tabBar, &bar); GetWindowRect(state.explorer, &host);
    Require(client.bottom == TabBarHeightFor(client.right, 4, 120) && state.barRegionHeight == client.bottom && bar.bottom == host.top,
        "DPI transition restored stale height or clipping region");

    // Cross multiple scale boundaries in both directions on the same host.
    for (const UINT dpi : {192u, 144u, 96u, 192u, 96u}) {
        dpiTestHostValue = dpi;
        dpiAfterPosition = dpi;
        SetWindowPos(state.tabBar, nullptr, 0, 0, 100, 20, SWP_NOZORDER | SWP_NOACTIVATE);
        PositionTabBar();
        GetClientRect(state.tabBar, &client);
        GetWindowRect(state.tabBar, &bar);
        Require(dpiTestBarValue == dpi && client.bottom == TabBarHeightFor(client.right, 4, dpi) &&
            state.barRegionHeight == client.bottom && bar.bottom == host.top, "stale layout after repeated DPI changes");
    }

    // Cap the simulated oscillation so a regression fails without overflowing the stack.
    SetWindowPos(state.tabBar, nullptr, 0, 0, 100, 20, SWP_NOZORDER | SWP_NOACTIVATE);
    dpiFlipsRemaining = 8;
    PositionTabBar();
    GetWindowRect(state.tabBar, &bar);
    Require(dpiFlipsRemaining == 6 && bar.bottom == host.top && state.barRegionHeight == bar.bottom - bar.top,
        "alternating DPI caused unbounded repositioning or stale clipping");
}

// Opt in with --live-tab-drag. Use the test profile and no real Explorer host.
int RunLiveTabDrag() {
    if (FAILED(OleInitialize(nullptr))) return 2;
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    try {
        State state;
        ReviewWindows windows;
        g_state = &state;
        state.tabBar = windows.Add();
        SetWindowTextW(state.tabBar, L"NativeTabBar drag test");
        Require(state.tabState.AddNew(L"C:\\Windows") && state.tabState.AddNew(L"C:\\Users") &&
            state.tabState.Save(), "drag fixture setup");
        Require(SetWindowLongPtrW(state.tabBar, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TabBarProc)) != 0,
            "install drag test window procedure");
        const int height = TabBarHeightFor(800, 2, GetDpiForWindow(state.tabBar));
        SetWindowPos(state.tabBar, HWND_TOP, 100, 200, 800, height, SWP_SHOWWINDOW);
        std::cout << "Drag the Windows tab onto Users within 90 seconds.\n" << std::flush;
        const ULONGLONG deadline = GetTickCount64() + 90000;
        while (IsWindow(state.tabBar) && GetTickCount64() < deadline) {
            MSG message{};
            if (!PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
                continue;
            }
            if (message.message == WM_QUIT) break;
            const bool released = message.hwnd == state.tabBar && message.message == WM_LBUTTONUP && state.dragging;
            DispatchMessageW(&message);
            if (!released) continue;
            const auto& paths = state.tabState.Paths();
            Require(paths.size() == 2 && paths[0] == L"C:\\Users" && paths[1] == L"C:\\Windows" &&
                state.tabState.ActiveIndex() == 0, "unexpected tab order or active tab after drag");
            native_tabbar::TabState saved;
            CollectTabWrites();
            Require(saved.Load() && saved.Paths() == paths && saved.ActiveIndex() == 0, "drag order not persisted");
            std::cout << "PASS live tab drag, active tab and persisted order\n";
            return 0;
        }
        std::cerr << "Drag test closed or timed out before release\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}

void RunReorderInputTests() {
    const std::vector<std::wstring> originalPaths{std::wstring(100, L'A'), std::wstring(100, L'B'), std::wstring(100, L'C')};
    for (int failure = 0; ; ++failure) {
        native_tabbar::TabState tabs;
        for (const auto& path : originalPaths) tabs.AddObservedLocation(path);
        tabs.SetActiveIndex(0);
        try {
            AllocationFailure inject(failure);
            tabs.Move(0, 2);
        } catch (const std::bad_alloc&) {
            Require(tabs.Paths() == originalPaths && tabs.ActiveIndex() == 0, "failed reorder lost a tab or selection");
            continue;
        }
        Require(tabs.Paths().size() == 3 && tabs.Paths()[2] == originalPaths[0] && tabs.ActiveIndex() == 2,
            "reorder did not move the active tab");
        break;
    }
    RunMixedDpiHeightTests();
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    SetWindowLongPtrW(state.tabBar, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TabBarProc));
    const std::vector<std::wstring> paths{L"C:\\A very long folder name", L"C:\\B", L"C:\\Another long folder name", L"C:\\D"};
    for (const auto& path : paths) state.tabState.AddObservedLocation(path);
    state.tabState.SetActiveIndex(0);
    const auto original = state.tabState;
    const int dpi = GetDpiForWindow(state.tabBar);
    int width = 0;
    for (int candidate = 350; candidate <= 1200; ++candidate) {
        state.tabState = original;
        const int before = LayoutTabs(candidate, paths.size(), dpi).rows;
        state.tabState.Move(1, 2);
        if (LayoutTabs(candidate, paths.size(), dpi).rows != before) { width = candidate; break; }
    }
    Require(width != 0, "fixture could not find a reorder that changes row count");
    state.tabState = original;
    SetWindowPos(state.explorer, nullptr, 100, 450, width, 300, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    PositionTabBar();
    for (bool reverse : {false, true}) {
        const size_t from = reverse ? 2 : 1, to = reverse ? 1 : 2;
        const auto before = LayoutTabs(width, paths.size(), dpi);
        auto point = [&](size_t index) {
            const RECT& rect = before.rects[index];
            return MAKELPARAM(rect.left + 30, (rect.top + rect.bottom) / 2);
        };
        SendMessageW(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, point(from));
        testCursor = {GET_X_LPARAM(point(to)), GET_Y_LPARAM(point(to))};
        ClientToScreen(state.tabBar, &testCursor); useTestCursor = true;
        SendMessageW(state.tabBar, WM_MOUSEMOVE, MK_LBUTTON, point(to));
        Require(state.dragging && state.dragTargetIndex == to &&
            state.dragTooltipText == UiText(L"この位置へ移動", L"Move to this position"),
            "reorder feedback did not identify the current destination");
        const auto unchanged = state.tabState.Paths();
        RECT host{}; GetWindowRect(state.explorer, &host);
        POINT outside{host.right + 30, host.bottom + 30};
        ScreenToClient(state.tabBar, &outside);
        SendMessageW(state.tabBar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(outside.x, outside.y));
        Require(state.dragTargetIndex == static_cast<size_t>(-1) &&
            state.dragTooltipText == UiText(L"別ウィンドウで開く（元のタブを閉じる）", L"Open in a separate window (close original tab)"),
            "detach feedback retained a reorder destination");
        POINT inside{host.left + 20, host.bottom - 20};
        ScreenToClient(state.tabBar, &inside);
        SendMessageW(state.tabBar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(inside.x, inside.y));
        Require(state.dragTooltipText == UiText(L"移動しない", L"No move"),
            "inside Explorer incorrectly advertises detachment");
        SendMessageW(state.tabBar, WM_MOUSEMOVE, MK_LBUTTON, point(to));
        Require(state.tabState.Paths() == unchanged && state.dragTargetIndex == to,
            "drag preview changed tab order or failed to restore the destination");
        useTestCursor = false;
        SendMessageW(state.tabBar, WM_LBUTTONUP, 0, point(to));
        Require(state.tabState.Paths()[to] == paths[1], "drag did not reorder the requested tab");
        Require(GetCapture() != state.tabBar && !state.dragging && state.dragTooltipText.empty(), "reorder retained mouse capture or drag feedback");
        const auto after = LayoutTabs(width, paths.size(), dpi);
        RECT client{}; GetClientRect(state.tabBar, &client);
        Require(client.bottom == after.rows * after.rowHeight, "reorder left stale window height and clipped input area");
        Require(state.barRegionHeight == client.bottom, "reorder left stale window region");
        for (size_t index = 0; index < paths.size(); ++index) {
            const RECT& rect = after.rects[index];
            POINT click{rect.left + 30, (rect.top + rect.bottom) / 2};
            Require(PtInRect(&client, click), "reordered tab is outside the input area");
            SendMessageW(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(click.x, click.y));
            SendMessageW(state.tabBar, WM_LBUTTONUP, 0, MAKELPARAM(click.x, click.y));
            Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == index, "click after reorder was lost");
            state.pendingTabs.reset(); state.pendingAvailability = false;
        }
    }
    Require(state.tabState.Paths() == paths && state.tabState.ActiveIndex() == 0 && state.tabState.ClosedPaths().empty(),
        "reorder changed active location or closed history");
}

void RunBlankReorderTests() {
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    SetWindowLongPtrW(state.tabBar, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TabBarProc));
    for (const auto* path : {L"C:\\A", L"C:\\B", L"C:\\C", L"C:\\D", L"C:\\E", L"C:\\F"})
        state.tabState.AddObservedLocation(path);
    state.tabState.SetActiveIndex(2);
    const auto original = state.tabState;
    const int dpi = GetDpiForWindow(state.tabBar);
    int width = 0;
    for (int candidate = 350; candidate <= 1200; ++candidate) {
        const auto layout = LayoutTabs(candidate, 6, dpi);
        if (layout.rows == 3 && layout.rects[1].top == layout.rects[0].top) { width = candidate; break; }
    }
    Require(width != 0, "blank reorder fixture needs three rows with two tabs each");
    SetWindowPos(state.explorer, nullptr, 100, 450, width, 300, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    PositionTabBar();
    const auto layout = LayoutTabs(width, 6, dpi);
    const int blankX = width - ScaleForDpi(kAbsorbZoneWidth, dpi) - 5;
    // Each row, both directions, and already-last no-ops. Expected order is
    // built by inserting after the row's last identity, not by Move's index.
    for (size_t last : {size_t(1), size_t(3), size_t(5)}) for (size_t source = 0; source < 6; ++source) {
        state.tabState = original;
        const POINT blank{blankX, (layout.rects[last].top + layout.rects[last].bottom) / 2};
        Require(IsFolderDropZone(state.tabBar, blank), "row-end fixture is not blank space");
        std::vector<std::wstring> expected(original.Paths().begin(), original.Paths().end());
        if (source != last) {
            const std::wstring moved = expected[source], anchor = expected[last];
            expected.erase(expected.begin() + source);
            const auto insertion = std::find(expected.begin(), expected.end(), anchor);
            expected.insert(insertion + 1, moved);
        }
        const RECT& start = layout.rects[source];
        SendMessageW(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(start.left + 30, (start.top + start.bottom) / 2));
        testCursor = blank; ClientToScreen(state.tabBar, &testCursor); useTestCursor = true;
        SendMessageW(state.tabBar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(blank.x, blank.y));
        useTestCursor = false;
        SendMessageW(state.tabBar, WM_LBUTTONUP, 0, MAKELPARAM(blank.x, blank.y));
        Require(state.tabState.Paths() == expected, "blank drop did not insert after the intended row");
        Require(state.tabState.Paths()[state.tabState.ActiveIndex()] == original.Paths()[2] &&
            state.tabState.ClosedPaths().empty(), "blank drop changed active location or history");
        Require(!state.pendingTabs && !state.dragging && GetCapture() != state.tabBar,
            "blank drop selected a tab or retained drag state");
    }
    state.tabState = original;
    const RECT add = AddButtonRect(width, 6, dpi);
    for (POINT rejected : {POINT{add.left + 2, add.top + 2}, POINT{width - 2, 12}, POINT{-1, 12},
        POINT{blankX, -1}, POINT{layout.rects[0].right + 1, layout.rects[0].top + 10}})
        Require(TabReorderTarget(state.tabBar, rejected, 0) == static_cast<size_t>(-1),
            "plus, absorb zone, outside, or inter-tab gap accepted a reorder");
    for (size_t index = 0; index < 6; ++index) {
        const RECT& rect = layout.rects[index];
        Require(TabReorderTarget(state.tabBar, {rect.left + 30, rect.top + 10}, 0) == index,
            "existing tab drop target changed");
    }
}

void RunTabCaptureTests() {
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    SetWindowLongPtrW(state.tabBar, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TabBarProc));
    SetWindowPos(state.tabBar, nullptr, 0, 0, 900, 80, SWP_NOZORDER | SWP_NOACTIVATE);
    state.tabState.AddNew(LR"(C:\Windows)");
    state.tabState.AddNew(LR"(C:\Windows\System32)");
    state.tabState.SetActiveIndex(0);
    const auto layout = LayoutTabs(900, 2, GetDpiForWindow(state.tabBar));
    auto point = [&](size_t index) {
        const RECT& rect = layout.rects[index];
        return MAKELPARAM(rect.left + 30, (rect.top + rect.bottom) / 2);
    };
    auto press = [&](size_t index) {
        SendMessageW(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, point(index));
        Require(GetCapture() == state.tabBar, "tab press did not capture the mouse");
    };

    press(1);
    SetCapture(state.explorer);
    SendMessageW(state.tabBar, WM_LBUTTONUP, 0, point(1));
    Require(!state.pendingTabs && GetCapture() == state.explorer, "capture transfer did not cancel the click");
    ReleaseCapture();

    // Startup trace: two downs at the same point followed by just one up.
    press(1);
    press(1);
    SendMessageW(state.tabBar, WM_LBUTTONUP, 0, point(1));
    Require(GetCapture() != state.tabBar && state.pendingTabs && state.pendingTabs->ActiveIndex() == 1,
        "duplicate press lost selection or left capture stuck");

    press(0);
    SendMessageW(state.tabBar, WM_CAPTURECHANGED, 0, reinterpret_cast<LPARAM>(state.tabBar));
    SendMessageW(state.tabBar, WM_LBUTTONUP, 0, point(0));
    Require(GetCapture() != state.tabBar && state.queuedSelection == 0,
        "same-window capture notification cancelled the next deferred selection");
}

void RunQueuedSelectionTests() {
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    SetWindowPos(state.tabBar, nullptr, 0, 0, 900, 80, SWP_NOZORDER | SWP_NOACTIVATE);
    state.tabState.AddNew(LR"(C:\Windows)");
    state.tabState.AddNew(LR"(C:\Windows\System32)");
    state.tabState.AddNew(LR"(C:\Windows)"); // Duplicate identity must remain index-based.
    state.tabState.SetActiveIndex(0);
    const auto paths = state.tabState.Paths();
    auto point = [&](size_t index, bool close = false) {
        const auto layout = LayoutTabs(900, state.tabState.Paths().size(), GetDpiForWindow(state.tabBar));
        RECT rect = close ? TabCloseRect(layout.rects[index], GetDpiForWindow(state.tabBar)) : layout.rects[index];
        return MAKELPARAM(close ? rect.right - 3 : rect.left + 32, (rect.top + rect.bottom) / 2);
    };
    auto click = [&](size_t index, bool close = false) {
        TabBarProc(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, point(index, close));
        TabBarProc(state.tabBar, WM_LBUTTONUP, 0, point(index, close));
    };
    RequestTabSelection(1);
    Require(state.pendingTabs && state.pendingAvailability && DisplayedActiveTab() == 1,
        "initial selection feedback waited for navigation");
    click(2);
    Require(state.queuedSelection == 2 && DisplayedActiveTab() == 2,
        "availability-stage click was lost");
    state.pendingAvailability = false;
    Require(state.navigationTarget.Assign(paths[1]), "location fixture allocation");
    click(0); click(2);
    Require(state.queuedSelection == 2 && DisplayedActiveTab() == 2 &&
        state.pendingTabs->ActiveIndex() == 1 && state.tabState.ActiveIndex() == 0,
        "busy click lost, duplicate collapsed, or in-flight request overwritten");
    ContinueQueuedSelection();
    Require(state.pendingTabs->ActiveIndex() == 1, "concurrent navigation was started");
    Require(CompletePendingTabChange(), "first arrival failed");
    state.navigationTarget.clear();
    ContinueQueuedSelection();
    Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 2 && DisplayedActiveTab() == 2 &&
        state.pendingAvailability && state.tabState.ActiveIndex() == 1,
        "latest click did not follow arrival or preview flickered back");
    state.pendingAvailability = false;
    click(0, true);
    Require(state.queuedSelection == static_cast<size_t>(-1) && state.tabState.Paths() == paths,
        "busy close became a selection or removed a tab");
    TabBarProc(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, point(0));
    TabBarProc(state.tabBar, WM_MOUSEMOVE, MK_LBUTTON, point(1));
    TabBarProc(state.tabBar, WM_LBUTTONUP, 0, point(0));
    Require(state.queuedSelection == static_cast<size_t>(-1), "busy drag became a click");
    TabBarProc(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, point(0));
    TabBarProc(state.tabBar, WM_CAPTURECHANGED, 0, 0);
    TabBarProc(state.tabBar, WM_LBUTTONUP, 0, point(0));
    Require(state.queuedSelection == static_cast<size_t>(-1), "capture loss retained a click");
    // Arrival between button down/up must not discard the gesture.
    TabBarProc(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, point(0));
    Require(CompletePendingTabChange(), "second arrival failed");
    TabBarProc(state.tabBar, WM_LBUTTONUP, 0, point(0));
    Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 0 && DisplayedActiveTab() == 0,
        "completion between down/up lost selection");
    state.pendingAvailability = false;
    Require(state.navigationTarget.Assign(paths[0]), "location fixture allocation");
    state.navigationStarted = GetTickCount64() - 6000;
    click(1);
    PollExplorer();
    Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 1 && DisplayedActiveTab() == 1,
        "superseded timeout discarded the latest selection");
    ContinueQueuedSelection();
    Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 1 &&
        state.tabState.Paths() == paths && state.tabState.ClosedPaths().empty(),
        "selection did not follow failure or modified history");
    state.pendingAvailability = false;
    click(2);
    state.pendingTabs.reset();
    state.tabState.RemoveAt(0); // Stale index must never select a different tab.
    ContinueQueuedSelection();
    Require(!state.pendingTabs && state.queuedSelection == static_cast<size_t>(-1),
        "stale queued index selected another tab");
}

void RunTabClickJitterTests() {
    for (bool busy : {false, true}) {
        ReviewWindows windows;
        State state; g_state = &state;
        struct Reset { ~Reset() { g_state = nullptr; } } reset;
        state.explorer = state.normalExplorer = windows.Add();
        state.tabBar = windows.Add(L"STATIC", state.explorer);
        SetWindowPos(state.tabBar, nullptr, 0, 0, 900, 80, SWP_NOZORDER | SWP_NOACTIVATE);
        for (const wchar_t* path : {L"C:\\Windows", L"C:\\Windows\\System32", L"C:\\Windows\\Temp"})
            state.tabState.AddObservedLocation(path);
        state.tabState.SetActiveIndex(0);
        const auto paths = state.tabState.Paths();
        if (busy) RequestTabSelection(1);
        const auto layout = LayoutTabs(900, paths.size(), GetDpiForWindow(state.tabBar));
        const RECT& rect = layout.rects[2];
        const POINT start{rect.left + 32, (rect.top + rect.bottom) / 2};
        const POINT end{start.x + GetSystemMetrics(SM_CXDRAG) + 1, start.y};
        Require(HitTestTab(layout, end) == 2, "jitter fixture left the clicked tab");
        TabBarProc(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(start.x, start.y));
        TabBarProc(state.tabBar, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(end.x, end.y));
        TabBarProc(state.tabBar, WM_LBUTTONUP, 0, MAKELPARAM(end.x, end.y));
        Require(DisplayedActiveTab() == 2 &&
            (busy ? state.queuedSelection == 2 : state.pendingTabs && state.pendingTabs->ActiveIndex() == 2),
            "small movement inside the clicked tab discarded selection");
        Require(state.tabState.Paths() == paths && state.tabState.ClosedPaths().empty(),
            "click jitter reordered or closed tabs");
    }
}

void RunNavigationCompletionSelectionTests() {
    for (bool resultPublished : {false, true}) for (bool succeeded : {false, true}) {
        ReviewWindows windows;
        TabStateFileBackup backup;
        State state; g_state = &state;
        struct Reset { ~Reset() { g_state = nullptr; } } reset;
        state.explorer = state.normalExplorer = windows.Add();
        state.tabBar = windows.Add(L"STATIC", state.explorer);
        ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
        for (const wchar_t* path : {LR"(C:\Windows)", LR"(C:\Windows\System32)", LR"(C:\Windows\Temp)"})
            state.tabState.AddObservedLocation(path);
        state.tabState.SetActiveIndex(0);
        const auto paths = state.tabState.Paths();
        RequestTabSelection(1);
        state.pendingAvailability = false;
        Require(state.navigationTarget.Assign(paths[1]), "location fixture allocation");
        state.navigationStarted = GetTickCount64() - 6000; // Cancellation wins over timeout.
        native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> result;
        std::promise<void> worker;
        state.shellExplorer.SetTestPendingOperation(0, state.explorer, L"0" + std::wstring(paths[1]),
            OpenTestResult(result), StartTestWorker<native_tabbar::BackgroundWorker>([gate = worker.get_future()] { gate.wait(); }));
        if (resultPublished) result.publish({succeeded, {}});
        RequestTabSelection(0);
        RequestTabSelection(2);
        state.shellExplorer.SetTestOperation(3, state.explorer, std::wstring(paths[2]), true, L"available");
        state.shellExplorer.SetTestLocation(state.explorer, std::wstring(paths[1]));
        PollExplorer();
        Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 2 &&
            state.navigationTarget == paths[2] && state.tabState.ActiveIndex() == 0 &&
            DisplayedActiveTab() == 2, "latest selection waited for cancelled result or committed stale arrival");
        if (!resultPublished) result.publish({succeeded, {}});
        worker.set_value();
        // Let the replacement helper retire before installing a deterministic result.
        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (state.shellExplorer.NavigationPending(state.explorer) && GetTickCount64() < deadline) {
            state.shellExplorer.NavigationFailed(state.explorer, std::wstring(paths[2]), true);
            Sleep(10);
        }
        Require(!state.shellExplorer.NavigationPending(state.explorer), "replacement helper did not retire");
        state.shellExplorer.SetTestOperation(0, state.explorer, L"0" + std::wstring(paths[2]), true);
        state.shellExplorer.SetTestLocation(state.explorer, std::wstring(paths[1]));
        PollExplorer();
        Require(state.pendingTabs && state.tabState.ActiveIndex() == 0,
            "late cancelled result committed the previous selection");
        state.shellExplorer.SetTestLocation(state.explorer, std::wstring(paths[2]));
        PollExplorer();
        Require(!state.pendingTabs && state.tabState.ActiveIndex() == 2 &&
            state.tabState.Paths() == paths && state.tabState.ClosedPaths().empty(),
            "latest selection did not arrive or modified tabs/history");
    }
}

void RunSelectionAliasArrivalTests() {
    for (bool held : {false, true}) for (size_t selected : {size_t(0), size_t(1)}) {
        ReviewWindows windows;
        TabStateFileBackup backup;
        State state; g_state = &state;
        struct Reset { ~Reset() { g_state = nullptr; } } reset;
        state.explorer = state.normalExplorer = windows.Add();
        state.tabBar = windows.Add(L"STATIC", state.explorer);
        SetWindowPos(state.tabBar, nullptr, 0, 0, 900, 80, SWP_NOZORDER | SWP_NOACTIVATE);
        state.tabState.AddObservedLocation(L"C:\\Windows");
        state.tabState.AddObservedLocation(L"shell:MyComputerFolder");
        state.tabState.SetActiveIndex(0);
        RequestTabSelection(1);
        state.pendingAvailability = false;
        Require(state.navigationTarget.Assign(state.tabState.Paths()[1]), "location fixture allocation");
        state.navigationStarted = GetTickCount64();
        const auto layout = LayoutTabs(900, 2, GetDpiForWindow(state.tabBar));
        const auto& rect = layout.rects[selected];
        const LPARAM point = MAKELPARAM(rect.left + 32, (rect.top + rect.bottom) / 2);
        TabBarProc(state.tabBar, WM_LBUTTONDOWN, MK_LBUTTON, point);
        if (!held) TabBarProc(state.tabBar, WM_LBUTTONUP, 0, point);
        const std::wstring canonical = L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
        ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
        state.shellExplorer.SetTestLocation(state.explorer, canonical);
        if (!held && selected == 0) {
            state.shellExplorer.SetTestOperation(3, state.explorer, L"C:\\Windows", true, L"available");
            state.shellExplorer.SetTestOperation(0, state.explorer, L"1C:\\Windows", true);
            PollExplorer();
            Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 0 &&
                state.tabState.Paths()[1] == L"shell:MyComputerFolder",
                "cancelled canonical arrival changed the old tab");
            state.shellExplorer.SetTestLocation(state.explorer, L"C:\\Windows");
            PollExplorer();
            Require(!state.pendingTabs && state.tabState.ActiveIndex() == 0,
                "return to original tab did not complete");
            continue;
        }
        PollExplorer();
        Require(!state.pendingTabs && state.tabState.ActiveIndex() == 1 &&
            state.tabState.Paths()[1] == canonical, "fixture did not observe canonical arrival");
        if (held) TabBarProc(state.tabBar, WM_LBUTTONUP, 0, point);
        Require(DisplayedActiveTab() == selected, "canonical arrival erased queued selection feedback");
        ContinueQueuedSelection();
        Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == selected,
            "canonical arrival discarded queued click");
        Require(state.tabState.ClosedPaths().empty(), "alias arrival changed closed history");
    }
    const std::vector<std::wstring> original{L"C:\\Windows", L"shell:MyComputerFolder"};
    Require(!SameSelectionPaths(original, {original[1], original[0]}), "reorder accepted stale indices");
    Require(!SameSelectionPaths(original, {original[0]}), "removal accepted stale indices");
    Require(!SameSelectionPaths(original, {L"C:\\Windows\\System32", original[1]}),
        "different location accepted stale selection");
}

void RunKjCompatibilityTests() {
    for (const std::wstring input : {L" +11.5", L"-2e0", L"0x1.7p3", L"１２.５", L"١٢.٥",
        L"１２e＋１", L"\u300012", L"1e-310", L"0x1p-1074", L"1e-9999", L"1e9999", L"nan", L"inf",
        L"12.", L"1e", L"+-12", L"0x-1", L"12 ", L"-0", L"12.00000000000000088817841970012523233890533447265625"}) {
        bool accepted = false;
        double expected = 0;
        try {
            size_t used = 0;
            expected = std::stod(input, &used);
            accepted = used == input.size() && std::isfinite(expected);
        } catch (const std::invalid_argument&) {} catch (const std::out_of_range&) {}
        double actual = 42.0;
        Require(native_tabbar::ParseFontSizeNumber(input.data(), input.size(), actual) == accepted &&
            (accepted ? memcmp(&expected, &actual, sizeof(actual)) == 0 : actual == 42.0),
            "font number parsing differs from persisted settings");
    }
    for (double value : {8.0, 8.0078125, 9.999996, 10.0, 12.3456789, 31.9999999, 32.0}) {
        wchar_t actual[32]{}, expected[32]{};
        native_tabbar::FormatFontSize(value, native_tabbar::FontSizeFormat::Display, actual);
        swprintf_s(expected, L"%g", value);
        Require(wcscmp(expected, actual) == 0, "font display precision changed");
        native_tabbar::FormatFontSize(value, native_tabbar::FontSizeFormat::Xml, actual);
        Require(std::to_wstring(value) == actual, "font XML precision changed");
    }
    Require(native_tabbar::EqualWideText(L"shell:", L"shell:folder", 6) &&
        !native_tabbar::EqualWideText(L"shell:", L"Shell:") &&
        !native_tabbar::EqualWideText(L"shell:", L"shell:folder"), "case-sensitive Shell token comparison");
    Require(native_tabbar::EqualWideTextIgnoreAsciiCase(L"FoLdEr資料", L"folder資料") &&
        native_tabbar::EqualWideTextIgnoreAsciiCase(L"FILE:", L"file:path", 5) &&
        !native_tabbar::EqualWideTextIgnoreAsciiCase(L"Ä", L"ä") &&
        !native_tabbar::EqualWideTextIgnoreAsciiCase(L"file", L"file:", 5), "C-locale path comparison");
    Require(FontHeightPixels(11.5, 96) == -12 && FontHeightPixels(11.499999999999998, 96) == -11 &&
        FontHeightPixels(10.0, 120) == -13 && FontHeightPixels(8.0, 0) == 0, "font DPI rounding");
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    const auto paintsExplorerPlaceholder = [&]() {
        watchedDrawText = UiText(L"エクスプローラー", L"Explorer");
        watchedDrawFlags = 0;
        InvalidateRect(state.tabBar, nullptr, FALSE);
        TabBarProc(state.tabBar, WM_PAINT, 0, 0);
        const bool drewPlaceholder = watchedDrawFlags != 0;
        watchedDrawText.clear();
        watchedDrawFlags = 0;
        return drewPlaceholder;
    };
    ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
    Require(!paintsExplorerPlaceholder(), "startup painted the empty Explorer placeholder");
    {
        WNDCLASSW type{};
        type.lpfnWndProc = DefWindowProcW;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"ShellTabWindowClass";
        const ATOM registered = RegisterClassW(&type);
        HWND tab = CreateWindowExW(0, type.lpszClassName, L"", WS_CHILD, 0, 0, 1, 1,
            state.explorer, nullptr, type.hInstance, nullptr);
        Require(tab != nullptr, "native tab fixture");
        const std::wstring child = LR"(C:\Windows\System32)";
        MSG close{};
        auto takeClose = [&]() { return PeekMessageW(&close, state.explorer, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE; };
        for (int scenario = 0; scenario < 3; ++scenario) {
            state.tabState = {};
            Require(state.tabState.AddObservedLocation(child) && RecordFolderRemoval(child.c_str()), "last removal fixture");
            state.shellExplorer.SetTestLocation(state.explorer, L"");
            state.removalProbe.SetTestOperation(3, state.explorer, child, true, L"deleted");
            Require(!PollActiveExplorerLocation() && takeClose() && state.tabState.Paths().empty(), "missing initial close");
            state.removalProbe.SetTestLocation(state.explorer, child);
            PollExplorer();
            Require(!takeClose(), "close repeated before parent navigation");
            if (scenario == 2) DestroyWindow(tab);
            state.removalProbe.SetTestLocation(state.explorer, scenario == 1 ? LR"(C:\Other)" : LR"(C:\Windows)");
            PollExplorer();
            Require(takeClose() == (scenario == 0), "close did not respect native tab or parent location");
            state.removalProbe.SetTestLocation(state.explorer, LR"(C:\Windows)");
            PollExplorer();
            Require(!takeClose(), "close replayed after completion or cancellation");
            state.closingExplorer = nullptr;
        }
        if (registered) UnregisterClassW(type.lpszClassName, type.hInstance);
    }
    for (const auto* result : {L"available", L"unknown", L""}) {
        state.tabState = {};
        const std::wstring path = LR"(C:\Windows\System32)";
        Require(state.tabState.AddObservedLocation(path) && state.explorerLocation.Assign(path), "removal fixture");
        state.shellExplorer.SetTestLocation(state.explorer, L"");
        PollActiveExplorerLocation();
        Require(state.removalProbe.TestOperationCount() == 0, "missing location alone triggered removal check");
        Require(RecordFolderRemoval(path.c_str()), "active removal not recorded");
        state.removalProbe.SetTestOperation(3, state.explorer, path, *result != 0, result);
        PollActiveExplorerLocation();
        Require(state.tabState.Paths() == std::vector<std::wstring>{path} && state.explorerLocation.View() == path &&
            state.reportedRemoval.empty() && state.removalProbe.TestOperationCount() == 0,
            "unconfirmed removal changed the tab or left the check pending");
    }
    for (const bool deleted : {false, true}) {
        state.tabState = {};
        const std::wstring child = LR"(C:\Windows\System32)";
        const std::wstring parent = LR"(C:\Windows)";
        const std::wstring neighbor = L"shell:MyComputerFolder";
        state.tabState.AddObservedLocation(neighbor);
        state.tabState.AddObservedLocation(child);
        Require(state.explorerLocation.Assign(child), "location fixture allocation");
        state.shellExplorer.SetTestLocation(state.explorer, parent);
        state.removalProbe.SetTestOperation(3, state.explorer, child, true, deleted ? L"deleted" : L"available");
        PollExplorer();
        if (deleted) {
            Require(state.tabState.Paths() == std::vector<std::wstring>{neighbor} &&
                state.pendingAvailability && state.pendingTabs->Paths()[state.availability.front()] == neighbor,
                "deletion replaced the tab with its parent instead of selecting its neighbor");
            state.pendingTabs.reset();
            state.pendingAvailability = false;
            state.retainTabLocation = false;
        } else Require(state.tabState.Paths() == std::vector<std::wstring>{neighbor, parent},
            "navigating up from an existing folder closed its tab");
        Require(state.tabState.ClosedPaths() == std::vector<std::wstring>{child}, "wrong source history");
    }
    for (const wchar_t* current : {L"C:\\Windows", L"shell:ControlPanelFolder"}) {
        state.tabState = {};
        const std::wstring missing = L"C:\\deleted-neighbor";
        state.tabState.AddObservedLocation(missing);
        state.tabState.AddObservedLocation(current);
        Require(CloseTab(1) && DisplayedTabPaths() == std::vector<std::wstring>{missing} &&
            state.tabState.ClosedPaths() == std::vector<std::wstring>{current} &&
            state.navigationTarget.empty(), "explicit close waited for navigation to deleted neighbor");
        state.shellExplorer.SetTestOperation(3, state.explorer, missing, true, L"deleted");
        PollExplorer();
        MSG close{};
        Require(state.tabState.Paths().empty() &&
            state.tabState.ClosedPaths() == std::vector<std::wstring>{current, missing} &&
            state.navigationTarget.empty() && PeekMessageW(&close, state.explorer, WM_CLOSE, WM_CLOSE, PM_REMOVE),
            "confirmed deleted last neighbor did not close Explorer with both tabs in history");
        state.closingExplorer = nullptr;
    }
    for (size_t active : {size_t(0), size_t(1), size_t(2)}) {
        state.tabState = {};
        for (auto path : {L"C:\\A", L"C:\\B", L"C:\\C"}) state.tabState.AddObservedLocation(path);
        state.tabState.SetActiveIndex(active);
        const std::wstring expected = active == 2 ? L"C:\\B" : active == 1 ? L"C:\\C" : L"C:\\B";
        const auto before = state.tabState.Paths();
        Require(CloseTab(active) && state.pendingAvailability && state.pendingTabs->Paths()[state.availability.front()] == expected &&
            state.tabState.Paths()[state.tabState.ActiveIndex()] == expected &&
            state.tabState.ClosedPaths() == std::vector<std::wstring>{std::wstring(before[active])},
            "explicit close must select the right neighbor, or the left at the end");
        state.shellExplorer.SetTestOperation(3, state.explorer, expected, true, L"available");
        state.shellExplorer.SetTestOperation(0, state.explorer, L"1" + expected, true, L"accepted");
        PollExplorer();
        Require(state.navigationTarget == expected, "available close destination was not requested");
        state.shellExplorer.SetTestLocation(state.explorer, expected);
        PollExplorer();
        Require(!state.pendingTabs && state.navigationTarget.empty(), "close destination did not finish");
    }
    state.tabState = {}; state.tabState.AddObservedLocation(L"C:\\original");
    Require(CloseTab(0) && state.tabState.Paths().empty() && !state.pendingTabs &&
        state.tabState.ClosedPaths() == std::vector<std::wstring>{L"C:\\original"}, "last close must retain only history");
    Require(!paintsExplorerPlaceholder(), "last close painted the empty Explorer placeholder");
    MSG close{};
    Require(PeekMessageW(&close, state.explorer, WM_CLOSE, WM_CLOSE, PM_REMOVE) &&
        close.wParam == 0 && close.lParam == 0, "last close must request Explorer frame closure");
    state.shellExplorer.SetTestLocation(state.explorer, L"C:\\original");
    PollExplorer();
    Require(state.tabState.Paths().empty(), "closing host recreated the last tab");
    state.settings.fontSize = 11.5;
    Require(TabFont(96).lfHeight == -12 && TabFont(144).lfHeight == -17 && TabFont(192).lfHeight == -23,
        "11.5 must be DIP, not points");
    state.settings.fontSize = 11.25;
    Require(TabFont(192).lfHeight == -23, "fractional DIP precision was truncated");
    state.settings.fontSize = 11.5;
    TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 120), 0);
    Require(state.settings.fontSize == 12.5, "Kj wheel increment must be one DIP");
    TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, static_cast<WORD>(-120)), 0);
    Require(state.settings.fontSize == 11.5, "wheel decrement must be one DIP");
    TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL | MK_SHIFT, 120), 0);
    TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 0), 0);
    Require(state.settings.fontSize == 11.5, "extra modifiers or zero delta changed font size");
    for (int delta : {30, -30, 30, 30, 30}) {
        TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, static_cast<WORD>(delta)), 0);
        Require(state.settings.fontSize == 11.5, "partial wheel delta changed font size");
    }
    TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 30), 0);
    Require(state.settings.fontSize == 12.5, "four quarter wheel steps must change one DIP");
    TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, static_cast<WORD>(-240)), 0);
    Require(state.settings.fontSize == 10.5, "two wheel steps must change two DIP");
    Require(wcscmp(UiText(L"日本語", L"English", MAKELANGID(LANG_JAPANESE, SUBLANG_DEFAULT)), L"日本語") == 0 &&
        wcscmp(UiText(L"日本語", L"English", MAKELANGID(LANG_FRENCH, SUBLANG_DEFAULT)), L"English") == 0,
        "Kj culture fallback changed");
    double size = 11.5;
    for (auto invalid : {L"", L"nan", L"inf", L"7.9", L"32.1", L"12foo"})
        Require(!ParseFontSize(invalid, size) && size == 11.5, "invalid settings changed size");
    Require(ParseFontSize(L"8", size) && size == 8 && ParseFontSize(L"32", size) && size == 32,
        "valid font boundaries rejected");
    state.shellExplorer.SetTestTitle(L"C:\\Users\\test\\Desktop", L"デスクトップ");
    state.shellExplorer.SetTestTitle(L"E:\\", L"ボリューム (E:)");
    Require(TabTitle(L"C:\\Users\\test\\Desktop") == L"デスクトップ" && TabTitle(L"E:\\") == L"ボリューム (E:)",
        "physical folders must use Shell display names");
    state.shellExplorer.SetTestTitle(L"C:\\missing", L"");
    Require(TabTitle(L"C:\\missing") == L"missing", "metadata failure lost leaf fallback");
    state.shellExplorer.SetTestTitle(L"C:\\parentA\\Desktop", L"デスクトップ");
    state.shellExplorer.SetTestTitle(L"C:\\parentB\\Desktop", L"デスクトップ");
    const auto names = TabTitles({L"C:\\parentA\\Desktop", L"C:\\parentB\\Desktop"});
    Require(names[0] == L"parentA\\デスクトップ" && names[1] == L"parentB\\デスクトップ",
        "localized title lost parent disambiguation");
}

static int dialogScenario = 0;
static bool dialogAssertions = false;
static INT_PTR CALLBACK TestSettingsDialog(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    const INT_PTR result = SettingsDialogProc(dialog, message, wParam, lParam);
    if (message == WM_TIMER && dialogScenario == 3) {
        auto* state = reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
        if (state && !state->write.valid()) SettingsDialogProc(dialog, WM_COMMAND, IDCANCEL, 0);
    }
    if (message == WM_INITDIALOG) PostMessageW(dialog, WM_APP + 99, 0, 0);
    if (message == WM_APP + 99) {
        auto* settings = &reinterpret_cast<SettingsDialogState*>(GetWindowLongPtrW(dialog, DWLP_USER))->settings;
        const auto before = *settings;
        dialogAssertions = SendDlgItemMessageW(dialog, IDC_FONT_FAMILY, CB_GETCOUNT, 0, 0) > 1;
        if (dialogScenario != 4) {
            SetDlgItemTextW(dialog, IDC_FONT_SIZE, dialogScenario == 2 ? L"nan" : L"18.5");
            SendDlgItemMessageW(dialog, IDC_FONT_FAMILY, CB_SETCURSEL, 0, 0);
        }
        CheckDlgButton(dialog, IDC_FONT_BOLD, BST_CHECKED);
        CheckDlgButton(dialog, IDC_FONT_ITALIC, BST_CHECKED);
        if (dialogScenario == 0) SettingsDialogProc(dialog, WM_COMMAND, IDCANCEL, 0);
        else {
            SettingsDialogProc(dialog, WM_COMMAND, IDOK, 0);
            if (dialogScenario == 2 || dialogScenario == 3) {
                dialogAssertions = dialogAssertions && settings->fontSize == before.fontSize && settings->bold == before.bold;
                SettingsDialogProc(dialog, WM_COMMAND, IDCANCEL, 0);
            }
        }
        return TRUE;
    }
    return result;
}

void RunKjSettingsTests() {
    for (dialogScenario = 0; dialogScenario < 5; ++dialogScenario) {
        native_tabbar::NativeSettings baseline;
        if (dialogScenario == 4) {
            Require(baseline.SetFontFamily(std::wstring(48, L'A')), "long font fixture");
            baseline.fontSize = 11.234567;
        }
        Require(baseline.Save(), "settings fixture save");
        auto settings = baseline;
        const auto path = native_tabbar::UserDataFile(L"settings.xml.tmp");
        const int warnings = testWarnings;
        // A directory at the temporary file path prevents publication regardless of sharing semantics.
        if (dialogScenario == 3) Require(CreateDirectoryW(path.c_str(), nullptr) != FALSE, "block settings temporary file");
        SettingsDialogState dialogState{settings};
        const INT_PTR result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_SETTINGS), nullptr,
            TestSettingsDialog, reinterpret_cast<LPARAM>(&dialogState));
        if (dialogScenario == 3) {
            Require(RemoveDirectoryW(path.c_str()) != FALSE, "remove settings save fixture");
            native_tabbar::NativeSettings loaded;
            Require(testWarnings == warnings + 1 && loaded.Load() && loaded.fontSize == baseline.fontSize &&
                loaded.bold == baseline.bold && loaded.italic == baseline.italic && loaded.FontFamily() == baseline.FontFamily(),
                "failed save did not warn or changed persisted settings");
        }
        if (dialogScenario == 4) {
            native_tabbar::NativeSettings loaded;
            Require(result == IDOK && loaded.Load() && loaded.bold && loaded.italic &&
                loaded.fontSize == baseline.fontSize && loaded.FontFamily() == baseline.FontFamily(),
                "editing font style changed the saved font name or size");
            continue;
        }
        Require(dialogAssertions && result == (dialogScenario == 1 ? IDOK : IDCANCEL), "settings transaction or controls failed");
        Require(settings.fontSize == (dialogScenario == 1 ? 18.5 : 11.5) && settings.bold == (dialogScenario == 1),
            "Save/Cancel/invalid/save failure modified wrong settings");
        if (dialogScenario == 1) {
            native_tabbar::NativeSettings loaded; loaded.Load();
            Require(loaded.fontSize == 18.5 && loaded.bold && loaded.italic && loaded.FontFamily() == settings.FontFamily(),
                "saved settings did not round trip");
        }
    }
}

void RunKjFileWorkerTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { if (releaseFileWorker) SetEvent(releaseFileWorker); for (auto& job : g_state->fileJobs) job.wait(); if (releaseFileWorker) CloseHandle(releaseFileWorker); if (fileWorkerStarted) CloseHandle(fileWorkerStarted); releaseFileWorker = fileWorkerStarted = nullptr; interceptFileOperation = false; g_state = nullptr; } } reset;
    state.tabBar = windows.Add(); state.messageWindow = windows.Add();
    state.tabState.AddObservedLocation(L"C:\\destination");
    interceptFileOperation = true;
    fileOperations = 0;
    fileWorkerStarted = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    releaseFileWorker = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Require(fileWorkerStarted && releaseFileWorker, "worker fixture events");
    DWORD effect = 0;
    Require(HandleDroppedFiles(state.tabBar, {L"C:\\source"}, false, MK_CONTROL, {}, DROPEFFECT_COPY, &effect) &&
        effect == DROPEFFECT_COPY && state.fileJobs.size() == 1, "file job was not retained");
    Require(WaitForSingleObject(fileWorkerStarted, 3000) == WAIT_OBJECT_0 &&
        fileWorkerThread != GetCurrentThreadId() && (fileWorkerApartment == APTTYPE_STA || fileWorkerApartment == APTTYPE_MAINSTA) &&
        !state.fileJobs.front().ready(), "file work must remain on a separate STA");
    Require(!LayoutTabs(800, 1).rects.empty(), "UI layout unavailable during file work");
    MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
    wchar_t status[128]{};
    Require(FormatExitWait(status) && wcsstr(status, UiText(L"コピー", L"copy")), "missing pending copy in exit status");
    Require(state.closeAfterFileJobs && IsWindow(state.messageWindow), "exit abandoned an accepted operation");
    Require(!HandleDroppedFiles(state.tabBar, {L"C:\\another"}, false, MK_CONTROL), "exit admitted another operation");
    SetEvent(releaseFileWorker);
    state.fileJobs.front().wait();
    PollFileJobs();
    Require(fileOperations == 1 && fileOperationDestination == L"C:\\destination\\" && state.fileJobs.empty(),
        "asynchronous operation lost its copied destination");
    MSG message{};
    Require(PeekMessageW(&message, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE,
        "completed worker did not resume exit");
    // Completion must distinguish user cancellation from actual failure.
    for (int result : {0, -1}) {
        const int warnings = testWarnings;
        state.fileJobs.push_back(StartTestWorker<native_tabbar::DroppedFileJob>([result] { return result; }));
        state.fileJobs.back().wait();
        PollFileJobs();
        Require(testWarnings == warnings + (result < 0 ? 1 : 0), "cancel was reported as failure, or failure was hidden");
    }
}


static bool TokenIsElevated();
#include "FileOperationTests.inl"

// A real child holds the link API until the harness releases it. The live mode
// additionally requires an elevated token; ordinary unit tests need no UAC.
static std::wstring stallPrefix;
static bool stallRequiresElevation;
static HANDLE stalledLinkReady, stalledLinkRelease;
using ProbeHandle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::EventTraits>;
static ProbeHandle observedLinkProcess;
static std::wstring stalledRequestPath;

static bool TokenIsElevated() {
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw)) throw std::runtime_error("open token");
    ProbeHandle token(raw);
    TOKEN_ELEVATION elevation{}; DWORD bytes = 0;
    if (!GetTokenInformation(raw, TokenElevation, &elevation, sizeof(elevation), &bytes)) throw std::runtime_error("read token");
    return elevation.TokenIsElevated != 0;
}

static BOOL WINAPI LaunchStalledLink(SHELLEXECUTEINFOW* info) {
    if (wcscmp(info->lpVerb, L"runas") != 0) return FALSE;
    std::wstring args = L"--stall-link-child " + stallPrefix +
        (stallRequiresElevation ? L" elevated " : L" normal ") + info->lpParameters;
    SHELLEXECUTEINFOW child = *info;
    child.lpParameters = args.c_str();
    child.lpVerb = stallRequiresElevation ? L"runas" : L"open";
    if (!::ShellExecuteExW(&child)) {
        const DWORD error = GetLastError();
        std::cerr << "link helper launch failed: " << error << std::endl;
        SetLastError(error);
        return FALSE;
    }
    info->hProcess = child.hProcess;
    HANDLE observed = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), child.hProcess, GetCurrentProcess(), &observed,
        0, FALSE, DUPLICATE_SAME_ACCESS)) observedLinkProcess.Attach(observed);
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(info->lpParameters, &argc);
    if (argv && argc >= 3) stalledRequestPath = argv[1];
    if (argv) LocalFree(argv);
    return TRUE;
}

int RunStalledLinkChild(int argc, wchar_t** argv) {
    if (argc < 7 || (wcscmp(argv[3], L"elevated") == 0 && !TokenIsElevated())) return 17;
    const std::wstring prefix = argv[2];
    ProbeHandle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, (prefix + L"-ready").c_str()));
    ProbeHandle release(OpenEventW(SYNCHRONIZE, FALSE, (prefix + L"-release").c_str()));
    if (!ready.Get() || !release.Get()) return 18;
    stalledLinkReady = ready.Get(); stalledLinkRelease = release.Get();
    realSymbolicLink = [](LPCWSTR, LPCWSTR, DWORD) -> BOOLEAN {
        SetEvent(stalledLinkReady);
        return WaitForSingleObject(stalledLinkRelease, INFINITE) == WAIT_OBJECT_0;
    };
    return RunLiveFileOperation(argc - 3, argv + 3);
}

int CheckLiveElevationCancellation() {
    if (TokenIsElevated()) {
        std::cerr << "Start this test without elevation.\n";
        return 2;
    }
    // An empty request path prevents link creation even if consent is granted.
    std::cout << "Decline the elevation request for NativeTabBar.Tests.exe.\n" << std::flush;
    const DWORD result = native_tabbar::LaunchSymbolicLinkWorker(L"", std::wstring(64, L'0').c_str());
    std::cout << "Elevation result=" << result << std::endl;
    return result == ERROR_CANCELLED ? 0 : 1;
}

void CheckStalledLinkExit(bool elevated, bool finishDuringGrace) {
    Require(SUCCEEDED(OleInitialize(nullptr)), "stall OLE");
    struct Apartment { ~Apartment() { OleUninitialize(); } } apartment;
    if (elevated) Require(!TokenIsElevated(), "live test must start at normal user privilege");
    GUID id{}; wchar_t guid[40]{};
    Require(SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, guid, 40), "stall event names");
    stallPrefix = std::wstring(L"Local\\NativeTabBar.TestLinkExit.") + guid;
    ProbeHandle ready(CreateEventW(nullptr, TRUE, FALSE, (stallPrefix + L"-ready").c_str()));
    ProbeHandle release(CreateEventW(nullptr, TRUE, FALSE, (stallPrefix + L"-release").c_str()));
    Require(ready.Get() && release.Get(), "stall events");
    State state{}; g_state = &state;
    struct Cleanup {
        HANDLE release;
        ~Cleanup() {
            SetEvent(release);
            for (auto& job : g_state->fileJobs) job.wait();
            realShellExecuteEx = ::ShellExecuteExW;
            interceptSymbolicLink = false;
            observedLinkProcess.Close();
            if (IsWindow(g_state->messageWindow)) DestroyWindow(g_state->messageWindow);
            MSG quit{}; PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE);
            UnregisterClassW(L"NativeTabBar.TestLinkExit", GetModuleHandleW(nullptr));
            g_state = nullptr;
        }
    } cleanup{release.Get()};
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"NativeTabBar.TestLinkExit"; wc.lpfnWndProc = MessageProc;
    Require(RegisterClassW(&wc) != 0, "stall message class");
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0,0,0,0,HWND_MESSAGE,nullptr,wc.hInstance,nullptr);
    state.messageWindow = window;
    Require(window && SetTimer(window,kPollTimer,100,nullptr), "stall message window");
    const auto dest = native_tabbar::UserDataDirectory();
    state.tabState.AddObservedLocation(dest); state.tabState.BlockSaving();
    realShellExecuteEx = LaunchStalledLink; interceptSymbolicLink = true;
    linkTargets.clear(); linkErrors = {ERROR_PRIVILEGE_NOT_HELD};
    stallRequiresElevation = elevated; stalledRequestPath.clear();
    auto pump = [] {
        MSG msg{};
        while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    };
    DropInput input{0,true}; DWORD effect = 0;
    Require(HandleDroppedFiles(window,{L"C:\\Windows"},false,0,dest,DROPEFFECT_LINK,&effect,&input) &&
        effect == DROPEFFECT_LINK, "submit link drop");
    const ULONGLONG launchDeadline = GetTickCount64() + (elevated ? 120000 : 10000);
    while (WaitForSingleObject(ready.Get(),0) == WAIT_TIMEOUT && GetTickCount64() < launchDeadline &&
           !state.fileJobs.back().ready()) { Sleep(10); }
    if (WaitForSingleObject(ready.Get(),0) != WAIT_OBJECT_0) {
        DWORD code = STILL_ACTIVE;
        if (state.fileJobs.back().ready() && observedLinkProcess.Get() && GetExitCodeProcess(observedLinkProcess.Get(), &code))
            std::cerr << "link helper exit before ready: " << code << std::endl;
        Require(false, "child did not enter stalled API");
    }
    auto started = GetTickCount64();
    SendMessageW(window,WM_CLOSE,0,0);
    const bool deferred = IsWindow(window) && state.closeAfterFileJobs;
    bool released = false;
    while (IsWindow(window) && GetTickCount64()-started < 10000) {
        if (finishDuringGrace && !released && GetTickCount64()-started >= 3100) {
            SetEvent(release.Get());
            released = true;
        }
        pump();
        Sleep(5);
    }
    bool closed = !IsWindow(window);
    Require(released == finishDuringGrace, "link helper stopped before grace period");
    std::cout << "link exit: elevated=" << elevated << " deferred=" << deferred << " closed=" << closed
              << " elapsed_ms=" << GetTickCount64()-started << std::endl;
    Require(deferred && closed, "shutdown still depends on a stalled child returning");
    DWORD code = STILL_ACTIVE;
    Require(observedLinkProcess.Get() && WaitForSingleObject(observedLinkProcess.Get(),1000) == WAIT_OBJECT_0 &&
        GetExitCodeProcess(observedLinkProcess.Get(),&code) && code == static_cast<DWORD>(finishDuringGrace ? ERROR_SUCCESS : ERROR_CANCELLED), "unexpected link helper exit");
    Require(!stalledRequestPath.empty() && GetFileAttributesW(stalledRequestPath.c_str()) == INVALID_FILE_ATTRIBUTES,
        "stalled link request retained");
}
void RunStalledLinkExitTests() { CheckStalledLinkExit(false, false); CheckStalledLinkExit(false, true); }



LRESULT CALLBACK SlowParkingProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_WINDOWPOSCHANGING) {
        const WINDOWPOS* position = reinterpret_cast<const WINDOWPOS*>(lParam);
        if (!(position->flags & SWP_NOMOVE) && position->x == kHiddenWindowCoordinate) Sleep(400);
    }
    if (message == WM_DESTROY) PostQuitMessage(0);
    return DefWindowProcW(window, message, wParam, lParam);
}

void RunSlowParkingTest() {
    std::promise<HWND> ready;
    std::future<HWND> windowReady = ready.get_future();
    std::future<void> worker = std::async(std::launch::async, [&ready]() {
        WNDCLASSW type{};
        type.lpfnWndProc = SlowParkingProc;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"NativeTabBarSlowParkingTest";
        const ATOM registered = RegisterClassW(&type);
        HWND window = CreateWindowExW(0, type.lpszClassName, L"", WS_POPUP,
            100, 200, 800, 600, nullptr, nullptr, type.hInstance, nullptr);
        ready.set_value(window);
        if (window) {
            MSG message{};
            while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
        }
        if (registered) UnregisterClassW(type.lpszClassName, type.hInstance);
    });
    HWND slow = windowReady.get();
    struct Cleanup {
        HWND window; std::future<void>& worker;
        ~Cleanup() { if (window) PostMessageW(window, WM_CLOSE, 0, 0); worker.wait(); }
    } cleanup{slow, worker};
    Require(slow != nullptr, "slow parking fixture creation");
    ReviewWindows windows;
    State state; g_state = &state;
    HWND later = windows.Add();
    const ULONGLONG started = GetTickCount64();
    ParkDesktopCandidate(slow);
    ParkDesktopCandidate(later);
    const ULONGLONG elapsed = GetTickCount64() - started;
    RECT position{}; GetWindowRect(later, &position);
    COLORREF key = 0; BYTE alpha = 255; DWORD flags = 0;
    const bool suppressed = GetLayeredWindowAttributes(slow, &key, &alpha, &flags) &&
        alpha == 0 && (flags & LWA_ALPHA);
    // Cancel immediately, while the first owner's positioning may still be pending.
    RestoreDesktopCandidate(slow);
    Sleep(450);
    RECT restored{}; GetWindowRect(slow, &restored);
    Require(restored.left == 100 && restored.top == 200, "pending parking overtook its restore");
    RestoreDesktopCandidate(later);
    Require(suppressed, "source remained opaque while asynchronous parking was pending");
    Require(!(GetWindowLongPtrW(slow, GWL_EXSTYLE) & WS_EX_LAYERED),
        "restored source retained temporary transparency");
    std::cout << "Slow owner parking submission ms: " << elapsed << '\n';
    Require(position.left == kHiddenWindowCoordinate && elapsed < 200,
        "slow Explorer positioning blocked the next desktop launch");
    ParkDesktopCandidate(slow);
    const ULONGLONG deadline = GetTickCount64() + 3000;
    do { GetWindowRect(slow, &position); if (position.left == kHiddenWindowCoordinate) break; Sleep(10); }
    while (GetTickCount64() < deadline);
    RestoreDesktopCandidate(slow);
    Require(position.left == kHiddenWindowCoordinate, "asynchronous parking never reached destination");
    HWND layered = windows.Add();
    SetWindowLongPtrW(layered, GWL_EXSTYLE, GetWindowLongPtrW(layered, GWL_EXSTYLE) | WS_EX_LAYERED);
    Require(SetLayeredWindowAttributes(layered, 0, 173, LWA_ALPHA), "layered source fixture");
    ParkDesktopCandidate(layered);
    Require(GetLayeredWindowAttributes(layered, &key, &alpha, &flags) && alpha == 173,
        "parking changed pre-existing source transparency");
    RestoreDesktopCandidate(layered);
    Require(GetLayeredWindowAttributes(layered, &key, &alpha, &flags) && alpha == 173,
        "restore removed pre-existing source transparency");
}

void RunAbsorptionPresentationTests() {
    for (int outcome : {0, 1, 2}) {
        ReviewWindows windows;
        TabStateFileBackup backup;
        State state; g_state = &state;
        struct Reset {
            ~Reset() { failureWindow = nullptr; failWindowPosition = false; g_state = nullptr; }
        } reset;
        HWND host = windows.Add(), target = windows.Add(), source = windows.Add();
        state.explorer = state.normalExplorer = host;
        state.controlPanelExplorer = target;
        state.tabBar = windows.Add(L"STATIC", host);
        state.messageWindow = windows.Add();
        ShowWindow(host, SW_SHOWNOACTIVATE);
        ShowWindow(target, SW_HIDE);
        const std::wstring original = LR"(C:\Windows)";
        const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
        state.tabState.AddNew(original);
        Require(state.tabState.Save(), "presentation baseline save");
        Require(state.explorerLocation.Assign(original), "location fixture allocation");
        state.pendingSource = source;
        Require(state.navigationTarget.Assign(root), "navigation fixture allocation"); state.pendingLocation = state.navigationTarget;
        state.pendingHostSwitch = target;
        state.pendingStarted = state.navigationStarted = GetTickCount64();
        state.pendingSelectionKnown = true;
        state.shellExplorer.SetTestLocation(host, original);
        state.shellExplorer.SetTestLocation(target, root);
        state.shellExplorer.SetTestLocation(source, root);
        state.shellExplorer.SetTestDeferredComparisons(true);
        native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> selection;
        state.shellExplorer.SetTestPendingOperation(2, target, L"", OpenTestResult(selection));
        PollExplorer();
        Require(state.explorer == host && IsWindowVisible(host) && !IsWindowVisible(target) &&
            state.pendingHostSwitch == target && state.tabState.Paths().size() == 1,
            "absorption revealed destination before selection and tab confirmation");
        selection.publish(native_tabbar::ShellTextResult::ForTest(outcome != 0, L""));
        if (outcome == 2) { failureWindow = target; failWindowPosition = true; }
        for (int i = 0; i < 5 && state.pendingSource; ++i) {
            state.shellExplorer.SetTestLocation(host, original);
            state.shellExplorer.SetTestLocation(target, root);
            state.shellExplorer.SetTestLocation(source, root);
            ProcessPendingAbsorption();
        }
        CollectAbsorptionSave();
        MSG message{};
        const bool closed = PeekMessageW(&message, source, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE;
        Require(!state.pendingSource && !state.pendingSelectionKnown && !state.pendingHostSwitch,
            "presentation transaction left source selection or host switch pending");
        if (outcome == 1) {
            Require(state.explorer == target && IsWindowVisible(target) && !IsWindowVisible(host) &&
                state.tabState.Paths().size() == 2 && state.tabState.Paths()[0] == original &&
                state.tabState.Paths()[1] == root && state.tabState.ActiveIndex() == 1 && closed,
                "confirmed presentation lost original tab or source closure");
        } else {
            native_tabbar::TabState saved;
            CollectTabWrites();
            Require(state.explorer == host && IsWindowVisible(host) && !IsWindowVisible(target) &&
                state.tabState.Paths() == std::vector<std::wstring>{original} && !closed &&
                saved.Load() && saved.Paths() == state.tabState.Paths(),
                "failed presentation changed host, tabs, persistence or closed source");
        }
    }
}

// Opt-in observation only: this does not assert that a real Explorer has
// the same paint delay, nor count a pending paint as a successful presentation.
struct HostPaintProbeState {
    bool deferPaint = true;
    unsigned completedPaints = 0;
};
LRESULT CALLBACK HostPaintProbeProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const CREATESTRUCTW* creation = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
    }
    HostPaintProbeState* probe = reinterpret_cast<HostPaintProbeState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_WINDOWPOSCHANGED) InvalidateRect(hwnd, nullptr, TRUE);
    if (message == WM_PAINT && probe) {
        if (probe->deferPaint) return 0;
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        FillRect(dc, &paint.rcPaint, GetSysColorBrush(COLOR_WINDOW));
        EndPaint(hwnd, &paint);
        ++probe->completedPaints;
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}
int RunHostPaintProbe() {
    try {
        WNDCLASSW type{};
        type.lpfnWndProc = HostPaintProbeProc;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"NativeTabBarHostPaintProbe";
        Require(RegisterClassW(&type) != 0, "paint probe class");
        struct Unregister { WNDCLASSW& type; ~Unregister() { UnregisterClassW(type.lpszClassName, type.hInstance); } } unregister{type};
        HostPaintProbeState paint;
        HWND target = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, type.lpszClassName,
            L"NativeTabBar paint probe", WS_POPUP, 100, 100, 240, 120,
            nullptr, nullptr, type.hInstance, &paint);
        Require(target != nullptr, "paint probe target");
        struct Destroy { HWND hwnd; ~Destroy() { DestroyWindow(hwnd); } } destroy{target};
        ReviewWindows windows;
        State state; g_state = &state;
        struct Clear { ~Clear() { g_state = nullptr; } } clear;
        HWND previous = windows.Add();
        SetWindowPos(previous, nullptr, 100, 100, 240, 120, SWP_NOZORDER | SWP_NOACTIVATE);
        state.explorer = previous;
        state.tabBar = windows.Add(L"STATIC", previous);
        ShowWindow(previous, SW_SHOWNOACTIVATE);
        InvalidateRect(target, nullptr, TRUE);
        const bool switched = SwitchExplorerHost(target);
        const bool previousVisible = IsWindowVisible(previous) != FALSE;
        const bool targetVisible = IsWindowVisible(target) != FALSE;
        const bool paintPending = GetUpdateRect(target, nullptr, FALSE) != FALSE;
        std::cout << "OBSERVATION switched=" << switched << " previousVisible=" << previousVisible
            << " targetVisible=" << targetVisible << " paintPending=" << paintPending
            << " completedPaints=" << paint.completedPaints << '\n';
        // Release the controlled delay and verify the fixture can really paint.
        paint.deferPaint = false;
        UpdateWindow(target);
        const bool pendingAfterRelease = GetUpdateRect(target, nullptr, FALSE) != FALSE;
        std::cout << "FIXTURE released: paintPending=" << pendingAfterRelease
            << " completedPaints=" << paint.completedPaints << '\n';
        Require(switched && paint.completedPaints > 0 && !pendingAfterRelease, "paint probe fixture failed");
        std::cout << "This is a controlled paint-delay observation, not proof of the reported Explorer flash.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL paint probe: " << error.what() << '\n';
        return 1;
    }
}

void RunHostFailureTests() {
    RunSlowParkingTest();
    RunAbsorptionPresentationTests();
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset {
        ~Reset() { failureWindow = nullptr; failWindowRect = failWindowPlacement = failWindowPosition = failWindowOwner = false; }
    } reset;
    HWND host = windows.Add(), target = windows.Add(), bar = windows.Add(L"STATIC", host);
    state.explorer = host; state.tabBar = bar;
    ShowWindow(host, SW_SHOWNOACTIVATE);
    failureWindow = host; failWindowRect = true;
    ParkDesktopCandidate(host);
    RestoreDesktopCandidate(host);
    Require(IsWindowVisible(host) && state.parkedCandidates.empty(), "failed rectangle query hid an unrecoverable source");
    failWindowRect = false; failWindowPosition = true;
    ParkDesktopCandidate(host);
    Require(!IsWindowVisible(host) && state.parkedCandidates.count(host) == 1, "failed parking lost recovery position");
    RestoreDesktopCandidate(host);
    Require(IsWindowVisible(host) && state.parkedCandidates.empty(), "parking fallback did not restore source");
    failureWindow = target;
    for (int failure = 0; failure < 3; ++failure) {
        failWindowPlacement = failure == 0;
        failWindowPosition = failure == 1;
        failWindowOwner = failure == 2;
        Require(!SwitchExplorerHost(target), "failed destination presentation committed a host switch");
        Require(state.explorer == host && GetWindowLongPtrW(bar, GWLP_HWNDPARENT) == reinterpret_cast<LONG_PTR>(host),
            "failed host switch changed logical host or bar owner");
        Require(IsWindowVisible(host) && !IsWindowVisible(target), "failed host switch lost source or exposed cached target");
    }
    // Ownership can fail after raising a destination that was already visible.
    ShowWindow(target, SW_SHOWNOACTIVATE);
    failWindowOwner = true;
    transitionProbeValues.clear();
    transitionProbeWindow = target;
    const bool switched = SwitchExplorerHost(target);
    transitionProbeWindow = nullptr;
    Require(!switched && IsWindowVisible(target) && IsWindowVisible(host) && state.explorer == host &&
        GetWindow(bar, GW_OWNER) == host, "rollback hid an independent target or changed the host");
    Require(transitionProbeValues == std::vector<BOOL>({TRUE, FALSE}), "rollback left transitions suppressed");
    ShowWindow(target, SW_HIDE);
    failureWindow = nullptr;
    // Restoring Control Panel transfers from a foreground Explorer on another thread.
    transferSource = host;
    fakeForeground = host;
    rejectForeground = true;
    transferAttaches = transferDetaches = unattachedForegroundCalls = 0;
    struct TransferReset { ~TransferReset() {
        transferSource = nullptr; transferAttached = denyTransfer = false;
        fakeForeground = nullptr; rejectForeground = false;
    } } transferReset;
    Require(SwitchExplorerHost(target) && state.explorer == target && IsWindowVisible(target) && !IsWindowVisible(host),
        "normal host switch regressed after failure");
    Require(fakeForeground == target && transferAttaches == 1 && transferDetaches == 1 && !transferAttached,
        "host switch did not transfer foreground from the previous Explorer");
    Require(unattachedForegroundCalls == 0, "host switch requested foreground before input attachment");
    transferSource = nullptr; fakeForeground = nullptr; rejectForeground = false;
    Require(SwitchExplorerHost(host) && state.explorer == host && IsWindowVisible(host), "return to original host failed");
    HWND destroyed = windows.Add(); DestroyWindow(destroyed);
    ParkDesktopCandidate(destroyed); RestoreDesktopCandidate(destroyed);
    Require(!SwitchExplorerHost(destroyed) && state.explorer == host, "destroyed target changed host");
}

void RunLiteralTabTitleTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    state.tabBar = windows.Add();
    SetWindowPos(state.tabBar, nullptr, 0, 0, 800, 80, SWP_NOZORDER | SWP_NOACTIVATE);
    const std::wstring path = L"shell:MyComputerFolder";
    state.tabState.AddObservedLocation(path);
    struct Reset { ~Reset() { watchedDrawText.clear(); watchedDrawFlags = 0; } } reset;
    for (const std::wstring title : {L"A&B", L"A&&B", L"日本語&資料", L"Long & folder name with more than thirty characters"}) {
        state.shellExplorer.SetTestTitle(path, title);
        watchedDrawText = ShortenTabTitle(title); watchedDrawFlags = 0;
        InvalidateRect(state.tabBar, nullptr, FALSE); TabBarProc(state.tabBar, WM_PAINT, 0, 0);
        Require((watchedDrawFlags & DT_NOPREFIX) != 0 && (watchedDrawFlags & DT_END_ELLIPSIS) != 0,
            "tab paint interpreted a path ampersand as a mnemonic");
        Require(state.tabState.Paths()[0] == path, "literal display changed stored location");
    }
}
void RunSupersededAvailabilityTests() {
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.tabState.AddObservedLocation(L"C:\\review-deleted");
    state.tabState.AddObservedLocation(L"C:\\Windows\\System32");
    state.tabState.SetActiveIndex(0);
    const auto original = state.tabState.Paths();
    for (const wchar_t* result : {L"deleted", L"available", L"unknown"}) {
        state.pendingTabs.reset(); state.pendingAvailability = false;
        state.navigationTarget.clear();
        RequestTabSelection(1);
        RequestTabSelection(2);
        state.shellExplorer.SetTestOperation(3, state.explorer, std::wstring(original[1]), true, result);
        PollExplorer();
        Require(state.tabState.Paths() == original && state.tabState.ActiveIndex() == 0 && state.tabState.ClosedPaths().empty(),
            "superseded availability changed tabs or history");
        Require(state.pendingTabs && state.pendingTabs->ActiveIndex() == 2 && state.pendingAvailability,
            "latest click was lost or old navigation started");
    }
}

void RunHistoryMenuTitleTests() {
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    const std::vector<std::wstring> paths = {
        L"::{26EE0668-A00A-44D7-9371-BEB064C98683}", L"shell:MyComputerFolder", L"C:\\A&B\\Folder"};
    const std::vector<std::wstring> labels = {L"Control Panel", L"PC && Devices", L"C:\\A&&B\\Folder"};
    for (size_t i = 0; i < paths.size(); ++i) {
        state.tabState.AddObservedLocation(paths[i]);
        state.tabState.RemoveAt(0);
        state.shellExplorer.SetTestTitle(paths[i], i == 0 ? L"Control Panel" : L"PC & Devices");
    }
    const auto original = state.tabState.ClosedPaths();
    HMENU menu = CreatePopupMenu();
    AppendHistoryMenu(menu);
    HMENU history = GetSubMenu(menu, 0);
    Require(history && GetMenuItemCount(history) == 3, "history menu entries missing");
    for (size_t i = 0; i < paths.size(); ++i) {
        wchar_t text[256]{};
        GetMenuStringW(history, static_cast<UINT>(100 + i), text, 256, MF_BYCOMMAND);
        Require(text == labels[i], "history exposed a parsing name or changed a filesystem path");
        Require(GetMenuItemID(history, static_cast<int>(paths.size() - 1 - i)) == 100 + i,
            "history command order changed");
    }
    DestroyMenu(menu);
    rejectedHistory = nullptr;
    AppendHistoryMenu(nullptr);
    Require(rejectedHistory && !IsMenu(rejectedHistory), "unattached history menu leaked");
    Require(state.tabState.ClosedPaths() == original, "display names changed restore locations");
}

void RunTitleCollisionTests() {
    State* previous = g_state; g_state = nullptr;
    struct Reset { State* previous; ~Reset() { g_state = previous; } } reset{previous};
    const auto labels = TabTitles({L"C:\\foo", L"C:\\foo", L"C:\\(1)foo", L"C:\\(2)foo"});
    for (size_t i = 0; i < labels.size(); ++i)
        for (size_t j = i + 1; j < labels.size(); ++j)
            Require(TitleKey(labels[i]) != TitleKey(labels[j]), "numbered title collided with a literal name");
    Require(labels[2] == L"(1)foo" && labels[3] == L"(2)foo", "unique literal title was changed");
    Require(TabTitles({L"C:\\foo", L"C:\\foo"}) == std::vector<std::wstring>{L"(1)foo", L"(2)foo"},
        "ordinary duplicate numbering changed");
}

void RunTitleCacheTests() {
    const std::wstring_view pathWithSuffix = L"C:\\alpha\\leaf\\ignored";
    TitleText leaf;
    Require(TabTitle({pathWithSuffix.data(), pathWithSuffix.find_last_of(L'\\')}, leaf) && leaf.View() == L"leaf",
        "title read past the end of a path view");
    State* previous = g_state; g_state = nullptr;
    struct Reset { State* previous; ~Reset() { g_state = previous; } } reset{previous};
    TitleCache cache;
    const auto cachedTitles = [&](const std::vector<std::wstring>& paths) { return TabTitles(paths, &cache); };
    const std::vector<std::wstring> paths{L"C:\\alpha\\same", L"C:\\beta\\same", L"C:\\beta\\same"};
    const std::vector<std::wstring> expected{L"alpha\\same", L"(1)C:\\beta\\same", L"(2)C:\\beta\\same"};
    Require(cachedTitles(paths) == expected && cachedTitles(paths) == expected, "warm title cache changed duplicate labels");
    const std::vector<std::wstring> changed{L"C:\\gamma\\same", L"C:\\beta\\same", L"C:\\beta\\same"};
    Require(cachedTitles(changed)[0] == L"gamma\\same", "same leaf titles hid a path change");
    const std::vector<std::wstring> reordered{paths[1], paths[0], paths[2]};
    Require(cachedTitles(reordered) == std::vector<std::wstring>{L"(1)C:\\beta\\same", L"alpha\\same", L"(2)C:\\beta\\same"},
        "title cache ignored tab order");
    Require(cachedTitles({paths[0]}) == std::vector<std::wstring>{L"same"} && cachedTitles({}).empty() &&
        cachedTitles(paths) == expected, "title cache ignored removal or an empty list");

    // Fail each allocation up to the first complete rebuild. A rejected update
    // must preserve both the output and the previously published cache.
    for (int failure = 0;; ++failure) {
        Require(cachedTitles(paths) == expected, "title cache recovery setup");
        TitleList output = cache.labels;
        bool built;
        {
            AllocationFailure fail(failure);
            built = TabTitles(changed, &cache, output);
        }
        if (built) { Require(output[0].View() == L"gamma\\same", "rebuilt label missing"); break; }
        Require(TestTitleStrings(output) == expected && TestTitleStrings(cache.labels) == expected &&
            TestTitleStrings(cache.paths) == paths, "failed rebuild changed the cache or output");
    }

    {
        State state; g_state = &state;
        const std::wstring path = L"shell:MyComputerFolder";
        state.shellExplorer.SetTestTitle(path, L"PC");
        Require(TabTitles({path}) == std::vector<std::wstring>{L"PC"}, "initial Shell title missing");
        state.shellExplorer.SetTestTitle(path, L"Updated PC");
        Require(TabTitles({path}) == std::vector<std::wstring>{L"Updated PC"},
            "same paths hid a completed Shell title update");
        state.shellExplorer.SetTestTitle(path, L"");
        Require(TabTitles({path}) == std::vector<std::wstring>{UiText(L"フォルダー", L"Folder")},
            "same paths hid a Shell fallback update");
        g_state = nullptr;
    }

    // Compare the prior formatting path with the warmed cache. Shell I/O is
    // excluded; timings are informational, not a scheduler-dependent assertion.
    for (size_t count : {10U, 100U, 300U}) {
        std::vector<std::wstring> sample;
        for (size_t i = 0; i < count; ++i)
            sample.push_back(L"C:\\parent" + std::to_wstring(i) + L"\\same");
        const auto uncached = [&]() {
            TitleList titles;
            Require(TabTitles(sample, nullptr, titles), "uncached title allocation");
            return TestTitleStrings(titles);
        };
        const auto reference = uncached();
        Require(cachedTitles(sample) == reference && cachedTitles(sample) == reference,
            "large warmed title list differs from uncached formatting");
        double elapsed[2]{};
        size_t observed = 0;
        for (int round = 0; round < 4; ++round) {
            for (int phase = 0; phase < 2; ++phase) {
                const int mode = (phase + round) % 2;
                const auto started = std::chrono::steady_clock::now();
                for (int iteration = 0; iteration < 100; ++iteration)
                    observed += (mode ? cachedTitles(sample) : uncached()).size();
                elapsed[mode] += std::chrono::duration<double, std::micro>(
                    std::chrono::steady_clock::now() - started).count() / 400;
            }
        }
        Require(observed == count * 800, "title measurement lost output");
        std::cout << "Title formatting " << count << " tabs mean us: uncached=" << elapsed[0]
            << " cached=" << elapsed[1] << '\n';
    }
}

void RunUnicodeAbbreviationTests() {
    for (const auto& title : {std::wstring(9, L'a') + L"\U0001F600" + std::wstring(25, L'b'),
         std::wstring(20, L'a') + L"\U0001F600" + std::wstring(16, L'b')}) {
        const auto shortened = ShortenTabTitle(title);
        Require(shortened.size() <= 30 && shortened.find(L"...") != std::wstring::npos, "abbreviation bounds changed");
        Require(WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, shortened.data(),
            static_cast<int>(shortened.size()), nullptr, 0, nullptr, nullptr) > 0, "abbreviation split a surrogate pair");
    }
    Require(ShortenTabTitle(std::wstring(40, L'a')) == std::wstring(10, L'a') + L"..." + std::wstring(17, L'a'),
        "ordinary abbreviation changed");
}
void RunAsyncDropResolutionTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.shellExplorer.SetTestLocation(state.explorer, L"C:\\Windows");
    const std::wstring raw = L"C:\\slow-folder-shortcut.lnk";
    native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> promise;
    state.shellExplorer.SetTestPendingOperation(6, state.explorer, raw, OpenTestResult(promise));
    DWORD effect = DROPEFFECT_NONE;
    const ULONGLONG started = GetTickCount64();
    Require(HandleDroppedFiles(state.tabBar, {raw, L"shell:MyComputerFolder"}, true, 0, {}, DROPEFFECT_LINK, &effect), "folder drop was not queued");
    PollExplorer();
    Require(GetTickCount64() - started < 500 && state.queuedFolders.size() == 2 && !state.pendingTabs &&
        state.tabState.Paths().size() == 1 && effect == DROPEFFECT_LINK, "pending resolver blocked UI or published a tab");
    promise.publish(native_tabbar::ShellTextResult::ForTest(true, L"C:\\Windows\\System32"));
    PollExplorer();
    Require(state.queuedFolders.size() == 1 && state.pendingTabs && state.pendingAvailability &&
        state.pendingTabs->Paths().back() == L"C:\\Windows\\System32" && state.tabState.Paths().size() == 1,
        "resolved drop bypassed the navigation transaction");
    state.pendingTabs.reset(); state.pendingAvailability = false;
    state.queuedFolders.clear();
    state.queuedFolders.Append(raw);
    state.shellExplorer.SetTestOperation(6, state.explorer, raw, false);
    const int warningsBefore = testWarnings;
    PollExplorer();
    PollFileJobs();
    Require(testWarnings == warningsBefore, "failed folder resolution displayed an error");
    PollFileJobs();
    Require(testWarnings == warningsBefore, "folder resolution failure displayed a delayed error");
    Require(state.queuedFolders.empty() && !state.pendingTabs && state.tabState.Paths().size() == 1,
        "failed resolution changed tabs");
    // Failures and positively identified ordinary files both preserve later items;
    // resolution failures are also ignored without a notification.
    const auto originalState = state.tabState.ExportRestoreState();
    const int mixedWarnings = testWarnings;
    for (bool failed : {true, false, true}) {
        SetQueuedFolders(state, {raw, L"C:\\later-folder"});
        state.shellExplorer.SetTestOperation(6, state.explorer, raw, !failed, {});
        PollExplorer();
        Require(state.queuedFolders.size() == 1 && state.queuedFolders.front() == L"C:\\later-folder" &&
            !state.pendingTabs && state.tabState.ExportRestoreState() == originalState,
            "resolver outcome changed later items or committed tabs/history");
    }
    PollFileJobs();
    Require(testWarnings == mixedWarnings,
        "resolution failures displayed an error");
    PollFileJobs();
    Require(testWarnings == mixedWarnings, "resolution failure displayed a delayed error");
    SetQueuedFolders(state, {raw});
    state.shellExplorer.SetTestOperation(6, state.explorer, raw, true, L"C:\\Windows");
    DestroyTabBar();
    Require(state.queuedFolders.empty(), "destroyed host retained a drop");
    // Exercise the real helper transport, including a shortcut and a non-folder.
    const std::wstring shortcut = native_tabbar::UserDataDirectory() + L"\\async-drop.lnk";
    Require(CreateShellShortcut(L"C:\\Windows", shortcut), "async shortcut fixture");
    for (const auto& input : {std::wstring(L"C:\\Windows"), shortcut, std::wstring(L"C:\\Windows\\System32\\notepad.exe")}) {
        std::wstring path; int status = 0;
        const ULONGLONG deadline = GetTickCount64() + 6000;
        while (status == 0 && GetTickCount64() < deadline) {
            status = state.shellExplorer.PollDroppedFolder(state.explorer, input, path); Sleep(5);
        }
        const bool file = input.find(L"notepad.exe") != std::wstring::npos;
        Require(file ? status == 2 : status == 1 && _wcsicmp(path.c_str(), L"C:\\Windows") == 0,
            "helper drop resolution differs from the existing folder/shortcut policy");
    }
    DeleteFileW(shortcut.c_str());
    const std::wstring fileShortcut = native_tabbar::UserDataDirectory() + L"\\ordinary-file.lnk";
    const std::wstring missing = native_tabbar::UserDataDirectory() + L"\\missing-drop-target";
    const std::wstring brokenShortcut = native_tabbar::UserDataDirectory() + L"\\missing-target.lnk";
    Require(CreateShellShortcut(L"C:\\Windows\\System32\\notepad.exe", fileShortcut), "file shortcut fixture");
    Require(CreateShellShortcut(missing, brokenShortcut), "missing target shortcut fixture");
    struct CleanupLinks {
        std::wstring first, second;
        ~CleanupLinks() { DeleteFileW(first.c_str()); DeleteFileW(second.c_str()); }
    } cleanup{fileShortcut, brokenShortcut};
    for (const auto& entry : std::vector<std::pair<std::wstring, int>>{{fileShortcut, 2}, {missing, -1}, {brokenShortcut, -1}}) {
        std::wstring path; int status = 0;
        const ULONGLONG deadline = GetTickCount64() + 6000;
        while (!status && GetTickCount64() < deadline) {
            status = state.shellExplorer.PollDroppedFolder(state.explorer, entry.first, path); Sleep(5);
        }
        Require(status == entry.second && path.empty(), "helper confused an ignored file with a resolution failure");
    }
}

void RunBackgroundBarRestoreTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { fakeForeground = nullptr; g_state = nullptr; } } reset;
    state.explorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    fakeForeground = windows.Add();
    ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
    PositionTabBar();
    Require(!IsWindowVisible(state.tabBar), "startup displayed the bar without tabs");
    state.tabState.AddNew(L"C:\\Windows");
    Require(state.settingsLoad.tryStart([]() noexcept {
        native_tabbar::NativeSettings settings;
        settings.fontSize = 24;
        return std::optional<native_tabbar::NativeSettings>{settings};
    }) == ERROR_SUCCESS && state.settingsLoad.ready(5000), "startup settings fixture");
    PositionTabBar();
    Require(!IsWindowVisible(state.tabBar), "bar appeared before startup settings were applied");
    PollSettingsWork();
    Require(IsWindowVisible(state.tabBar) && state.settings.fontSize == 24,
        "first tab did not appear with the saved font size");
    RECT before{}; GetWindowRect(state.tabBar, &before);
    ShowWindow(state.explorer, SW_HIDE);
    PositionTabBar();
    Require(!IsWindowVisible(state.tabBar), "hidden host retained its bar");
    PositionTabBar();
    Require(!IsWindowVisible(state.tabBar), "hidden host restored its bar prematurely");
    ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
    const HWND foreground = ::GetForegroundWindow();
    PositionTabBar();
    RECT after{}; GetWindowRect(state.tabBar, &after);
    Require(IsWindowVisible(state.tabBar), "background bar stayed hidden at unchanged coordinates");
    Require(EqualRect(&before, &after) && !state.barRaisedForExplorer && ::GetForegroundWindow() == foreground,
        "background restore moved the bar or changed activation");
    PositionTabBar();
    Require(IsWindowVisible(state.tabBar), "repeated positioning hid the restored bar");
    ShowWindow(state.explorer, SW_MINIMIZE);
    PositionTabBar();
    Require(!IsWindowVisible(state.tabBar), "minimized host retained its bar");
}

void RunBarCreationFailureTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "bar creation OLE initialization");
    WNDCLASSW hostClass{}; hostClass.lpfnWndProc = DefWindowProcW; hostClass.hInstance = GetModuleHandleW(nullptr); hostClass.lpszClassName = L"CabinetWClass";
    WNDCLASSW barClass{}; barClass.lpfnWndProc = TabBarProc; barClass.hInstance = GetModuleHandleW(nullptr); barClass.lpszClassName = kBarClassName;
    RegisterClassW(&hostClass); RegisterClassW(&barClass);
    struct Classes { ~Classes() { UnregisterClassW(kBarClassName, GetModuleHandleW(nullptr)); UnregisterClassW(L"CabinetWClass", GetModuleHandleW(nullptr)); OleUninitialize(); } } classes;
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { failBarCreation = false; g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add(L"CabinetWClass");
    failBarCreation = true;
    for (int i = 0; i < 3; ++i) {
        EnsureTabBar(state.explorer, false);
        Require(!state.tabBar && !state.tooltip, "failed bar creation allocated an orphan tooltip");
    }
    state.tooltip = windows.Add();
    HWND orphan = state.tooltip;
    DestroyTabBar();
    Require(!IsWindow(orphan) && !state.tooltip, "barless cleanup retained tooltip");
    // Recovery must come through the normal one-second timer, not a direct call.
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.tabState.AddObservedLocation(L"C:\\Windows\\System32");
    state.tabState.RemoveAt(1);
    const std::wstring saved = state.tabState.ExportRestoreState();
    ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
    state.desktopLaunchNewTab = false;
    state.shellExplorer.SetTestLocation(state.explorer, L"C:\\Windows");
    state.pendingTabs = std::make_unique<native_tabbar::TabState>(state.tabState);
    state.pendingOriginalPaths = state.tabState.Paths();
    state.pendingOriginalActive = state.tabState.ActiveIndex();
    state.pendingAvailability = true;
    state.availabilityHost = state.explorer;
    state.availability.append(0);
    native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> availability;
    state.shellExplorer.SetTestPendingOperation(3, state.explorer, L"C:\\Windows", OpenTestResult(availability));
    const auto* pending = state.pendingTabs.get();
    MessageProc(nullptr, WM_TIMER, kPollTimer, 0);
    Require(!state.tabBar && !state.tooltip, "persistent creation failure allocated UI");
    failBarCreation = false;
    MessageProc(nullptr, WM_TIMER, kTransitionTimer, 0);
    Require(!state.tabBar, "transition timer retried bar creation");
    state.modalDepth = 1;
    MessageProc(nullptr, WM_TIMER, kPollTimer, 0);
    Require(!state.tabBar, "modal loop retried bar creation");
    state.modalDepth = 0;
    MessageProc(nullptr, WM_TIMER, kPollTimer, 0);
    Require(IsWindow(state.tabBar) && IsWindow(state.tooltip), "poll timer did not recover bar creation");
    Require(state.pendingTabs.get() == pending && state.pendingAvailability &&
        state.tabState.ExportRestoreState() == saved, "bar recovery changed pending selection or history");
    const HWND recovered = state.tabBar;
    MessageProc(nullptr, WM_TIMER, kPollTimer, 0);
    Require(state.tabBar == recovered, "poll timer recreated an existing bar");
    DestroyTabBar();
}

#include "DroppedDataTests.inl"

class AsyncTestData final : public ReviewDropData, public IDataObjectAsyncCapability {
public:
    std::atomic<int> refs{1}, reads{0}, starts{0}, ends{0}, notices{0};
    HANDLE readEntered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE releaseRead = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    IUnknown* marshaler = nullptr;
    bool enabled = true, failRead = false, failStart = false, otherDrive = false, releaseOnEnd = false;
    bool closeDuringStart = false;
    DWORD readTimeout = 10000;
    bool checkApartment = true;
    DWORD owner = GetCurrentThreadId(), reader = 0;
    HRESULT ended = E_PENDING;
    DWORD endedEffect = ~0u, notifiedEffect = ~0u;
    AsyncTestData() { Require(SUCCEEDED(CoCreateFreeThreadedMarshaler(static_cast<IDataObject*>(this), &marshaler)), "FTM creation"); }
    ~AsyncTestData() { marshaler->Release(); CloseHandle(readEntered); CloseHandle(releaseRead); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** value) override {
        if (!value) return E_POINTER;
        *value = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDataObject) *value = static_cast<IDataObject*>(this);
        else if (iid == __uuidof(IDataObjectAsyncCapability)) *value = static_cast<IDataObjectAsyncCapability*>(this);
        else if (iid == IID_IMarshal) return marshaler->QueryInterface(iid, value);
        else return E_NOINTERFACE;
        AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL value) override { enabled = value != FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL* value) override { *value = enabled; return S_OK; }
    HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx*) override {
        if (checkApartment) Require(GetCurrentThreadId() == owner, "StartOperation apartment");
        if (failStart) return E_FAIL;
        if (closeDuringStart) MessageProc(g_state->messageWindow, WM_CLOSE, 0, 0);
        ++starts; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE InOperation(BOOL* value) override { *value = starts > ends; return S_OK; }
    HRESULT STDMETHODCALLTYPE EndOperation(HRESULT result, IBindCtx*, DWORD effect) override {
        if (checkApartment) Require(GetCurrentThreadId() == owner, "EndOperation apartment");
        ended = result; endedEffect = effect; ++ends; if (releaseOnEnd) SetEvent(releaseRead); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
        ++reads; reader = GetCurrentThreadId(); SetEvent(readEntered);
        if (WaitForSingleObject(releaseRead, readTimeout) != WAIT_OBJECT_0) return E_FAIL;
        if (failRead) return E_OUTOFMEMORY;
        HRESULT result = ReviewDropData::GetData(format, medium);
        if (SUCCEEDED(result) && otherDrive) {
            DROPFILES* drop = static_cast<DROPFILES*>(GlobalLock(medium->hGlobal));
            reinterpret_cast<wchar_t*>(reinterpret_cast<BYTE*>(drop) + drop->pFiles)[0] = L'D';
            GlobalUnlock(medium->hGlobal);
        }
        return result;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* format, STGMEDIUM* medium, BOOL release) override {
        Require(GetCurrentThreadId() == owner, "completion notification apartment");
        Require(format->cfFormat == RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT), "notification format");
        DWORD* value = static_cast<DWORD*>(GlobalLock(medium->hGlobal));
        notifiedEffect = *value; GlobalUnlock(medium->hGlobal);
        ++notices;
        if (release) ReleaseStgMedium(medium);
        return S_OK;
    }
};

void RunAsyncDataDropTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "async drop OLE");
    struct Ole { ~Ole() { OleUninitialize(); } } ole;
    ReviewWindows windows;
    State state; g_state = &state;
    AsyncTestData data;
    auto pump = [&]() {
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
        MessageProc(state.messageWindow, WM_TIMER, kTransitionTimer, 0);
    };
    struct Cleanup {
        State& state; AsyncTestData& data;
        ~Cleanup() {
            SetEvent(data.releaseRead);
            if (releaseFileWorker) SetEvent(releaseFileWorker);
            while (!state.asyncDrops.empty() || !state.fileJobs.empty()) {
                MSG message{};
                while (PeekMessageW(&message,nullptr,0,0,PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
                PollFileJobs(); Sleep(1);
            }
            failDropMarshal = false;
            failDropUnmarshal = false;
            modalTestCallback = {};
            if (fileWorkerStarted) CloseHandle(fileWorkerStarted);
            if (releaseFileWorker) CloseHandle(releaseFileWorker);
            fileWorkerStarted = releaseFileWorker = nullptr;
            interceptDropMenu = interceptFileOperation = false;
            fileOperationResult = 0; fileOperationAborted = false; g_state = nullptr;
        }
    } cleanup{state,data};
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.messageWindow = windows.Add();
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.shellExplorer.SetTestTitle(L"C:\\Windows", L"Windows");
    TabDropTarget target(state.tabBar, BindRecordingFolder);
    POINT point{20,10}; ClientToScreen(state.tabBar, &point);
    const POINTL location{point.x,point.y};
    const DWORD all = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    auto drain = [&]() {
        const ULONGLONG start = GetTickCount64();
        while ((!state.asyncDrops.empty() || !state.fileJobs.empty()) && GetTickCount64()-start < 6000) { pump(); Sleep(1); }
        Require(state.asyncDrops.empty() && state.fileJobs.empty(), "async drop did not complete");
    };
    DWORD effect = all;
    target.DragEnter(&data, 0, location, &effect);
    Require(data.reads == 0 && effect == DROPEFFECT_COPY, "async hover rendered data or lost provisional feedback");
    effect = all; target.DragOver(MK_SHIFT,location,&effect);
    Require(data.reads == 0 && effect == DROPEFFECT_MOVE, "async hover ignored Shift");
    effect = DROPEFFECT_COPY; target.DragOver(MK_SHIFT,location,&effect);
    Require(effect == DROPEFFECT_NONE, "async hover offered forbidden move");
    interceptFileOperation = true; fileOperations = 0;
    fileWorkerStarted = CreateEventW(nullptr,TRUE,FALSE,nullptr);
    releaseFileWorker = CreateEventW(nullptr,TRUE,FALSE,nullptr);
    // A synchronous source must relinquish deletion before the worker finishes.
    AsyncTestData sync;
    sync.enabled = false;
    SetEvent(sync.releaseRead);
    for (bool cancel : {false, true}) {
        fileOperationAborted = cancel;
        fileOperationResult = cancel ? 0 : ERROR_ACCESS_DENIED;
        const int notices = sync.notices;
        const int warnings = testWarnings;
        effect = all;
        Require(SUCCEEDED(target.Drop(&sync, MK_SHIFT, location, &effect)) && effect == DROPEFFECT_NONE &&
            sync.notices == notices + 1 && sync.notifiedEffect == DROPEFFECT_NONE && !sync.starts &&
            state.fileJobs.size() == 1 && !state.fileJobs.front().ready(), "synchronous move ownership");
        SetEvent(releaseFileWorker);
        state.fileJobs.front().wait();
        PollFileJobs();
        Require(sync.notices == notices + 1 && !sync.ends && fileOperationKind == FO_MOVE &&
            testWarnings == warnings + (cancel ? 0 : 1), "synchronous move failure or cancellation");
        ResetEvent(releaseFileWorker);
        ResetEvent(fileWorkerStarted);
    }
    fileOperationAborted = false;
    fileOperations = 0;
    effect = all;
    Require(SUCCEEDED(target.Drop(&data,0,location,&effect)), "async Drop failed");
    Require(data.starts == 1 && effect == DROPEFFECT_NONE, "Drop failed to negotiate or authorized source deletion");
    MessageProc(state.messageWindow, kProcessExplorerMessage, 0, 0);
    Require(state.transitionTimerArmed, "async drop waits for the one-second idle timer");
    Require(WaitForSingleObject(data.readEntered,3000) == WAIT_OBJECT_0, "data worker did not start");
    Require(data.reader != data.owner && data.ends == 0 && fileOperations == 0, "Drop blocked or operation started before data");
    Require(TabBarProc(state.tabBar,WM_SETCURSOR,0,MAKELPARAM(HTCLIENT,WM_MOUSEMOVE)) == TRUE && GetCursor() == LoadCursorW(nullptr,IDC_APPSTARTING), "pending drop lacks busy cursor");
    SetEvent(data.releaseRead);
    const ULONGLONG started = GetTickCount64();
    while (WaitForSingleObject(fileWorkerStarted,0) != WAIT_OBJECT_0 && GetTickCount64()-started < 3000) { pump(); Sleep(1); }
    Require(WaitForSingleObject(fileWorkerStarted,0) == WAIT_OBJECT_0 && data.ends == 0 && data.notices == 0, "move completion reported before filesystem completion");
    MessageProc(state.messageWindow,WM_CLOSE,0,0);
    Require(state.closeAfterFileJobs && IsWindow(state.messageWindow), "close destroyed started file operation");
    effect = all;
    Require(target.Drop(&data,0,location,&effect) == E_ABORT && data.starts == 1, "shutdown accepted another drop");
    SetEvent(releaseFileWorker); drain();
    Require(data.ends == 1 && data.ended == S_OK && data.endedEffect == DROPEFFECT_NONE && data.notices == 1 && data.notifiedEffect == DROPEFFECT_NONE && fileOperationKind == FO_MOVE, "optimized move notification/EndOperation");
    Require(data.refs == 1, "completed async drop retained source");
    state.closeAfterFileJobs = false;
    // Discard the close posted by PollFileJobs so this fixture can continue.
    MSG close{}; PeekMessageW(&close,state.messageWindow,WM_CLOSE,WM_CLOSE,PM_REMOVE);
    CloseHandle(fileWorkerStarted); CloseHandle(releaseFileWorker); fileWorkerStarted = releaseFileWorker = nullptr;

    // Exit before extraction completes must not turn the late result into file work.
    // Same-apartment/FTM calls cannot be forcibly cancelled: keep their references
    // until they return, then finish exactly once without using the extracted paths.
    for (bool readyBeforeClose : {false, true}) {
        ResetEvent(data.releaseRead); ResetEvent(data.readEntered);
        const int operations = fileOperations, completions = data.ends;
        effect = all; target.Drop(&data, 0, location, &effect);
        Require(WaitForSingleObject(data.readEntered, 3000) == WAIT_OBJECT_0, "cancel fixture read did not start");
        if (readyBeforeClose) {
            SetEvent(data.releaseRead);
            Require(state.asyncDrops.back()->read.ready(3000), "cancel ready fixture");
        }
        MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
        MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
        PollFileJobs();
        if (!readyBeforeClose) {
            Require(!state.asyncDrops.empty() && data.refs > 1 && data.ends == completions,
                "cancel released an active in-process reader");
            SetEvent(data.releaseRead);
        }
        drain();
        Require(fileOperations == operations && data.ends == completions + 1 && data.ended == E_ABORT &&
            data.refs == 1, "cancelled extraction started work or broke COM lifetime");
        state.closeAfterFileJobs = false;
        while (PeekMessageW(&close, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE)) {}
    }
    data.otherDrive = true; effect = all;
    target.DragEnter(&data,0,location,&effect);
    target.Drop(&data,0,location,&effect); drain();
    Require(fileOperationKind == FO_COPY && data.endedEffect == DROPEFFECT_COPY && data.notices == 1, "cross-drive default or copy completion changed");

    // Shift opens our menu before negotiating extraction. Copy must override Shift's default move.
    const int priorStarts = data.starts, priorReads = data.reads, priorOperations = fileOperations;
    bool menuBeforeRead = false;
    interceptDropMenu = true;
    dropMenuCommand = 1;
    modalTestCallback = [&] { menuBeforeRead = data.starts == priorStarts && data.reads == priorReads; };
    effect = all;
    target.DragEnter(&data, MK_RBUTTON | MK_SHIFT, location, &effect);
    effect = all;
    target.Drop(&data, MK_SHIFT, location, &effect);
    modalTestCallback = {};
    interceptDropMenu = false;
    drain();
    Require(menuBeforeRead && data.starts == priorStarts + 1 && data.reads == priorReads + 1 &&
        fileOperations == priorOperations + 1 && fileOperationKind == FO_COPY && data.endedEffect == DROPEFFECT_COPY,
        "Shift right-drop must choose the operation before async extraction");

    const int beforeCancel = fileOperations, startsBeforeShell = data.starts;
    recordingFolder.choice = DROPEFFECT_MOVE;
    effect = all;
    target.DragEnter(&data, MK_RBUTTON, location, &effect);
    effect = all; target.Drop(&data, 0, location, &effect);
    Require(effect == DROPEFFECT_MOVE && recordingFolder.droppedAt.x == point.x &&
        recordingFolder.droppedAt.y == point.y && data.starts == startsBeforeShell &&
        fileOperations == beforeCancel && data.refs == 1, "native right-drop lost effect or duplicated async work");

    const int readsBeforeCancel = data.reads;
    interceptDropMenu = true;
    dropMenuCommand = 5;
    effect = all;
    target.DragEnter(&data, MK_RBUTTON | MK_SHIFT, location, &effect);
    target.Drop(&data, MK_SHIFT, location, &effect);
    Require(effect == DROPEFFECT_NONE && data.starts == startsBeforeShell && data.refs == 1 &&
        data.reads == readsBeforeCancel && fileOperations == beforeCancel, "legacy menu cancellation started async work");
    interceptDropMenu = false;

    const int endsBeforeUnmarshal = data.ends;
    failDropUnmarshal = true; effect = all;
    target.Drop(&data, 0, location, &effect); drain();
    failDropUnmarshal = false;
    Require(data.ends == endsBeforeUnmarshal + 1 && data.ended == E_FAIL && data.refs == 1 &&
        data.endedEffect == DROPEFFECT_NONE && fileOperations == beforeCancel, "unmarshal failure lifecycle");

    data.failRead = true; effect = all;
    target.Drop(&data,0,location,&effect); drain();
    Require(data.ended == E_OUTOFMEMORY && data.refs == 1 && fileOperations == beforeCancel, "read allocation failure lifecycle");
    data.failRead = false;
    for (bool cancel : {false, true}) {
        const int notices = data.notices, ends = data.ends;
        fileOperationResult = cancel ? 0 : ERROR_ACCESS_DENIED;
        fileOperationAborted = cancel;
        effect = all;
        target.Drop(&data, MK_SHIFT, location, &effect); drain();
        Require(data.ends == ends + 1 && data.ended == (cancel ? E_ABORT : E_FAIL) &&
            data.endedEffect == DROPEFFECT_NONE && data.notices == notices, "async move failure or cancellation");
    }
    fileOperationAborted = false;

    {
        const int ends = data.ends, notices = data.notices, warnings = testWarnings, operations = fileOperations;
        effect = all;
        Require(SUCCEEDED(target.Drop(&data, MK_SHIFT, location, &effect)) && !state.asyncDrops.empty(),
            "worker failure drop fixture");
        WaitForUiCompletion(state.asyncDrops.front()->read.completionEvent());
        native_tabbar::createWorkerEvent = [](LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR) -> HANDLE {
            SetLastError(ERROR_NO_SYSTEM_RESOURCES); return nullptr;
        };
        PollFileJobs();
        native_tabbar::createWorkerEvent = ::CreateEventW;
        Require(data.ends == ends + 1 && data.ended == HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES) &&
            data.endedEffect == DROPEFFECT_NONE && data.notices == notices && testWarnings == warnings + 1 &&
            fileOperations == operations && state.asyncDrops.empty(), "worker start failure reported as cancellation");
    }

    // Destination and modifiers are captured at Drop, not when extraction finishes.
    ResetEvent(data.releaseRead); data.otherDrive = false; effect = all;
    target.Drop(&data,MK_CONTROL,location,&effect);
    state.tabState.UpdateActiveLocation(L"D:\\changed");
    SetEvent(data.releaseRead); drain();
    Require(fileOperationKind == FO_COPY && fileOperationDestination == LR"(C:\Windows\)", "pending drop followed changed tab or lost Ctrl");
    state.tabState.UpdateActiveLocation(L"C:\\Windows");
    const int beforeMarshal = data.starts;
    failDropMarshal = true; effect = all;
    Require(FAILED(target.Drop(&data,0,location,&effect)) && data.starts == beforeMarshal && data.refs == 1 && state.asyncDrops.empty(), "marshal failure retained operation or source");
    failDropMarshal = false;
    data.failStart = true;
    const int readsBefore = data.reads, startsBefore = data.starts, endsBefore = data.ends;
    effect = all;
    Require(FAILED(target.Drop(&data,0,location,&effect)) && data.reads == readsBefore && data.starts == startsBefore && data.ends == endsBefore && data.refs == 1, "StartOperation failure leaked or extracted data");
    data.failStart = false;
    // Destroying the OLE target does not release an accepted source prematurely.
    ResetEvent(data.releaseRead);
    HWND originalBar = state.tabBar;
    HWND replacementBar = windows.Add(L"STATIC",state.explorer);
    state.tabBar = replacementBar;
    POINT replacementPoint{20,10}; ClientToScreen(replacementBar,&replacementPoint);
    const int beforeDestroyed = fileOperations;
    {
        TabDropTarget abandoned(replacementBar);
        effect = all;
        Require(SUCCEEDED(abandoned.Drop(&data,0,{replacementPoint.x,replacementPoint.y},&effect)), "temporary target drop");
    }
    Require(data.refs > 1, "target destruction released accepted source");
    DestroyWindow(replacementBar); state.tabBar = originalBar;
    SetEvent(data.releaseRead); drain();
    Require(data.ended == E_ABORT && data.refs == 1 && fileOperations == beforeDestroyed, "destroyed target executed work or leaked source");

    const int beforeSyncReads = data.reads, beforeSyncStarts = data.starts;
    data.enabled = false; effect = all;
    target.DragEnter(&data,0,location,&effect);
    Require(data.reads == beforeSyncReads, "disabled async mode read data during hover");
    effect = all; target.Drop(&data,0,location,&effect); drain();
    Require(data.starts == beforeSyncStarts && data.reads == beforeSyncReads+1, "disabled async mode negotiated or skipped fresh Drop data");
    Require(data.starts == data.ends && data.refs == 1, "unbalanced async operations");
    data.enabled = true;
    for (size_t existing : {size_t(63), size_t(64)}) {
        state.queuedFolders.clear();
        for (size_t i = 0; i < existing; ++i) Require(state.queuedFolders.Append(L"C:/existing"), "queue fixture allocation");
        const int warnings = testWarnings;
        Require(SUCCEEDED(BeginAsyncDrop(&data, &data, state.tabBar, true, {}, {}, DROPEFFECT_COPY)),
            "async folder drop did not start");
        // The free-threaded source needs no UI callbacks. A transition timer would
        // also run PollExplorer and consume the very queue being measured.
        Require(state.asyncDrops.back()->read.ready(6000), "async folder read timeout");
        PollFileJobs();
        Require(state.asyncDrops.empty() && state.queuedFolders.size() == 64, "async folder limit changed queue");
        Require(data.refs == 1 && data.starts == data.ends, "async folder drop retained source");
        Require(data.ended == (existing == 64 ? E_ABORT : S_OK) &&
            testWarnings == warnings + (existing == 64 ? 1 : 0), "async folder overflow completion or notification");
    }

    // The source can pump a close request before StartOperation returns to Drop.
    data.closeDuringStart = true;
    const int shutdownReads = data.reads, shutdownEnds = data.ends, shutdownOperations = fileOperations;
    ResetEvent(data.readEntered);
    effect = all;
    const HRESULT result = target.Drop(&data, 0, location, &effect);
    if (!state.asyncDrops.empty()) WaitForSingleObject(data.readEntered, 1000);
    Require(data.reads == shutdownReads, "GetData started after shutdown during StartOperation");
    Require(state.closeAfterFileJobs && result == E_ABORT && effect == DROPEFFECT_NONE &&
        fileOperations == shutdownOperations && state.asyncDrops.empty() && data.ends == shutdownEnds + 1 &&
        data.starts == data.ends && data.ended == E_ABORT && data.endedEffect == DROPEFFECT_NONE && data.refs == 1,
        "shutdown during StartOperation left the operation unfinished");
}

void RunCandidateRestoreFailureTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { failureWindow = nullptr; failWindowPosition = false; g_state = nullptr; } } reset;
    HWND candidate = windows.Add();
    RECT original{}; GetWindowRect(candidate, &original);
    ParkDesktopCandidate(candidate);
    failureWindow = candidate; failWindowPosition = true;
    RestoreDesktopCandidate(candidate);
    Require(state.parkedCandidates.count(candidate) == 1, "failed restore discarded recovery position");
    RetryDesktopCandidateRestores();
    RECT restored{}; GetWindowRect(candidate, &restored);
    Require(restored.left == original.left && restored.top == original.top && state.parkedCandidates.empty(), "restore retry did not recover position");
    Require(state.parkedCandidates.find(candidate) == state.parkedCandidates.end(), "successful retry retained request");
    ParkDesktopCandidate(candidate);
    failWindowPosition = true;
    RestoreAllDesktopCandidates();
    Require(state.parkedCandidates.count(candidate) == 1, "shutdown retried failure without bound");
    DestroyWindow(candidate);
    RetryDesktopCandidateRestores();
    Require(state.parkedCandidates.empty(), "destroyed candidate retained recovery records");
}

void RunFolderQueueLimitTests() {
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    for (size_t existing : {size_t(0), size_t(63), size_t(64)}) {
        for (size_t count : {size_t(63), size_t(64), size_t(65)}) {
            state.queuedFolders.clear();
            for (size_t i = 0; i < existing; ++i) Require(state.queuedFolders.Append(L"C:/existing"), "queue fixture allocation");
            std::vector<std::wstring> paths;
            for (size_t i = 0; i < count; ++i) paths.push_back(L"C:\\incoming-" + std::to_wstring(i));
            const size_t accepted = min(count, 64 - existing);
            const size_t rejected = count - accepted;
            const int warnings = testWarnings;
            DWORD effect = DROPEFFECT_NONE;
            const bool handled = HandleDroppedFiles(nullptr, paths, true, 0, {}, DROPEFFECT_COPY, &effect);
            Require(handled == (accepted != 0) && state.queuedFolders.size() == existing + accepted &&
                effect == static_cast<DWORD>(accepted ? DROPEFFECT_COPY : DROPEFFECT_NONE), "folder limit changed acceptance or effect");
            for (size_t i = 0; i < accepted; ++i) Require(state.queuedFolders[existing + i] == paths[i], "queue reordered or duplicated folders");
            PollFileJobs();
            Require(testWarnings == warnings + (rejected ? 1 : 0), "folder queue overflow was not reported exactly once");
            if (rejected) Require(lastTestWarning.find(std::to_wstring(rejected)) != std::wstring::npos, "overflow count missing");
            PollFileJobs();
            Require(testWarnings == warnings + (rejected ? 1 : 0), "overflow warning repeated");
        }
    }
}

void RunStartupPlacementRetryTests() {
    WNDCLASSW cls{}; cls.lpfnWndProc = DefWindowProcW; cls.hInstance = GetModuleHandleW(nullptr); cls.lpszClassName = L"CabinetWClass";
    const ATOM registered = RegisterClassW(&cls);
    {
        ReviewWindows windows; State state; g_state = &state;
        struct Reset { ~Reset() { failureWindow = nullptr; failWindowPlacement = false; } } reset;
        for (bool visible : {false, true}) {
            HWND host = windows.Add(L"CabinetWClass");
            if (visible) ShowWindow(host, SW_SHOWNOACTIVATE);
            Require(GetWindowPlacement(host, &state.restoringStartupPlacement), "startup placement fixture");
            RECT original{}; GetWindowRect(host, &original);
            SetWindowPos(host, nullptr, -32000, -32000, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            state.restoringStartupHost = host;
            failureWindow = host;
            for (int attempt = 0; attempt < 3; ++attempt) {
                failWindowPlacement = true;
                RestoreStartupPlacement();
                Require(state.restoringStartupHost == host, "failed startup restore discarded recovery owner");
            }
            RestoreStartupPlacement();
            RECT restored{}; GetWindowRect(host, &restored);
            Require(!state.restoringStartupHost && restored.left == original.left && restored.top == original.top,
                "startup restore retry did not recover position");
            Require((IsWindowVisible(host) != FALSE) == visible, "startup restore changed cache visibility");
            state.restoringStartupHost = host;
            DestroyWindow(host);
            RestoreStartupPlacement();
            Require(!state.restoringStartupHost, "destroyed startup host retained");
        }
    }
    if (registered) UnregisterClassW(cls.lpszClassName, cls.hInstance);
}

void RunNormalStartupPresentationTests() {
    WNDCLASSW cls{}; cls.lpfnWndProc = DefWindowProcW; cls.hInstance = GetModuleHandleW(nullptr); cls.lpszClassName = L"CabinetWClass";
    const ATOM registered = RegisterClassW(&cls);
    struct Unregister { ATOM atom; ~Unregister() { if (atom) UnregisterClassW(L"CabinetWClass", GetModuleHandleW(nullptr)); } } unregister{registered};
    WNDCLASSW trayClass = cls;
    trayClass.lpszClassName = L"Shell_TrayWnd";
    const ATOM trayRegistered = RegisterClassW(&trayClass);
    struct TrayCleanup { ATOM atom; ~TrayCleanup() { if (atom) UnregisterClassW(L"Shell_TrayWnd", GetModuleHandleW(nullptr)); } } trayCleanup{trayRegistered};
    for (bool previouslyOpened : {false, true}) for (bool maximized : {false, true}) {
        ReviewWindows windows; State state; g_state = &state;
        HWND host = windows.Add(L"CabinetWClass");
        state.tabBar = windows.Add(); state.messageWindow = windows.Add();
        state.hostEstablished = previouslyOpened; state.initialHostDiscovery = false;
        RecordDesktopMouseDown(windows.Add(trayClass.lpszClassName));
        const std::wstring saved = L"C:\\Windows\\System32";
        state.tabState.AddObservedLocation(saved);
        GetWindowPlacement(host, &state.lastHostPlacement);
        state.lastHostPlacement.showCmd = maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        state.lastHostPlacementValid = true;
        PrepareStartupPlacement(host);
        ShowWindow(host, maximized ? SW_SHOWMAXIMIZED : SW_SHOWNOACTIVATE);
        const std::wstring home = L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
        state.shellExplorer.SetTestLocation(host, home);
        EnsureTabBar(host);
        Require(IsWindowVisible(host) && MonitorFromWindow(host, MONITOR_DEFAULTTONULL) &&
            !(GetWindowLongPtrW(host, GWL_EXSTYLE) & WS_EX_LAYERED) && !state.restoringStartupHost &&
            !state.explorer && state.replacementCandidate == host,
            "reopened Explorer must be on screen while Home is being classified");
        EnsureTabBar(host);
        Require(!state.explorer, "taskbar reopen restored from a cached Home observation");
        state.replacementCandidateStarted = GetTickCount64() - 150;
        state.shellExplorer.SetTestLocation(host, L"");
        EnsureTabBar(host);
        Require(!state.explorer, "taskbar reopen skipped the fresh location query");
        state.shellExplorer.SetTestLocation(host, home);
        state.shellExplorer.SetTestOperation(0, host, L"0" + saved, true);
        EnsureTabBar(host);
        Require(state.explorer == host && state.restoringHost && state.navigationTarget == saved &&
            IsWindowVisible(host) && MonitorFromWindow(host, MONITOR_DEFAULTTONULL),
            "visible Explorer did not begin restoring its saved folder");
        state.shellExplorer.SetTestLocation(host, saved);
        PollExplorer();
        RECT restored{}; GetWindowRect(host, &restored);
        Require(!state.restoringStartupHost && !state.restoringHost && state.navigationTarget.empty() &&
            restored.left != kHiddenWindowCoordinate && (IsZoomed(host) != FALSE) == maximized,
            "normal saved-folder arrival did not restore the saved window state");
        Require((GetWindowLongPtrW(host, GWL_EXSTYLE) & WS_EX_LAYERED) == 0,
            "startup restoration retained its temporary transparency");
    }
    {
        ReviewWindows windows; State state; g_state = &state;
        HWND host = windows.Add(cls.lpszClassName);
        state.hostEstablished = true; state.initialHostDiscovery = false;
        state.tabState.AddObservedLocation(L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{7B81BE6A-CE2B-4676-A29E-EB907A5126C5}");
        ShowWindow(host, SW_SHOWNOACTIVATE);
        state.shellExplorer.SetTestLocation(host, L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}");
        EnsureTabBar(host);
        Require(!state.explorer && state.replacementCandidate == host &&
            !state.restoringStartupHost && IsWindowVisible(host) &&
            MonitorFromWindow(host, MONITOR_DEFAULTTONULL) && !(GetWindowLongPtrW(host, GWL_EXSTYLE) & WS_EX_LAYERED),
            "external Control Panel reopen hid Explorer while classifying Home");
    }
    for (bool anotherApp : {false, true}) {
        ReviewWindows windows; State state; g_state = &state;
        state.hostEstablished = true; state.initialHostDiscovery = false;
        state.tabState.AddObservedLocation(L"C:\\Windows");
        RecordDesktopMouseDown(windows.Add(trayClass.lpszClassName));
        if (anotherApp)
            WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, windows.Add(), OBJID_WINDOW, CHILDID_SELF, 0, 0);
        HWND host = windows.Add(cls.lpszClassName);
        const std::wstring home = L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
        state.shellExplorer.SetTestLocation(host, home);
        EnsureTabBar(host);
        state.replacementCandidateStarted = GetTickCount64() - 500;
        EnsureTabBar(host);
        if (anotherApp) {
            state.shellExplorer.SetTestLocation(host, home);
            EnsureTabBar(host);
            Require(!state.explorer, "another application inherited the taskbar shortcut");
        }
        state.shellExplorer.SetTestLocation(host, L"C:\\Users");
        EnsureTabBar(host);
        Require(state.explorer == host && state.desktopLaunchNewTab && state.navigationTarget.empty(),
            "early restore overrode an explicit destination after temporary Home");
    }
    {
        ReviewWindows windows; State state; g_state = &state;
        HWND host = windows.Add(L"CabinetWClass");
        state.hostEstablished = true; state.initialHostDiscovery = false;
        state.tabState.AddObservedLocation(L"C:\\Windows");
        SetWindowLongPtrW(host, GWL_EXSTYLE, GetWindowLongPtrW(host, GWL_EXSTYLE) | WS_EX_LAYERED);
        Require(SetLayeredWindowAttributes(host, 0, 173, LWA_ALPHA), "existing alpha fixture");
        PrepareStartupPlacement(host);
        RestoreStartupPlacement();
        COLORREF key = 0; BYTE alpha = 0; DWORD flags = 0;
        Require(GetLayeredWindowAttributes(host, &key, &alpha, &flags) && alpha == 173 && flags == LWA_ALPHA,
            "startup restoration changed pre-existing transparency");
    }
}

void RunPollTimerStartupTests() {
    ReviewWindows windows;
    const HWND failedWindow = windows.Add();
    rejectPollTimer = true;
    const bool started = StartPollTimer(failedWindow);
    rejectPollTimer = false;
    Require(!started && !IsWindow(failedWindow), "poll timer failure left startup active");
    const HWND nextWindow = windows.Add();
    Require(StartPollTimer(nextWindow) && KillTimer(nextWindow, kPollTimer),
        "startup did not arm the poll timer on retry");
}

void RunWinEventRelayTests() {
    WinEventQueue queue;
    QueuedWinEvent item{};
    for (DWORD i = 0; i < 32; ++i) Require(queue.Push({i}), "initial event queue fill");
    for (DWORD i = 0; i < 16; ++i) Require(queue.Take(item) && item.event == i, "initial queue order");
    for (DWORD i = 32; i < 48; ++i) Require(queue.Push({i}), "wrapped event queue fill");
    {
        AllocationFailure fail;
        Require(!queue.Push({48}), "event queue growth ignored allocation failure");
    }
    Require(queue.Push({48}), "event queue growth retry");
    queue.UndoPush();
    for (DWORD i = 16; i < 48; ++i) Require(queue.Take(item) && item.event == i, "event lost across growth");
    Require(!queue.Take(item), "rolled back event was delivered");
    item.time = MAXDWORD - 2;
    item.received = (1ULL << 32) + 4;
    Require(item.receiptDelay() == 7, "WinEvent receipt delay across DWORD wrap");

    ReviewWindows windows;
    HWND target = windows.Add();
    HWND source = windows.Add();
    for (int cycle = 0; cycle < 3; ++cycle) {
        WinEventRelay relay;
        Require(relay.Start(target, WINEVENT_OUTOFCONTEXT), "event relay failed to start");
        const ULONGLONG sent = GetTickCount64();
        NotifyWinEvent(EVENT_OBJECT_LOCATIONCHANGE, source, OBJID_WINDOW, CHILDID_SELF);
        // Deliberately do not pump this UI thread. Reception must continue on
        // the independent receiver, not wait for the UI to become available.
        Sleep(300);
        MSG message{};
        bool found = false;
        while (PeekMessageW(&message, target, kWinEventMessage, kWinEventMessage, PM_REMOVE)) {
            Require(message.lParam == 0 && message.wParam == 0, "relay exposed payload in notification");
            QueuedWinEvent relayedEvent{};
            Require(relay.Take(relayedEvent), "missing queued event");
            if (relayedEvent.window == source && relayedEvent.event == EVENT_OBJECT_LOCATIONCHANGE) {
                Require(relayedEvent.received - sent < 250, "event receipt waited for the UI message loop");
                Require(relayedEvent.thread == GetCurrentThreadId() && relayedEvent.object == OBJID_WINDOW &&
                    relayedEvent.child == CHILDID_SELF, "relay changed event identity");
                found = true;
            }
        }
        Require(found, "relay did not queue a notification while the UI was unavailable");
        NotifyWinEvent(EVENT_OBJECT_LOCATIONCHANGE, source, OBJID_WINDOW, CHILDID_SELF);
        relay.Stop();
        QueuedWinEvent discarded{};
        Require(!relay.Take(discarded), "relay shutdown retained queued data");
        Require(!PeekMessageW(&message, target, kWinEventMessage, kWinEventMessage, PM_REMOVE),
            "relay shutdown retained an owned event payload");
        relay.Stop();
    }
}

void RunSlowHostLaunchTests() {
    WNDCLASSW cls{}; cls.lpfnWndProc = DefWindowProcW; cls.hInstance = GetModuleHandleW(nullptr); cls.lpszClassName = L"CabinetWClass";
    const ATOM registered = RegisterClassW(&cls);
    struct Unregister { ATOM atom; ~Unregister() { if (atom) UnregisterClassW(L"CabinetWClass", GetModuleHandleW(nullptr)); } } unregister{registered};
    const std::wstring root = L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}";
    const std::wstring power = L"::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\\::{025A5937-A6BE-4686-A844-36FE4BEC8B6D}";
    for (int kind : {0, 1, 2}) {
        ReviewWindows windows; State state; g_state = &state;
        state.explorer = windows.Add(L"CabinetWClass"); state.tabBar = windows.Add(); state.messageWindow = windows.Add();
        ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
        const std::wstring target = kind == 0 ? L"C:\\Windows" : kind == 1 ? root : power;
        const std::wstring initial = kind == 2 ? root : target;
        state.tabState.AddObservedLocation(target);
        state.restoringHost = true; Require(state.navigationTarget.Assign(target), "location fixture allocation");
        state.navigationStarted = GetTickCount64() - 15000;
        if (kind == 0) {
            state.controlPanelExplorer = state.explorer;
            Require(state.openingNormal.Assign(target), "location fixture allocation"); state.openingNormalStarted = state.navigationStarted;
        } else {
            state.normalExplorer = state.explorer;
            Require(state.openingControlPanel.Assign(initial), "location fixture allocation"); state.openingControlPanelStarted = state.navigationStarted;
            if (kind == 2) Require(state.controlPanelRestoreTarget.Assign(target), "location fixture allocation");
        }
        state.shellExplorer.SetTestLocation(state.explorer, kind == 0 ? root : L"C:\\Windows");
        if (kind != 0) {
            state.restoringStartupHost = state.explorer;
            GetWindowPlacement(state.explorer, &state.restoringStartupPlacement);
            state.restoringStartupPlacement.showCmd = SW_SHOWMAXIMIZED;
            state.restoringStartupStarted = state.navigationStarted;
            SetWindowPos(state.explorer, nullptr, kHiddenWindowCoordinate, kHiddenWindowCoordinate, 0, 0,
                SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
        }
        const int warnings = testWarnings;
        PollExplorer();
        if (kind != 0) {
            RECT parked{}; GetWindowRect(state.explorer, &parked);
            Require(state.restoringStartupHost == state.explorer && parked.left == kHiddenWindowCoordinate,
                "startup fallback revealed the temporary frame while its host launch was still pending");
        }
        Require(testWarnings == warnings && state.restoringHost && state.navigationTarget == target,
            "accepted host launch was cancelled by the ordinary five-second navigation deadline");
        HWND candidate = windows.Add(L"CabinetWClass");
        state.shellExplorer.SetTestLocation(state.explorer, kind == 0 ? root : L"C:\\Windows");
        if (kind == 0) {
            state.shellExplorer.SetTestLocation(candidate, initial);
            Require(TryAbsorbControlPanelExplorer(candidate), "late normal host was rejected");
        } else {
            // The hidden launch need not send another SHOW after Shell registration.
            WinEventProc(nullptr, EVENT_OBJECT_CREATE, candidate, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            state.shellExplorer.SetTestLocation(candidate, kind == 1 ? L"C:\\Windows" : L"");
            PollExplorer();
            HWND independent = windows.Add(cls.lpszClassName);
            ShowWindow(independent, SW_SHOWNOACTIVATE);
            WinEventProc(nullptr, EVENT_OBJECT_CREATE, independent, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            state.shellExplorer.SetTestLocation(independent, L"C:\\Users");
            PollExplorer();
            Require(state.explorer != independent && IsWindowVisible(independent) &&
                !state.openingControlPanel.empty(), "taskbar launch replaced the requested Control Panel");
            if (kind == 2) state.shellExplorer.SetTestOperation(0, candidate, L"1" + target, true);
            state.shellExplorer.SetTestLocation(candidate, initial);
            PollExplorer();
            Require(state.controlPanelExplorer == candidate && state.openingControlPanel.empty() &&
                IsWindowVisible(independent), "later taskbar CREATE lost the hidden Control Panel launch");
        }
        Require(GetTickCount64() - state.navigationStarted < 1000,
            "host startup consumed the destination navigation confirmation budget");
        state.shellExplorer.SetTestLocation(candidate, target);
        PollExplorer();
        Require(state.explorer == candidate && state.navigationTarget.empty() && !state.restoringHost &&
            testWarnings == warnings && state.tabState.Paths() == std::vector<std::wstring>{target},
            "late host did not commit the retained tab after arrival");
    }
    for (bool launching : {false, true}) {
        ReviewWindows windows; State state; g_state = &state;
        state.explorer = state.normalExplorer = windows.Add(); state.tabBar = windows.Add();
        state.messageWindow = windows.Add(); state.tabState.AddObservedLocation(root);
        state.restoringHost = true; Require(state.navigationTarget.Assign(root), "location fixture allocation");
        state.navigationStarted = GetTickCount64() - (launching ? 31000 : 6000);
        if (launching) { Require(state.openingControlPanel.Assign(root), "location fixture allocation"); state.openingControlPanelStarted = state.navigationStarted; }
        const int warnings = testWarnings;
        PollExplorer();
        Require(testWarnings == warnings + 1 && state.navigationTarget.empty() && state.openingControlPanel.empty() &&
            state.tabState.Paths() == std::vector<std::wstring>{root}, "expired navigation/launch was not cancelled while retaining its tab");
    }
}

void RunFolderFailureNotificationTests() {
    for (bool timeout : {false, true}) {
        ReviewWindows windows; State state; g_state = &state;
        state.explorer = windows.Add(); state.tabBar = windows.Add(); state.messageWindow = windows.Add();
        state.tabState.AddObservedLocation(L"C:\\Windows");
        native_tabbar::TabState proposed = state.tabState;
        proposed.AddObservedLocation(L"C:\\missing-first");
        Require(BeginTabChange(proposed), "folder failure fixture");
        SetQueuedFolders(state, {L"C:\\Windows\\System32", L"C:\\Windows\\Temp"});
        if (timeout) {
            state.pendingAvailability = false;
            Require(state.navigationTarget.Assign(L"C:\\missing-first"), "location fixture allocation");
            state.navigationStarted = GetTickCount64() - 6000;
        } else state.shellExplorer.SetTestOperation(3, state.explorer, L"C:\\missing-first", true, L"unknown");
        const int warnings = testWarnings;
        PollExplorer();
        PollFileJobs();
        Require(state.queuedFolders.empty() && state.tabState.Paths().size() == 1 && !state.pendingTabs,
            "folder failure changed cancellation or committed tabs");
        Require(testWarnings == warnings,
            "cancelled queued folders displayed an error");
        PollFileJobs();
        Require(testWarnings == warnings, "cancelled folders displayed a delayed error");
    }
}

void RunPositionCoalescingTests() {
    ReviewWindows windows; State state; g_state = &state;
    state.explorer = windows.Add(); state.tabBar = windows.Add(); state.messageWindow = windows.Add();
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.shellExplorer.SetTestTitle(L"C:\\Windows", L"Windows");
    ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
    MSG message{};
    for (int i = 0; i < 1000; ++i)
        WinEventProc(nullptr, EVENT_OBJECT_LOCATIONCHANGE, state.explorer, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    Require(state.positionUpdatePending, "position update not queued");
    Require(PeekMessageW(&message, state.messageWindow, kPositionExplorerMessage, kPositionExplorerMessage, PM_REMOVE), "position notification missing");
    Require(!PeekMessageW(&message, state.messageWindow, kPositionExplorerMessage, kPositionExplorerMessage, PM_REMOVE), "position events were not coalesced");
    SetWindowPos(state.explorer, nullptr, 300, 400, 900, 600, SWP_NOZORDER | SWP_NOACTIVATE);
    MessageProc(state.messageWindow, kPositionExplorerMessage, 0, 0);
    RECT bar{}, host{}, client{};
    GetWindowRect(state.tabBar, &bar); GetWindowRect(state.explorer, &host); GetClientRect(state.explorer, &client);
    Require(!state.positionUpdatePending && bar.bottom == host.top && bar.right - bar.left == client.right,
        "position notification did not use latest dimensions");
    // Pending notification follows the current host rather than retaining a stale HWND.
    WinEventProc(nullptr, EVENT_OBJECT_LOCATIONCHANGE, state.explorer, OBJID_WINDOW, CHILDID_SELF, 0, 0);
    HWND previous = state.explorer; state.explorer = windows.Add(); ShowWindow(state.explorer, SW_SHOWNOACTIVATE);
    DestroyWindow(previous);
    MessageProc(state.messageWindow, kPositionExplorerMessage, 0, 0);
    GetWindowRect(state.tabBar, &bar); GetWindowRect(state.explorer, &host);
    Require(bar.bottom == host.top, "coalesced update used stale host");
    state.messageWindow = nullptr;
    WinEventProc(nullptr, EVENT_OBJECT_LOCATIONCHANGE, state.explorer, OBJID_CLIENT, CHILDID_SELF, 0, 0);
    Require(!state.positionUpdatePending, "child event queued position work");
}

void RunMetadataWorkingSetTests() {
    ReviewWindows windows;
    native_tabbar::ShellExplorer shell;
    HWND notify = windows.Add(); const UINT ready = WM_APP + 145;
    shell.SetQueryNotification(notify, ready);
    for (int i = 0; i < 256; ++i) {
        const std::wstring key = L"seed-" + std::to_wstring(i);
        shell.SetTestTitle(key, key);
        shell.SetTestIconResource(key, key, GetTickCount64());
    }
    const ULONGLONG started = GetTickCount64();
    for (int pass = 0; pass < 4; ++pass) {
        for (int i = 0; i < 300; ++i) {
            const std::wstring key = L"seed-" + std::to_wstring(i);
            Require(shell.GetDisplayTitle(key, L"fallback") == (i < 256 ? key : L"fallback"), "warm title evicted by oversized working set");
            Require(shell.GetIconResource(key) == (i < 256 ? key : L""), "warm icon evicted by oversized working set");
        }
    }
    native_tabbar::SharedTextBuffer<wchar_t> icon;
    ULONGLONG completed = 0;
    const ULONGLONG timestamp = GetTickCount64() - 1000;
    shell.SetTestIconResource(L"seed-42", L"known", timestamp);
    shell.GetIconResource(L"seed-42", icon, &completed);
    Require(icon.View() == L"known" && completed == timestamp, "icon timestamp came from another entry");
    icon = {};
    shell.GetIconResource(L"overflow", icon, &completed);
    Require(!completed && icon.View().empty(), "metadata miss retained a previous timestamp");
    Require(shell.TestMetadataCount(false) == 256 && shell.TestMetadataCount(true) == 256, "metadata capacity changed");
    std::cout << "300 metadata entries x4 measured ms: " << GetTickCount64() - started << '\n';
    shell.SetTestIconResource(L"seed-0", L"old", GetTickCount64() - 31000);
    Require(shell.GetIconResource(L"folder").empty(), "expired eviction did not start async request");
    Require(WaitReviewMessage(notify, ready), "overflow metadata never admitted after expiry");
    Require(!shell.GetIconResource(L"folder").empty() && shell.TestMetadataCount(true) == 256,
        "expired metadata request did not complete within bound");
}

struct ExceptionDiagnosticEnvironment {
    struct Variable {
        const wchar_t* key; std::wstring value; bool present;
        explicit Variable(const wchar_t* name) : key(name) {
            const DWORD size = GetEnvironmentVariableW(key, nullptr, 0); present = size != 0;
            if (present) { value.resize(size); GetEnvironmentVariableW(key, value.data(), size); value.resize(size - 1); }
        }
        ~Variable() { SetEnvironmentVariableW(key, present ? value.c_str() : nullptr); }
    } enabled{L"NATIVE_TABBAR_DIAGNOSTICS"}, directory{L"NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY"};
    std::wstring root = native_tabbar::UserDataDirectory() + L"\\exception-diagnostics";
    ExceptionDiagnosticEnvironment() {
        CreateDirectoryW(native_tabbar::UserDataDirectory().c_str(), nullptr);
        Require(CreateDirectoryW(root.c_str(), nullptr) != FALSE, "exception diagnostic directory");
        SetEnvironmentVariableW(directory.key, root.c_str());
        SetEnvironmentVariableW(enabled.key, L"1");
    }
    ~ExceptionDiagnosticEnvironment() {
        DeleteFileW((root + L"\\NativeTabBar.operations.log").c_str());
        DeleteFileW((root + L"\\failure.log").c_str());
        DeleteFileW((root + L"\\NativeTabBar.cp-tabs.log").c_str());
        RemoveDirectoryW(root.c_str());
    }
    bool Contains(const char* label) const {
        std::ifstream input(root + L"\\NativeTabBar.operations.log", std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(input)), {});
        return text.find(label) != std::string::npos;
    }
};

namespace native_tabbar { bool TestShellTransport(); }
void ShellTransport() {
    // Leading argument whitespace forces the long command path without changing argv.
    const std::wstring padded = std::wstring(512, L' ') + L"test-echo";
    {
        AllocationFailure fail(1); // Allow the process lease, then fail the long launch buffers.
        Require(!native_tabbar::RunShellProcess(padded.c_str(), nullptr, {}).first &&
            allocationFailureCountdown == -1, "Shell launch buffer failure");
    }
    ExceptionDiagnosticEnvironment environment;
    Require(native_tabbar::TestShellTransport(), "large Shell response, timeout or handle cleanup failed");
    Require(environment.Contains("operation=test-stall code=1223\r\n") &&
        environment.Contains("operation=test-stall code=258\r\n"), "cancel and timeout diagnostics");
    const auto echoed = native_tabbar::RunShellProcess(padded.c_str(), nullptr, L"long");
    Require(echoed.first && echoed.second.size() == 4 * sizeof(wchar_t) &&
        !memcmp(echoed.second.data(), L"long", echoed.second.size()), "Shell launch truncated a long command");
}

void RunDiagnosticExceptionTests() {
    ExceptionDiagnosticEnvironment environment;
    bool escaped = false, written = true;
    for (int index : {0, 1}) {
        SetLastError(ERROR_ACCESS_DENIED);
        {
            AllocationFailure failure(index);
            try { written = native_tabbar::AppendDiagnosticLog(L"failure.log", L"record"); }
            catch (...) { escaped = true; }
        }
        Require(!escaped && !written, "diagnostic allocation exception escaped");
        Require(GetLastError() == ERROR_ACCESS_DENIED, "diagnostic exception changed caller error");
    }
    // This path is noexcept: a logging exception would terminate the test process.
    {
        AllocationFailure failure;
        native_tabbar::DiagnosticDuration duration(L"exception-duration");
        Sleep(110);
    }
    Require(native_tabbar::AppendDiagnosticLog(L"failure.log", L"retry"), "diagnostic retry failed");

    ReviewWindows windows;
    HWND source = windows.Add();
    HWND stale = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
    Require(stale && DestroyWindow(stale), "could not create stale notification target");
    WinEventRelay relay;
    Require(relay.Start(stale, WINEVENT_OUTOFCONTEXT), "could not start diagnostic relay");
    NotifyWinEvent(EVENT_OBJECT_LOCATIONCHANGE, source, OBJID_WINDOW, CHILDID_SELF);
    const ULONGLONG deadline = GetTickCount64() + 2000;
    const std::string expected = "win-event-post code=" + std::to_string(ERROR_INVALID_WINDOW_HANDLE);
    while (!environment.Contains(expected.c_str()) && GetTickCount64() < deadline) Sleep(10);
    Require(environment.Contains(expected.c_str()), "missing PostMessage error for destroyed relay target");
    QueuedWinEvent discarded{};
    Require(!relay.Take(discarded), "failed notification left a queued event");
}

void RunSettingsExceptionTests() {
    ExceptionDiagnosticEnvironment environment;
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.tabBar = windows.Add();
    state.settings.SetFontFamily(L"Segoe UI");
    Require(state.settings.Save(), "exception settings fixture");
    const double previous = state.settings.fontSize;
    const int warnings = testWarnings;
    const size_t beforeCopy = allocationCount;
    const native_tabbar::NativeSettings copy = state.settings;
    Require(copy.FontFamily() == state.settings.FontFamily() && allocationCount == beforeCopy,
        "copying settings allocated memory");
    bool escaped = false;
    {
        AllocationFailure failure;
        try { TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 120), 0); }
        catch (...) { escaped = true; }
    }
    Require(!escaped && state.settings.fontSize == previous && testWarnings == warnings + 1,
        "settings exception escaped or skipped rollback/notification");
    native_tabbar::NativeSettings loaded; loaded.Load();
    Require(loaded.fontSize == previous && loaded.FontFamily() == state.settings.FontFamily(),
        "settings exception changed persisted settings");
    Require(environment.Contains("settings-worker-start"), "settings submission failure was not logged");
    TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 120), 0);
    Require(state.settingsWrite.ready(5000), "wheel save timeout");
    PollSettingsWork();
    Require(state.settings.fontSize == previous + 1, "settings retry failed");
    for (const int limit : {8, 32}) {
        state.settings.fontSize = limit;
        const int outward = limit == 8 ? -WHEEL_DELTA : WHEEL_DELTA;
        TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, static_cast<WORD>(outward)), 0);
        Require(!state.settingsWrite.valid(), "wheel at font size limit started a save");
        TabBarProc(state.tabBar, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, static_cast<WORD>(-outward)), 0);
        Require(state.settingsWrite.ready(5000), "wheel away from font size limit did not save");
        PollSettingsWork();
        native_tabbar::NativeSettings persisted;
        Require(persisted.Load() && persisted.fontSize == limit - outward / WHEEL_DELTA,
            "wheel away from font size limit saved the wrong size");
    }
    auto candidate = state.settings;
    Require(candidate.SetFontFamily(L"Test & <font>"), "settings allocation fixture");
    for (int failure = 0; ; ++failure) {
        bool saved;
        {
            AllocationFailure inject(failure);
            saved = candidate.Save();
        }
        native_tabbar::NativeSettings actual;
        Require(actual.Load(), "reload after save attempt");
        if (saved) {
            Require(actual.FontFamily() == candidate.FontFamily(), "settings retry lost escaped characters");
            break;
        }
        Require(actual.FontFamily() == state.settings.FontFamily(), "allocation failure changed settings on disk");
    }
    for (int failure = 0; ; ++failure) {
        native_tabbar::NativeSettings actual;
        bool loadSucceeded;
        {
            AllocationFailure inject(failure);
            loadSucceeded = actual.Load();
        }
        if (loadSucceeded) {
            Require(actual.FontFamily() == candidate.FontFamily(), "settings load lost font");
            break;
        }
        Require(actual.FontFamily() == L"Segoe UI" && actual.fontSize == 11.5, "failed load partially applied settings");
    }
}

void RunStartupSettingsReadTests() {
    ReviewWindows windows;
    State state;
    g_state = &state;
    state.messageWindow = windows.Add();
    native_tabbar::NativeSettings saved;
    saved.fontSize = 23;
    Require(saved.Save(), "startup settings fixture");
    Require(StartSettingsLoad(state) == ERROR_SUCCESS && state.settingsLoad.ready(6000),
        "startup settings did not arrive");
    PollSettingsWork();
    Require(!state.settingsLoadFailed && state.settings.fontSize == 23, "saved startup font was lost");
    saved.bold = true;
    Require(saved.Save() && !state.settings.Save() && GetLastError() == ERROR_REVISION_MISMATCH,
        "startup settings lost their conflict baseline");

    ExceptionDiagnosticEnvironment::Variable stall(L"NATIVE_TABBAR_TEST_STALL_SETTINGS");
    Require(SetEnvironmentVariableW(stall.key, L"1") != FALSE, "stall settings fixture");
    const int warnings = testWarnings;
    const ULONGLONG started = GetTickCount64();
    Require(StartSettingsLoad(state) == ERROR_SUCCESS && state.settingsLoad.ready(6500),
        "stalled settings read exceeded the helper deadline");
    PollSettingsWork();
    Require(GetTickCount64() - started >= 3900 && state.settingsLoadFailed && !SettingsBusy() &&
        testWarnings == warnings + 1, "settings timeout accepted unread settings or did not warn");

    Require(StartSettingsLoad(state) == ERROR_SUCCESS && !state.settingsLoad.ready(200),
        "shutdown fixture was not pending");
    MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
    Require(state.settingsLoad.ready(2000), "shutdown waited for the settings timeout");
    MessageProc(state.messageWindow, WM_TIMER, kPollTimer, 0);
    MSG close{};
    Require(!SettingsBusy() && testWarnings == warnings + 1 &&
        PeekMessageW(&close, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE),
        "cancelled startup read warned or did not resume shutdown");
}

void RunSettingsComFailureTests() {
    HRESULT apartment = E_FAIL;
    State state;
    g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    const auto path = native_tabbar::UserDataFile(L"settings.xml");
    const auto readBytes = [&] {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    native_tabbar::NativeSettings existing;
    existing.Load();
    existing.bold = true;
    existing.fontSize = 19;
    Require(existing.Save(), "existing settings fixture");
    const auto before = readBytes();
    Require(!before.empty(), "missing settings XML");
    Require(state.settingsLoad.tryStart([&apartment]() noexcept -> std::optional<native_tabbar::NativeSettings> {
        apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(apartment)) return std::nullopt;
        auto result = ParseStartupSettings({});
        CoUninitialize();
        return result;
    }) == ERROR_SUCCESS && state.settingsLoad.ready(5000), "settings worker timeout");
    Require(SUCCEEDED(apartment), "MTA fixture");
    const int warnings = testWarnings;
    PollSettingsWork();
    Require(state.settingsLoadFailed && testWarnings == warnings + 1 && !SettingsBusy(),
        "unavailable settings were accepted or shutdown stayed busy");
    TabBarProc(nullptr, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 120), 0);
    Require(!state.settingsWrite.valid() && readBytes() == before,
        "wheel edit changed settings after COM initialization failure");

    native_tabbar::SharedTextBuffer<char> xml;
    Require(xml.Assign(before), "settings XML fixture");
    Require(state.settingsLoad.tryStart([xml]() noexcept {
        AllocationFailure failure(0); // Fail XML parsing after the input bytes have been read.
        return ParseStartupSettings(xml);
    }) == ERROR_SUCCESS && state.settingsLoad.ready(5000), "settings read failure fixture");
    PollSettingsWork();
    Require(state.settingsLoadFailed && testWarnings == warnings + 2, "startup accepted unread settings");
    TabBarProc(nullptr, WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, 120), 0);
    Require(!state.settingsWrite.valid() && readBytes() == before, "wheel edit replaced unread XML");
}

void RunStartupExceptionTests() {
    ExceptionDiagnosticEnvironment environment;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.menuOpen = true; // Stop after consuming restoration; do not discover real Explorer windows.
    state.tabState.ImportRestoreState({});
    native_tabbar::ResultPublisher<native_tabbar::SharedTextBuffer<wchar_t>> startup;
    state.startupState = OpenTestResult(startup);
    startup.fail();
    PollExplorer();
    Require(!state.startupState.valid() && state.tabState.IsSaveBlocked(), "restore exception removed save protection");
    Require(environment.Contains("startup-restore-failed"), "restore exception was not logged");
    Require(!environment.Contains("private startup detail"), "restore exception exposed input details");
}

static void CheckWideFormat(const wchar_t* format, ...) {
    for (size_t capacity = 1; capacity <= 128; ++capacity) {
        wchar_t expected[129]{}, actual[129]{};
        actual[capacity] = L'!';
        va_list args;
        va_start(args, format);
        const int length = _vsnwprintf_s(expected, capacity, _TRUNCATE, format, args);
        va_end(args);
        va_start(args, format);
        const bool fits = native_tabbar::FormatWideV(actual, capacity, format, args);
        va_end(args);
        Require(fits == (length >= 0) && wcscmp(actual, expected) == 0 && actual[capacity] == L'!',
            "wide formatting or truncation differs");
    }
}

void RunNativeMemoryTests() {
    // Call the linked implementation even when the optimizer recognizes memmove.
    void* (__cdecl *volatile moveBytes)(void*, const void*, size_t) = &memmove;
    for (size_t count = 0; count <= 16; ++count) {
        for (size_t from = 0; from + count <= 16; ++from) {
            for (size_t to = 0; to + count <= 16; ++to) {
                BYTE bytes[16];
                for (size_t i = 0; i < 16; ++i) bytes[i] = static_cast<BYTE>(i);
                Require(moveBytes(bytes + to, bytes + from, count) == bytes + to, "memmove return value");
                for (size_t i = 0; i < 16; ++i)
                    Require(bytes[i] == (i >= to && i < to + count ? from + (i - to) : i), "memmove overlap or bounds");
            }
        }
    }

    TitleText text;
    TitleList list;
    Require(text.Assign(L"alpha") && list.Allocate(1), "shared storage fixture");
    list[0] = text;
    for (int index : {0, 1}) {
        AllocationFailure fail(index);
        native_tabbar::UserDataWriteLock lock(L"unused");
        Require(!lock && GetLastError() == ERROR_OUTOFMEMORY, "failed lock path allocation continued");
    }
    CheckedList<TitleText> nodes;
    Require(nodes.push_back(text) != nodes.end(), "list allocation fixture");
    {
        AllocationFailure fail;
        Require(nodes.push_back(text) == nodes.end() && nodes.size() == 1 &&
            nodes.front().View() == L"alpha", "failed insertion modified list");
    }
    native_tabbar::BackgroundWorker worker;
    {
        AllocationFailure fail(1);
        Require(worker.tryStart([text]() noexcept {}) == ERROR_OUTOFMEMORY &&
            !worker.valid(), "callback allocation failure started worker");
    }
    {
        State state;
        g_state = &state;
        struct ClearState { ~ClearState() { g_state = nullptr; } } clear;
        AllocationFailure fail(1);
        Require(!StartTabSave(state.tabState, true) && !state.tabSave.valid(),
            "failed dedicated save published a task");
    }
    wchar_t digits[33];
    Require(native_tabbar::FormatWide(digits, L"%032llu", ULLONG_MAX) &&
        !wcscmp(digits, L"00000000000018446744073709551615") &&
        !native_tabbar::FormatWide(digits, L"%033u", 1u) && !digits[0], "numeric width boundary");
    const TitleList retained = list;
    for (int failure : {0, 1}) {
        bool assigned, allocated;
        {
            AllocationFailure fail(failure);
            assigned = text.AssignParts({text.View(), L"-beta"});
        }
        {
            AllocationFailure fail(failure);
            allocated = list.Allocate(2);
        }
        Require(!assigned && !allocated && text.View() == L"alpha" &&
            list.size() == 1 && list[0].View() == L"alpha", "allocation failure replaced shared storage");
    }
    Require(!text.Allocate(SIZE_MAX) && !list.Allocate(SIZE_MAX) &&
        text.AssignParts({text.View(), L"-beta"}) && text.View() == L"alpha-beta" &&
        text.c_str()[text.View().size()] == 0 && list.Allocate(2) &&
        retained[0].View() == L"alpha", "overflow, aliasing or retained owner");
}

void RunDiagnosticPrivacyTests() {
    CheckWideFormat(L"%04u-%02u-%02u %02u:%02u:%02u.%03u pid=%lu tick=%llu %s\r\n",
        2026u, 1u, 2u, 3u, 4u, 5u, 6u, 123ul, ULLONG_MAX, L"資料");
    CheckWideFormat(L"%d %ld %lld %llu %p %p %s %%", INT_MIN, LONG_MIN, LLONG_MIN, 0ull,
        static_cast<void*>(nullptr), reinterpret_cast<void*>(UINTPTR_MAX), static_cast<const wchar_t*>(nullptr));
    CheckWideFormat(L"%08lX%04X%04X.tmp.lnk %llx %llx", 0xab01ul, 5u, 0xffffu, ULLONG_MAX, 0ull);
    struct Environment {
        const wchar_t* key; std::wstring value; bool present;
        explicit Environment(const wchar_t* name) : key(name) {
            const DWORD size = GetEnvironmentVariableW(key, nullptr, 0); present = size != 0;
            if (present) { value.resize(size); GetEnvironmentVariableW(key, value.data(), size); value.resize(size - 1); }
        }
        ~Environment() { SetEnvironmentVariableW(key, present ? value.c_str() : nullptr); }
    } enabled(L"NATIVE_TABBAR_DIAGNOSTICS"), paths(L"NATIVE_TABBAR_DIAGNOSTIC_PATHS"), directory(L"NATIVE_TABBAR_DIAGNOSTIC_DIRECTORY");
    SetEnvironmentVariableW(directory.key, L"C:\\DiagnosticSession");
    wchar_t logPath[32768]; size_t logPathLength = 0;
    Require(native_tabbar::DiagnosticLogPath(L"test.log", logPath, logPathLength) && std::wstring_view(logPath, logPathLength) == L"C:\\DiagnosticSession\\test.log", "diagnostic session directory ignored");
    SetLastError(ERROR_ACCESS_DENIED);
    { native_tabbar::DiagnosticErrorGuard guard; SetLastError(ERROR_SUCCESS); }
    Require(GetLastError() == ERROR_ACCESS_DENIED, "diagnostics changed caller error");
    const std::wstring secret = L"C:\\Users\\private\\document";
    SetEnvironmentVariableW(enabled.key, L"1"); SetEnvironmentVariableW(paths.key, nullptr);
    Require(wcscmp(native_tabbar::DiagnosticLocation(secret), L"(redacted)") == 0, "default diagnostics expose paths");
    SetEnvironmentVariableW(paths.key, L"1");
    Require(native_tabbar::DiagnosticLocation(secret) == secret, "explicit path diagnostics unavailable");
    SetEnvironmentVariableW(enabled.key, nullptr);
    Require(wcscmp(native_tabbar::DiagnosticLocation(secret), L"(redacted)") == 0, "path opt-in bypasses diagnostic enablement");
    const std::wstring root = native_tabbar::UserDataDirectory() + L"\\diagnostic-rotation";
    CreateDirectoryW(native_tabbar::UserDataDirectory().c_str(), nullptr);
    Require(CreateDirectoryW(root.c_str(), nullptr) != FALSE, "diagnostic test directory");
    struct Cleanup {
        std::wstring root;
        ~Cleanup() {
            for (const wchar_t* name : {L"rotation.log", L"parallel.log"}) {
                const std::wstring path = root + L"\\" + name;
                DeleteFileW(path.c_str());
                for (int generation = 1; generation <= 3; ++generation)
                    DeleteFileW((path + L"." + std::to_wstring(generation)).c_str());
            }
            RemoveDirectoryW(root.c_str());
        }
    } cleanup{root};
    SetEnvironmentVariableW(directory.key, root.c_str());
    Require(!native_tabbar::AppendDiagnosticLog(L"rotation.log", L"disabled"), "disabled logging wrote data");
    SetEnvironmentVariableW(enabled.key, L"1");
    for (int generation = 0; generation < 5; ++generation) {
        const std::wstring block(1024 * 1024, static_cast<wchar_t>(L'A' + generation));
        SetLastError(ERROR_ACCESS_DENIED);
        Require(native_tabbar::AppendDiagnosticLog(L"rotation.log", block.c_str()), "diagnostic rotation write failed");
        Require(GetLastError() == ERROR_ACCESS_DENIED, "log write changed caller error");
    }
    for (int generation = 0; generation <= 3; ++generation) {
        const std::wstring path = root + L"\\rotation.log" +
            (generation ? L"." + std::to_wstring(generation) : L"");
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER length{}; char first = 0; DWORD read = 0;
        const bool ok = file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &length) &&
            ReadFile(file, &first, 1, &read, nullptr);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        Require(ok && length.QuadPart == 1024 * 1024 && read == 1 && first == 'E' - generation,
            "diagnostic generation order or byte limit changed");
    }
    Require(GetFileAttributesW((root + L"\\rotation.log.4").c_str()) == INVALID_FILE_ATTRIBUTES,
        "diagnostic generations exceeded retention limit");
    // A busy writer must not block the UI: a 50 ms timeout deliberately drops a line.
    {
        HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\NativeTabBar.DiagnosticLogWriter");
        Require(mutex != nullptr, "diagnostic contention mutex");
        const DWORD waited = WaitForSingleObject(mutex, 5000);
        struct Lock {
            HANDLE handle; bool acquired;
            ~Lock() { if (acquired) ReleaseMutex(handle); CloseHandle(handle); }
        } lock{mutex, waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED};
        Require(lock.acquired, "diagnostic contention setup");
        auto blocked = std::async(std::launch::async, []() {
            SetLastError(ERROR_ACCESS_DENIED);
            const bool written = native_tabbar::AppendDiagnosticLog(L"parallel.log", L"record\r\n");
            return !written && native_tabbar::diagnosticWaitResultForTest == WAIT_TIMEOUT &&
                GetLastError() == ERROR_ACCESS_DENIED;
        });
        Require(blocked.get(), "busy diagnostic writer did not drop the line on timeout");
        Require(GetFileAttributesW((root + L"\\parallel.log").c_str()) == INVALID_FILE_ATTRIBUTES,
            "timed-out diagnostic write created a file");
    }
    Require(native_tabbar::AppendDiagnosticLog(L"parallel.log", L"record\r\n"),
        "diagnostic writer did not recover after contention");
    size_t writtenLines = 1;
    std::vector<std::future<size_t>> writers;
    for (int writer = 0; writer < 4; ++writer) {
        writers.push_back(std::async(std::launch::async, []() {
            size_t written = 0;
            for (int line = 0; line < 64; ++line) {
                if (native_tabbar::AppendDiagnosticLog(L"parallel.log", L"record\r\n")) ++written;
                else Require(native_tabbar::diagnosticWaitResultForTest == WAIT_TIMEOUT,
                    "concurrent log writer failed without a timeout");
            }
            return written;
        }));
    }
    for (auto& writer : writers) writtenLines += writer.get();
    Require(writtenLines > 1, "no concurrent diagnostic write succeeded");
    HANDLE parallel = CreateFileW((root + L"\\parallel.log").c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER length{};
    const bool sizeKnown = parallel != INVALID_HANDLE_VALUE && GetFileSizeEx(parallel, &length);
    if (parallel != INVALID_HANDLE_VALUE) CloseHandle(parallel);
    Require(sizeKnown && length.QuadPart == static_cast<LONGLONG>(writtenLines * 8), "concurrent logging lost records");
    std::ifstream contents(root + L"\\parallel.log", std::ios::binary);
    const std::string actual((std::istreambuf_iterator<char>(contents)), {});
    std::string expected;
    for (size_t line = 0; line < writtenLines; ++line) expected += "record\r\n";
    Require(actual == expected, "concurrent logging corrupted records");
}

void RunExtendedDropEffectTests() {
    for (const wchar_t* destination : {LR"(C:\to)", LR"(\\?\c:\to)"}) {
        Require(DefaultDropEffect({LR"(c:\one)", LR"(\\?\C:\two)"}, destination) == DROPEFFECT_MOVE,
            "same extended drive defaulted to copy");
        Require(DefaultDropEffect({LR"(\\?\C:\one)", LR"(D:\two)"}, destination) == DROPEFFECT_COPY,
            "mixed drives defaulted to move");
    }
    Require(DefaultDropEffect({LR"(\\server\share\one)"}, LR"(\\server\share\two)") == DROPEFFECT_COPY,
        "UNC default changed");
}

void RunStartupUnregisterTests() {
    auto unregister = [](const std::wstring& command, unsigned expectedDeletes, LSTATUS queryStatus = ERROR_SUCCESS) {
        startupQueryStatus = queryStatus;
        startupTestCommand = command;
        startupDeleteCalls = 0;
        const bool ok = UpdateStartupRegistration(false);
        startupTestKey = nullptr;
        startupQueryStatus = ERROR_SUCCESS;
        Require(ok == (queryStatus != ERROR_ACCESS_DENIED) && startupDeleteCalls == expectedDeletes,
            "unexpected startup unregister result or deletion");
    };
    unregister(L"", 0, ERROR_FILE_NOT_FOUND);
    unregister(L"", 0, ERROR_ACCESS_DENIED);
    unregister(L"", 0);
    unregister(L"\"unterminated", 0);
    unregister(L"\"C:\\other.exe\"x", 0);
    unregister(L"C:\\" + std::wstring(1100, L'a'), 0);
    unregister(L"C:\\" + std::wstring(4096, L'a'), 0);
    unregister(L"\"C:\\Other\\NativeTabBar.exe\" --background", 0);
    TitleText modulePath;
    Require(ModulePath(modulePath), "module path unavailable");
    unregister(L"\"" + std::wstring(modulePath.View()) + L"\" --background", 1);
}


// Only the private child process installs this ShellExecute stall.
int RunLaunchExitChild(const wchar_t* mode) {
    if (FAILED(OleInitialize(nullptr))) return 2;
    struct Apartment { ~Apartment() { OleUninitialize(); } } apartment;
    State state;
    g_state = &state;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (!RegisterClasses(instance)) return 3;
    state.messageWindow = CreateWindowExW(0, kClassName, L"launch exit test", 0,
        0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
    if (!state.messageWindow) return 4;
    auto& tabs = state.tabState;
    if (!tabs.AddObservedLocation(L"C:\\Windows") || !tabs.Save() ||
        !tabs.AddObservedLocation(L"C:\\Windows\\System32") || !tabs.AddObservedLocation(L"C:\\") ||
        !tabs.RemoveAt(2) || tabs.ActiveIndex() != 1) return 5;
    tabs.MarkSavePending();
    stalledLaunchCloseWindow = state.messageWindow;
    if (!wcscmp(mode, L"detach") || !wcscmp(mode, L"menu")) {
        const bool detach = !wcscmp(mode, L"detach");
        if (!OpenIndependentExplorer(nullptr, tabs.Paths()[1], detach)) return 6;
        if (detach) {
            state.detachedSourceIndex = 1;
            state.detachedSourcePaths = tabs.Paths();
        }
    } else {
        state.pendingTabs.reset(new native_tabbar::TabState(tabs));
        state.pendingTabs->SetActiveIndex(0);
        const bool control = !wcscmp(mode, L"control");
        TitleText path;
        if (!path.Assign(control ? L"shell:ControlPanelFolder" : L"C:\\Windows") ||
            !StartHostLaunch(std::move(path), control)) return 7;
    }
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return IsWindow(state.messageWindow) ? 8 : 0;
}

void RunLaunchExitTests() {
    TabStateFileBackup backup;
    TitleText module;
    Require(ModulePath(module), "launch exit test module");
    for (const wchar_t* mode : {L"detach", L"control", L"normal", L"menu"}) {
        std::wstring command = L"\"" + std::wstring(module.View()) + L"\" --test-launch-exit " + mode;
        STARTUPINFOW startup{sizeof(startup)};
        PROCESS_INFORMATION process{};
        Require(CreateProcessW(module.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &process) != FALSE, "start launch exit child");
        CloseHandle(process.hThread);
        const ULONGLONG started = GetTickCount64();
        DWORD waited = WaitForSingleObject(process.hProcess, 5000);
        DWORD code = 0;
        if (waited != WAIT_OBJECT_0) {
            TerminateProcess(process.hProcess, 9);
            WaitForSingleObject(process.hProcess, 3000);
        }
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hProcess);
        std::wcout << L"Launch exit " << mode << L": process ms=" << GetTickCount64()-started
            << L" wait=" << waited << L" exit=" << code << L'\n';
        Require(waited == WAIT_OBJECT_0 && code == 0, "process waited for stalled Explorer launch");
        native_tabbar::TabState saved;
        Require(saved.Load() && saved.Paths() == std::vector<std::wstring>{L"C:\\Windows", L"C:\\Windows\\System32"} &&
            saved.ActiveIndex() == 1 && saved.ClosedPaths() == std::vector<std::wstring>{L"C:\\"},
            "shutdown failed to persist confirmed tabs, selection or history");
    }
}

void RunSingleInstanceExitTests() {
    GUID id{};
    wchar_t name[40]{};
    Require(SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, name, ARRAYSIZE(name)), "instance fixture name");
    HANDLE existing = CreateMutexW(nullptr, FALSE, name);
    Require(existing != nullptr, "instance fixture mutex");
    const int duplicate = RunSingleInstance(GetModuleHandleW(nullptr), name);
    CloseHandle(existing);
    Require(duplicate == 0, "duplicate instance exit status");

    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, name);
    Require(event != nullptr, "instance fixture event");
    const int failed = RunSingleInstance(GetModuleHandleW(nullptr), name);
    CloseHandle(event);
    Require(failed != 0, "mutex creation failure reported success");
}

static DWORD saveUiThread;
static std::atomic<bool> replacedOnUi;
static std::atomic<int> replacements;
static bool ObserveTabReplacement(const wchar_t* source, const wchar_t* destination, DWORD flags) {
    ++replacements;
    if (GetCurrentThreadId() == saveUiThread) replacedOnUi = true;
    return MoveFileExW(source, destination, flags) != FALSE;
}

void RunBackgroundTabSaveTests() {
    using namespace native_tabbar;
    ReviewWindows windows;
    TabStateFileBackup backup;
    State state;
    g_state = &state;
    struct Reset {
        ~Reset() {
            if (g_state->tabSaveWorker.valid()) g_state->tabSaveWorker.wait();
            TabState::SetTestReplaceFile(nullptr);
            submitWorkerCallback = ::TrySubmitThreadpoolCallback;
            g_state = nullptr;
        }
    } reset;
    auto& tabs = state.tabState;
    tabs.BlockSaving();
    const int warnings = testWarnings;
    Require(SaveTabs() && state.tabSave.ready(10000), "blocked save fixture");
    PollTabSave();
    Require(tabs.IsSaveBlocked() && testWarnings == warnings + 1 &&
        lastTestWarning.find(UiText(L"エクスポート", L"Export")) != std::wstring::npos &&
        lastTestWarning.find(UiText(L"再試行", L"retried")) == std::wstring::npos,
        "blocked save promised a retry or omitted recovery guidance");
    Require(!SaveTabsNow() && testWarnings == warnings + 1, "repeated blocked save warning");
    TabState imported;
    Require(imported.AddObservedLocation(L"shell:MyComputerFolder") &&
        ApplyImportedTabList(imported) && tabs.IsSaveBlocked() && state.tabSave.ready(10000),
        "import did not queue recovery while keeping protection");
    PollTabSave();
    TabState reopened;
    Require(!tabs.IsSaveBlocked() && !tabs.NeedsSave() && !state.saveWarningShown &&
        reopened.Load() && reopened.Paths() == imported.Paths(), "import did not resume saving");
    tabs = TabState{};
    state.saveWarningShown = false;
    Require(tabs.AddObservedLocation(L"C:\\Windows") && tabs.Save(), "save worker baseline");
    saveUiThread = GetCurrentThreadId();
    replacedOnUi = false;
    replacements = 0;
    TabState::SetTestReplaceFile(ObserveTabReplacement);
    Require(SaveTabs() && state.tabSave.ready(10000), "small save did not use worker");
    PollTabSave();
    Require(!replacedOnUi && replacements == 3 && !tabs.NeedsSave(), "small save ran on UI or failed to commit");
    TabState::SetTestReplaceFile(nullptr);
    // The first save must drop the old batch to fit the restore transport.
    // Shrinking the open path before collecting it must not revive that batch.
    const std::wstring huge = L"shell:" + std::wstring(2100000, L'A');
    Require(tabs.AddObservedLocation(huge) && tabs.RemoveAt(tabs.ActiveIndex()) &&
        tabs.UpdateObservedLocation(huge) && SaveTabs(), "overlapping trim fixture");
    Require(tabs.UpdateObservedLocation(L"C:\\") && tabs.AddObservedLocation(L"C:\\Windows") &&
        tabs.RemoveAt(tabs.ActiveIndex()) && SaveTabs(), "newer history while trimming");
    Require(state.tabSave.ready(15000), "overlapping trim timeout");
    PollTabSave();
    FlushTabSaves();
    Require(!tabs.NeedsSave() && tabs.ClosedPaths().size() == 1 &&
        tabs.ClosedPaths().front() == L"C:\\Windows", "superseded save revived trimmed history or lost new batch");

    // Reopening the submitted batch and closing a different location must not
    // recycle a group number that the outstanding save is about to remove.
    Require(tabs.AddObservedLocation(huge) && tabs.RemoveAt(tabs.ActiveIndex()) &&
        tabs.UpdateObservedLocation(huge) && SaveTabs(), "reopen during trim fixture");
    Require(tabs.ReopenClosed(1) && tabs.UpdateObservedLocation(L"C:\\Windows\\System32") &&
        tabs.RemoveAt(tabs.ActiveIndex()) && tabs.UpdateObservedLocation(L"C:\\Windows") && SaveTabs(),
        "reclose while trimming");
    FlushTabSaves();
    Require(!tabs.NeedsSave() && tabs.ClosedPaths().size() == 1 &&
        tabs.ClosedPaths().front() == L"C:\\Windows\\System32", "trim dropped a newly closed batch");

    const std::wstring path = L"C:\\" + std::wstring(1000, L'あ');
    for (int i = 0; i < 250; ++i) Require(tabs.AddObservedLocation(path), "save worker fixture");
    Require(tabs.RemoveRange(1, 251), "save worker history");
    saveUiThread = GetCurrentThreadId();
    replacements = 0;
    replacedOnUi = false;
    TabState::SetTestReplaceFile(ObserveTabReplacement);
    Require(SaveTabs() && !replacedOnUi, "large save replaced files on the UI thread");
    Require(state.tabSave.valid() && tabs.NeedsSave(), "queued save marked committed");
    Require(tabs.AddObservedLocation(L"C:\\") && SaveTabs() &&
        tabs.UpdateObservedLocation(L"C:\\Windows\\System32") && SaveTabs(), "queue newer changes");
    Require(state.tabSave.ready(10000), "initial save timeout");
    PollTabSave();
    Require(tabs.NeedsSave() && state.tabSave.valid() && tabs.Paths().back() == L"C:\\Windows\\System32",
        "older completion overwrote new state");
    Require(state.tabSave.ready(10000), "latest save timeout");
    state.pendingTabs.reset(new TabState(tabs));
    PollTabSave();
    Require(state.tabSave.valid() && !SaveTabs(), "pending proposal published");
    state.pendingTabs.reset();
    PollTabSave();
    Require(!tabs.NeedsSave() && !state.tabSave.valid() && !replacedOnUi && replacements == 6,
        "coalesced commits lost, duplicated or ran on UI");
    TabState::SetTestReplaceFile(nullptr);
    TabState restored;
    Require(restored.Load() && restored.Paths() == tabs.Paths() && restored.ActiveIndex() == tabs.ActiveIndex(),
        "latest selection not persisted");

    // Hold the result until WM_CLOSE returns. The window must survive until the
    // confirmed save completes, even when a new navigation is still pending.
    state.messageWindow = windows.Add();
    ResultPublisher<State::TabSave> pendingSave;
    Require(pendingSave.open(state.tabSave) == ERROR_SUCCESS, "pending save fixture");
    state.pendingTabs.reset(new TabState(tabs));
    Require(state.pendingTabs->DuplicateAt(0), "pending shutdown proposal");
    MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
    Require(IsWindow(state.messageWindow) && state.tabSave.valid() && !state.pendingTabs,
        "shutdown destroyed the window before collecting the confirmed save");
    pendingSave.publish({std::make_unique<TabState>(tabs), true, ERROR_SUCCESS});
    MessageProc(state.messageWindow, kTabSaveMessage, 0, 0);
    MSG resume{};
    Require(!state.tabSave.valid() && PeekMessageW(&resume, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE) &&
        restored.Load() && restored.Paths() == tabs.Paths(), "shutdown lost completion or published pending tabs");
    state.closeAfterFileJobs = false;

    Require(tabs.SetActiveIndex(0) && SaveTabs() && tabs.RemoveAt(1) && SaveTabs(), "shutdown queue");
    Require(state.tabSave.ready(10000), "shutdown first result");
    MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
    Require(state.closeAfterFileJobs && IsWindow(state.messageWindow) && state.tabSave.ready(10000),
        "shutdown did not defer for queued save");
    MessageProc(state.messageWindow, kTabSaveMessage, 0, 0);
    MSG close{};
    Require(PeekMessageW(&close, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE,
        "save completion did not resume shutdown");
    state.closeAfterFileJobs = false;
    state.messageWindow = nullptr;
    FlushTabSaves();
    Require(!tabs.NeedsSave() && !state.tabSave.valid() && restored.Load() && restored.Paths() == tabs.Paths(),
        "shutdown lost latest state");

    {
        UserDataWriteLock lock(UserDataFile(L"tabs.txt"));
        Require(lock && SaveTabs() && state.tabSave.ready(10000), "failed save fixture");
        PollTabSave();
        Require(tabs.NeedsSave() && !tabs.IsSaveBlocked() && state.saveWarningShown, "retry lost");
    }
    FlushTabSaves();
    Require(!tabs.NeedsSave() && !state.saveWarningShown, "shutdown did not retry failure");
    submitWorkerCallback = [](PTP_SIMPLE_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON) -> BOOL {
        SetLastError(ERROR_OUTOFMEMORY); return FALSE;
    };
    Require(!SaveTabs() && !state.tabSave.valid() && tabs.NeedsSave(), "worker start failure lost pending save");
    // A blocked UI cannot answer this worker until the file replacement returns.
    static HWND sessionProbe;
    sessionProbe = windows.Add();
    replacements = 0;
    replacedOnUi = false;
    TabState::SetTestReplaceFile([](const wchar_t* source, const wchar_t* destination, DWORD flags) {
        DWORD_PTR reply = 0;
        if (!SendMessageTimeoutW(sessionProbe, WM_NULL, 0, 0, SMTO_BLOCK, 1000, &reply)) return false;
        return ObserveTabReplacement(source, destination, flags);
    });
    Require(tabs.AddObservedLocation(L"C:\\Windows"), "session fallback edit");
    state.pendingTabs.reset(new TabState(tabs));
    Require(state.pendingTabs->AddObservedLocation(L"C:\\"), "session fallback proposal");
    MessageProc(nullptr, WM_ENDSESSION, TRUE, 0);
    state.pendingTabs.reset();
    TabState::SetTestReplaceFile(nullptr);
    Require(!replacedOnUi && replacements == 3 && !tabs.NeedsSave() &&
        restored.Load() && restored.Paths() == tabs.Paths(), "session fallback stalled UI or lost confirmed tabs");
    // A fallback write can outlive the stack frame that started it.
    Require(tabs.AddObservedLocation(L"C:\\Users"), "delayed fallback edit");
    tabs.MarkSavePending();
    replacements = 0;
    TabState::SetTestReplaceFile([](const wchar_t* source, const wchar_t* destination, DWORD flags) {
        if (!replacements) Sleep(500);
        return ObserveTabReplacement(source, destination, flags);
    });
    FlushTabSaves(GetTickCount64() + 100);
    const bool stillSaving = state.tabSave.valid() && !state.tabSave.ready() && tabs.NeedsSave();
    Require(state.tabSave.ready(10000), "delayed fallback result missing");
    TabState::SetTestReplaceFile(nullptr);
    FinishTabSave(false, false);
    Require(stillSaving && !replacedOnUi && replacements == 3 && !tabs.NeedsSave() &&
        restored.Load() && restored.Paths() == tabs.Paths(), "timed-out fallback lost the confirmed snapshot");
    submitWorkerCallback = ::TrySubmitThreadpoolCallback;

    Require(tabs.AddObservedLocation(L"C:\\") && SaveTabs() &&
        tabs.UpdateObservedLocation(L"C:\\Windows\\System32") && SaveTabs(), "session end queue");
    state.pendingTabs.reset(new TabState(tabs));
    Require(state.pendingTabs->AddObservedLocation(L"C:\\"), "session end proposal");
    MessageProc(nullptr, WM_ENDSESSION, TRUE, 0);
    Require(!state.tabSave.valid() && !tabs.NeedsSave() && restored.Load() && restored.Paths() == tabs.Paths(),
        "session end lost confirmed state or published pending navigation");
    state.pendingTabs.reset();
    TabState other = tabs;
    Require(other.AddObservedLocation(L"C:\\") && other.Save(), "competing commit");
    Require(SaveTabs() && SaveTabs() && state.tabSave.ready(10000), "stale writer");
    PollTabSave();
    FlushTabSaves();
    Require(tabs.IsSaveBlocked() && tabs.NeedsSave() && !state.tabSave.valid() &&
        restored.Load() && restored.Paths() == other.Paths(), "conflict overwritten by queued or final save");
}

void RunSaveCostMeasurementTests() {
    Require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "save measurement COM initialization");
    struct ComCleanup { ~ComCleanup() { CoUninitialize(); } } comCleanup;
    TabStateFileBackup backup;
    for (int count : {10, 255}) {
        native_tabbar::TabState tabs;
        for (int i = 0; i < count; ++i) tabs.AddObservedLocation(L"shell:MyComputerFolder");
        const std::wstring expected = tabs.ExportRestoreState();
        const ULONGLONG started = GetTickCount64();
        Require(tabs.Save() && !tabs.NeedsSave(), "measured save failed");
        std::cout << "Save " << count << " tabs measured ms: " << GetTickCount64() - started << '\n';
        native_tabbar::TabState restored;
        Require(restored.Load() && restored.ExportRestoreState() == expected, "measured save changed persisted state");
    }

    // 50 batches fit the UTF-16 transport, but only the newest 41 fit after protection.
    native_tabbar::TabState large;
    Require(large.AddObservedLocation(L"C:\\Windows") && large.Save(), "large history baseline");
    const std::wstring path = L"C:\\" + std::wstring(10000, L'\x3042');
    for (int batch = 0; batch < 50; ++batch) {
        for (int item = 0; item < 5; ++item) Require(large.AddObservedLocation(path), "large history add");
        Require(large.RemoveRange(1, 6), "large history close");
    }
    const size_t before = allocationCount;
    const ULONGLONG started = GetTickCount64();
    const bool saved = large.Save();
    const size_t allocations = allocationCount - before;
    std::cout << "Save 250 long history entries ms: " << GetTickCount64() - started << ", allocations: " << allocations << '\n';
    Require(saved && large.ClosedPaths().size() == 205 && large.Paths().size() == 1, "wrong large history suffix");
    const size_t retry = allocationCount;
    const bool repeated = large.Save();
    const size_t stableAllocations = allocationCount - retry;
    Require(repeated && allocations <= stableAllocations + 6, "over-limit history repeatedly rebuilt and encrypted");
}

void RunImmediateFolderFailureTests() {
    struct Reset { ~Reset() { acceptTestLaunch = false; } } reset;
    for (bool accepted : {false, true}) for (size_t queued : {size_t(0), size_t(2)}) {
        ReviewWindows windows; State state; g_state = &state;
        state.explorer = windows.Add(); state.normalExplorer = state.explorer;
        state.tabBar = windows.Add(); state.messageWindow = windows.Add();
        state.tabState.AddObservedLocation(LR"(C:\Windows)");
        const auto original = state.tabState.ExportRestoreState();
        native_tabbar::TabState proposed = state.tabState;
        proposed.AddObservedLocation(L"shell:ControlPanelFolder");
        Require(BeginTabChange(proposed), "immediate failure fixture");
        Require(DisplayedTabPaths() == state.tabState.Paths(), "pending launch displayed an unconfirmed tab");
        if (queued) SetQueuedFolders(state, {L"shell:MyComputerFolder", L"shell:RecycleBinFolder"});
        state.shellExplorer.SetTestTitle(LR"(C:\Windows)", L"Windows");
        acceptTestLaunch = accepted;
        const int before = launches, warnings = testWarnings;
        PollExplorer();
        // The first poll may already have consumed a fast launch result.
        if (!state.hostLaunches.empty()) {
            Require(state.hostLaunches.back().worker.ready(5000), "host launch timeout");
            PollPendingNavigation();
        }
        Require(launches == before + 1 && state.tabState.ExportRestoreState() == original,
            "immediate result changed committed tabs/history or retried launch");
        if (accepted) {
            Require(state.pendingTabs && state.queuedFolders.size() == queued && !state.cancelledFolderDrops,
                "successful launch cancelled pending additions");
        } else {
            Require(!state.pendingTabs && DisplayedTabPaths() == state.tabState.Paths() &&
                state.queuedFolders.empty() && state.cancelledFolderDrops == 0,
                "immediate launch failure continued queued additions");
            PollFileJobs();
            Require(testWarnings == warnings, "incorrect immediate failure warnings");
            PollFileJobs();
            Require(testWarnings == warnings, "repeated cancellation warning");
        }
    }
}

void RunSharedFolderIconTests() {
    ReviewWindows windows;
    const int destroyedBefore = destroyedReviewIcons;
    {
        State state; g_state = &state; state.tabBar = windows.Add();
        BITMAPINFOHEADER header{};
        header.biSize = sizeof(header); header.biWidth = 16; header.biHeight = 32;
        header.biPlanes = 1; header.biBitCount = 32; header.biSizeImage = 16 * 16 * 4 + 4 * 16;
        std::wstring resource((sizeof(header) + header.biSizeImage) / sizeof(wchar_t), 0);
        memcpy(resource.data(), &header, sizeof(header));
        state.shellExplorer.SetTestIconResource(L"folder", resource, GetTickCount64());
        const int createdBefore = createdReviewIcons;
        HICON shared = nullptr;
        for (int pass = 0; pass < 3; ++pass) for (int i = 0; i < 300; ++i) {
            HICON icon = TabIcon(LR"(\\server\share\folder-)" + std::to_wstring(i));
            Require(icon != nullptr, "shared folder icon missing");
            if (!shared) shared = icon;
            Require(icon == shared, "identical folder resources do not share an icon");
        }
        Require(createdReviewIcons == createdBefore + 1 && state.tabIcons.size() == 1,
            "warm shared folder set recreated icons");
        const std::wstring special = L"shell:MyComputerFolder";
        state.shellExplorer.SetTestIconResource(special, resource, GetTickCount64());
        HICON individual = TabIcon(special);
        Require(individual && individual != shared, "individual icon ownership merged with generic folder");
        for (auto& entry : state.tabIcons) entry.completed = GetTickCount64() - 31000;
        resource[sizeof(header) / sizeof(wchar_t)] = 1;
        state.shellExplorer.SetTestIconResource(L"folder", resource, GetTickCount64());
        HICON updated = TabIcon(LR"(\\server\share\updated)");
        Require(updated && createdReviewIcons == createdBefore + 3 && destroyedReviewIcons == destroyedBefore + 1,
            "shared icon refresh did not replace exactly one resource");
        for (auto& entry : state.tabIcons) entry.completed = GetTickCount64() - 31000;
        state.shellExplorer.SetTestIconResource(L"folder", {}, GetTickCount64());
        Require(TabIcon(LR"(\\server\share\failed)") == updated, "failed refresh discarded shared icon");
        TabBarProc(state.tabBar, WM_DPICHANGED, 0, 0);
        Require(state.tabIcons.size() == 0 && destroyedReviewIcons == destroyedBefore + 3,
            "DPI invalidation leaked or multiply destroyed shared icons");
        state.shellExplorer.SetTestIconResource(L"folder", resource, GetTickCount64());
        HICON network = TabIcon(LR"(\\server\share\new-dpi)");
        Require(network != nullptr, "DPI invalidation prevented icon recreation");
        Require(TabIcon(LR"(\\?\UNC\server\share\folder)") == network, "extended UNC lost shared icon");
        const std::wstring local = native_tabbar::UserDataDirectory();
        state.shellExplorer.SetTestIconResource(local, resource, GetTickCount64());
        HICON localIcon = TabIcon(LR"(\\?\)" + local);
        Require(localIcon && localIcon != network && TabIcon(local) == localIcon && state.tabIcons.find(local) != nullptr,
            "extended local folder did not use its path-specific icon");
    }
    Require(destroyedReviewIcons == destroyedBefore + 5, "State destruction did not release shared and local icons once");
}

// Pending read-only queries must survive replacement and retain the next input.
static void CheckSupersededRead(int kind) {
    ReviewWindows windows;
    HWND host = windows.Add();
    native_tabbar::ShellExplorer shell;
    native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> pending;
    shell.SetTestPendingOperation(kind, host, L"old", OpenTestResult(pending));
    std::wstring output;
    const int status = kind == 6 ? shell.PollDroppedFolder(host, L"new", output)
        : shell.CheckAvailability(host, L"new", true);
    pending.publish(native_tabbar::ShellTextResult::ForTest(true, L"available"));
    Require(status == 0 && shell.TestOperationCount() == 1, "superseded read failed or discarded running operation");
    const std::wstring target = L"C:\\Windows";
    int result = 0;
    const ULONGLONG deadline = GetTickCount64() + 6000;
    do {
        result = kind == 6 ? shell.PollDroppedFolder(host, target, output) : shell.CheckAvailability(host, target, true);
        if (!result) Sleep(5);
    } while (!result && GetTickCount64() < deadline);
    Require(result == 1 && shell.TestOperationCount() == 0, "replacement query did not finish successfully");
    if (kind == 6) Require(output == target, "replacement folder result lost");
}
void RunSupersededHomeReadTests() { CheckSupersededRead(5); }
void RunSupersededDropReadTests() { CheckSupersededRead(6); }

static void CheckModalReentry(int mode) {
    Require(SUCCEEDED(OleInitialize(nullptr)), "modal fixture OLE initialization");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } oleCleanup;
    ReviewWindows windows;
    State state; g_state = &state;
    state.messageWindow = windows.Add(); state.tabBar = windows.Add();
    state.tabState.AddNew(L"shell:MyComputerFolder");
    struct Reset { ~Reset() { modalTestCallback = {}; interceptPicker = false; interceptDropMenu = false; g_state = nullptr; } } reset;
    if (mode == 2) Require(SetWindowSubclass(state.messageWindow, TestShellMenuSubclass, 1, 0) != FALSE,
        "modal Shell menu callback setup");
    bool called = false;
    modalTestCallback = [&] {
        if (called) return;
        called = true;
        native_tabbar::ResultPublisher<native_tabbar::SharedTextBuffer<wchar_t>> startup;
        state.startupState = OpenTestResult(startup);
        const auto snapshot = state.tabState.ExportRestoreState();
        native_tabbar::SharedTextBuffer<wchar_t> message;
        wchar_t* buffer = message.Allocate(snapshot.size());
        Require(buffer != nullptr, "prepare modal restore");
        memcpy(buffer, snapshot.data(), snapshot.size() * sizeof(wchar_t));
        startup.publish(std::move(message));
        state.cancelledFolderDrops = 1;
        const int warnings = testWarnings;
        MessageProc(state.messageWindow, WM_TIMER, kPollTimer, 0);
        Require(testWarnings == warnings && state.cancelledFolderDrops == 1, "modal timer displayed nested warning");
        Require(state.startupState.valid(), "modal timer reentered Explorer state processing");
        MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
        Require(IsWindow(state.messageWindow) && state.closeAfterFileJobs, "modal close destroyed owner before returning");
    };
    if (mode == 0) {
        state.rejectedFolderDrops = 1;
        PollFileJobs();
    } else if (mode == 1) {
        interceptPicker = true;
        std::wstring path;
        Require(PickFolder(state.tabBar, path) && !path.empty(), "modal picker result lost");
    } else {
        TabDropTarget target(state.tabBar, BindRecordingFolder);
        ReviewDropData data;
        POINT point{20,10}; ClientToScreen(state.tabBar, &point);
        DWORD effect = DROPEFFECT_COPY;
        target.Drop(&data, MK_RBUTTON, {point.x,point.y}, &effect);
    }
    Require(called, "modal callback not reached");
    modalTestCallback = {};
    MSG message{};
    Require(PeekMessageW(&message, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE) != FALSE,
        "deferred close was not resumed after modal return");
}
void RunModalWarningReentryTests() { CheckModalReentry(0); }
void RunModalPickerReentryTests() { CheckModalReentry(1); }
void RunModalDropMenuReentryTests() {
    CheckModalReentry(2);
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { modalTestCallback = {}; interceptDropMenu = false; g_state = nullptr; } } reset;
    state.tabBar = windows.Add(); state.messageWindow = windows.Add();
    state.tabState.AddObservedLocation(L"C:\\Windows");
    interceptDropMenu = true; dropMenuCommand = 3;
    modalTestCallback = [&] { state.tabState.UpdateActiveLocation(L"C:\\Users"); };
    TabBarProc(state.tabBar, WM_RBUTTONUP, 0, MAKELPARAM(30, 12));
    Require(state.tabState.Paths()[0] == L"C:\\Users" && !state.pendingTabs && !state.menuOpen,
        "context menu duplicated a changed tab");
}

static void CheckTransferSettingsModalReentry(int command) {
    Require(SUCCEEDED(OleInitialize(nullptr)), "dialog fixture OLE initialization");
    struct OleCleanup { ~OleCleanup() { OleUninitialize(); } } oleCleanup;
    for (bool accepted : {false, true}) {
        ReviewWindows windows;
        State state; g_state = &state;
        state.messageWindow = windows.Add(); state.tabBar = windows.Add();
        state.tabState.AddObservedLocation(L"C:\\Windows");
        state.shellExplorer.SetTestTitle(L"C:\\Windows", L"Windows");
        struct Reset {
            ~Reset() {
                modalTestCallback = {};
                interceptModalDialogs = modalDialogActive = interceptDropMenu = false;
                DeleteFileW(modalDialogPath.c_str()); modalDialogPath.clear();
                // Accepted import publishes state in the isolated test profile.
                for (const wchar_t* name : {L"tabs.snapshot.txt", L"tabs.txt", L"tabs.active.txt"})
                    DeleteFileW(native_tabbar::UserDataFile(name).c_str());
                g_state = nullptr;
            }
        } reset;
        modalDialogPath = native_tabbar::UserDataFile(L"modal-transfer.txt");
        CreateDirectoryW(native_tabbar::UserDataDirectory().c_str(), nullptr);
        native_tabbar::TabState imported;
        imported.AddObservedLocation(L"shell:RecycleBinFolder");
        Require(imported.ExportTabList(modalDialogPath), "dialog fixture export");
        interceptModalDialogs = true; modalDialogAccepted = accepted;
        interceptDropMenu = true; dropMenuCommand = command;
        bool called = false, timerDeferred = false, closeDeferred = false, closeQueuedInside = false;
        modalTestCallback = [&] {
            // Ignore the preceding context menu: test the actual dialog scope.
            if (!modalDialogActive || called) return;
            called = true;
            state.cancelledFolderDrops = 1;
            const int warnings = testWarnings;
            MessageProc(state.messageWindow, WM_TIMER, kPollTimer, 0);
            timerDeferred = testWarnings == warnings && state.cancelledFolderDrops == 1;
            MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
            closeDeferred = IsWindow(state.messageWindow) && state.closeAfterFileJobs;
            MSG message{};
            closeQueuedInside = PeekMessageW(&message, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_NOREMOVE) != FALSE;
        };
        // A point outside every tab takes the background menu, including Settings.
        TabBarProc(state.tabBar, WM_RBUTTONUP, 0, MAKELPARAM(-1, -1));
        if (accepted && command != 15) {
            Require(state.transfer.ready(5000), "transfer did not complete on worker");
            PollTabTransfer();
        }
        Require(called, "target dialog was not reached");
        Require(timerDeferred, "dialog timer dispatched a nested warning");
        Require(closeDeferred && !closeQueuedInside, "dialog close was not deferred until return");
        MSG message{};
        Require(state.modalDepth == 0 && !state.menuOpen &&
            PeekMessageW(&message, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE),
            "dialog return did not resume deferred close");
        const std::wstring expected = command == 17 && accepted ? L"shell:RecycleBinFolder" : L"C:\\Windows";
        Require(state.tabState.Paths().size() == 1 && state.tabState.Paths()[0] == expected,
            "dialog acceptance/cancellation changed the wrong tabs");
        if (command == 16 && accepted) {
            native_tabbar::TabState exported;
            Require(exported.ImportTabList(modalDialogPath) && exported.Paths() == state.tabState.Paths(),
                "guard prevented accepted export");
        }
    }
}
void RunModalImportReentryTests() { CheckTransferSettingsModalReentry(17); }
void RunModalExportReentryTests() { CheckTransferSettingsModalReentry(16); }
void RunModalSettingsReentryTests() { CheckTransferSettingsModalReentry(15); }

void RunReadWorkerLifetimeTests() {
    using namespace native_tabbar;
    std::atomic<int> callbacks{0};
    BackgroundJob<int> retry;
    for (int allocation = 0; allocation < 3; ++allocation) {
        AllocationFailure fail(allocation);
        Require(retry.tryStart([&] { return ++callbacks; }) == ERROR_OUTOFMEMORY && !retry.valid(),
            "worker result, event state or callback allocation did not return out-of-memory");
    }
    ResultPublisher<int> retryPublisher;
    WorkerResult<int> pending;
    {
        AllocationFailure fail;
        Require(retryPublisher.open(pending) == ERROR_OUTOFMEMORY && !pending.valid(),
            "publisher allocation returned a pending result");
    }
    struct ResetWorkerApis {
        ~ResetWorkerApis() { createWorkerEvent = ::CreateEventW; submitWorkerCallback = ::TrySubmitThreadpoolCallback; }
    } resetWorkerApis;
    createWorkerEvent = [](LPSECURITY_ATTRIBUTES, BOOL, BOOL, LPCWSTR) -> HANDLE {
        SetLastError(ERROR_NO_SYSTEM_RESOURCES); return nullptr;
    };
    Require(retryPublisher.open(pending) == ERROR_NO_SYSTEM_RESOURCES && !pending.valid(),
        "publisher lost event creation error");
    Require(retry.tryStart([&] { return ++callbacks; }) == ERROR_NO_SYSTEM_RESOURCES && !retry.valid(),
        "worker lost event creation error");
    createWorkerEvent = ::CreateEventW;
    submitWorkerCallback = [](PTP_SIMPLE_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON) -> BOOL {
        SetLastError(ERROR_NOT_ENOUGH_QUOTA); return FALSE;
    };
    BackgroundWorker rejectedWorker;
    Require(ResultPublisher<int>::start(rejectedWorker, pending, [&](auto&) { ++callbacks; }) == ERROR_NOT_ENOUGH_QUOTA &&
        !pending.valid() && !rejectedWorker.valid() && callbacks == 0, "failed submission published a worker or result");
    submitWorkerCallback = ::TrySubmitThreadpoolCallback;
    Require(retryPublisher.open(pending) == ERROR_SUCCESS && retryPublisher.open(pending) == ERROR_INVALID_STATE,
        "publisher retry or duplicate receiver handling failed");
    retryPublisher.publish(42);
    Require(pending.take() == 42, "failed open damaged the retried result");
    Require(retry.tryStart([&] { return ++callbacks; }) == ERROR_SUCCESS && retry.take() == 1,
        "failed worker start could not be retried");
    native_tabbar::ResultPublisher<std::wstring> publisher;
    auto published = OpenTestResult(publisher);
    publisher.publish({});
    auto empty = published.take();
    Require(empty && empty->empty() && !published.take(), "empty worker result must be delivered exactly once");

    native_tabbar::ResultPublisher<std::wstring> failed;
    auto missing = OpenTestResult(failed);
    failed.fail();
    Require(!missing.take(), "failed worker produced a value");

    native_tabbar::WorkerResult<std::wstring> abandoned;
    {
        native_tabbar::ResultPublisher<std::wstring> owner;
        abandoned = OpenTestResult(owner);
    }
    Require(abandoned.ready() && !abandoned.take(), "abandoned publisher did not signal failure");

    auto zero = StartTestWorker<native_tabbar::BackgroundJob<int>>([] { return 0; });
    Require(zero.take() == 0 && !zero.take(), "zero worker result must be delivered exactly once");
    ReviewWindows windows;
    HWND host = windows.Add();
    for (int kind : {5, 6}) {
        native_tabbar::ShellExplorer shell;
        native_tabbar::ResultPublisher<native_tabbar::ShellTextResult> result;
        std::promise<void> release;
        auto finished = StartTestWorker<native_tabbar::BackgroundWorker>([wait = release.get_future()]() mutable { wait.wait_for(std::chrono::seconds(2)); });
        shell.SetTestPendingOperation(kind, host, L"candidate", OpenTestResult(result), std::move(finished));
        result.publish(native_tabbar::ShellTextResult::ForTest(true, kind == 5 ? L"available" : L"C:\\Windows"));
        std::wstring path;
        const ULONGLONG start = GetTickCount64();
        int status = kind == 5 ? shell.CheckAvailability(host, L"candidate", true) : shell.PollDroppedFolder(host, L"candidate", path);
        release.set_value();
        Require(status == 0 && GetTickCount64() - start < 500 && shell.TestOperationCount() == 1,
            "published result destroyed a still-running worker");
        const ULONGLONG deadline = GetTickCount64() + 3000;
        do {
            status = kind == 5 ? shell.CheckAvailability(host, L"candidate", true) : shell.PollDroppedFolder(host, L"candidate", path);
            if (!status) Sleep(1);
        } while (!status && GetTickCount64() < deadline);
        Require(status == 1 && shell.TestOperationCount() == 0, "completed worker result not consumed");
        for (int i = 0; i < 8; ++i) shell.SetTestOperation(kind, windows.Add(), L"abandoned", true, L"available");
        Require(shell.CheckAvailability(host, L"C:\\Windows", true) == 0, "completed read-only queries exhausted operation slots");
    }
}

void RunNestedModalGuardTests() {
    ReviewWindows windows; State state; g_state = &state;
    state.messageWindow = windows.Add();
    {
        ScopedModalGuard outer;
        {
            ScopedModalGuard inner;
            MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
        }
        Require(state.modalDepth == 1 && IsWindow(state.messageWindow), "inner modal released outer protection");
        MSG message{};
        Require(!PeekMessageW(&message, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE), "close resumed before outer modal return");
    }
    MSG message{};
    Require(state.modalDepth == 0 && PeekMessageW(&message, state.messageWindow, WM_CLOSE, WM_CLOSE, PM_REMOVE), "outer modal did not resume close");
}

void RunCapacityHistoryRestoreTests() {
    for (size_t count : { 1u, 3u }) {
        native_tabbar::TabState baseline;
        for (size_t index = 0; index < count; ++index)
            Require(baseline.AddObservedLocation(L"shell:MyComputerFolder"), "history baseline");
        for (int failure = 0; ; ++failure) {
            native_tabbar::TabState tabs = baseline;
            bool removed;
            {
                AllocationFailure inject(failure);
                removed = tabs.RemoveRange(0, count);
            }
            if (removed) {
                Require(tabs.Paths().empty() && tabs.ClosedPaths().size() == count, "incomplete close batch");
                break;
            }
            Require(tabs.ClosedPaths().empty() && tabs.Paths() == baseline.Paths() &&
                tabs.ActiveIndex() == baseline.ActiveIndex(), "allocation failure partially closed a batch");
        }
    }
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add(); state.tabBar = windows.Add();
    state.tabState.AddObservedLocation(L"C:\\Windows");
    Require(state.tabState.Save(), "history tracking baseline");
    const std::wstring huge = L"shell:" + std::wstring(2200000, L'A');
    state.tabState.AddObservedLocation(huge); state.tabState.AddObservedLocation(huge);
    state.tabState.RemoveRange(1, 3);
    const std::vector<std::wstring> recent{L"shell:MyComputerFolder", L"shell:RecycleBinFolder", L"shell:NetworkPlacesFolder"};
    for (const auto& path : recent) state.tabState.AddObservedLocation(path);
    state.tabState.RemoveRange(1, 4);
    Require(BeginHistoryRestore(), "capacity batch restore rejected");
    ContinueHistoryRestore();
    {
        native_tabbar::UserDataWriteLock lock(native_tabbar::UserDataFile(L"tabs.txt"));
        Require(static_cast<bool>(lock), "history failure lock");
        Require(CompletePendingTabChange(), "history item failed to commit");
        Require(state.tabSave.ready(10000), "history save timeout");
        PollTabSave();
        Require(state.tabState.NeedsSave() && state.tabState.ClosedPaths().size() == 4 &&
            state.historyRestore.expected == state.tabState.ClosedPaths() &&
            state.historyRestore.remaining.size() == 2 && state.historyRestore.remaining[0] == 3 && state.historyRestore.remaining[1] == 2,
            "failed save changed history tracking");
    }
    Require(SaveTabs() && state.tabSave.ready(10000), "history retry timeout");
    PollTabSave();
    Require(!state.tabState.NeedsSave() && state.tabState.ClosedPaths().size() == 2 &&
        state.historyRestore.expected == state.tabState.ClosedPaths() &&
        state.historyRestore.remaining.size() == 2 && state.historyRestore.remaining[0] == 1 && state.historyRestore.remaining[1] == 0, "trim did not rebase remaining history");
    for (size_t i = 1; i < recent.size(); ++i) {
        ContinueHistoryRestore();
        Require(state.pendingTabs && state.pendingTabs->Paths().back() == recent[i], "trim lost remaining restore item");
        Require(CompletePendingTabChange(), "remaining history commit failed");
    }
    Require(state.tabState.ClosedPaths().empty() && state.tabState.Paths().size() == 4,
        "capacity restore left or lost history");
}

int RunDropSourceTest(int argc, wchar_t** argv) {
    if (argc != 4 || FAILED(OleInitialize(nullptr))) return 2;
    int result = 3;
    {
        AsyncTestData data;
        data.readTimeout = INFINITE;
        data.checkApartment = false;
        data.releaseOnEnd = true;
        CloseHandle(data.readEntered);
        data.readEntered = OpenEventW(EVENT_MODIFY_STATE, FALSE, (std::wstring(argv[3]) + L"-entered").c_str());
        HANDLE ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, (std::wstring(argv[3]) + L"-ready").c_str());
        HANDLE stop = OpenEventW(SYNCHRONIZE, FALSE, (std::wstring(argv[3]) + L"-stop").c_str());
        IStream* stream = nullptr;
        if (ready && stop && data.readEntered && SUCCEEDED(SHCreateStreamOnFileEx(argv[2],
            STGM_CREATE | STGM_READWRITE | STGM_SHARE_DENY_NONE, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &stream))) {
            const HRESULT hr = CoMarshalInterface(stream, IID_IDataObject, static_cast<IDataObject*>(&data),
                MSHCTX_LOCAL, nullptr, MSHLFLAGS_TABLESTRONG);
            stream->Commit(STGC_DEFAULT);
            // Keep the packet alive until the client releases all its references.
            if (SUCCEEDED(hr)) {
                SetEvent(ready);
                const ULONGLONG deadline = GetTickCount64() + 30000;
                while (WaitForSingleObject(stop, 0) != WAIT_OBJECT_0 && GetTickCount64() < deadline) {
                    MSG message{};
                    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
                    Sleep(1);
                }
                LARGE_INTEGER start{}; stream->Seek(start, STREAM_SEEK_SET, nullptr); CoReleaseMarshalData(stream);
                const ULONGLONG released = GetTickCount64();
                while (data.refs != 1 && GetTickCount64() - released < 3000) {
                    MSG message{};
                    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
                    Sleep(1);
                }
                result = data.starts == 1 && data.ends == 1 && data.refs == 1 && data.ended == E_ABORT && data.endedEffect == DROPEFFECT_NONE ? 0 : 4;
            }
            stream->Release();
        }
        if (ready) CloseHandle(ready);
        if (stop) CloseHandle(stop);
    }
    OleUninitialize(); return result;
}

void RunDropShutdownCancellationTests() {
    Require(SUCCEEDED(OleInitialize(nullptr)), "drop cancel OLE");
    struct Ole { ~Ole() { OleUninitialize(); } } ole;
    ReviewWindows windows;
    State state; g_state = &state;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer); state.messageWindow = windows.Add();
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.shellExplorer.SetTestTitle(L"C:\\Windows", L"Windows");
    GUID id{}; wchar_t text[40]{}; CoCreateGuid(&id); StringFromGUID2(id, text, 40);
    const std::wstring prefix = std::wstring(L"Local\\NativeTabBar-drop-test-") + text;
    const std::wstring packet = native_tabbar::UserDataDirectory() + L"-drop-" + text + L".bin";
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, (prefix + L"-ready").c_str());
    HANDLE entered = CreateEventW(nullptr, TRUE, FALSE, (prefix + L"-entered").c_str());
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, (prefix + L"-stop").c_str());
    PROCESS_INFORMATION process{};
    IDataObject* data = nullptr;
    struct Cleanup {
        HANDLE ready, entered, stop; PROCESS_INFORMATION& process; IDataObject*& data; const std::wstring& packet;
        ~Cleanup() {
            // Also unblock the client's real RPC before State destroys any pending future on failure.
            if (process.hProcess) { TerminateProcess(process.hProcess, 9); WaitForSingleObject(process.hProcess, 3000); }
            if (data) data->Release();
            if (process.hThread) CloseHandle(process.hThread);
            if (process.hProcess) CloseHandle(process.hProcess);
            CloseHandle(ready); CloseHandle(entered); CloseHandle(stop); DeleteFileW(packet.c_str());
            interceptFileOperation = false;
        }
    } cleanup{ready, entered, stop, process, data, packet};
    TitleText modulePath;
    Require(ModulePath(modulePath), "module path unavailable");
    const std::wstring module(modulePath.View());
    std::wstring command = L"\"" + module + L"\" --test-drop-source \"" + packet + L"\" \"" + prefix + L"\"";
    STARTUPINFOW startup{sizeof(startup)};
    Require(CreateProcessW(module.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &process) != FALSE, "drop source process");
    Require(WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0, "drop source ready");
    IStream* stream = nullptr;
    Require(SUCCEEDED(SHCreateStreamOnFileEx(packet.c_str(), STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, nullptr, &stream)), "drop packet read");
    const HRESULT unmarshaled = CoUnmarshalInterface(stream, IID_IDataObject, reinterpret_cast<void**>(&data));
    stream->Release(); Require(SUCCEEDED(unmarshaled), "drop source unmarshal");
    interceptFileOperation = true; fileOperations = 0;
    TabDropTarget target(state.tabBar);
    POINT point{20,10}; ClientToScreen(state.tabBar, &point); DWORD effect = DROPEFFECT_COPY;
    Require(SUCCEEDED(target.Drop(data, MK_CONTROL, {point.x, point.y}, &effect)), "cancel drop acceptance");
    Require(WaitForSingleObject(entered, 5000) == WAIT_OBJECT_0, "cancel drop entered GetData");
    const ULONGLONG started = GetTickCount64();
    MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
    while (!state.asyncDrops.empty() && GetTickCount64() - started < 3000) {
        PollFileJobs();
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message != WM_CLOSE) { TranslateMessage(&message); DispatchMessageW(&message); }
        }
        Sleep(5);
    }
    Require(state.asyncDrops.empty(), "shutdown still waits for unresponsive GetData");
    Require(fileOperations == 0 && state.fileJobs.empty(), "shutdown started a cancelled file operation");
    Require(WaitForSingleObject(process.hProcess, 0) == WAIT_TIMEOUT, "source was killed to cancel read");
    MessageProc(state.messageWindow, WM_CLOSE, 0, 0);
    Require(!IsWindow(state.messageWindow), "cancelled read still blocks close");
    data->Release(); data = nullptr; SetEvent(stop);
    Require(WaitForSingleObject(process.hProcess, 5000) == WAIT_OBJECT_0, "source did not finish");
    DWORD code = 99; GetExitCodeProcess(process.hProcess, &code);
    Require(code == 0, "source did not receive exactly one abort completion");
    std::cout << "Cancelled external drop read ms: " << GetTickCount64() - started << '\n';
}

int RunLiveDetachOverlap(int argc, wchar_t** argv) {
    if (argc != 4 || FAILED(OleInitialize(nullptr))) return 2;
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    try {
        const HWND host = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[2], nullptr, 10)));
        const std::wstring folder = argv[3];
        Require(IsExplorer(host), "live detach host missing");
        ReviewWindows windows;
        State state; g_state = &state;
        struct Clear { ~Clear() { g_state = nullptr; } } clear;
        state.explorer = state.normalExplorer = host;
        state.tabBar = windows.Add(L"STATIC", host);
        Require(state.tabState.AddNew(folder) && state.tabState.AddNew(L"C:\\Windows"), "live detach tabs");
        state.dragging = true; state.dragIndex = 0;
        launchNextLiveExplorer = true;
        TabBarProc(state.tabBar, WM_LBUTTONUP, 0, MAKELPARAM(30000, 30000));
        Require(state.detachedPresentationPending && state.detachedSourceIndex == 0, "live detach launch failed");
        Require(!OpenIndependentExplorer(state.tabBar, state.tabState.Paths()[1]),
            "second command interrupted live detach");
        const ULONGLONG deadline = state.detachedDragTokenUntil;
        do {
            PresentDetachedExplorer();
            if (!state.detachedPresentationPending) break;
            Sleep(20);
        } while (GetTickCount64() < deadline);
        Require(!state.detachedPresentationPending && IsWindow(host) &&
            state.tabState.Paths() == std::vector<std::wstring>{L"C:\\Windows"} &&
            state.tabState.ClosedPaths() == std::vector<std::wstring>{folder}, "live source tab not closed exactly once");
        std::cout << "PASS live detach: overlapping launch blocked; matching destination confirmed and source tab closed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL live detach: " << error.what() << '\n';
        return 1;
    }
}

// Opt-in integration: all supplied, disposable Explorer windows show the same location.
static void CheckExplorerTabColors(HWND host, HWND other, const std::wstring& folder) {
    WINDOWPLACEMENT placement{ sizeof(placement) };
    Require(GetWindowPlacement(host, &placement), "cannot read fixture placement");
    struct Restore {
        HWND host;
        WINDOWPLACEMENT placement;
        ~Restore() { SetWindowPlacement(host, &placement); }
    } restore{host, placement};
    RECT work{};
    Require(SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0), "missing work area");
    // Keep the foreground fixture clear of the inactive bar and title samples.
    Require(GetWindowPlacement(other, &placement), "cannot read second fixture placement");
    Restore restoreOther{other, placement};
    ShowWindow(other, SW_SHOWNOACTIVATE);
    Require(SetWindowPos(other, nullptr, work.left + 40, work.top + 260, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE), "cannot separate color fixtures");
    ShowWindow(host, SW_SHOWNOACTIVATE);
    SetWindowPos(host, HWND_TOP, work.left + 40, work.top + 100,
        work.right - work.left - 80, 420, SWP_NOACTIVATE);
    State state;
    g_state = &state;
    struct Clear { ~Clear() { DestroyTabBar(); g_state = nullptr; } } clear;
    state.explorer = host;
    state.darkMode = DetectDarkMode();
    Require(state.tabState.AddNew(folder), "color fixture tab");
    state.tabBar = NewTabBarWindow(host, 0);
    Require(state.tabBar != nullptr, "color fixture bar");
    PositionTabBar();
    bool matched = true;
    for (bool active : { true, false }) {
        const HWND target = active ? host : other;
        PresentExplorerWindow(target, GetForegroundWindow());
        SetWindowPos(host, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        PositionTabBar();
        ScheduleTabSurface(state.tabBar);
        const auto deadline = GetTickCount64() + 1000;
        do {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
            Sleep(10);
        } while (GetTickCount64() < deadline);
        DwmFlush();
        RECT bar{}, frame{};
        GetWindowRect(state.tabBar, &bar);
        Require(SUCCEEDED(DwmGetWindowAttribute(host, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))), "fixture frame");
        Require(GetForegroundWindow() == target, "could not activate the requested Explorer fixture");
        std::cout << "Expected active=" << active << " actual=" << (GetForegroundWindow() == host)
            << " frame=" << frame.left << "," << frame.top << "," << frame.right << " bar=" << bar.top << "," << bar.bottom << '\n';
        const int dpi = GetDpiForWindow(host);
        const RECT selected = LayoutTabs(bar.right - bar.left, 1, dpi).rects[0];
        HDC display = GetDC(nullptr);
        const COLORREF nativeFill = GetPixel(display, frame.left + ScaleForDpi(40, dpi), frame.top + ScaleForDpi(12, dpi));
        const COLORREF tabFill = GetPixel(display, bar.left + selected.left + ScaleForDpi(24, dpi),
            bar.top + (selected.top + selected.bottom) / 2);
        ReleaseDC(nullptr, display);
        std::cout << "Selected Explorer=" << std::hex << nativeFill << " bar=" << tabFill << std::dec << '\n';
        Require(nativeFill != CLR_INVALID && tabFill != CLR_INVALID &&
            abs(GetRValue(nativeFill) - GetRValue(tabFill)) <= 2 &&
            abs(GetGValue(nativeFill) - GetGValue(tabFill)) <= 2 &&
            abs(GetBValue(nativeFill) - GetBValue(tabFill)) <= 2, "selected tab differs from Explorer");
        for (int percent : { 40, 55, 70 }) {
            int x = frame.left + (frame.right - frame.left) * percent / 100;
            const POINT title{ x, frame.top + ScaleForDpi(16, GetDpiForWindow(host)) };
            const POINT tab{ x, (bar.top + bar.bottom) / 2 };
            Require(GetAncestor(WindowFromPoint(title), GA_ROOT) == host && WindowFromPoint(tab) == state.tabBar,
                "color sample obstructed");
            HDC screen = GetDC(nullptr);
            const COLORREF expected = GetPixel(screen, x, title.y);
            const COLORREF actual = GetPixel(screen, x, tab.y);
            ReleaseDC(nullptr, screen);
            std::cout << percent << "% Explorer=" << std::hex << expected << " bar=" << actual << std::dec << '\n';
            Require(expected != CLR_INVALID && actual != CLR_INVALID, "color sampling failed");
            matched = matched && abs(GetRValue(expected) - GetRValue(actual)) <= 2 &&
                abs(GetGValue(expected) - GetGValue(actual)) <= 2 &&
                abs(GetBValue(expected) - GetBValue(actual)) <= 2;
        }
    }
    Require(matched, "tab surface differs from Explorer");

    // A drag can expose cached samples before the next surface timer fires.
    PresentExplorerWindow(host, GetForegroundWindow());
    const int edge = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const TabSurface previous = state.tabSurface;
    const int width = work.right - work.left - 80;
    Require(SetWindowPos(host, HWND_TOP, edge - width / 2, work.top + 100, width, 420, SWP_NOACTIVATE),
        "could not straddle the desktop edge");
    PositionTabBar();
    DwmFlush();
    RECT bounds{};
    GetWindowRect(state.tabBar, &bounds);
    state.tabSurface = {};
    ReadTabSurface(state.tabBar);
    Require(state.tabSurface.owner == host && bounds.left < edge && bounds.right > edge,
        "missing partially visible Explorer sample");
    for (int i = 1; i < TabSurface::segments; ++i) {
        const int x = bounds.left + (bounds.right - bounds.left) * i / TabSurface::segments;
        if (x >= edge) break;
        std::cout << "Offscreen x=" << x << " sample=" << std::hex << state.tabSurface.colors[i] << std::dec << '\n';
        Require(!state.tabSurface.colors[i], "offscreen pixels cached as Explorer colors");
    }

    state.tabSurface = previous;
    ReadTabSurface(state.tabBar);
    Require(SetWindowPos(host, HWND_TOP, work.left + 40, work.top + 100, width, 420, SWP_NOACTIVATE),
        "could not return Explorer to the desktop");
    PositionTabBar();
    GetWindowRect(state.tabBar, &bounds);
    const int offset = (bounds.right - bounds.left) * 40 / 100;
    for (bool settled : { false, true }) {
        if (settled) {
            const auto deadline = GetTickCount64() + 700;
            do {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
                Sleep(10);
            } while (GetTickCount64() < deadline);
        }
        UpdateWindow(state.tabBar);
        DwmFlush();
        HDC screen = GetDC(nullptr);
        const POINT probe{ bounds.left + offset, (bounds.top + bounds.bottom) / 2 };
        const HWND hit = WindowFromPoint(probe);
        char hitClass[128]{};
        GetClassNameA(hit, hitClass, 128);
        std::cout << "Return probe class=" << hitClass << " bar=" << (hit == state.tabBar)
            << " active=" << (GetForegroundWindow() == host) << '\n';
        const COLORREF color = GetPixel(screen, probe.x, probe.y);
        ReleaseDC(nullptr, screen);
        std::cout << "Returned settled=" << settled << " screen=" << std::hex << color
            << " cached=" << state.tabSurface.colors[8] << " previous=" << previous.colors[8] << std::dec << '\n';
        const DWORD expected = previous.colors[8];
        matched = matched && expected && color != CLR_INVALID &&
            abs(GetRValue(color) - GetBValue(expected)) <= 2 &&
            abs(GetGValue(color) - GetGValue(expected)) <= 2 &&
            abs(GetBValue(color) - GetRValue(expected)) <= 2;
        if (!settled) matched = matched && state.tabSurface.colors[8] == expected;
    }
    const bool returnedColorMatched = matched;

    RECT frame{};
    Require(SUCCEEDED(DwmGetWindowAttribute(host, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))),
        "missing Explorer frame for occlusion test");
    const POINT sample{ bounds.left + offset, frame.top + ScaleForDpi(3, GetDpiForWindow(host)) };
    const HWND cover = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"BUTTON", nullptr, WS_POPUP, sample.x - 40, sample.y - 60,
        80, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    Require(cover != nullptr, "could not create topmost cover");
    ShowWindow(cover, SW_SHOWNOACTIVATE);
    UpdateWindow(cover);
    DwmFlush();
    const bool covered = WindowFromPoint(sample) == cover;
    const DWORD cached = state.tabSurface.colors[8];
    state.tabSurface.colors[14] = 0;
    ReadTabSurface(state.tabBar);
    const TabSurface obscured = state.tabSurface;
    std::cout << "Covered=" << covered << " active=" << (GetForegroundWindow() == host)
        << " cached=" << std::hex << cached << " hidden=" << obscured.colors[8]
        << " visible=" << obscured.colors[14] << std::dec << '\n';
    state.tabSurface.owner = other;
    ReadTabSurface(state.tabBar);
    const TabSurface partial = state.tabSurface;
    const bool expanded = SetWindowPos(cover, HWND_TOPMOST, bounds.left, sample.y - 60,
        bounds.right - bounds.left, 100, SWP_NOACTIVATE) != FALSE;
    DwmFlush();
    state.tabSurface = {};
    ReadTabSurface(state.tabBar);
    DestroyWindow(cover);
    Require(covered && cached && obscured.colors[8] == cached && obscured.colors[14],
        "topmost cover must preserve hidden samples while refreshing visible ones");
    Require(partial.owner == host && !partial.colors[8] && partial.colors[7] &&
        partial.nearby[8] == partial.colors[7], "missing nearest visible color for a new Explorer");
    Require(expanded && state.tabSurface.owner == host, "missing fully covered Explorer sample");
    for (const DWORD fill : { 0xfafafau, 0x262626u }) {
        DWORD pixels[100];
        std::fill_n(pixels, 100, fill);
        CompositeTabBackdrop(pixels, 100, 1, fill, &state.tabSurface);
        for (DWORD pixel : pixels)
            Require(pixel == (0xff000000u | fill), "fully covered first sample must use theme background");
    }
    std::cout << "PASS first sample uses nearest visible color or theme when fully covered\n";
    std::cout << "PASS topmost cover preserves only same-owner colors and visible samples refresh\n";
    Require(returnedColorMatched, "returning from offscreen lost the active Explorer background before resampling");
}

// Burst mode injects desktop-origin events during absorption; it does not click the desktop.
// Runs real Shell operations and closes only source windows.
int RunLiveExternalFirstHost(int argc, wchar_t** argv) {
    if (argc != 5 || FAILED(OleInitialize(nullptr))) return 2;
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    try {
        Require(RegisterClasses(GetModuleHandleW(nullptr)), "live first-host window classes");
        const HWND host = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[2], nullptr, 10)));
        const HWND later = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[3], nullptr, 10)));
        const std::wstring folder = argv[4];
        Require(IsExplorer(host) && IsExplorer(later) && host != later, "distinct live folder windows required");
        native_tabbar::ShellExplorer reader(true);
        const auto verify = [&](HWND window, const std::vector<std::wstring>& expected) {
            IWebBrowser2* browser = nullptr;
            Require(native_tabbar::FindExplorerBrowser(window, &browser), "live first-host browser missing");
            std::wstring location;
            const bool read = native_tabbar::ReadExplorerLocation(browser, location);
            browser->Release();
            Require(read && _wcsicmp(location.c_str(), folder.c_str()) == 0, "first-host folder changed");
            std::vector<std::wstring> selected;
            bool known = false;
            Require(reader.GetSelectedItems(window, selected, &known) && known && selected == expected,
                "first-host selection changed or could not be read");
        };
        const std::vector<std::wstring> selected{folder + L"\\A.txt"};
        verify(host, selected);
        verify(later, {});
        if (GetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_COLORS", nullptr, 0))
            CheckExplorerTabColors(later, host, folder);
        native_tabbar::ShellExplorer probe;
        const auto checkRestore = [&](HWND window, const std::wstring& expectedLocation, bool expected) {
            using DefaultView = native_tabbar::ShellExplorer::DefaultView;
            DefaultView result;
            const ULONGLONG start = GetTickCount64();
            do {
                result = probe.CheckDefaultView(window, expectedLocation, start);
                if (result != DefaultView::Pending && result != DefaultView::Busy) break;
                Sleep(20);
            } while (GetTickCount64() - start < 5000);
            Require(result == (expected ? DefaultView::Restore : DefaultView::Preserve),
                "restore probe lost the location or selection guard");
        };
        checkRestore(host, folder, false);
        checkRestore(later, folder, true);
        checkRestore(later, L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}", false);
        for (bool existing : {false, true}) {
            ReviewWindows windows;
            State state; g_state = &state;
            struct Clear { ~Clear() { DestroyTabBar(); g_state = nullptr; } } clear;
            state.initialHostDiscovery = false;
            state.hostEstablished = true;
            state.lastForeground = windows.Add();
            Require(state.tabState.AddNew(L"C:\\Windows"), "saved folder setup");
            if (existing) Require(state.tabState.AddNew(folder), "existing folder setup");
            state.tabState.SetActiveIndex(0);
            const ULONGLONG deadline = GetTickCount64() + 10000;
            do {
                if (!IsWindow(state.explorer)) EnsureTabBar(host);
                if (state.explorer == host) PollExplorer();
                Sleep(20);
            } while ((!state.explorer || state.desktopLaunchNewTab) && GetTickCount64() < deadline);
            Require(IsWindow(state.tabBar) && state.explorer == host && !state.desktopLaunchNewTab && !state.restoringHost &&
                state.navigationTarget.empty() && state.tabState.Paths().size() == 2 &&
                state.tabState.Paths()[0] == L"C:\\Windows" && state.tabState.Paths()[1] == folder &&
                state.tabState.ActiveIndex() == 1, "live first host failed to add/select folder");
            verify(host, selected);
            WinEventProc(nullptr, EVENT_OBJECT_SHOW, later, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, later, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            ProcessPendingAbsorption();
            Require(state.explorer == host && !state.pendingSource && !state.desktopCandidate &&
                state.tabState.Paths().size() == 2 && IsWindowVisible(later), "pre-existing live window was absorbed");
            verify(later, {});
            verify(host, selected);
        }
        std::cout << "PASS live external first host: add/reuse, selected file retained, pre-existing window independent\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL live external first host: " << error.what() << '\n';
        return 1;
    }
}

int RunLiveCachedNormalReuse(int argc, wchar_t** argv) {
    if (argc != 5 || FAILED(OleInitialize(nullptr))) return 2;
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    try {
        HWND control = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[2], nullptr, 10)));
        HWND normal = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[3], nullptr, 10)));
        const std::wstring folder = argv[4];
        Require(IsExplorer(control) && IsExplorer(normal) && control != normal, "live cached hosts missing");
        ReviewWindows windows;
        State state; g_state = &state;
        struct Clear {
            HWND normal, control;
            ~Clear() { ShowWindow(normal, SW_SHOWNOACTIVATE); ShowWindow(control, SW_SHOWNOACTIVATE); g_state = nullptr; }
        } clear{normal, control};
        state.explorer = state.normalExplorer = normal;
        state.controlPanelExplorer = control;
        state.tabBar = windows.Add(L"STATIC", normal);
        state.initialHostDiscovery = false;
        state.tabState.AddNew(folder);
        state.tabState.AddNew(L"::{21EC2020-3AEA-1069-A2DD-08002B30309D}");
        const auto original = state.tabState.Paths();
        Require(state.explorerLocation.Assign(folder), "location fixture allocation");
        // Reproduce revealing a cached, hidden Control Panel host. The update
        // regions are observations, not a compositor-ready assertion.
        ShowWindow(control, SW_HIDE);
        paintObservationPrevious = normal;
        paintObservationTarget = control;
        struct PaintObservationReset {
            ~PaintObservationReset() { paintObservationPrevious = paintObservationTarget = nullptr; }
        } paintObservationReset;
        Require(SwitchExplorerHost(control) && !IsWindowVisible(normal), "live normal host was not cached");
        paintObservationPrevious = control;
        paintObservationTarget = normal;
        state.desktopLaunchNewTab = true;
        Require(state.desktopReuseOriginalLocation.Assign(original[1]), "location fixture allocation");
        state.desktopLaunchStarted = GetTickCount64();
        state.lastForeground = windows.Add(L"SysListView32");
        ShowWindow(normal, SW_SHOWNOACTIVATE);
        WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, normal, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        Require(state.explorer == normal && state.desktopLaunchNewTab, "live cached normal foreground was ignored");
        const ULONGLONG acceptedAt = GetTickCount64();
        const ULONGLONG deadline = acceptedAt + 4000;
        while (state.desktopLaunchNewTab && GetTickCount64() < deadline) { PollExplorer(); Sleep(20); }
        std::cout << "Cached normal tab confirmation ms: " << GetTickCount64() - acceptedAt << '\n';
        Require(!state.desktopLaunchNewTab && state.tabState.Paths() == original && state.tabState.ActiveIndex() == 0,
            "live cached reuse overwrote CP or failed to select the existing folder");
        Require(IsWindow(normal) && IsWindow(control) && IsWindowVisible(normal) && !IsWindowVisible(control) &&
            GetWindow(state.tabBar, GW_OWNER) == normal, "live cached reuse lost host or bar ownership");
        std::cout << "PASS live cached normal reuse: folder selected, CP preserved, both hosts retained\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL live cached normal reuse: " << error.what() << '\n';
        return 1;
    }
}

static bool WaitForClosedExplorer(HWND window, ULONGLONG deadline, bool pollClosingHost = false) {
    // Explorer may hide first and destroy its namespace view later. Share the
    // existing absorption deadline instead of imposing another two-second limit.
    const ULONGLONG closeDeadline = deadline;
    // This STA owns windows; dispatch messages while Explorer completes WM_CLOSE.
    while (IsWindow(window) && GetTickCount64() < closeDeadline) {
        MSG message{};
        while (GetTickCount64() < closeDeadline && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(message.wParam));
                return false;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (pollClosingHost && IsWindow(window)) PollExplorer();
        if (IsWindow(window) && GetTickCount64() < closeDeadline)
            MsgWaitForMultipleObjectsEx(0, nullptr, 20, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    return !IsWindow(window);
}

int RunLiveLastClose(int argc, wchar_t** argv) {
    if ((argc != 4 && argc != 5) || FAILED(OleInitialize(nullptr))) return 2;
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    try {
        HWND host = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[2], nullptr, 10)));
        IWebBrowser2* browser = nullptr;
        Require(IsExplorer(host) && native_tabbar::FindExplorerBrowser(host, &browser), "last-close fixture missing");
        std::wstring location;
        const bool read = native_tabbar::ReadExplorerLocation(browser, location);
        browser->Release();
        Require(read && _wcsicmp(location.c_str(), argv[3]) == 0, "unexpected last-close fixture location");
        TabStateFileBackup backup;
        ReviewWindows windows;
        State state; g_state = &state;
        struct Clear { ~Clear() { g_state = nullptr; } } clear;
        state.explorer = host;
        if (IsControlPanelRootLocation(location)) state.controlPanelExplorer = host;
        else state.normalExplorer = host;
        Require(state.explorerLocation.Assign(location), "location fixture allocation");
        state.tabBar = windows.Add(L"STATIC", host);
        PositionTabBar();
        Require(!IsWindowVisible(state.tabBar), "empty startup bar was visible");
        std::vector<std::wstring> expectedHistory{location};
        const bool unavailable = argc == 5 && wcscmp(argv[4], L"--delete-selected-no-location") == 0;
        const bool deleteSelected = unavailable || (argc == 5 && wcscmp(argv[4], L"--delete-selected") == 0);
        if (argc == 5 && !deleteSelected) {
            Require(state.tabState.AddObservedLocation(argv[4]), "deleted neighbor setup failed");
            expectedHistory.emplace_back(argv[4]);
        }
        Require(state.tabState.AddNew(location), "first tab setup failed");
        PositionTabBar();
        Require(IsWindowVisible(state.tabBar), "first tab was hidden");
        if (deleteSelected) {
            Require(RegisterClasses(GetModuleHandleW(nullptr)), "folder removal window classes");
            HWND listener = windows.Add(kClassName);
            struct RemovalWatch {
                ULONG registration;
                ~RemovalWatch() { if (registration) SHChangeNotifyDeregister(registration); }
            } watch{RegisterFolderRemovalNotifications(listener)};
            Require(watch.registration != 0, "folder removal registration");
            state.removalProbe.SetQueryNotification(listener, kProcessExplorerMessage);
            Require(wcsncmp(PathFindFileNameW(location.c_str()), L"NativeTabBar-delete-test-", 25) == 0 &&
                RemoveDirectoryW(location.c_str()), "could not delete the empty fixture");
            SHChangeNotify(SHCNE_RMDIR, SHCNF_PATHW, location.c_str(), nullptr);
            const ULONGLONG deadline = GetTickCount64() + 10000;
            while (!state.tabState.Paths().empty() && IsWindow(host) && GetTickCount64() < deadline) {
                // An empty cached result makes ReadLocation fail even if Explorer has moved up.
                if (unavailable) state.shellExplorer.SetTestLocation(host, L"");
                MSG message{};
                while (GetTickCount64() < deadline && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                    Require(message.message != WM_QUIT, "quit during folder removal");
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
                PollExplorer();
                if (!state.tabState.Paths().empty())
                    MsgWaitForMultipleObjectsEx(0, nullptr, 20, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            }
            if (!state.tabState.Paths().empty()) std::wcerr << L"Remaining tab: " << state.tabState.Paths().front() << L'\n';
            Require(state.tabState.Paths().empty(), "selected deleted folder was retained or replaced");
        } else Require(CloseTab(state.tabState.ActiveIndex()), "last close rejected");
        if (argc == 5 && !deleteSelected) {
            Require(DisplayedTabPaths() == std::vector<std::wstring>{argv[4]} &&
                state.tabState.ClosedPaths() == std::vector<std::wstring>{location}, "clicked tab remained visible");
            const ULONGLONG deadline = GetTickCount64() + 10000;
            while (state.pendingAvailability && GetTickCount64() < deadline) {
                PollExplorer();
                Require(state.navigationTarget.empty() && state.openingNormal.empty() && !testWarnings,
                    "deleted neighbor triggered navigation or a warning");
                Sleep(10);
            }
        }
        Require(!IsWindowVisible(state.tabBar), "last close left an empty bar visible");
        Require(WaitForClosedExplorer(host, GetTickCount64() + 10000, deleteSelected), "Explorer frame remained open");
        Require(state.tabState.Paths().empty() && state.tabState.ClosedPaths() == expectedHistory,
            "last close lost empty state or history");
        native_tabbar::TabState saved;
        CollectTabWrites();
        Require(saved.Load() && saved.Paths().empty() && saved.ClosedPaths() == state.tabState.ClosedPaths(),
            "last close did not persist the empty tab list and its history");
        std::cout << "PASS last tab closed its Explorer frame\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL last close: " << error.what() << '\n';
        return 1;
    }
}

void RunExplorerCloseDeadlineTests() {
    ReviewWindows windows;
    const HWND delayed = windows.Add();
    Require(SetTimer(delayed, 1, 2200, [](HWND window, UINT, UINT_PTR id, DWORD) {
        KillTimer(window, id);
        PostMessageW(window, WM_CLOSE, 0, 0);
    }) != 0, "delayed close timer creation");
    Require(WaitForClosedExplorer(delayed, GetTickCount64() + 5000),
        "Explorer closure after two seconds must use the remaining absorption deadline");
    const HWND retained = windows.Add();
    Require(!IsWindowVisible(retained) &&
        !WaitForClosedExplorer(retained, GetTickCount64() + 40) && IsWindow(retained),
        "hidden but live source must fail at the shared deadline");
    PostMessageW(retained, WM_CLOSE, 0, 0);
    Require(!WaitForClosedExplorer(retained, GetTickCount64()),
        "expired absorption deadline must not restart for another source");
    Require(WaitForClosedExplorer(retained, GetTickCount64() + 1000), "posted close must be dispatched");
    Require(WaitForClosedExplorer(retained, GetTickCount64()), "already destroyed source is closed");
    const HWND interrupted = windows.Add();
    PostQuitMessage(23);
    Require(!WaitForClosedExplorer(interrupted, GetTickCount64() + 1000), "quit must interrupt close wait");
    MSG quit{};
    Require(PeekMessageW(&quit, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE) && quit.wParam == 23,
        "close wait must preserve quit message");
}

// Only relay a real move of the dedicated fixture. Never observe other Explorer threads.
static HWND dragFixture = nullptr;
static bool dragReleased = false;
static void CALLBACK ObserveFixtureMove(HWINEVENTHOOK, DWORD, HWND window, LONG, LONG, DWORD, DWORD) {
    if (window == dragFixture) dragReleased = true;
}

static void WaitForFixtureDrag(State& state, ReviewWindows& windows, HWND source, const std::wstring& location) {
    const HWND host = state.explorer;
    ShowWindow(host, SW_RESTORE);
    ShowWindow(source, SW_RESTORE);
    Require(SetWindowPos(host, HWND_TOP, 40, 260, 800, 420, SWP_SHOWWINDOW) &&
        SetWindowPos(source, HWND_TOP, 240, 60, 800, 440, SWP_SHOWWINDOW), "position drag fixtures");
    state.tabBar = windows.Add(L"STATIC", host);
    Require(SetWindowLongPtrW(state.tabBar, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(TabBarProc)) != 0,
        "install absorption bar procedure");
    PositionTabBar();
    Require(IsWindowVisible(state.tabBar), "drag target not visible");
    DWORD process = 0;
    const DWORD thread = GetWindowThreadProcessId(source, &process);
    Require(thread && process, "missing drag source thread");
    dragFixture = source;
    dragReleased = false;
    struct Hook {
        HWINEVENTHOOK value;
        ~Hook() { if (value) UnhookWinEvent(value); dragFixture = nullptr; }
    } hook{SetWinEventHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, nullptr,
        ObserveFixtureMove, process, thread, WINEVENT_OUTOFCONTEXT)};
    Require(hook.value != nullptr, "install move-end hook");
    std::cout << "Drag the upper SelectionFixture title bar to the absorption box within 90 seconds." << std::endl;
    const ULONGLONG until = GetTickCount64() + 90000;
    while (!dragReleased && GetTickCount64() < until) {
        MSG message{};
        if (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) break;
            DispatchMessageW(&message);
        } else MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
    }
    Require(dragReleased, "no source move-end event");
    for (HWND window : {host, source}) {
        Microsoft::WRL::ComPtr<IWebBrowser2> browser;
        std::wstring actual;
        Require(native_tabbar::FindExplorerBrowser(window, browser.GetAddressOf()) &&
            native_tabbar::ReadExplorerLocation(browser.Get(), actual) && _wcsicmp(actual.c_str(), location.c_str()) == 0,
            "drag fixture changed or unreadable during gesture");
    }
    HandleExplorerMoveSizeEnd(source);
    Require(state.pendingSource == source || state.absorbCandidate == source, "drop outside visible absorption box");
}

int RunLiveAbsorptionRegression(int argc, wchar_t** argv) {
    // Flush before blocking Shell calls. The regression runner can terminate
    // a timed-out process before buffered output or the final result is written.
    const ULONGLONG started = GetTickCount64();
    const auto stage = [started](const char* name, const char* role = nullptr) {
        std::cout << "absorption elapsed_ms=" << (GetTickCount64() - started) << " stage=" << name;
        if (role) std::cout << " window=" << role;
        std::cout << std::endl;
    };
    const bool burst = argc == 7 && wcscmp(argv[1], L"--live-desktop-burst") == 0;
    const bool external = argc == 6 && wcscmp(argv[1], L"--live-external-independence") == 0;
    const bool existing = external && wcscmp(argv[5], L"reuse") == 0;
    stage("initialize-ole");
    if ((!burst && !external && argc != 5) || FAILED(OleInitialize(nullptr))) return 2;
    struct OleGuard { ~OleGuard() { OleUninitialize(); } } ole;
    try {
        const HWND host = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[2], nullptr, 10)));
        const HWND source = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[3], nullptr, 10)));
        const HWND later = burst ? reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[4], nullptr, 10))) : nullptr;
        const HWND third = burst ? reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[5], nullptr, 10))) : nullptr;
        const std::wstring location = argv[burst ? 6 : 4];
        stage("validate-windows");
        Require(!burst || (third != host && third != source && third != later && IsExplorer(third)), "distinct third Explorer required");
        Require(!burst || (later != host && later != source && IsExplorer(later)), "distinct later Explorer required");
        Require(host != source && IsExplorer(host) && IsExplorer(source), "distinct Explorer windows required");
        native_tabbar::ShellExplorer reader(true);
        for (HWND window : (burst ? std::vector<HWND>{host, source, later, third} : std::vector<HWND>{host, source})) {
            IWebBrowser2* browser = nullptr;
            const char* role = window == host ? "host" : window == source ? "source" : window == later ? "second" : "third";
            stage("find-browser", role);
            Require(native_tabbar::FindExplorerBrowser(window, &browser), "live browser missing");
            std::wstring actual;
            stage("read-location", role);
            const bool read = native_tabbar::ReadExplorerLocation(browser, actual);
            browser->Release();
            Require(read && _wcsicmp(actual.c_str(), location.c_str()) == 0, "live location mismatch");
            std::vector<std::wstring> selected;
            bool known = false;
            stage("read-selection", role);
            Require(reader.GetSelectedItems(window, selected, &known) && known &&
                selected == (external && window == source ? std::vector<std::wstring>{location + L"\\A.txt"} : std::vector<std::wstring>{}),
                "live source selection fixture mismatch");
        }
        stage("prepare-tabs");
        ReviewWindows windows;
        State state; g_state = &state;
        struct Clear { ~Clear() { RestoreAllDesktopCandidates(); g_state = nullptr; } } clear;
        state.explorer = host;
        if (IsControlPanelRootLocation(location)) state.controlPanelExplorer = host;
        else state.normalExplorer = host;
        Require(state.explorerLocation.Assign(location), "location fixture allocation");
        Require(state.tabState.AddNew(external ? L"C:\\Windows" : location), "live initial tab");
        if (existing) Require(state.tabState.AddNew(location), "live existing external tab");
        if (external) {
            stage("check-independence");
            state.tabState.SetActiveIndex(0);
            state.initialHostDiscovery = false;
            const auto originalTabs = state.tabState.Paths();
            const HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            Require(taskbar != nullptr, "live taskbar missing");
            for (HWND origin : {taskbar, host, windows.Add()}) {
                state.newExplorerWindows.clear();
                state.shownOutsideDesktopLaunch.clear();
                state.lastForeground = origin;
                WinEventProc(nullptr, EVENT_OBJECT_CREATE, source, OBJID_WINDOW, CHILDID_SELF, 0, 0);
                WinEventProc(nullptr, EVENT_OBJECT_SHOW, source, OBJID_WINDOW, CHILDID_SELF, 0, 0);
                WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, source, OBJID_WINDOW, CHILDID_SELF, 0, 0);
                ProcessPendingAbsorption();
                Require(!state.desktopCandidate && state.desktopCandidates.empty() && !state.pendingSource &&
                    state.parkedCandidates.empty() && IsWindow(source) && IsWindowVisible(source) &&
                    state.tabState.Paths() == originalTabs && state.tabState.ActiveIndex() == 0,
                    "live non-desktop launch was absorbed or changed tabs");
            }
            std::vector<std::wstring> selected;
            bool known = false;
            Require(reader.GetSelectedItems(source, selected, &known) && known &&
                selected == std::vector<std::wstring>{location + L"\\A.txt"}, "independent source lost selection");
            Require(IsWindow(host), "independent launch closed host");
            stage("verified");
            std::cout << "PASS live independent launch: taskbar, Explorer, other app; source and selection retained\n";
            return 0;
        }
        if (burst) {
            state.initialHostDiscovery = false;
            state.lastForeground = windows.Add(L"SysListView32");
            WinEventProc(nullptr, EVENT_SYSTEM_FOREGROUND, source, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            WinEventProc(nullptr, EVENT_OBJECT_CREATE, source, OBJID_WINDOW, CHILDID_SELF, 0, 0);
        }
        const bool drag = wcscmp(argv[1], L"--live-drag-absorption") == 0;
        if (drag) WaitForFixtureDrag(state, windows, source, location);
        bool accepted = false;
        stage("request-absorption");
        const ULONGLONG deadline = GetTickCount64() + 12000;
        while (!accepted && GetTickCount64() < deadline) {
            if (drag || burst || external) {
                if (!state.pendingSource) ProcessPendingAbsorption();
                accepted = state.pendingSource == source;
            } else accepted = AbsorbExplorer(source, false);
            if (!accepted) Sleep(20);
        }
        Require(accepted, "live absorption was not accepted");
        stage("confirm-absorption");
        if (burst) {
            WinEventProc(nullptr, EVENT_OBJECT_CREATE, later, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            std::cout << "Later CREATE while first pending: captured=" << (state.desktopCandidate == later) << '\n';
            Require(state.desktopCandidate == later, "later desktop CREATE was dropped during pending absorption");
            WinEventProc(nullptr, EVENT_OBJECT_SHOW, source, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            Require(state.desktopCandidate == later, "repeated source event overwrote later launch");
            while (state.pendingSource == source && GetTickCount64() < deadline) {
                PollExplorer(); Sleep(20);
            }
            Require(state.pendingSource != source, "first absorption did not complete before third CREATE");
            state.lastForeground = host; // No new desktop foreground event between the launches.
            WinEventProc(nullptr, EVENT_OBJECT_CREATE, third, OBJID_WINDOW, CHILDID_SELF, 0, 0);
            const bool captured = state.desktopCandidate == third || std::any_of(
                state.desktopCandidates.begin(), state.desktopCandidates.end(),
                [third](const auto& queued) { return queued.first == third; });
            std::cout << "Third CREATE after first completion: captured=" << captured << '\n';
            Require(captured, "third launch after first completion was dropped");
        }
        bool saving = false;
        while ((state.pendingSource || state.desktopCandidate || !state.desktopCandidates.empty()) && GetTickCount64() < deadline) {
            if (drag) {
                // The visible bar is owned by Explorer. Keep servicing its window messages during navigation.
                MSG message{};
                while (GetTickCount64() < deadline && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                    Require(message.message != WM_QUIT, "quit during drag absorption");
                    DispatchMessageW(&message);
                }
            }
            PollExplorer();
            if (drag && !saving && state.absorptionSave) {
                saving = true;
                stage("saving-drag");
            }
            Sleep(20);
        }
        if (drag) std::cout << "drag pending=" << (state.pendingSource != nullptr)
            << " tabs=" << state.tabState.Paths().size() << std::endl;
        Require(!state.pendingSource && state.tabState.Paths().size() == (burst ? 1U : 2U),
            "live empty selection absorption cancelled or timed out");
        stage("wait-for-close", "source");
        Require(WaitForClosedExplorer(source, deadline), "live absorption did not close source");
        if (burst) {
            stage("wait-for-close", "second");
            Require(WaitForClosedExplorer(later, deadline), "later desktop source remained open");
            stage("wait-for-close", "third");
            Require(WaitForClosedExplorer(third, deadline), "third desktop source remained open");
        }
        Require(IsWindow(host), "live absorption closed host");
        stage("verified");
        std::cout << (burst ? "PASS live desktop burst: all three sources closed, existing tab reused\n"
            : "PASS live empty-selection absorption and source closure\n");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL live absorption: " << error.what() << '\n';
        return 1;
    }
}

void RunShortcutPathLengthTests() {
    Require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "long shortcut COM");
    struct ComGuard { ~ComGuard() { CoUninitialize(); } } com;
    Require(CreateDirectoryW(native_tabbar::UserDataDirectory().c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS,
        "long shortcut profile");
    std::wstring directory = native_tabbar::UserDataDirectory() + L"\\long-link-";
    Require(directory.size() <= 220, "long shortcut fixture root exceeds test boundary");
    directory.append(220 - directory.size(), L'a');
    Require(CreateDirectoryW(directory.c_str(), nullptr) != FALSE, "long shortcut directory");
    const std::wstring target = directory + L"\\test.lnk";
    struct Cleanup {
        std::wstring target, directory;
        ~Cleanup() { DeleteFileW(target.c_str()); RemoveDirectoryW(directory.c_str()); }
    } cleanup{target, directory};
    const DWORD result = native_tabbar::SaveShellShortcut(L"C:\\Windows", target);
    if (result != ERROR_SUCCESS) throw std::runtime_error("long shortcut error=" + std::to_string(result));
    Require(target.size() == 229 && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES,
        "long shortcut was not published");
    Require(native_tabbar::SaveShellShortcut(L"C:\\Windows\\System32", target) == ERROR_ALREADY_EXISTS,
        "long shortcut collision was overwritten");
    IShellLinkW* link = nullptr; IPersistFile* file = nullptr;
    HRESULT loaded = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
    if (SUCCEEDED(loaded)) loaded = link->QueryInterface(IID_PPV_ARGS(&file));
    if (SUCCEEDED(loaded)) loaded = file->Load(target.c_str(), STGM_READ);
    wchar_t path[MAX_PATH]{};
    if (SUCCEEDED(loaded)) loaded = link->GetPath(path, ARRAYSIZE(path), nullptr, SLGP_RAWPATH);
    if (file) file->Release(); if (link) link->Release();
    Require(SUCCEEDED(loaded) && _wcsicmp(path, L"C:\\Windows") == 0, "long shortcut target changed");
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((directory + L"\\*.tmp.lnk").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) FindClose(search);
    Require(search == INVALID_HANDLE_VALUE, "long shortcut temporary leaked");
}