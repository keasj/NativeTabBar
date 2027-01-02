#include "../NativeTabBar/TabState.h"
#include "../NativeTabBar/NativeSettings.h"
#include "../NativeTabBar/ShellExplorer.h"
#include <iostream>
#include <future>
#include <thread>
#include <algorithm>
#include <stdexcept>
#include <windows.h>
#include <psapi.h>
#include <shlwapi.h>
#include <fstream>
#include <wincrypt.h>
#include "../NativeTabBar/UserDataPath.h"

using native_tabbar::TabState;

void Check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(std::string(message) + " (Win32=" + std::to_string(GetLastError()) + ")");
}

// These tests inject foreground activation but inspect real HWND stacking. Keep
// unrelated input-desktop windows out of that Z order, including during minimize.
template<void (*Test)()>
void RunOnTestDesktop() {
    HDESK desktop = nullptr;
    std::packaged_task<void()> run([&desktop] {
        const std::wstring name = L"NativeTabBar-ZOrder-" + std::to_wstring(GetCurrentProcessId());
        desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0,
            DESKTOP_CREATEWINDOW | DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE, nullptr);
        Check(desktop && SetThreadDesktop(desktop), "could not select the Z-order test desktop");
        Test();
    });
    std::thread worker(std::ref(run));
    worker.join();
    if (desktop) Check(CloseDesktop(desktop) != FALSE, "could not close the Z-order test desktop");
    run.get_future().get();
}

// Exercise the public history primitives in the same order as the UI restore loop.
// Shell navigation/commit failures are covered by RuntimeTests.cpp.
static bool RestoreLatestBatchForTest(TabState& tabs) {
    auto indices = tabs.LastClosedBatchIndices();
    if (indices.empty()) return false;
    size_t first = static_cast<size_t>(-1);
    for (size_t i = 0; i < indices.size(); ++i) {
        const size_t index = indices[i];
        if (!tabs.ReopenClosed(index)) return false;
        const size_t inserted = tabs.ActiveIndex();
        if (first == static_cast<size_t>(-1)) first = inserted;
        else if (inserted <= first) ++first;
        for (size_t j = i + 1; j < indices.size(); ++j)
            if (indices[j] > index) --indices[j];
    }
    return tabs.ActiveIndex() == first || tabs.SetActiveIndex(first);
}

void IndependentUserData() {
    const std::wstring other = native_tabbar::UserDataDirectory(L"KjTabBar");
    Check(CreateDirectoryW(other.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS, "other app fixture directory");
    const std::pair<const wchar_t*, const char*> fixtures[] = {
        {L"settings.xml", "<Settings><FontFamily>OtherApp</FontFamily><FontSize>24</FontSize><IsBold>true</IsBold></Settings>"},
        {L"tabs.txt", "C:\\Windows\r\nC:\\Windows\\System32\r\n"},
        {L"tabs.active.txt", "index=1\r\n"}
    };
    for (const auto& fixture : fixtures) {
        std::ofstream output(other + L"\\" + fixture.first, std::ios::binary);
        output << fixture.second;
        Check(output.good(), "other app fixture write");
    }
    native_tabbar::NativeSettings settings;
    const native_tabbar::NativeSettings defaults;
    settings.Load();
    Check(settings.FontFamily() == defaults.FontFamily() && settings.fontSize == defaults.fontSize &&
        settings.bold == defaults.bold, "imported other app settings");
    TabState empty;
    Check(!empty.Load() && empty.Paths().empty() && !empty.IsSaveBlocked(), "imported other app tabs");
    for (const auto& fixture : fixtures)
        Check(GetFileAttributesW(native_tabbar::UserDataFile(fixture.first).c_str()) == INVALID_FILE_ATTRIBUTES,
            "copied other app data");

    const std::wstring home = L"::{F874310E-B6B7-47DC-BC84-B9E6B38F5903}";
    TabState initial;
    Check(initial.AddNew(home) && initial.Save(), "save own Home snapshot");
    TabState restored;
    Check(restored.Load() && restored.Paths().size() == 1 && restored.Paths()[0] == home &&
        restored.ActiveIndex() == 0, "other app tabs replaced own Home snapshot");
    Check(GetFileAttributesW(native_tabbar::UserDataFile(L"tabs.legacy-migrated").c_str()) == INVALID_FILE_ATTRIBUTES,
        "created migration marker");
    settings.SetFontFamily(L"Consolas");
    settings.fontSize = 16;
    Check(settings.Save(), "save own settings");
    native_tabbar::NativeSettings loaded;
    loaded.Load();
    Check(loaded.FontFamily() == settings.FontFamily() && loaded.fontSize == settings.fontSize, "own settings round trip");
    for (const auto& fixture : fixtures) {
        const std::wstring path = other + L"\\" + fixture.first;
        std::ifstream input(path, std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(input)), {});
        Check(text == fixture.second, "modified other app data");
        input.close();
        DeleteFileW(path.c_str());
        DeleteFileW(native_tabbar::UserDataFile(fixture.first).c_str());
    }
    DeleteFileW(native_tabbar::UserDataFile(L"tabs.snapshot.txt").c_str());
    RemoveDirectoryW(other.c_str());
}

void SettingsSizeBoundary() {
    const std::wstring path = native_tabbar::UserDataFile(L"settings.xml");
    const std::string original = "<Settings><FontFamily><![CDATA[" + std::string(220000, '&') +
        "]]></FontFamily><FontSize>14</FontSize></Settings>";
    { std::ofstream out(path, std::ios::binary); out << original; }
    native_tabbar::NativeSettings settings;
    settings.Load();
    Check(settings.fontSize == 14 && settings.FontFamily().size() == 220000, "settings fixture did not load");
    settings.fontSize = 15;
    Check(!settings.Save() && GetLastError() == ERROR_FILE_TOO_LARGE, "expanded XML exceeded the read limit");
    {
        std::ifstream in(path, std::ios::binary);
        Check(std::string((std::istreambuf_iterator<char>(in)), {}) == original, "oversize save replaced original XML");
    }

    settings.SetFontFamily(L"A");
    Check(settings.Save(), "smaller settings retry failed");
    std::ifstream savedSettings(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = savedSettings.tellg();
    savedSettings.close();
    Check(size > 0 && size < 1024 * 1024, "unexpected settings fixture size");
    Check(settings.SetFontFamily(std::wstring(1 + 1024 * 1024 - static_cast<size_t>(size), L'A')), "exact-size font fixture");
    Check(settings.Save(), "exactly 1 MiB should save");
    native_tabbar::NativeSettings loaded;
    loaded.Load();
    Check(loaded.FontFamily() == settings.FontFamily() && loaded.fontSize == 15, "exactly 1 MiB did not reload");
    Check(loaded.SetFontFamily(std::wstring(loaded.FontFamily()) + L'A'), "oversize font fixture");
    Check(!loaded.Save() && GetLastError() == ERROR_FILE_TOO_LARGE, "accepted settings one byte over limit");
    DeleteFileW(path.c_str());
}

void SettingsConflict() {
    native_tabbar::NativeSettings first, second;
    first.Load();
    second.Load();
    first.bold = !first.bold;
    Check(first.Save(), "initial settings edit failed");
    second.fontSize = 24;
    Check(!second.Save() && GetLastError() == ERROR_REVISION_MISMATCH, "stale settings replaced another session's edit");
    native_tabbar::NativeSettings latest;
    latest.Load();
    Check(latest.bold == first.bold && latest.fontSize == first.fontSize, "conflict changed saved settings");
    second.Load();
    second.fontSize = 24;
    Check(second.Save(), "settings retry after reload failed");
    latest.Load();
    Check(latest.bold == first.bold && latest.fontSize == 24, "settings retry lost either edit");
}

void SettingsIgnoreComments() {
    const std::wstring path = native_tabbar::UserDataFile(L"settings.xml");
    std::ofstream out(path, std::ios::binary);
    out << "<Settings><!-- previous settings:\r\n<FontSize>9</FontSize><IsBold>true</IsBold> -->"
           "<FontSize>24</FontSize><!-- <FontFamily>Old</FontFamily> -->"
           "<FontFamily>A&amp;B</FontFamily><IsItalic>true</IsItalic></Settings>";
    out.close();
    Check(!out.fail(), "write commented settings fixture");
    native_tabbar::NativeSettings settings;
    settings.Load();
    DeleteFileW(path.c_str());
    Check(settings.fontSize == 24 && !settings.bold && settings.italic && settings.FontFamily() == L"A&B",
        "commented settings affected active or missing elements");
}

void SettingsXmlStructure() {
    const std::wstring path = native_tabbar::UserDataFile(L"settings.xml");
    std::ofstream out(path, std::ios::binary);
    out << "<Settings><Notes><![CDATA[<FontSize>9</FontSize>]]><IsBold>true</IsBold></Notes>"
           "<FontSize>24</FontSize><FontFamily>Segoe&#32;U&#x49;</FontFamily></Settings>";
    out.close();
    native_tabbar::NativeSettings settings;
    settings.Load();
    DeleteFileW(path.c_str());
    Check(!out.fail() && settings.fontSize == 24 && !settings.bold && settings.FontFamily() == L"Segoe UI",
        "settings used nested markup or did not decode XML characters");
}

void InvalidOperations() {
    TabState tabs;
    Check(!tabs.AddOrActivate(L""), "empty location accepted");
    Check(!tabs.SetActiveIndex(0), "empty selection accepted");
    Check(!tabs.RemoveAt(0), "empty removal accepted");
    Check(!tabs.DuplicateAt(0), "empty duplicate accepted");
    Check(tabs.Paths().empty(), "invalid operations changed state");
}

void DuplicateSurvivesPolling() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\Work");
    tabs.DuplicateAt(0);
    Check(!tabs.AddOrActivate(L"c:\\work"), "poll changed selected duplicate");
    Check(tabs.ActiveIndex() == 1, "poll selected first duplicate");
    Check(tabs.Paths().size() == 2, "poll changed tab count");
}

void ActiveLocationUpdatePreservesDuplicates() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\A");
    tabs.DuplicateAt(0);
    Check(tabs.UpdateActiveLocation(L"C:\\B"), "active location was not updated");
    Check(tabs.ActiveIndex() == 1 && tabs.Paths().size() == 2, "active location update changed tab count or selection");
    Check(tabs.Paths()[0] == L"C:\\A" && tabs.Paths()[1] == L"C:\\B", "active location update changed the wrong tab");
}

void ExistingLocationSelection() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\A");
    tabs.AddOrActivate(L"C:\\B");
    Check(tabs.AddOrActivate(L"c:\\a"), "existing location not selected");
    Check(tabs.ActiveIndex() == 0 && tabs.Paths().size() == 2, "existing location duplicated");
}

void RemoveBeforeActive() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\A");
    tabs.AddOrActivate(L"C:\\B");
    tabs.AddOrActivate(L"C:\\C");
    tabs.RemoveAt(0);
    Check(tabs.ActiveIndex() == 1 && tabs.Paths()[1] == L"C:\\C", "selection lost after removal");
}

void RemoveLast() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\A");
    tabs.AddOrActivate(L"C:\\B");
    tabs.RemoveAt(1);
    Check(tabs.ActiveIndex() == 0 && tabs.Paths().size() == 1, "last removal invalid");
    tabs.RemoveAt(0);
    Check(tabs.ActiveIndex() == 0 && tabs.Paths().empty(), "empty state invalid");
}

void DiscardAddedTab() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\A");
    tabs.AddOrActivate(L"C:\\B");
    size_t previousActive = tabs.ActiveIndex();
    {
        TabState proposed = tabs;
        Check(proposed.AddNew(L"C:\\C"), "proposed tab was not added");
        // An uncommitted proposal is discarded without changing the live state.
    }
    Check(tabs.Paths().size() == 2 && tabs.ActiveIndex() == previousActive, "discard changed existing tabs or active index");
}

void ReopenClosedTab() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\A");
    tabs.AddOrActivate(L"C:\\B");
    tabs.RemoveAt(1);
    Check(tabs.HasClosedTabs(), "closed tab history was not recorded");
    Check(RestoreLatestBatchForTest(tabs), "closed tab was not reopened");
    Check(tabs.ActiveIndex() == 1 && tabs.Paths()[1] == L"C:\\B", "reopened tab was not activated");
    Check(!tabs.HasClosedTabs(), "closed tab history was not consumed");
}

void MoveTab() {
    TabState tabs;
    tabs.AddOrActivate(L"C:\\A");
    tabs.AddOrActivate(L"C:\\B");
    tabs.AddOrActivate(L"C:\\C");
    Check(tabs.Move(0, 2), "tab was not moved");
    Check(tabs.Paths()[0] == L"C:\\B" && tabs.Paths()[2] == L"C:\\A", "tab order was not changed");
    Check(tabs.ActiveIndex() == 1, "active index was not adjusted");
}

void RejectExistingFile() {
    TabState tabs;
    Check(!tabs.AddOrActivate(L"C:\\Windows\\System32\\notepad.exe"), "file path was accepted as a tab");
    Check(tabs.Paths().empty(), "file path changed tab state");
}

namespace native_tabbar { bool TestBrowserMatchSelection(); }
void BrowserMatchSelection() { Check(native_tabbar::TestBrowserMatchSelection(), "browser selection, visibility probes or COM ownership changed"); }
void ShellTransport();

void RunRuntimeTests();
void RunFeedbackTests();
void RunReviewRuntimeTests();
void RunSecondReviewTests();
void RunThirdReviewTests();
void RunRestoreDpiShortcutTests();
void RunAvailabilityTests();
void RunTransitionPerformanceTests();
void ReviewIdentityAndSize();
void BatchHistoryRoundTrip();
void PersistenceFailures();
void RunFullReviewRegressions();
void RestoreTransportBoundaries();
void RunDesktopOriginForegroundTests();
void RunLocationCapacityTests();
void RunMetadataNotificationTests();
void RunFontBoundsTests();
void RunAdoptionHistoryTests();
void RunIconEvictionTests();
void RunOperationLifetimeTests();
void RunBackgroundMoveTests();
void RunCaptureLossTests();
void RunDesktopControlPanelTests();
void RunDesktopBeforeHostReadyTests();
void RunNormalHostForegroundBeforeCreateTests();
void RunExternalFolderFirstHostTests();
void RunReopenedControlPanelWithoutForegroundTests();
void RunControlPanelOnlyHostTests();
void RunForegroundReturnTests();
void RunCachedNormalDesktopReuseTests();
void RunAsyncComparisonTests();
void RunActiveSelectionReuseTests();
void RunQueuedFolderTimerTests();
void RunPendingComparisonStateTests();
void RunDesktopShortcutIdentityTests();

void RunDesktopAliasReuseTests();
void RunNarrowCloseTests();
void RunChildRestoreRoundTripTests();
void RunAccessDeniedPersistenceTests();
void RunGdiLifecycleTests();

void RunLegacyCommitFailureTests();
void RunControlPanelDetachReabsorptionTests();
void RunCloseAbsorptionSerializationTests();
void RunSelectionFailureAbsorptionTests();
void RunEmptySelectionAbsorptionTests();
void RunDesktopBatchPriorityTests();
void RunDesktopBatchDeadlineTests();
void RunLargeDesktopComparisonTests();
void RunPublisherLockTests();
void RunSelectionPreviewTests();
void RunBlankReorderTests();
void RunReorderInputTests();
void RunTabCaptureTests();
void RunQueuedSelectionTests();
void RunTabClickJitterTests();
void RunNavigationCompletionSelectionTests();
void RunSelectionAliasArrivalTests();

void RunKjCompatibilityTests();
void RunKjSettingsTests();
void RunKjFileWorkerTests();
void RunKjRealFileOperations();
void RunSymbolicLinkElevationTests();
void RunStalledLinkExitTests();
int CheckLiveElevationCancellation();
void CheckStalledLinkExit(bool elevated, bool finishDuringGrace);
int RunStalledLinkChild(int argc, wchar_t** argv);
void RunShortcutElevationTests();
void RunFileOperationFailureMatrixTests();
void RunLinkPartialFailureTests();
void RunHostFailureTests();
void RunLiteralTabTitleTests();
void RunSupersededAvailabilityTests();
void RunHistoryMenuTitleTests();
void RunTitleCollisionTests();
void RunTitleCacheTests();
void RunUnicodeAbbreviationTests();
void RunAsyncDropResolutionTests();
void RunBackgroundBarRestoreTests();
void RunSharedPidlValidationTests();
void RunBarCreationFailureTests();
void RunDropAcquisitionTests();
void RunDropExceptionCleanupTests();
void RunAsyncDataDropTests();
void RunCandidateRestoreFailureTests();
void RunFolderQueueLimitTests();
void UnknownLegacyProtection();
void DeletedFolderSeparators() {
    using native_tabbar::IsConfirmedDeletedFolder;
    const std::wstring folder = native_tabbar::UserDataDirectory();
    Check(CreateDirectoryW(folder.c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS, "test folder");
    const std::wstring missing = folder + L"\\absent";
    Check(!IsConfirmedDeletedFolder(missing + L"\\", ERROR_ACCESS_DENIED), "access denied treated as deletion");
    Check(!IsConfirmedDeletedFolder(missing + L"\\child\\", ERROR_PATH_NOT_FOUND), "missing parent treated as accessible");
    Check(!IsConfirmedDeletedFolder(L"C:\\", ERROR_PATH_NOT_FOUND), "drive root treated as deleted");
    Check(!IsConfirmedDeletedFolder(L"\\\\server\\share\\absent\\", ERROR_PATH_NOT_FOUND), "UNC treated as deleted");
    Check(!IsConfirmedDeletedFolder(LR"(\\?\UNC\server\share\absent)", ERROR_FILE_NOT_FOUND),
        "extended UNC treated as deleted");
    for (DWORD error : {ERROR_BAD_NETPATH, ERROR_NETNAME_DELETED, ERROR_NETWORK_UNREACHABLE, ERROR_SEM_TIMEOUT})
        Check(!IsConfirmedDeletedFolder(missing, error), "network failure treated as deletion");
    if (!native_tabbar::IsFixedDrivePath(missing)) return;
    for (const wchar_t* suffix : {L"", L"\\", L"\\\\", L"/"}) {
        const std::wstring path = missing + suffix;
        Check(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES, "missing fixture exists");
        const DWORD error = GetLastError();
        Check(IsConfirmedDeletedFolder(path, error), "trailing separator changed deletion check");
    }
    Check(IsConfirmedDeletedFolder(L"\\\\?\\" + missing + L"\\", ERROR_FILE_NOT_FOUND), "extended drive deletion");
}

void TabListTransfer();
void RunExtendedDropEffectTests();
void RunStartupUnregisterTests();
void RunExtendedDriveRestoreTests();
void RunBoundedLegacyLoadTests();
void RunBoundedTabListImportTests();
void RunTabListImportTests();
void RunImportAfterHostLossTests();
void RunRepeatedSelectionTests();
void RunSessionSaveDeadlineTests();
void RunSessionEndSettingsTests();
void RunNetworkRecoveryTests();
void RunImportDuringSaveTests();
void RunSessionEndTransferTests();
void RunUiStallRegressionTests();
void RunShellExtensionStallTests();
void RunStartupSettingsReadTests();
void RunSettingsComFailureTests();
void RunStartupPlacementRetryTests();
void RunImmediateFolderFailureTests();
void RunSharedFolderIconTests();
void RunSlowHostLaunchTests();
void RunWinEventRelayTests();
void RunPollTimerStartupTests();
void RunNormalStartupPresentationTests();
void RunFolderFailureNotificationTests();
void RunPositionCoalescingTests();
void RunMetadataWorkingSetTests();
void RunNativeMemoryTests();
void RunDiagnosticPrivacyTests();
void RunDiagnosticExceptionTests();
void RunSettingsExceptionTests();
void RunStartupExceptionTests();
void RunBackgroundTabSaveTests();
void RunSaveCostMeasurementTests();

void RunSupersededHomeReadTests();
void RunSupersededDropReadTests();
void RunModalWarningReentryTests();
void RunModalPickerReentryTests();
void RunModalDropMenuReentryTests();
void RunModalImportReentryTests();
void RunModalExportReentryTests();
void RunModalSettingsReentryTests();
void MixedHistoryGroups();
void TransientSaveReplacement();
void CapacityBoundedHistory();
void MaximumClosedHistory();
void RunCapacityHistoryRestoreTests();
void RunReadWorkerLifetimeTests();
void RunNestedModalGuardTests();
int RunLiveFileOperation(int argc, wchar_t* argv[]);

void MaximumTabCount();
void RunTabLimitAbsorptionTests();
void RunExplorerCloseDeadlineTests();
void RunDropShutdownCancellationTests();
int RunDropSourceTest(int argc, wchar_t** argv);
// Opt-in integration regression. Open a dedicated Explorer at folder, containing
// A.txt, B.txt and C.txt, and select only A.txt before invoking this command.
// Optional final argument: a second Explorer HWND in the same folder, with no selection.
// Never navigate away from the fixture folder, close the window, or modify files.
int RunLiveSelectionRegression(int argc, wchar_t** argv) {
    if (argc != 4 && argc != 5) return 2;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return 2;
    struct Uninitialize { ~Uninitialize() { CoUninitialize(); } } uninitialize;
    try {
        wchar_t* end = nullptr;
        const ULONG_PTR handle = static_cast<ULONG_PTR>(_wcstoui64(argv[2], &end, 10));
        Check(handle && end && !*end, "invalid Explorer handle");
        const HWND window = reinterpret_cast<HWND>(handle);
        const std::wstring folder = argv[3];
        IWebBrowser2* browser = nullptr;
        Check(native_tabbar::FindExplorerBrowser(window, &browser), "Explorer not found");
        std::wstring actual;
        const bool read = native_tabbar::ReadExplorerLocation(browser, actual);
        browser->Release();
        Check(read && _wcsicmp(actual.c_str(), folder.c_str()) == 0, "fixture location mismatch");
        const std::wstring a = folder + L"\\A.txt", b = folder + L"\\B.txt", c = folder + L"\\C.txt";
        const std::wstring missing = folder + L"\\R01-missing.txt";
        for (const auto& path : {a, b, c})
            Check(GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES, "missing fixture file");
        Check(GetFileAttributesW(missing.c_str()) == INVALID_FILE_ATTRIBUTES, "missing item fixture exists");
        native_tabbar::ShellExplorer shell(true);
        const auto expect = [&](std::vector<std::wstring> wanted, const char* message) {
            std::vector<std::wstring> selected;
            Check(shell.GetSelectedItems(window, selected), "read live selection");
            std::sort(selected.begin(), selected.end());
            std::sort(wanted.begin(), wanted.end());
            Check(selected == wanted, message);
        };
        expect({a}, "initial selection must be only A.txt");
        bool reused = false;
        Check(shell.Navigate(window, folder, true, &reused) && reused, "same folder was not reused");
        expect({a}, "reuse lost initial selection");
        if (argc == 5) {
            const HWND source = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(_wcstoui64(argv[4], nullptr, 10)));
            Check(source != window && native_tabbar::FindExplorerBrowser(source, &browser), "source Explorer not found");
            const bool sourceRead = native_tabbar::ReadExplorerLocation(browser, actual);
            browser->Release();
            Check(sourceRead && _wcsicmp(actual.c_str(), folder.c_str()) == 0, "source fixture location mismatch");
            std::vector<std::wstring> emptySelection;
            bool known = false;
            Check(shell.GetSelectedItems(source, emptySelection, &known) && known && emptySelection.empty(),
                "source must have a successfully read empty selection" );
            Check(shell.SelectItems(window, emptySelection), "restore empty selection failed");
            expect({}, "R-01: stale A remained after restoring an empty source selection");
        }
        Check(shell.SelectItems(window, {b}), "restore B failed");
        expect({b}, "R-01: stale A remained selected after restoring B");
        Check(shell.SelectItems(window, {a, c}), "restore multiple items failed");
        expect({a, c}, "multi-selection lost an item or retained stale B");
        Check(shell.SelectItems(window, {}), "clear multiple selected items failed");
        expect({}, "clearing multiple selected items skipped an item");
        Check(!shell.SelectItems(window, {missing, b, c}), "missing first item reported success");
        expect({b, c}, "first valid item did not replace stale selection");
        Check(!shell.SelectItems(window, {a, missing, b}), "missing middle item reported success");
        expect({a, b}, "partial failure cleared a restored item or retained stale C");
        // Exercise the production asynchronous worker/IPC path as well.
        native_tabbar::ShellExplorer parent;
        int status = 0;
        const ULONGLONG deadline = GetTickCount64() + 15000;
        while (status == 0 && GetTickCount64() < deadline) {
            status = parent.PollSelection(window, {c});
            if (status == 0) Sleep(20);
        }
        Check(status == 1, "asynchronous selection worker failed or timed out");
        expect({c}, "worker retained stale selection");
        status = 0;
        const ULONGLONG emptyDeadline = GetTickCount64() + 15000;
        while (status == 0 && GetTickCount64() < emptyDeadline) {
            status = parent.PollSelection(window, {});
            if (status == 0) Sleep(20);
        }
        Check(status == 1, "empty selection worker failed or timed out");
        expect({}, "empty selection worker retained stale selection");
        Check(shell.SelectItems(window, {a}), "restore fixture selection failed");
        expect({a}, "fixture selection not restored");
        std::cout << "PASS live Explorer selection replacement (single, multiple, missing items, worker)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL live Explorer selection: " << error.what() << '\n';
        return 1;
    }
}

int RunLiveAbsorptionRegression(int argc, wchar_t** argv);
int RunLiveLastClose(int argc, wchar_t** argv);
int RunLiveDetachOverlap(int argc, wchar_t** argv);
int RunLiveExternalFirstHost(int argc, wchar_t** argv);
int RunLiveCachedNormalReuse(int argc, wchar_t** argv);
int RunHostPaintProbe();
int RunLiveMonitorDpi();
int RunLiveTabDrag();
namespace native_tabbar { bool TestFileUrlPath(bool drop); bool TestExtendedDriveNavigation(); }
int RunLaunchExitChild(const wchar_t* mode);
void RunLaunchExitTests();
void RunSingleInstanceExitTests();
void RunShortcutPathLengthTests();
static int RunGdiSoak(const wchar_t* minutes, bool keepOle) {
    wchar_t* end = nullptr;
    const unsigned long duration = wcstoul(minutes, &end, 10);
    if (!duration || duration > 1440 || *end || wcsspn(minutes, L"0123456789") != wcslen(minutes)) {
        std::cerr << "Expected --gdi-soak-minutes 1..1440\n";
        return 2;
    }
    try {
        // Match the application's apartment lifetime while preserving the teardown stress mode.
        if (keepOle) Check(SUCCEEDED(OleInitialize(nullptr)), "soak OLE initialization failed");
        struct ApartmentGuard {
            bool active;
            ~ApartmentGuard() { if (active) OleUninitialize(); }
        } apartment{keepOle};
        const ULONGLONG start = GetTickCount64();
        unsigned batches = 0;
        do {
            RunGdiLifecycleTests();
            // Do not log or allocate while holding the default heap lock.
            HANDLE heap = GetProcessHeap();
            PROCESS_HEAP_ENTRY entry{};
            size_t busyBlocks = 0, busyBytes = 0, committedBytes = 0;
            Check(HeapLock(heap) != FALSE, "default heap lock failed");
            while (HeapWalk(heap, &entry)) {
                if (entry.wFlags & PROCESS_HEAP_REGION) committedBytes += entry.Region.dwCommittedSize;
                if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) {
                    ++busyBlocks;
                    busyBytes += entry.cbData;
                }
            }
            const DWORD walkError = GetLastError();
            const BOOL unlocked = HeapUnlock(heap);
            Check(unlocked && walkError == ERROR_NO_MORE_ITEMS, "default heap sampling failed");
            DWORD handles = 0;
            PROCESS_MEMORY_COUNTERS_EX memory{};
            memory.cb = sizeof(memory);
            Check(GetProcessHandleCount(GetCurrentProcess(), &handles) &&
                GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),
                    sizeof(memory)), "resource sampling failed");
            std::cout << "elapsed_ms=" << GetTickCount64() - start << " batches=" << ++batches
                << " handles=" << handles << " gdi=" << GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS)
                << " user=" << GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS)
                << " private_bytes=" << memory.PrivateUsage
                << " heap_busy_blocks=" << busyBlocks << " heap_busy_bytes=" << busyBytes
                << " heap_region_committed_bytes=" << committedBytes << " keep_ole=" << keepOle << std::endl;
        } while (GetTickCount64() - start < duration * 60000ULL);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}

int wmain(int argc, wchar_t* argv[]) {
    native_tabbar::ShellProcessSession shellProcesses;
    if (argc > 1 && wcscmp(argv[1], L"--gdi-soak-minutes") == 0) {
        const bool keepOle = argc == 4 && wcscmp(argv[3], L"--keep-ole") == 0;
        return argc == 3 || keepOle ? RunGdiSoak(argv[2], keepOle) : 2;
    }
    if (argc == 2 && wcscmp(argv[1], L"--live-cancel-elevation") == 0) {
        try { return CheckLiveElevationCancellation(); }
        catch (const std::exception& ex) { std::cerr << ex.what() << std::endl; return 1; }
    }
    if (argc > 1 && wcscmp(argv[1], L"--stall-link-child") == 0) return RunStalledLinkChild(argc, argv);
    if (argc == 2 && (wcscmp(argv[1], L"--live-stalled-link-exit") == 0 || wcscmp(argv[1], L"--test-stalled-link-exit") == 0)) {
        try { CheckStalledLinkExit(wcscmp(argv[1], L"--live-stalled-link-exit") == 0, false); return 0; }
        catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
    }
    if (argc > 1 && wcscmp(argv[1], L"--win-event-relay") == 0) { RunWinEventRelayTests(); return 0; }
    if (argc > 1 && wcscmp(argv[1], L"--host-paint-probe") == 0) return RunHostPaintProbe();
    if (argc == 3 && wcscmp(argv[1], L"--test-launch-exit") == 0) return RunLaunchExitChild(argv[2]);
    if (argc > 1 && wcscmp(argv[1], L"--live-unc-availability") == 0) {
        if (argc != 4 || !PathIsUNCW(argv[2]) ||
            (wcscmp(argv[3], L"unknown") && wcscmp(argv[3], L"available"))) return 2;
        const auto result = native_tabbar::RunShellTextOperation(L"available", nullptr, argv[2]);
        if (!result.succeeded) {
            std::cerr << "Availability worker failed or timed out.\n";
            return 1;
        }
        std::wcout << L"Availability=" << result.text.View() << std::endl;
        return result.text.View() == argv[3] ? 0 : 1;
    }
    if (argc == 2 && wcscmp(argv[1], L"--live-monitor-dpi") == 0) return RunLiveMonitorDpi();
    if (argc == 2 && wcscmp(argv[1], L"--live-tab-drag") == 0) return RunLiveTabDrag();
    if (argc > 1 && wcscmp(argv[1], L"--live-external-first-host") == 0) return RunLiveExternalFirstHost(argc, argv);
    if (argc > 1 && wcscmp(argv[1], L"--live-cached-normal") == 0) return RunLiveCachedNormalReuse(argc, argv);
    if (argc > 1 && (wcscmp(argv[1], L"--live-absorption") == 0 ||
        wcscmp(argv[1], L"--live-drag-absorption") == 0 || wcscmp(argv[1], L"--live-desktop-burst") == 0)) return RunLiveAbsorptionRegression(argc, argv);
    if (argc > 1 && wcscmp(argv[1], L"--live-external-independence") == 0) return RunLiveAbsorptionRegression(argc, argv);
    if (argc > 1 && wcscmp(argv[1], L"--live-last-close") == 0) return RunLiveLastClose(argc, argv);
    if (argc > 1 && wcscmp(argv[1], L"--live-detach-overlap") == 0) return RunLiveDetachOverlap(argc, argv);
    if (argc > 1 && wcscmp(argv[1], L"--live-selection") == 0) return RunLiveSelectionRegression(argc, argv);
    if (argc > 1 && wcscmp(argv[1], L"--test-drop-source") == 0) return RunDropSourceTest(argc, argv);
    if (argc > 1 && (wcscmp(argv[1], L"--live-file-operation") == 0 || wcscmp(argv[1], L"--native-create-symbolic-links") == 0))
        return RunLiveFileOperation(argc, argv);
    if (argc == 5 && wcscmp(argv[1], L"--native-shell-operation") == 0)
        return native_tabbar::RunShellOperation(argv[2], argv[3], argv[4]);
    if (argc > 1 && wcscmp(argv[1], L"--native-query-location") == 0)
        return native_tabbar::RunLocationQuery(argc == 3 ? argv[2] : nullptr);
    SetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_RUN_ID", nullptr);
    std::wcout << L"Test profile: " << native_tabbar::UserDataDirectory() << L'\n';
    struct Test { const char* name; void (*run)(); };
    const Test tests[] = {
        {"native memory and shared storage boundaries", RunNativeMemoryTests},
        {"extended drive path navigation", [] { Check(native_tabbar::TestExtendedDriveNavigation(), "Navigate2 drive path argument"); }},
        {"Explorer file URL conversion", [] { Check(native_tabbar::TestFileUrlPath(false), "Explorer file URL path"); }},
        {"drop file URL conversion", [] { Check(native_tabbar::TestFileUrlPath(true), "drop file URL path"); }},
        {"extended drive default drop effect", RunExtendedDropEffectTests},
        {"startup unregister ownership", RunStartupUnregisterTests},
        {"extended drive restore", RunExtendedDriveRestoreTests},
        {"bounded legacy restore", RunBoundedLegacyLoadTests},
        {"stalled Explorer launch shutdown", RunLaunchExitTests},
        {"single instance exit status", RunSingleInstanceExitTests},
        {"shortcut path length and collision", RunShortcutPathLengthTests},
        {"unresponsive drop shutdown cancellation", RunDropShutdownCancellationTests},
        {"maximum 255 tabs", MaximumTabCount},
        {"maximum tabs absorption preserves source", RunTabLimitAbsorptionTests},
        {"Explorer close shared deadline", RunExplorerCloseDeadlineTests},
        {"superseded home read", RunSupersededHomeReadTests},
        {"superseded drop read", RunSupersededDropReadTests},
        {"modal warning reentry", RunModalWarningReentryTests},
        {"modal picker reentry", RunModalPickerReentryTests},
        {"modal drop menu reentry", RunModalDropMenuReentryTests},
        {"modal import reentry", RunModalImportReentryTests},
        {"modal export reentry", RunModalExportReentryTests},
        {"modal settings reentry", RunModalSettingsReentryTests},
        {"mixed optional history groups", MixedHistoryGroups},
        {"read worker lifetime and capacity", RunReadWorkerLifetimeTests},
        {"nested modal close deferral", RunNestedModalGuardTests},
        {"independent user data", IndependentUserData},
        {"settings conflict across sessions", SettingsConflict},
        {"serialized settings size boundary", SettingsSizeBoundary},
        {"settings ignore XML comments", SettingsIgnoreComments},
        {"settings XML structure", SettingsXmlStructure},
        {"poll timer startup failure", RunPollTimerStartupTests},
        {"bounded tab list import", RunBoundedTabListImportTests},
        {"Kj reference compatibility", RunKjCompatibilityTests},
        {"Kj settings Save Cancel and failure", RunKjSettingsTests},
        {"Kj tracked STA file operations", RunKjFileWorkerTests},
        {"Kj real copy move shortcut", RunKjRealFileOperations},
        {"stalled link child shutdown", RunStalledLinkExitTests},
        {"Symbolic link permission elevation", RunSymbolicLinkElevationTests},
        {"Shortcut permission elevation", RunShortcutElevationTests},
        {"Copy move failure and cancellation matrix", RunFileOperationFailureMatrixTests},
        {"Link partial failure and cancellation", RunLinkPartialFailureTests},
        {"host presentation failure recovery", RunHostFailureTests},
        {"literal tab title rendering", RunLiteralTabTitleTests},
        {"superseded availability clicks", RunSupersededAvailabilityTests},
        {"history special folder display names", RunHistoryMenuTitleTests},
        {"numbered title collisions", RunTitleCollisionTests},
        {"title cache invalidation and cost", RunTitleCacheTests},
        {"Unicode abbreviation boundaries", RunUnicodeAbbreviationTests},
        {"asynchronous folder drop resolution", RunAsyncDropResolutionTests},
        {"background bar visibility restoration", RunBackgroundBarRestoreTests},
        {"shared PIDL validation bounds and cost", RunSharedPidlValidationTests},
        {"invalid operations", InvalidOperations},
        {"duplicate survives Explorer polling", DuplicateSurvivesPolling},
        {"active location update preserves duplicates", ActiveLocationUpdatePreservesDuplicates},
        {"existing location selection", ExistingLocationSelection},
        {"remove before active tab", RemoveBeforeActive},
        {"remove last tab", RemoveLast}
        ,{"discard added tab", DiscardAddedTab},
        {"reopen closed tab", ReopenClosedTab},
        {"move tab", MoveTab},
        {"reject existing file", RejectExistingFile},
        {"runtime input and display", RunRuntimeTests},
        {"bar creation failure cleanup", RunBarCreationFailureTests},
        {"drop acquisition scope and feedback", RunDropAcquisitionTests},
        {"drop exception cleanup", RunDropExceptionCleanupTests},
        {"async data drop lifecycle", RunAsyncDataDropTests},
        {"reported feedback regressions", RunFeedbackTests},
        {"review runtime regressions", RunReviewRuntimeTests},
        {"persistence failure and restoration", PersistenceFailures},
        {"Shell pipe transport and timeout", ShellTransport},
        {"single and native multi-tab browser selection", BrowserMatchSelection},
        {"second review failure boundaries", RunSecondReviewTests},
        {"identity and persistence size boundaries", ReviewIdentityAndSize},
        {"batch history compatibility", BatchHistoryRoundTrip},
        {"bounded save replacement recovery", TransientSaveReplacement},
        {"capacity bounded history commits", CapacityBoundedHistory},
        {"maximum 255 closed history entries", MaximumClosedHistory},
        {"capacity trim during history restore", RunCapacityHistoryRestoreTests},
        {"availability and stale selections", RunAvailabilityTests},
        {"cancelled launches and existing windows", RunThirdReviewTests},
        {"isolated restore, DPI layout, shortcut race", RunRestoreDpiShortcutTests},
        {"transition notification and refresh", RunTransitionPerformanceTests},
        {"full review state transitions and caches", RunFullReviewRegressions},
        {"snapshot restore transport boundaries", RestoreTransportBoundaries},
        {"desktop origin foreground transitions", RunDesktopOriginForegroundTests},
        {"RunLocationCapacityTests", RunLocationCapacityTests},
        {"RunMetadataNotificationTests", RunMetadataNotificationTests},
        {"RunFontBoundsTests", RunFontBoundsTests},
        {"RunAdoptionHistoryTests", RunAdoptionHistoryTests},
        {"RunIconEvictionTests", RunIconEvictionTests},
        {"operation result lifetime", RunOperationLifetimeTests},
        {"background host move", RunBackgroundMoveTests},
        {"mouse capture loss", RunCaptureLossTests},
        {"desktop Control Panel preserves tabs", RunDesktopControlPanelTests},
        {"desktop launches before first host readiness", RunDesktopBeforeHostReadyTests},
        {"normal host foreground before create", RunNormalHostForegroundBeforeCreateTests},
        {"external folder first host", RunExternalFolderFirstHostTests},
        {"reopened CP without desktop foreground", RunReopenedControlPanelWithoutForegroundTests},
        {"cached normal desktop reuse", RunCachedNormalDesktopReuseTests},
        {"Control Panel only host replacement", RunControlPanelOnlyHostTests},
        {"foreground return", RunForegroundReturnTests},
        {"asynchronous location equivalence", RunAsyncComparisonTests},
        {"active selection requests live view reuse", RunActiveSelectionReuseTests},
        {"queued folder transition timer", RunQueuedFolderTimerTests},
        {"pending comparison retains absorption", RunPendingComparisonStateTests},
        {"desktop shortcut identity", RunDesktopShortcutIdentityTests},
        {"desktop alias reuse", RunOnTestDesktop<RunDesktopAliasReuseTests>},
        {"narrow close hit testing", RunNarrowCloseTests},
        {"child restore round trip", RunChildRestoreRoundTripTests},
        {"access denied preserves committed state", RunAccessDeniedPersistenceTests},
        {"GDI painting and icon lifecycle", RunGdiLifecycleTests},
        {"legacy first commit rollback", RunLegacyCommitFailureTests},
        {"control panel detach reabsorption", RunControlPanelDetachReabsorptionTests},
        {"close absorption serialization", RunCloseAbsorptionSerializationTests},
        {"selection failure cancels absorption", RunOnTestDesktop<RunSelectionFailureAbsorptionTests>},
        {"empty selection and unavailable query absorption", RunEmptySelectionAbsorptionTests},
        {"desktop batch priority and stale results", RunDesktopBatchPriorityTests},
        {"cold desktop absorption deadline", RunDesktopBatchDeadlineTests},
        {"large desktop comparison", RunLargeDesktopComparisonTests},
        {"publisher serialization", RunPublisherLockTests},
        {"selection preview preserves commit and rollback", RunSelectionPreviewTests},
        {"blank row drop inserts after the row", RunBlankReorderTests},
        {"reorder resizes input area and preserves subsequent clicks", RunReorderInputTests},
        {"duplicate tab press and capture transfer", RunTabCaptureTests},
        {"latest busy click preview and serialized navigation", RunQueuedSelectionTests},
        {"tab click tolerates movement within the same tab", RunTabClickJitterTests},
        {"rapid selection cancels superseded navigation", RunNavigationCompletionSelectionTests},
        {"queued selection survives canonical arrival", RunSelectionAliasArrivalTests},
        {"unknown legacy protection", UnknownLegacyProtection},
        {"deleted folder separators", DeletedFolderSeparators},
        {"tab list file transfer", TabListTransfer},
        {"tab list replacement uses normal selection", RunTabListImportTests},
        {"import after host loss", RunImportAfterHostLossTests},
        {"repeated selection failure", RunRepeatedSelectionTests},
        {"candidate restore failure", RunCandidateRestoreFailureTests},
        {"folder queue limit notification", RunFolderQueueLimitTests},
        {"startup placement retry", RunStartupPlacementRetryTests},
        {"slow host launch confirmation", RunSlowHostLaunchTests},
        {"independent WinEvent reception", RunWinEventRelayTests},
        {"normal startup shows Explorer before restoring the saved folder", RunNormalStartupPresentationTests},
        {"folder failure cancellation notification", RunFolderFailureNotificationTests},
        {"immediate folder failure cancellation", RunImmediateFolderFailureTests},
        {"shared folder icon lifecycle", RunSharedFolderIconTests},
        {"position update coalescing", RunPositionCoalescingTests},
        {"bounded metadata working set", RunMetadataWorkingSetTests},
        {"diagnostic path privacy", RunDiagnosticPrivacyTests},
        {"diagnostic allocation exception", RunDiagnosticExceptionTests},
        {"settings allocation exception", RunSettingsExceptionTests},
        {"startup restore exception", RunStartupExceptionTests},
        {"background tab save", RunBackgroundTabSaveTests},
        {"Shell extension and Control Panel 3100 ms stalls", RunShellExtensionStallTests},
        {"UI response during 3100 ms stalls", RunUiStallRegressionTests},
        {"shared session save deadline", RunSessionSaveDeadlineTests},
        {"session end with queued settings and tab edits", RunSessionEndSettingsTests},
        {"UNC unavailable, failed query and recovery", RunNetworkRecoveryTests},
        {"import and reorder during save", RunImportDuringSaveTests},
        {"session end during tab transfer", RunSessionEndTransferTests},
        {"settings COM initialization failure", RunSettingsComFailureTests},
        {"startup settings timeout and shutdown", RunStartupSettingsReadTests},
        {"save cost and integrity", RunSaveCostMeasurementTests}
    };
    int failed = 0;
    for (const Test& test : tests) {
        try { test.run(); std::cout << "PASS " << test.name << '\n'; }
        catch (const std::exception& error) {
            ++failed;
            std::cerr << "FAIL " << test.name << ": " << error.what() << '\n';
        }
    }
    std::cout << "Test groups: " << (sizeof(tests) / sizeof(tests[0])) << ", failed: " << failed << '\n';
    return failed == 0 ? 0 : 1;
}

void PersistenceFailures() {
    const std::wstring directory = native_tabbar::UserDataDirectory();
    CreateDirectoryW(directory.c_str(), nullptr);
    const std::wstring snapshot = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    { std::ofstream output(snapshot, std::ios::binary); output << "corrupt-snapshot"; }
    TabState corrupt;
    Check(!corrupt.Load() && corrupt.IsSaveBlocked(), "corrupt snapshot did not block saving");
    corrupt.AddNew(LR"(C:\Windows)");
    Check(!corrupt.Save(), "corrupt snapshot overwritten");
    { std::ifstream input(snapshot, std::ios::binary); std::string text((std::istreambuf_iterator<char>(input)), {}); Check(text == "corrupt-snapshot", "corrupt input lost"); }
    const std::wstring recoveryFile = directory + L"\\recovery.txt";
    { std::ofstream out(recoveryFile); out << "active=1\nC:\\Windows\nC:\\"; }
    Check(corrupt.ImportTabList(recoveryFile) && corrupt.IsSaveBlocked() && !corrupt.Save(),
        "validation alone enabled saving");
    DeleteFileW(recoveryFile.c_str());
    HANDLE held = CreateFileW(snapshot.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(held != INVALID_HANDLE_VALUE, "lock backup source");
    const bool backupFailed = !corrupt.SaveImportedRecovery();
    CloseHandle(held);
    Check(backupFailed && corrupt.IsSaveBlocked(), "failed backup enabled saving");
    held = CreateFileW((snapshot + L".tmp").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(held != INVALID_HANDLE_VALUE, "lock recovery target");
    const bool commitFailed = !corrupt.SaveImportedRecovery();
    const DWORD commitError = GetLastError();
    CloseHandle(held);
    Check(commitError == ERROR_SHARING_VIOLATION, "recovery target lock was not observed");
    Check(commitFailed && corrupt.IsSaveBlocked(), "failed publication enabled saving");
    { std::ifstream input(snapshot, std::ios::binary); std::string text((std::istreambuf_iterator<char>(input)), {});
        Check(text == "corrupt-snapshot", "failed recovery replaced source"); }
    Check(corrupt.SaveImportedRecovery() && !corrupt.IsSaveBlocked(), "recovery failed");
    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW((directory + L"\\backup-*").c_str(), &data);
    int copies = 0;
    if (search != INVALID_HANDLE_VALUE) {
        do {
            std::ifstream input(directory + L"\\" + data.cFileName + L"\\tabs.snapshot.txt", std::ios::binary);
            std::string text((std::istreambuf_iterator<char>(input)), {});
            if (text == "corrupt-snapshot") ++copies;
        } while (FindNextFileW(search, &data));
        FindClose(search);
    }
    Check(copies >= 2, "recovery did not preserve distinct backups");
    TabState recovered;
    Check(recovered.Load(), "recovered state did not reload");
    Check(recovered.Paths() == corrupt.Paths(), "recovered paths changed");
    Check(recovered.ActiveIndex() == 1, "recovered selection changed");
    Check(corrupt.Save(), "recovered state did not save");
    DeleteFileW(snapshot.c_str());
    const std::wstring a = directory + LR"(\first)";
    const std::wstring b = directory + LR"(\second)";
    const std::wstring c = directory + LR"(\third)";
    CreateDirectoryW(a.c_str(), nullptr); CreateDirectoryW(b.c_str(), nullptr); CreateDirectoryW(c.c_str(), nullptr);
    TabState before; before.AddNew(a); before.AddNew(b); before.AddNew(c); before.SetActiveIndex(1);
    Check(before.Save(), "snapshot save");
    RemoveDirectoryW(a.c_str());
    TabState restored;
    Check(restored.Load() && restored.Paths()[restored.ActiveIndex()] == b, "filtered restore changed active tab");
    restored.RemoveAt(1);
    Check(restored.Save(), "closed-history save");
    TabState history;
    Check(history.Load() && history.HasClosedTabs() && RestoreLatestBatchForTest(history) && history.Paths().back() == c, "closed-history round trip");
    const std::wstring blocked = snapshot + L".tmp";
    HANDLE lock = CreateFileW(blocked.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(lock != INVALID_HANDLE_VALUE, "failure fixture lock");
    history.AddNew(b);
    Check(!history.Save() && history.NeedsSave(), "failed save not retained for retry");
    Check(GetLastError() == ERROR_SHARING_VIOLATION, "cleanup replaced the original save error");
    CloseHandle(lock);
    Check(history.Save() && !history.NeedsSave(), "save retry failed");
    const std::wstring firstTemp = native_tabbar::UserDataFile(L"tabs.txt.tmp");
    lock = CreateFileW(firstTemp.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(lock != INVALID_HANDLE_VALUE, "first temporary file lock");
    const bool savedWhileLocked = history.Save();
    const DWORD firstError = GetLastError();
    CloseHandle(lock);
    Check(!savedWhileLocked && firstError == ERROR_SHARING_VIOLATION, "later cleanup masked first-file sharing failure");
    Check(history.Save(), "first-file retry failed");
    Check(!history.AddNew(L"C:\\bad\npath"), "line injection accepted");
}

void ReviewIdentityAndSize() {
    TabState tabs; tabs.AddNew(LR"(C:\Windows\System32)"); tabs.AddNew(LR"(C:\Windows\System32\)");
    Check(!tabs.AddOrActivate(LR"(C:\Windows\System32)") && tabs.ActiveIndex() == 1, "active equivalent tab not preferred");
    tabs.AddNew(L"shell:MyComputerFolder");
    Check(!tabs.AddOrActivate(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}"), "shell alias duplicated");
    Check(tabs.AddNew(L"shell:MyComputerFolder") && tabs.Paths().size() == 4, "explicit duplicate suppressed");
    Check(tabs.Save(), "size boundary baseline save");
    const std::wstring snapshot = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    std::ifstream beforeFile(snapshot, std::ios::binary);
    std::string before((std::istreambuf_iterator<char>(beforeFile)), {}); beforeFile.close();
    tabs.AddNew(L"shell:" + std::wstring(7 * 1024 * 1024, L'A'));
    Check(!tabs.Save(), "unreadable oversized snapshot committed");
    std::ifstream afterFile(snapshot, std::ios::binary);
    std::string after((std::istreambuf_iterator<char>(afterFile)), {});
    Check(before == after, "size rejection changed committed snapshot");
}

void BatchHistoryRoundTrip() {
    const std::wstring directory = native_tabbar::UserDataDirectory();
    std::vector<std::wstring> paths;
    for (int i = 0; i < 4; ++i) { paths.push_back(directory + L"\\history-" + std::to_wstring(i)); CreateDirectoryW(paths.back().c_str(), nullptr); }
    TabState tabs; for (const auto& path : paths) tabs.AddNew(path);
    tabs.RemoveRange(1, 4);
    Check(tabs.Paths().size() == 1 && tabs.ClosedPaths().size() == 3 && tabs.Save(), "batch close/save failed");
    TabState restored; Check(restored.Load() && RestoreLatestBatchForTest(restored), "batch reload/reopen failed");
    Check(restored.Paths() == paths && restored.ActiveIndex() == 1 && !restored.HasClosedTabs(), "batch positions/order not restored");
    restored.UpdateActiveLocation(paths[0], true);
    Check(restored.ClosedPaths().size() == 1 && restored.ClosedPaths()[0] == paths[1], "navigation history missing");
    restored.UpdateActiveLocation(paths[0] + L"\\", true);
    Check(restored.ClosedPaths().size() == 1, "spelling-only update created history");
    Check(restored.ReopenClosed(0) && restored.Paths()[1] == paths[1] && restored.ActiveIndex() == 1, "individual history restoration failed");
    TabState middle; for (const auto& path : paths) middle.AddNew(path);
    middle.RemoveRange(1, 3);
    Check(RestoreLatestBatchForTest(middle) && middle.Paths() == paths &&
        middle.ActiveIndex() == 1 && !middle.HasClosedTabs(), "middle batch was not restored at original positions");
    middle.RemoveAt(0);
    Check(middle.ReopenClosed(0) && middle.Paths() == paths &&
        middle.ActiveIndex() == 0 && !middle.HasClosedTabs(), "leftmost history was not restored and selected");
    TabState shortened;
    Check(shortened.ImportRestoreState(L"ready\nv2\nactive=0\npath=" + paths[0] +
        L"\nclosedgroup=1\nclosedindex=3\nclosed=" + paths[3] +
        L"\nclosedgroup=1\nclosedindex=2\nclosed=" + paths[2]), "shortened batch fixture");
    Check(RestoreLatestBatchForTest(shortened) && shortened.Paths() == std::vector<std::wstring>{paths[0], paths[2], paths[3]} &&
        shortened.ActiveIndex() == 1, "batch beyond current end was not appended in original order");
    Check(shortened.ImportRestoreState(L"ready\nv2\nactive=0\npath=" + paths[0] +
        L"\nclosedgroup=1\nclosedindex=2\nclosed=" + paths[3]), "shortened single fixture");
    Check(shortened.ReopenClosed(0) && shortened.Paths() == std::vector<std::wstring>{paths[0], paths[3]} &&
        shortened.ActiveIndex() == 1, "single history beyond current end was not appended");
    TabState bounded;
    for (int i = 0; i < 55; ++i) { bounded.AddNew(paths[0]); bounded.RemoveAt(0); }
    Check(bounded.ClosedPaths().size() == 50, "history batch count bound failed");
    const bool boundedSaved = bounded.Save();
    const DWORD boundedSaveError = GetLastError();
    if (!boundedSaved) throw std::runtime_error("bounded history save failed (Win32=" + std::to_string(boundedSaveError) + ")");
    TabState reload; Check(reload.Load() && reload.ClosedPaths().size() == 50, "history limit not persisted");
    auto writeFixture = [&](const std::string& plain, bool oldFormat = false, const wchar_t* name = L"tabs.snapshot.txt") {
        const std::string entropyText = oldFormat ? "KjTabBar.TabState" : "NativeTabBar.TabState";
        DATA_BLOB input{ static_cast<DWORD>(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data())) };
        DATA_BLOB entropy{ static_cast<DWORD>(entropyText.size()), reinterpret_cast<BYTE*>(const_cast<char*>(entropyText.data())) }, output{};
        Check(CryptProtectData(&input, nullptr, &entropy, nullptr, nullptr, 0, &output) != FALSE, "fixture protection failed");
        DWORD length = 0;
        CryptBinaryToStringA(output.pbData, output.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &length);
        std::string encoded(length, '\0');
        const bool encodedOk = CryptBinaryToStringA(output.pbData, output.cbData, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, encoded.data(), &length) != FALSE;
        LocalFree(output.pbData);
        Check(encodedOk, "fixture encoding failed");
        if (!encoded.empty() && encoded.back() == '\0') encoded.pop_back();
        const std::string persisted = std::string(oldFormat ? "kjtb-dpapi-v1:" : "nativetabbar-dpapi-v1:") + encoded;
        std::ofstream file(native_tabbar::UserDataFile(name), std::ios::binary);
        file << persisted; file.close(); Check(!file.fail(), "fixture write failed");
        return persisted;
    };
    writeFixture("v2\nactive=0\npath=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\nclosed=shell:RecycleBinFolder");
    TabState flat; Check(flat.Load() && RestoreLatestBatchForTest(flat) && flat.Paths().size() == 2 && flat.ActiveIndex() == 1,
        "old flat v2 history no longer loads/appends");
    writeFixture("v2\nactive=1\npath=C:.\npath=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\nclosed=d:relative\nclosed=shell:RecycleBinFolder");
    TabState filtered;
    Check(filtered.Load() && filtered.Paths().size() == 1 && filtered.ActiveIndex() == 0 &&
        filtered.ClosedPaths().size() == 1 && filtered.ClosedPaths()[0] == L"shell:RecycleBinFolder",
        "drive-relative snapshot entries survived restore");
    const std::string oldSnapshot = "v2\nactive=1\npath=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\npath=::{645FF040-5081-101B-9F08-00AA002F954E}\nclosedindex=0\nclosedgroup=1\nclosed=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
    writeFixture(oldSnapshot, true);
    TabState old;
    Check(old.Load(), "own old snapshot decode failed");
    Check(!old.IsSaveBlocked(), "own old snapshot save blocked");
    Check(old.Paths().size() == 2, "own old snapshot path count changed");
    Check(old.ActiveIndex() == 1 && old.ClosedPaths().size() == 1, "own old snapshot selection/history changed");
    Check(old.Save(), "own old snapshot could not be saved in new format");
    for (const wchar_t* name : {L"tabs.snapshot.txt", L"tabs.txt", L"tabs.active.txt"}) {
        std::ifstream saved(native_tabbar::UserDataFile(name), std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(saved)), {});
        Check(text.rfind("nativetabbar-dpapi-v1:", 0) == 0, "save retained old format");
    }
    TabState converted;
    Check(converted.Load() && converted.Paths() == old.Paths() && converted.ActiveIndex() == old.ActiveIndex() &&
        converted.ClosedPaths() == old.ClosedPaths(), "format conversion changed tab state");
    Check(RestoreLatestBatchForTest(converted) && converted.ActiveIndex() == 0, "converted history lost original position");
    DeleteFileW(native_tabbar::UserDataFile(L"tabs.snapshot.txt").c_str());
    writeFixture("::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\n::{645FF040-5081-101B-9F08-00AA002F954E}", true, L"tabs.txt");
    writeFixture("index=1", true, L"tabs.active.txt");
    TabState oldList;
    oldList.AddNew(L"shell:MyComputerFolder"); oldList.RemoveAt(0);
    Check(oldList.Load() && !oldList.HasClosedTabs() && oldList.Paths().size() == 2 && oldList.ActiveIndex() == 1 && oldList.Save(),
        "own old list or selection did not load/save");
    writeFixture("v2\nactive=0\npath=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\nclosedindex=0\nclosed=\nclosed=shell:RecycleBinFolder");
    TabState skipped;
    Check(skipped.Load() && RestoreLatestBatchForTest(skipped) && skipped.ActiveIndex() == 1, "skipped history leaked insertion index");
    for (const std::string& invalid : {std::string("-1"), std::string("18446744073709551616")}) {
        writeFixture("v2\nactive=0\npath=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\nclosedindex=" + invalid + "\nclosed=shell:RecycleBinFolder");
        TabState numeric;
        Check(!numeric.Load() && numeric.IsSaveBlocked(), "invalid history number accepted");
    }
    for (const std::string invalid : {"abc", "-1", "", "1tail", "4294967296"}) {
        const auto original = writeFixture("v2\nactive=" + invalid + "\npath=C:\\Windows");
        TabState malformed;
        Check(!malformed.Load() && malformed.IsSaveBlocked() && !malformed.Save(),
            "malformed snapshot active index did not block saving");
        std::ifstream file(native_tabbar::UserDataFile(L"tabs.snapshot.txt"), std::ios::binary);
        Check(std::string((std::istreambuf_iterator<char>(file)), {}) == original, "malformed snapshot overwritten");
    }
    std::string oversized = "v2\nactive=0";
    for (int i = 0; i < 256; ++i) oversized += "\npath=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
    const std::string oversizedSaved = writeFixture(oversized);
    TabState oversizedState;
    Check(!oversizedState.Load() && oversizedState.IsSaveBlocked() && !oversizedState.Save(), "oversize snapshot not protected");
    { std::ifstream input(native_tabbar::UserDataFile(L"tabs.snapshot.txt"), std::ios::binary);
      Check(std::string((std::istreambuf_iterator<char>(input)), {}) == oversizedSaved, "oversize snapshot overwritten"); }
    const std::wstring missingPath = directory + L"\\missing-snapshot-limit-folder";
    Check(GetFileAttributesW(missingPath.c_str()) == INVALID_FILE_ATTRIBUTES, "missing path fixture exists");
    const int missingLength = WideCharToMultiByte(CP_UTF8, 0, missingPath.data(), static_cast<int>(missingPath.size()), nullptr, 0, nullptr, nullptr);
    Check(missingLength > 0, "missing path UTF-8 length");
    std::string missingUtf8(missingLength, '\0');
    Check(WideCharToMultiByte(CP_UTF8, 0, missingPath.data(), static_cast<int>(missingPath.size()), missingUtf8.data(), missingLength, nullptr, nullptr) == missingLength,
        "missing path UTF-8 conversion");
    for (bool oldFormat : {false, true}) {
        for (int count : {255, 256}) {
            for (int missingIndex : {0, count / 2, count - 1}) {
                std::string mixed = "v2\nactive=" + std::to_string(missingIndex);
                for (int i = 0; i < count; ++i)
                    mixed += "\npath=" + (i == missingIndex ? missingUtf8 : "::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
                const std::string persisted = writeFixture(mixed, oldFormat);
                TabState mixedState;
                if (count == 256) {
                    Check(!mixedState.Load() && mixedState.IsSaveBlocked() && !mixedState.Save(), "filtered oversize snapshot not protected");
                    std::ifstream input(native_tabbar::UserDataFile(L"tabs.snapshot.txt"), std::ios::binary);
                    Check(std::string((std::istreambuf_iterator<char>(input)), {}) == persisted, "filtered oversize snapshot overwritten");
                } else {
                    Check(mixedState.Load() && !mixedState.IsSaveBlocked() && mixedState.Paths().size() == 254 &&
                        mixedState.ActiveIndex() == static_cast<size_t>((std::min)(missingIndex, count - 2)) && mixedState.Save(),
                        "within-limit snapshot filtering or selection changed");
                }
            }
        }
        std::string multipleMissing = "v2\nactive=0";
        for (int i = 0; i < 256; ++i)
            multipleMissing += i % 2 == 0 ? "\npath=" : "\npath=::{20D04FE0-3AEA-1069-A2D8-08002B30309D}";
        const std::string persisted = writeFixture(multipleMissing, oldFormat);
        TabState multipleState;
        Check(!multipleState.Load() && multipleState.IsSaveBlocked() && !multipleState.Save(), "multiple filtered paths bypassed snapshot limit");
        std::ifstream input(native_tabbar::UserDataFile(L"tabs.snapshot.txt"), std::ios::binary);
        Check(std::string((std::istreambuf_iterator<char>(input)), {}) == persisted, "multiple filtered paths changed snapshot bytes");
    }
    const auto snapshotFile = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    const auto expectBlocked = [&](const std::string& original) {
        TabState damaged;
        Check(!damaged.Load() && damaged.IsSaveBlocked() && !damaged.Save(), "NTB-002: malformed snapshot accepted");
        std::ifstream input(snapshotFile, std::ios::binary);
        Check(std::string((std::istreambuf_iterator<char>(input)), {}) == original, "NTB-002: damaged bytes overwritten");
    };
    for (bool legacy : {false, true}) {
        for (const char* invalid : {"v2", "v2\npath=C:\\Windows", "v2\nactive=0\nactive=0",
                "v2\nactive=1\npath=C:\\Windows", "v2\nactive=1", "v2\nactive=0\npath=",
                "v2\nactive=0\nclosedgroup=1\npath=C:\\Windows\nclosed=shell:Desktop",
                "v2\nactive=0\npatX=C:\\Windows", "v2\nactive=0\nclosedgroup=1",
                "v2\nactive=0\nclosedindex=0\nclosedindex=1\nclosed=shell:Desktop"}) {
            expectBlocked(writeFixture(invalid, legacy));
        }
        expectBlocked(writeFixture(std::string("v2\nactive=0\nclosedgroup=1") + '\0' + "bad\nclosed=shell:Desktop", legacy));
        const std::string original = writeFixture("v2\nactive=0", legacy);
        TabState empty;
        Check(empty.Load() && empty.Paths().empty() && !empty.IsSaveBlocked(), "valid empty snapshot rejected");
        for (const auto& suffix : {std::string(1, '\0') + "junk", std::string("!junk")}) {
            std::ofstream out(snapshotFile, std::ios::binary);
            out << original << suffix;
            out.close();
            Check(!out.fail(), "snapshot suffix fixture");
            expectBlocked(original + suffix);
        }
    }
    const std::string corrupt = "kjtb-dpapi-v1:invalid";
    { std::ofstream output(native_tabbar::UserDataFile(L"tabs.snapshot.txt"), std::ios::binary); output << corrupt; }
    TabState broken;
    Check(!broken.Load() && broken.IsSaveBlocked() && !broken.Save(), "corrupt old snapshot was not protected");
    { std::ifstream input(native_tabbar::UserDataFile(L"tabs.snapshot.txt"), std::ios::binary);
      Check(std::string((std::istreambuf_iterator<char>(input)), {}) == corrupt, "corrupt old snapshot overwritten"); }
    const std::string unknown = writeFixture("v1\nunknown-schema");
    TabState version; Check(!version.Load() && version.IsSaveBlocked() && !version.Save(), "unknown version overwritten");
    std::ifstream file(native_tabbar::UserDataFile(L"tabs.snapshot.txt"), std::ios::binary);
    Check(std::string((std::istreambuf_iterator<char>(file)), {}) == unknown, "unknown version bytes changed");
}

void RestoreTransportBoundaries() {
    TabState baseline; baseline.AddNew(L"shell:MyComputerFolder");
    Check(baseline.Save(), "transport baseline save");
    const std::wstring path = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    auto read = [&]() { std::ifstream file(path, std::ios::binary); return std::string((std::istreambuf_iterator<char>(file)), {}); };
    const std::string before = read();
    TabState large;
    large.AddNew(L"shell:" + std::wstring(5 * 1024 * 1024, L'A'));
    Check(large.ExportRestoreState().size() * sizeof(wchar_t) > 8 * 1024 * 1024, "fixture did not cross transport limit");
    Check(!large.Save() && large.NeedsSave(), "saved state exceeding restore transport bound");
    Check(read() == before, "transport rejection replaced committed data");
    // Exercise both sides of the exact UTF-16 import boundary without shell validation.
    const size_t limit = 8 * 1024 * 1024 / sizeof(wchar_t);
    std::wstring boundary = L"ready\nv2\nactive=0\npath=shell:";
    boundary.append(limit - boundary.size(), L'A');
    TabState imported;
    Check(imported.ImportRestoreState(boundary), "exact restore limit rejected");
    boundary += L'A';
    Check(!imported.ImportRestoreState(boundary) && imported.IsSaveBlocked(), "oversize restore accepted");
    TabState observed; observed.AddNew(L"shell:MyComputerFolder");
    const auto original = observed.ExportRestoreState();
    Check(!observed.AddNew(L"C:") && !observed.AddObservedLocation(L"d:relative") &&
        !observed.AddOrActivate(L"C:.") && !observed.UpdateObservedLocation(L"D:folder", true) &&
        !observed.UpdateActiveLocation(L"C:..", true) && observed.ExportRestoreState() == original,
        "drive-relative location changed current tabs or history");
    for (const auto* invalid : {L"v2\nactive=1\npath=C:\\Windows", L"v2\nactive=0\npath=",
            L"v2\nactive=0\nclosedgroup=1\npath=C:\\Windows\nclosed=shell:Desktop"}) {
        TabState worker = observed;
        Check(!worker.ImportRestoreState(std::wstring(L"ready\n") + invalid) && worker.IsSaveBlocked() &&
            worker.Paths() == observed.Paths(), "malformed worker snapshot changed tabs or allowed saving");
    }
    for (const auto* entry : {L"path=C:relative", L"closed=d:"}) {
        TabState worker = observed;
        Check(!worker.ImportRestoreState(std::wstring(L"ready\nv2\nactive=0\npath=shell:Desktop\n") + entry) &&
            worker.IsSaveBlocked() && worker.Paths() == observed.Paths() && worker.ClosedPaths().empty(),
            "drive-relative worker state accepted");
    }
    Check(observed.UpdateObservedLocation(LR"(\\offline-provider\share\folder)", true), "observed folder rejected");
    Check(!observed.UpdateObservedLocation(LR"(\\offline-provider\share\folder)", true), "unchanged observation mutated state");
    Check(observed.ClosedPaths().size() == 1 && !observed.UpdateObservedLocation(L"bad\npath"), "observed history or input validation changed");
    Check(!observed.UpdateActiveLocation(LR"(C:\Windows\System32\notepad.exe)"), "untrusted file location accepted");
    TabState added;
    Check(added.AddObservedLocation(LR"(\\offline-provider\share\folder)") && added.ActiveIndex() == 0,
        "observed folder insertion failed");
    Check(!added.AddObservedLocation(L"") && !added.AddObservedLocation(L"bad\npath") &&
        !added.AddObservedLocation(std::wstring(L"bad\0path", 8)), "observed insertion accepted invalid transport characters");
    Check(!added.AddNew(LR"(C:\Windows\System32\notepad.exe)"), "untrusted insertion accepted a file");
}

void TabListTransfer() {
    const std::wstring file = native_tabbar::UserDataFile(L"transfer.txt");
    struct Cleanup { std::wstring path; ~Cleanup() { DeleteFileW(path.c_str()); } } cleanup{file};
    TabState source;
    source.AddObservedLocation(L"C:\\存在しないフォルダー\\資料");
    source.AddObservedLocation(L"shell:RecycleBinFolder");
    source.AddObservedLocation(LR"(\\offline-provider\share\folder)");
    source.AddObservedLocation(source.Paths()[0]);
    source.SetActiveIndex(1);
    Check(source.ExportTabList(file), "tab list export");
    {
        std::ifstream exported(file, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(exported)), {});
        Check(bytes == u8"active=1\r\nC:\\存在しないフォルダー\\資料\r\nshell:RecycleBinFolder\r\n"
            u8"\\\\offline-provider\\share\\folder\r\nC:\\存在しないフォルダー\\資料",
            "export is not active index followed by plain paths");
    }
    TabState target;
    target.AddNew(L"shell:MyComputerFolder");
    target.RemoveAt(0);
    target.AddNew(L"shell:Desktop");
    const auto history = target.ClosedPaths();
    Check(target.ImportTabList(file) && target.Paths() == source.Paths() && target.ActiveIndex() == 1 &&
        target.ClosedPaths() == history && target.NeedsSave(), "replacement round trip or history changed");
    const std::wstring before = target.ExportRestoreState();
    const auto write = [&](const std::string& bytes) {
        std::ofstream out(file, std::ios::binary); out.write(bytes.data(), bytes.size()); out.close();
        Check(!out.fail(), "tab list fixture write");
    };
    const std::vector<std::string> invalid = {
        "active=0\nC:\\bad:name\\child", "active=0\nC:\\folder:stream",
        "active=0\nC:\\Windows\n\\\\?\\D:\\bad:name", "active=0\nC:/folder:stream",
        "", "NativeTabBar-tabs-v1\nactive=0\npath=C:\\Windows",
        "active=0", "active=1\nC:\\Windows", "active=-1\nC:\\Windows",
        "active=18446744073709551616\nC:\\Windows",
        "active=\nC:\\Windows", "active=abc\nC:\\Windows", "C:\\Windows",
        "active=0\n", "active=0\nC:\\Windows\n\nC:\\Users",
        "active=0\nC:\\Windows\nbad\rpath",
        "active=0\nactive=1", "active=0\npath=C:\\Windows", "active=0\n..\\relative",
        "active=0\n::bad", "active=0\nshell:::{broken}", "active=0\n\\\\?\\Volume{}\\",
        "active=0\nC:\\bad|name", "active=0\nC:\\Windows\r", "active=0\n\\\\?\\UNC\\server\\",
        "active=0\nC:\\Windows\nC:\\bad*name",
        "active=0\nC:\\bad\tname", "active=0\nC:\\Windows\nC:\\bad\x01name",
        "active=0\n\\\\server\\share\\bad\x1fname", "active=0\n\\\\?\\D:\\bad\vname",
        "active=0\nC:\\Windows\nrelative", "active=0\n\\rooted", "active=0\nshell:",
        "active=0\n::", "active=0\n\\\\?\\relative", "active=0\nC:\\Windows\n\r",
        "active=0\nC:\\Windows\nd:relative", "active=0\nC:", "active=0\n\\\\?\\C:relative",
        std::string("active=0\n") + "\xff",
        std::string("active=0\nC:\\Windows") + '\0' + "hidden"
    };
    write("active=0\nC:/folder\n\\\\?\\D:\\folder\nshell:Desktop");
    TabState absolute;
    Check(absolute.ImportTabList(file) && absolute.Paths().size() == 3, "absolute drive or Shell path rejected");
    write("active=1\n\\\\?\\UNC\\offline-provider\\share\\folder\n::{20D04FE0-3AEA-1069-A2D8-08002B30309D}");
    Check(absolute.ImportTabList(file) && absolute.Paths().size() == 2 && absolute.ActiveIndex() == 1,
        "extended UNC or namespace path rejected");
    write("active=1\r\nshell:::{26EE0668-A00A-44D7-9371-BEB064C98683}\\0\r\n"
          "::{20D04FE0-3AEA-1069-A2D8-08002B30309D}\r\n\\\\?\\Volume{20D04FE0-3AEA-1069-A2D8-08002B30309D}\\");
    Check(absolute.ImportTabList(file) && absolute.Paths().size() == 3, "namespace child or volume root rejected");
    write("active=1\nC:\\Windows\nC:\\Windows");
    Check(absolute.ImportTabList(file) && absolute.Save(), "save imported duplicates");
    TabState reloaded;
    Check(reloaded.Load() && reloaded.Paths() == absolute.Paths() && reloaded.ActiveIndex() == 1,
        "imported duplicates or selection lost after restart");
    for (const wchar_t* name : {L"tabs.snapshot.txt", L"tabs.txt", L"tabs.active.txt", L"settings.xml",
            L"tabs.txt.tmp", L"tabs.active.txt.tmp", L"tabs.snapshot.txt.tmp", L"settings.xml.tmp",
            L"tabs.txt.lock", L"settings.xml.lock", L".\\TABS.TXT.LOCK"}) {
        const std::wstring path = native_tabbar::UserDataFile(name);
        const auto read = [&]() {
            std::ifstream in(path, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), {});
        };
        const std::string previous = read();
        Check(!source.ExportTabList(path) && read() == previous, "export replaced private data");
    }
    Check(!source.ExportTabList(native_tabbar::UserDataFile(L".\\TABS.SNAPSHOT.TXT")) &&
        reloaded.Load() && reloaded.Paths() == absolute.Paths(), "snapshot alias bypassed export guard");
    for (const wchar_t* name : {L"tabs.active.txt.lock", L"tabs.snapshot.txt.lock", L"tabs.txt.tmp.tmp", L"settings.xml.lock.tmp"}) {
        const std::wstring path = native_tabbar::UserDataFile(name);
        Check(source.ExportTabList(path) && DeleteFileW(path.c_str()), "unrelated profile name rejected");
    }
    // Both lists fit the text limits. Only the larger one exceeds the encrypted snapshot limit.
    std::string unicodePath = "C:\\";
    for (int i = 0; i < 10000; ++i) unicodePath += u8"あ";
    std::string largeList = "active=0";
    for (int i = 0; i < 200; ++i) largeList += "\n" + unicodePath;
    write(largeList);
    TabState fitting = target;
    Check(fitting.ImportTabList(file) && fitting.Save(), "persistable Unicode list rejected");
    for (int i = 0; i < 25; ++i) largeList += "\n" + unicodePath;
    write(largeList);
    TabState::ImportLimit limit{};
    Check(!target.ImportTabList(file.c_str(), &limit) && limit == TabState::ImportLimit::Protected &&
        target.ExportRestoreState() == before, "encrypted-size overflow replaced tabs or history");
    for (int i = 0; i < 25; ++i) Check(fitting.DuplicateAt(0), "duplicate long tab");
    Check(fitting.ExportTabList(file) && !target.ImportTabList(file) && target.ExportRestoreState() == before,
        "oversize recovery export or import protection regressed");
    for (const auto& bytes : invalid) {
        write(bytes);
        Check(!target.ImportTabList(file) && target.ExportRestoreState() == before && target.NeedsSave(),
            "invalid file changed current state");
    }
    write(std::string(8 * 1024 * 1024 + 1, 'x'));
    Check(!target.ImportTabList(file.c_str(), &limit) && limit == TabState::ImportLimit::File &&
        target.ExportRestoreState() == before && target.NeedsSave(),
        "oversized input file was not identified");
    write("active=0\nrelative");
    Check(!target.ImportTabList(file.c_str(), &limit) && limit == TabState::ImportLimit::None,
        "invalid input retained a previous size error");
    TabState withHistory = target;
    Check(withHistory.AddObservedLocation(L"shell:" + std::wstring(2100000, L'a')) &&
        withHistory.RemoveAt(withHistory.ActiveIndex()), "large history fixture");
    write("active=0\nshell:" + std::string(2100000, 'b'));
    const auto beforeLargeImport = withHistory.ExportRestoreState();
    Check(!withHistory.ImportTabList(file.c_str(), &limit) && limit == TabState::ImportLimit::Restore &&
        withHistory.ExportRestoreState() == beforeLargeImport && fitting.ImportTabList(file.c_str(), &limit) &&
        limit == TabState::ImportLimit::None, "restore size error did not account for retained history");
    write("\xef\xbb\xbf" "active=0\n\\\\offline-provider\\share\\folder\n");
    Check(target.ImportTabList(file) && target.Paths().size() == 1 &&
        target.Paths()[0] == LR"(\\offline-provider\share\folder)", "BOM/LF or unavailable location rejected");
    write("active=2\r\nC:\\Windows\r\nshell:RecycleBinFolder\r\nC:\\Windows\r\n");
    Check(target.ImportTabList(file) && target.ActiveIndex() == 2 && target.Paths().size() == 3 &&
        target.Paths()[0] == L"C:\\Windows" && target.Paths()[1] == L"shell:RecycleBinFolder" &&
        target.Paths()[2] == target.Paths()[0], "plain CRLF paths or last duplicate selection lost");
    const std::wstring directory = native_tabbar::UserDataDirectory();
    const std::wstring extended = directory.rfind(L"\\\\", 0) == 0
        ? L"\\\\?\\UNC\\" + directory.substr(2) : L"\\\\?\\" + directory;
    const std::wstring longFile = extended + L"\\" + std::wstring(220, L'x') + L".txt";
    Check(!source.ExportTabList(extended + L"\\tabs.snapshot.txt"), "extended snapshot alias accepted");
    const std::wstring other = directory + L"\\export";
    Check(CreateDirectoryW(other.c_str(), nullptr) != FALSE, "create export directory");
    const std::wstring sameName = other + L"\\tabs.snapshot.txt";
    Check(source.ExportTabList(sameName) && target.ExportTabList(sameName), "unrelated same-name export rejected");
    const std::wstring otherTemp = other + L"\\tabs.txt.tmp";
    Check(source.ExportTabList(otherTemp) && DeleteFileW(otherTemp.c_str()), "unrelated temporary name rejected");
    Check(DeleteFileW(sameName.c_str()) && RemoveDirectoryW(other.c_str()), "clean export directory");
    Cleanup longCleanup{longFile};
    TabState roundTrip;
    Check(source.ExportTabList(longFile) && roundTrip.ImportTabList(longFile) &&
        roundTrip.Paths() == source.Paths(), "long filename export");
    Check(target.ExportTabList(longFile) && roundTrip.ImportTabList(longFile) &&
        roundTrip.Paths() == target.Paths(), "long filename export overwrite");
    Check(source.ExportTabList(file), "export overwrite");
    std::ifstream original(file, std::ios::binary);
    const std::string contents((std::istreambuf_iterator<char>(original)), {});
    original.close();
    HANDLE locked = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(locked != INVALID_HANDLE_VALUE, "lock export fixture");
    const bool exported = target.ExportTabList(file);
    CloseHandle(locked);
    std::ifstream after(file, std::ios::binary);
    Check(!exported && std::string((std::istreambuf_iterator<char>(after)), {}) == contents,
        "failed export damaged existing file");
    after.close();
    DeleteFileW(file.c_str());
    Check(!target.ImportTabList(file), "missing file accepted");
}

void UnknownLegacyProtection() {
    const std::wstring snapshot = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    const std::wstring list = native_tabbar::UserDataFile(L"tabs.txt");
    const std::wstring active = native_tabbar::UserDataFile(L"tabs.active.txt");
    const auto read = [](const std::wstring& path) { std::ifstream in(path, std::ios::binary); return std::string((std::istreambuf_iterator<char>(in)), {}); };
    const auto write = [](const std::wstring& path, const std::string& value) { std::ofstream out(path, std::ios::binary); out << value; out.close(); Check(!out.fail(), "legacy fixture write"); };
    DeleteFileW(snapshot.c_str()); DeleteFileW(active.c_str());
    for (const std::string& prefix : {std::string("nativetabbar-dpapi-v2:"), std::string("kjtb-dpapi-v2:"), std::string("nativetabbar-dpapi-v1:")}) {
        const std::string original = prefix + "invalid-or-unsupported";
        write(list, original);
        TabState tabs;
        Check(!tabs.Load() && tabs.IsSaveBlocked(), "unknown or corrupt legacy envelope did not block saving");
        tabs.AddObservedLocation(L"C:\\Windows");
        Check(!tabs.Save() && read(list) == original, "unknown legacy data overwritten");
    }
    write(list, "C:\\Windows\r\nC:\\Windows\\System32");
    // The legacy selection is optional. An unknown selection must not block a valid list.
    const std::string unknownSelection = "nativetabbar-dpapi-v2:future";
    write(active, unknownSelection);
    TabState fallback;
    Check(fallback.Load() && !fallback.IsSaveBlocked() && fallback.Paths().size() == 2 &&
        fallback.ActiveIndex() == 0 && fallback.SetActiveIndex(1) && fallback.Save() &&
        read(active) != unknownSelection, "optional legacy selection blocked migration");
    Check(DeleteFileW(snapshot.c_str()), "remove migrated snapshot");
    write(list, "C:\\Windows\r\nC:\\Windows\\System32");
    write(active, "index=1");
    TabState plain;
    Check(plain.Load() && plain.Paths().size() == 2 && plain.ActiveIndex() == 1 && plain.Save(), "plain legacy compatibility regressed");
    const std::string saved = read(snapshot);
    write(list, "nativetabbar-dpapi-v2:unsupported");
    TabState priority;
    Check(priority.Load() && !priority.IsSaveBlocked() && priority.Paths() == plain.Paths() && read(snapshot) == saved,
        "legacy protection overrode authoritative snapshot");
    DeleteFileW(snapshot.c_str()); DeleteFileW(list.c_str()); DeleteFileW(active.c_str());
}

void MixedHistoryGroups() {
    for (const wchar_t* group : {L"2", L"10"}) {
        TabState state;
        const std::wstring snapshot = std::wstring(L"ready\nv2\nactive=0\npath=shell:MyComputerFolder\nclosedgroup=") + group +
            L"\nclosedindex=0\nclosed=shell:RecycleBinFolder\nclosed=shell:ControlPanelFolder";
        Check(state.ImportRestoreState(snapshot), "mixed history fixture rejected");
        Check(state.LastClosedBatchIndices().size() == 1, "missing group inherited preceding explicit group");
        Check(RestoreLatestBatchForTest(state) && state.ClosedPaths().size() == 1 && state.Paths().size() == 2,
            "mixed history reopened unrelated batch");
    }
    TabState mixed;
    Check(mixed.ImportRestoreState(L"ready\nv2\nactive=0\npath=shell:MyComputerFolder\nclosedgroup=2\nclosed=shell:RecycleBinFolder\nclosed=shell:ControlPanelFolder\nclosedgroup=2\nclosed=shell:MyComputerFolder") &&
        mixed.LastClosedBatchIndices().size() == 1, "explicit group merged with preceding ungrouped entry");
    TabState roundTrip;
    Check(roundTrip.ImportRestoreState(mixed.ExportRestoreState()) && roundTrip.LastClosedBatchIndices().size() == 1,
        "mixed group normalization changed on round trip");
    TabState flat;
    Check(flat.ImportRestoreState(L"ready\nv2\nactive=0\npath=shell:MyComputerFolder\nclosed=shell:RecycleBinFolder\nclosed=shell:ControlPanelFolder") &&
        flat.LastClosedBatchIndices().size() == 1, "legacy flat history merged");
    TabState normal;
    Check(normal.ImportRestoreState(L"ready\nv2\nactive=0\npath=shell:MyComputerFolder\nclosedgroup=2\nclosed=shell:RecycleBinFolder\nclosedgroup=2\nclosed=shell:ControlPanelFolder") &&
        normal.LastClosedBatchIndices().size() == 2 && normal.LastClosedBatchIndices()[0] == 1 && normal.LastClosedBatchIndices()[1] == 0, "equal-position batch lost newest-first order");
}

namespace {
std::wstring replaceFailureTarget;
int replaceFailuresRemaining = 0, replaceTargetCalls = 0;
DWORD replaceFailureCode = ERROR_SUCCESS;
bool InjectSaveReplacement(const wchar_t* source, const wchar_t* destination, unsigned long flags) {
    if (destination == replaceFailureTarget) {
        ++replaceTargetCalls;
        if (replaceFailuresRemaining > 0) {
            --replaceFailuresRemaining;
            SetLastError(replaceFailureCode);
            return false;
        }
    }
    return MoveFileExW(source, destination, flags) != FALSE;
}
}
void TransientSaveReplacement() {
    Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "replacement recovery COM initialization");
    struct Reset { ~Reset() { TabState::SetTestReplaceFile(nullptr); CoUninitialize(); } } reset;
    for (const wchar_t* name : {L"tabs.txt", L"tabs.active.txt", L"tabs.snapshot.txt"}) {
        for (DWORD error : {DWORD(ERROR_ACCESS_DENIED), DWORD(ERROR_SHARING_VIOLATION)}) {
            TabState original;
            original.AddNew(L"shell:MyComputerFolder");
            Check(original.Save(), "replacement recovery baseline");
            TabState changed = original;
            changed.AddNew(L"shell:RecycleBinFolder");
            replaceFailureTarget = native_tabbar::UserDataFile(name);
            replaceFailuresRemaining = 1; replaceTargetCalls = 0; replaceFailureCode = error;
            TabState::SetTestReplaceFile(InjectSaveReplacement);
            const bool saved = changed.Save();
            TabState::SetTestReplaceFile(nullptr);
            Check(saved && !changed.NeedsSave() && replaceTargetCalls == 2,
                "single transient replacement failure was not recovered");
            TabState loaded;
            Check(loaded.Load() && loaded.ExportRestoreState() == changed.ExportRestoreState(), "recovered save did not publish snapshot");
        }
    }
    for (DWORD error : {DWORD(ERROR_ACCESS_DENIED), DWORD(ERROR_SHARING_VIOLATION), DWORD(ERROR_DISK_FULL)}) {
        TabState original;
        original.AddNew(L"shell:MyComputerFolder");
        Check(original.Save(), "persistent replacement baseline");
        TabState changed = original; changed.AddNew(L"shell:RecycleBinFolder");
        replaceFailureTarget = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
        replaceFailuresRemaining = 10; replaceTargetCalls = 0; replaceFailureCode = error;
        TabState::SetTestReplaceFile(InjectSaveReplacement);
        const bool saved = changed.Save(); const DWORD savedError = GetLastError();
        TabState::SetTestReplaceFile(nullptr);
        Check(!saved && savedError == error && changed.NeedsSave() &&
            replaceTargetCalls == (error == ERROR_DISK_FULL ? 1 : 2), "permanent failure lost error, dirty state, or retry bound");
        TabState loaded;
        Check(loaded.Load() && loaded.ExportRestoreState() == original.ExportRestoreState(), "failed save changed authoritative snapshot");
        Check(changed.Save() && !changed.NeedsSave(), "later save after failure did not recover");
    }
}

void MaximumTabCount() {
    Check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "tab limit COM initialization");
    struct Cleanup {
        ~Cleanup() {
            for (const wchar_t* name : {L"tabs.snapshot.txt", L"tabs.txt", L"tabs.active.txt", L"tab-limit.txt"})
                DeleteFileW(native_tabbar::UserDataFile(name).c_str());
            CoUninitialize();
        }
    } cleanup;
    TabState state;
    Check(state.AddNew(L"shell:Desktop"), "first tab");
    for (size_t i = 1; i < TabState::kMaximumTabs; ++i)
        Check(state.AddObservedLocation(L"shell:MyComputerFolder"), "add through 255");
    const std::wstring full = state.ExportRestoreState();
    Check(!state.AddNew(L"shell:RecycleBinFolder") && !state.AddObservedLocation(L"C:\\Windows") &&
        !state.DuplicateAt(0) && !state.AddOrActivate(L"shell:RecycleBinFolder") &&
        state.ExportRestoreState() == full, "overflow addition changed state");
    Check(state.AddOrActivate(L"shell:Desktop") && state.ActiveIndex() == 0, "full list cannot select existing tab");
    Check(state.RemoveRange(253, 255), "close pair");
    Check(state.AddNew(L"shell:RecycleBinFolder"), "refill slot");
    const auto batch = state.LastClosedBatchIndices();
    Check(batch.size() == 2, "closed pair missing from batch");
    Check(state.ReopenClosed(batch.front()) && state.Paths().size() == 255 && state.ClosedPaths().size() == 1, "restore last free slot");
    const std::wstring beforeFull = state.ExportRestoreState();
    Check(!state.ReopenClosed(0) && state.ExportRestoreState() == beforeFull, "full restore consumed history");
    Check(state.Save(), "save maximum tabs");
    TabState reload;
    Check(reload.Load() && reload.Paths() == state.Paths(), "maximum save/load");
    TabState transport;
    Check(transport.ImportRestoreState(state.ExportRestoreState()), "maximum transport");
    const auto paths = transport.Paths();
    Check(!transport.ImportRestoreState(state.ExportRestoreState() + L"\npath=shell:Desktop") &&
        transport.IsSaveBlocked() && transport.Paths() == paths, "oversize transport changed paths");
    const std::wstring file = native_tabbar::UserDataFile(L"tab-limit.txt");
    Check(state.ExportTabList(file), "maximum export");
    TabState imported;
    Check(imported.ImportTabList(file) && imported.Paths().size() == 255, "maximum import");
    const std::wstring beforeImport = imported.ExportRestoreState();
    { std::ofstream out(file, std::ios::binary | std::ios::app); out << "\r\nshell:Desktop"; }
    Check(!imported.ImportTabList(file) && imported.ExportRestoreState() == beforeImport, "oversize import changed state");
    DeleteFileW(file.c_str());
    // An old over-limit list must remain intact, never silently truncated.
    DeleteFileW(native_tabbar::UserDataFile(L"tabs.snapshot.txt").c_str());
    std::string legacy;
    for (int i = 0; i < 256; ++i) { if (i) legacy += '\n'; legacy += "shell:Desktop"; }
    const std::wstring legacyFile = native_tabbar::UserDataFile(L"tabs.txt");
    for (const std::string ending : {"", "\n", "\r\n"}) {
        std::ofstream out(legacyFile, std::ios::binary);
        out << legacy.substr(0, legacy.rfind('\n')) << ending;
        out.close();
        TabState fullLegacy;
        Check(fullLegacy.Load() && fullLegacy.Paths().size() == 255 && !fullLegacy.IsSaveBlocked(),
            "255 legacy paths with a final newline must load");
    }
    { std::ofstream out(legacyFile, std::ios::binary); out << legacy.substr(0, legacy.rfind('\n')) << "\r\n\r\n"; }
    TabState extraLine;
    Check(!extraLine.Load() && extraLine.IsSaveBlocked(), "excess blank legacy record bypassed the limit");
    { std::ofstream out(legacyFile, std::ios::binary); out << legacy; }
    TabState old;
    Check(!old.Load() && old.IsSaveBlocked() && old.Paths().empty() && !old.Save(), "oversize legacy not protected");
    { std::ifstream in(legacyFile, std::ios::binary);
      Check(std::string((std::istreambuf_iterator<char>(in)), {}) == legacy, "legacy overwritten"); }
    DeleteFileW(legacyFile.c_str());
    DeleteFileW(native_tabbar::UserDataFile(L"tabs.active.txt").c_str());
}

void CapacityBoundedHistory() {
    struct Reset { ~Reset() { TabState::SetTestReplaceFile(nullptr); } } reset;
    const auto read = [](const std::wstring& path) {
        std::ifstream input(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(input)), {});
    };
    const std::wstring snapshot = native_tabbar::UserDataFile(L"tabs.snapshot.txt");
    for (bool unicode : {true, false}) {
        TabState baseline;
        baseline.AddObservedLocation(L"C:\\Windows");
        Check(baseline.Save(), "history capacity baseline");
        const std::string committed = read(snapshot);
        TabState candidate = baseline;
        // Two entries in the oldest batch: neither may survive on its own.
        const std::wstring large = L"shell:" + std::wstring(unicode ? 1100000 : 2200000, unicode ? L'\x3042' : L'A');
        candidate.AddObservedLocation(large + L"1"); candidate.AddObservedLocation(large + L"2");
        candidate.RemoveRange(1, 3);
        candidate.AddObservedLocation(L"shell:MyComputerFolder");
        candidate.AddObservedLocation(L"shell:RecycleBinFolder");
        candidate.RemoveRange(1, 3);
        candidate.AddObservedLocation(L"C:\\Windows\\System32");
        candidate.SetActiveIndex(0);
        const auto open = candidate.Paths();
        const auto closed = candidate.ClosedPaths();
        const std::wstring before = candidate.ExportRestoreState();
        if (unicode) Check(before.size() * sizeof(wchar_t) < 8 * 1024 * 1024,
            "unicode fixture must fit transport but exceed encrypted storage");
        else Check(before.size() * sizeof(wchar_t) > 8 * 1024 * 1024, "transport fixture too small");

        for (const wchar_t* name : {L"tabs.txt", L"tabs.active.txt", L"tabs.snapshot.txt"}) {
            replaceFailureTarget = native_tabbar::UserDataFile(name);
            replaceFailuresRemaining = 10; replaceTargetCalls = 0; replaceFailureCode = ERROR_DISK_FULL;
            TabState::SetTestReplaceFile(InjectSaveReplacement);
            const bool saved = candidate.Save();
            const DWORD error = GetLastError();
            TabState::SetTestReplaceFile(nullptr);
            Check(!saved && replaceTargetCalls == 1 && error == ERROR_DISK_FULL,
                "capacity candidate did not reach injected replacement failure");
            Check(candidate.ExportRestoreState() == before && candidate.NeedsSave() && read(snapshot) == committed,
                "failed capacity save changed memory or authoritative snapshot");
        }
        Check(candidate.Save() && !candidate.NeedsSave(), "capacity retry did not save");
        Check(candidate.Paths() == open && candidate.ActiveIndex() == 0 &&
            candidate.ClosedPaths().size() == closed.size() - 2 &&
            candidate.ClosedPaths()[0] == closed[2] && candidate.ClosedPaths()[1] == closed[3],
            "capacity save lost open tabs, recent history, or split oldest batch");
        Check(read(snapshot).size() <= 8 * 1024 * 1024 &&
            candidate.ExportRestoreState().size() * sizeof(wchar_t) <= 8 * 1024 * 1024,
            "trimmed state exceeds persistence or transport limit");
        TabState loaded;
        Check(loaded.Load() && loaded.Paths() == open && loaded.ActiveIndex() == 0 &&
            loaded.ClosedPaths() == candidate.ClosedPaths() && loaded.LastClosedBatchIndices().size() == 2,
            "trimmed history did not survive reload");
        Check(RestoreLatestBatchForTest(loaded) && loaded.Paths().size() == 4 &&
            loaded.Paths()[1] == L"shell:MyComputerFolder" && loaded.Paths()[2] == L"shell:RecycleBinFolder" &&
            loaded.Paths()[3] == open[1] && loaded.ActiveIndex() == 1,
            "retained batch order or original indices lost");
        const std::wstring stable = candidate.ExportRestoreState();
        Check(candidate.Save() && candidate.ExportRestoreState() == stable, "fitting history was pruned again");

        // Open tabs alone cannot fit: even removable history must stay in memory.
        candidate.AddObservedLocation(large); candidate.AddObservedLocation(large);
        const std::wstring oversized = candidate.ExportRestoreState();
        const std::string savedBefore = read(snapshot);
        Check(!candidate.Save() && candidate.NeedsSave() &&
            candidate.ExportRestoreState() == oversized && read(snapshot) == savedBefore,
            "oversized open tabs were discarded or history changed on failure");
    }
    TabState onlyOld;
    onlyOld.AddObservedLocation(L"C:\\Windows");
    onlyOld.AddObservedLocation(L"shell:" + std::wstring(5 * 1024 * 1024, L'A'));
    onlyOld.RemoveAt(1);
    Check(onlyOld.Save() && onlyOld.ClosedPaths().empty() && onlyOld.Paths().size() == 1,
        "could not remove all oversized history while preserving open tab");
}

void MaximumClosedHistory() {
    TabState state;
    const auto closeBatch = [&](size_t count, const wchar_t* path) {
        for (size_t i = 0; i < count; ++i) Check(state.AddObservedLocation(path), "history fixture add");
        Check(state.RemoveRange(0, count), "history fixture close");
    };
    closeBatch(100, L"shell:MyComputerFolder");
    closeBatch(155, L"shell:RecycleBinFolder");
    Check(state.ClosedPaths().size() == 255, "exact history maximum rejected");
    closeBatch(1, L"shell:NetworkPlacesFolder");
    Check(state.ClosedPaths().size() == 156 && state.ClosedPaths().front() == L"shell:RecycleBinFolder",
        "count limit split or retained oldest batch");
    Check(state.Save(), "bounded history save");
    TabState loaded;
    Check(loaded.Load() && loaded.ClosedPaths() == state.ClosedPaths() &&
        RestoreLatestBatchForTest(loaded) && loaded.Paths()[0] == L"shell:NetworkPlacesFolder" &&
        RestoreLatestBatchForTest(loaded) && loaded.Paths().size() == 156, "bounded history batch round trip");
    closeBatch(255, L"shell:MyComputerFolder");
    Check(state.ClosedPaths().size() == 255 && state.LastClosedBatchIndices().size() == 255,
        "maximum single batch was split");
    std::wstring old = L"ready\nv2\nactive=0\npath=C:\\Windows";
    for (int i = 0; i < 256; ++i) old += L"\nclosedgroup=1\nclosed=shell:MyComputerFolder";
    old += L"\nclosedgroup=2\nclosed=shell:RecycleBinFolder";
    Check(loaded.ImportRestoreState(old) && loaded.ClosedPaths() == std::vector<std::wstring>{L"shell:RecycleBinFolder"},
        "legacy oversized batch was split instead of dropped");
    old = L"ready\nv2\nactive=0\npath=C:\\Windows";
    for (int i = 0; i < 256; ++i) old += L"\nclosedgroup=1\nclosed=shell:MyComputerFolder";
    Check(loaded.ImportRestoreState(old) && loaded.ClosedPaths().empty(),
        "oversized newest legacy batch exceeds maximum");
}
