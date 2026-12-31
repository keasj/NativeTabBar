// Included by RuntimeTests.cpp to share its Win32 hooks and fixtures.
void RunKjRealFileOperations() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { for (auto& job : g_state->fileJobs) job.wait(); g_state = nullptr; } } reset;
    state.tabBar = windows.Add();
    const std::wstring root = native_tabbar::UserDataDirectory() + L"\\file-worker-" + std::to_wstring(GetTickCount64());
    const std::wstring source = root + L"\\source", dest = root + L"\\dest";
    Require(CreateDirectoryW(root.c_str(), nullptr) && CreateDirectoryW(source.c_str(), nullptr) &&
        CreateDirectoryW(dest.c_str(), nullptr), "real file fixture directories");
    const std::wstring original = source + L"\\compatibility.txt", copy = dest + L"\\compatibility.txt";
    HANDLE file = CreateFileW(original.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    Require(file != INVALID_HANDLE_VALUE, "real file fixture");
    DWORD written = 0; const bool wrote = WriteFile(file, "Kj compatibility", 16, &written, nullptr) != FALSE;
    CloseHandle(file); Require(wrote && written == 16, "fixture bytes");
    state.tabState.AddObservedLocation(dest);
    auto execute = [&](const std::wstring& from, DWORD keys, const std::wstring& to) {
        Require(HandleDroppedFiles(state.tabBar, {from}, false, keys, to), "real worker rejected drop");
        state.tabState.UpdateObservedLocation(root); // Accepted destination must be immutable.
        const int outcome = state.fileJobs.back().take().value(); state.fileJobs.pop_back();
        Require(outcome == 1, "real shell file operation failed");
    };
    execute(original, MK_CONTROL, dest);
    Require(GetFileAttributesW(original.c_str()) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(copy.c_str()) != INVALID_FILE_ATTRIBUTES,
        "copy deleted source or lost destination");
    execute(copy, MK_SHIFT, root);
    Require(GetFileAttributesW(copy.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW((root + L"\\compatibility.txt").c_str()) != INVALID_FILE_ATTRIBUTES,
        "move failed or copied instead");
    const std::wstring prefix = LR"(\\?\)";
    execute(original, MK_CONTROL, prefix + dest);
    Require(GetFileAttributesW(original.c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(copy.c_str()) != INVALID_FILE_ATTRIBUTES, "extended destination copy failed");
    const std::wstring moved = dest + L"\\moved";
    Require(CreateDirectoryW(moved.c_str(), nullptr) != FALSE, "extended move directory");
    execute(prefix + copy, MK_SHIFT, moved);
    Require(GetFileAttributesW(copy.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW((moved + L"\\compatibility.txt").c_str()) != INVALID_FILE_ATTRIBUTES,
        "extended source move failed");
    const std::wstring deep = prefix + dest + L"\\" + std::wstring(180, L'd');
    const std::wstring deepFile = deep + L"\\compatibility.txt";
    Require(CreateDirectoryW(deep.c_str(), nullptr) != FALSE, "long destination fixture");
    execute(prefix + original, MK_CONTROL, deep);
    Require(GetFileAttributesW(deepFile.c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(original.c_str()) != INVALID_FILE_ATTRIBUTES, "long copy failed");
    execute(deepFile, MK_SHIFT, prefix + dest);
    Require(GetFileAttributesW(deepFile.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW(copy.c_str()) != INVALID_FILE_ATTRIBUTES, "long move failed");
    // The Shell creates directories using ordinary paths even for extended input.
    // Check that capability before dispatch so a regression cannot block on a Shell dialog.
    DWORD enabled = 0, size = sizeof(enabled);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, LR"(SYSTEM\CurrentControlSet\Control\FileSystem)", L"LongPathsEnabled",
            RRF_RT_REG_DWORD, nullptr, &enabled, &size) == ERROR_SUCCESS && enabled == 1) {
        const std::wstring target = deep.substr(prefix.size()) + L"\\target";
        Require(target.size() >= MAX_PATH && CreateDirectoryW(target.c_str(), nullptr),
            "long folder creation failed with LongPathsEnabled (check longPathAware)");
        const std::wstring copied = deep + L"\\source", relocated = prefix + target + L"\\source";
        const std::wstring leaf = L"\\compatibility.txt";
        execute(prefix + source, MK_CONTROL, deep);
        Require(GetFileAttributesW(original.c_str()) != INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW((copied + leaf).c_str()) != INVALID_FILE_ATTRIBUTES, "long folder copy incomplete");
        execute(copied, MK_SHIFT, prefix + target);
        Require(GetFileAttributesW(copied.c_str()) == INVALID_FILE_ATTRIBUTES &&
            GetFileAttributesW((relocated + leaf).c_str()) != INVALID_FILE_ATTRIBUTES, "long folder move incomplete");
        Require(DeleteFileW((relocated + leaf).c_str()) && RemoveDirectoryW(relocated.c_str()) &&
            RemoveDirectoryW(target.c_str()), "long folder cleanup");
    } else {
        std::cout << "SKIP long folder operations: LongPathsEnabled is not enabled\n";
    }
    Require(RemoveDirectoryW(deep.c_str()) != FALSE, "long destination cleanup");
    execute(original, MK_CONTROL | MK_SHIFT, dest);
    Require(GetFileAttributesW((copy + L".lnk").c_str()) != INVALID_FILE_ATTRIBUTES,
        "STA shortcut creation failed");
    const std::wstring shortcut = dest + L"\\Assets - ショートカット.LNK";
    Require(MoveFileW((copy + L".lnk").c_str(), shortcut.c_str()) != FALSE, "rename shortcut fixture");
    execute(shortcut, MK_CONTROL | MK_SHIFT, source);
    const std::wstring nested = source + L"\\Assets - ショートカット.LNK";
    Require(GetFileAttributesW(nested.c_str()) != INVALID_FILE_ATTRIBUTES, "shortcut extension duplicated");
    Require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "nested shortcut COM initialization");
    struct ComCleanup { ~ComCleanup() { CoUninitialize(); } } comCleanup;
    {
        using namespace native_tabbar;
        const std::wstring parent = root + L"\\other", output = root + L"\\output";
        Require(CreateDirectoryW(parent.c_str(), nullptr) && CreateDirectoryW(output.c_str(), nullptr),
            "Shell identity fixture");
        const std::wstring unc = LR"(\\server\share\)" + std::wstring(244, L'p') + L"\\pack";
        struct ResetParser { ~ResetParser() { shellParent = nullptr; uncParse = UncParse::Real; uncSteps = 0; } } resetParser;
        struct ParseCase { UncParse mode; bool valid; int steps; };
        const ParseCase cases[] = {
            {UncParse::Missing, true, 2}, {UncParse::Truncated, true, 2},
            {UncParse::WrongParent, false, 1}, {UncParse::WrongLeaf, false, 2}, {UncParse::Denied, false, 0}
        };
        for (const auto& test : cases) {
            uncParse = test.mode;
            uncSteps = 0;
            Microsoft::WRL::ComPtr<IShellItem> resolved;
            const bool valid = ResolveDropItem(unc.c_str(), resolved);
            Require(valid == test.valid && bool(resolved) == test.valid && uncSteps == test.steps,
                "long UNC fallback must verify every component after a failed or truncated parse");
        }
        uncParse = UncParse::Missing;
        for (const auto& invalid : {unc + L"\\..", unc + L"\\NUL", unc + L"\\x.", unc + L"\\\\y"}) {
            Microsoft::WRL::ComPtr<IShellItem> resolved;
            Require(!ResolveDropItem(invalid.c_str(), resolved), "unsafe UNC fallback component accepted");
        }
        uncParse = UncParse::Real;
        shellParent = parent.c_str();
        for (auto operation : {DropOperation::Copy, DropOperation::Move}) {
            bool cancelled = true;
            const bool from = CopyDroppedFiles({original, unc}, output, operation, &cancelled);
            Require(!from && !cancelled && GetFileAttributesW(original.c_str()) != INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW(parent.c_str()) != INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW((output + L"\\other").c_str()) == INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW((output + L"\\compatibility.txt").c_str()) == INVALID_FILE_ATTRIBUTES,
                "Shell source mismatch executed a partial or misdirected batch");
            cancelled = true;
            Require(!CopyDroppedFiles({original}, unc, operation, &cancelled) && !cancelled &&
                GetFileAttributesW(original.c_str()) != INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW((parent + L"\\compatibility.txt").c_str()) == INVALID_FILE_ATTRIBUTES,
                "Shell destination mismatch wrote into the parent");
        }
        Require(RemoveDirectoryW(output.c_str()) && RemoveDirectoryW(parent.c_str()), "Shell identity cleanup");
    }
    IShellLinkW* nestedLink = nullptr;
    Require(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&nestedLink))), "nested shortcut COM");
    IPersistFile* persist = nullptr;
    HRESULT loaded = nestedLink->QueryInterface(IID_PPV_ARGS(&persist));
    if (SUCCEEDED(loaded)) { loaded = persist->Load(nested.c_str(), STGM_READ); persist->Release(); }
    wchar_t resolved[MAX_PATH]{};
    const HRESULT gotPath = nestedLink->GetPath(resolved, ARRAYSIZE(resolved), nullptr, SLGP_RAWPATH);
    nestedLink->Release();
    Require(SUCCEEDED(loaded) && SUCCEEDED(gotPath) && lstrcmpiW(resolved, original.c_str()) == 0,
        "nested shortcut is empty or lost its resolved target");
    WIN32_FIND_DATAW found{};
    HANDLE search = FindFirstFileW((source + L"\\Assets*").c_str(), &found);
    Require(search != INVALID_HANDLE_VALUE, "nested shortcut missing");
    const bool onlyExpected = wcscmp(found.cFileName, L"Assets - ショートカット.LNK") == 0 && !FindNextFileW(search, &found);
    FindClose(search);
    Require(onlyExpected, "shortcut left GUID or temporary files");
    Require(!CopyDroppedFiles({shortcut}, source, DropOperation::Shortcut), "existing shortcut overwritten");
    file = CreateFileW((root + L"\\compatibility.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    char bytes[17]{}; DWORD read = 0; const bool readOk = file != INVALID_HANDLE_VALUE && ReadFile(file, bytes, 16, &read, nullptr);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    Require(readOk && read == 16 && memcmp(bytes, "Kj compatibility", 16) == 0, "copy/move content changed");
}


static DWORD linkLaunchResult = ERROR_SUCCESS;
static int linkElevations = 0;
static std::wstring lastLinkRequestPath;
static DWORD TestLinkWorker(const wchar_t* path, const wchar_t* hash) {
    ++linkElevations; lastLinkRequestPath = path;
    HANDLE writer = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    const DWORD writeError = GetLastError();
    if (writer != INVALID_HANDLE_VALUE) CloseHandle(writer);
    Require(writer == INVALID_HANDLE_VALUE && writeError == ERROR_SHARING_VIOLATION, "elevation request writable while pending");
    Require(!DeleteFileW(path) && GetLastError() == ERROR_SHARING_VIOLATION, "elevation request replaceable while pending");
    const size_t before = linkTargets.size();
    Require(native_tabbar::RunSymbolicLinkWorker(path, std::wstring(64, L'0').c_str()) == ERROR_INVALID_DATA, "hash mismatch accepted");
    Require(linkTargets.size() == before, "hash mismatch created link");
    return linkLaunchResult == ERROR_SUCCESS ? native_tabbar::RunSymbolicLinkWorker(path, hash) : linkLaunchResult;
}

void RunSymbolicLinkElevationTests() {
    using namespace native_tabbar;
    struct Reset {
        ~Reset() { interceptSymbolicLink = false; testLinkWorkerLauncher = nullptr; interceptElevationLaunch = false; }
    } reset;
    interceptElevationLaunch = true;
    LinkRetries requests;
    SharedTextBuffer<wchar_t> target;
    Require(target.Assign(LR"(C:\target)") && requests.Add(target, LR"(C:\source)", false, false),
        "link request allocation fixture");
    for (int index : {1, 2}) {
        AllocationFailure fail(index);
        Require(ElevateSymbolicLinks(requests) == ERROR_NOT_ENOUGH_MEMORY,
            "failed request or launcher buffer allocation continued to elevation");
    }
    Require(LaunchSymbolicLinkWorker(LR"(C:\request with space.bin)", std::wstring(64, L'a').c_str()) == ERROR_CANCELLED, "runas cancellation lost");
    wchar_t module[32768]{}; GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
    Require(elevationVerb == L"runas" && elevationModule == module && (elevationMask & SEE_MASK_NOCLOSEPROCESS), "worker launch did not request elevation of current binary");
    Require(elevationParameters == std::wstring(kLinkWorkerArgument) + LR"( "C:\request with space.bin" )" + std::wstring(64, L'a'), "worker request path not quoted");
    interceptElevationLaunch = false;
    interceptSymbolicLink = true; testLinkWorkerLauncher = TestLinkWorker;
    auto start = [](std::vector<DWORD> errors, DWORD result = ERROR_SUCCESS) {
        linkErrors = std::move(errors); linkTargets.clear(); linkFlags.clear();
        linkElevations = 0; lastLinkRequestPath.clear(); linkLaunchResult = result;
    };
    auto cleaned = []() { Require(!lastLinkRequestPath.empty() && GetFileAttributesW(lastLinkRequestPath.c_str()) == INVALID_FILE_ATTRIBUTES, "request file leaked"); };
    const std::wstring destination = LR"(C:\NativeTabBar-elevation-test-destination)";
    start({ERROR_SUCCESS});
    Require(!CopyDroppedFiles({LR"(C:\source\file.txt)", L"d:relative"}, destination, DropOperation::SymbolicLink) &&
        !CopyDroppedFiles({LR"(C:\source\file.txt)"}, L"C:", DropOperation::SymbolicLink) &&
        linkTargets.empty() && !linkElevations, "drive-relative link request caused partial creation");
    Require(!AbsoluteLinkPath(LR"(\\?\C:relative)") && !AbsoluteLinkPath(LR"(\\.\d:relative)"),
        "drive-relative device path accepted by link worker");
    Require(DroppedLinkName(LR"(\\server\share\)") == L"share" &&
        DroppedLinkName(LR"(\\?\D:\)") == L"D" && DroppedLinkName(L"C:/folder//") == L"folder" &&
        DroppedLinkName(L"C:\\..\\").empty(), "invalid root or directory link name");
    start({ERROR_SUCCESS, ERROR_SUCCESS});
    Require(CopyDroppedFiles({LR"(C:\)", LR"(C:\Windows\)"}, destination, DropOperation::SymbolicLink) &&
        linkTargets == std::vector<std::wstring>{destination + L"\\C", destination + L"\\Windows"},
        "drive or directory symbolic link escaped destination");
    bool cancelled = true;
    start({ERROR_SUCCESS});
    Require(CopyDroppedFiles({LR"(C:\source\file.txt)"}, destination, DropOperation::SymbolicLink, &cancelled) && !cancelled && linkElevations == 0, "successful unprivileged creation elevated");
    start({ERROR_SUCCESS, ERROR_PRIVILEGE_NOT_HELD, ERROR_SUCCESS});
    Require(CopyDroppedFiles({LR"(C:\source\first.txt)", LR"(C:\source\second.txt)"}, destination, DropOperation::SymbolicLink), "privilege retry failed");
    Require(linkElevations == 1 && linkTargets.size() == 3 && linkTargets[1] == linkTargets[2] && linkFlags[2] == 0, "retry duplicated successful link or retained unprivileged flag"); cleaned();
    wchar_t windows[MAX_PATH]{}; Require(GetWindowsDirectoryW(windows, ARRAYSIZE(windows)) > 0, "Windows directory unavailable");
    start({ERROR_ACCESS_DENIED, ERROR_SUCCESS});
    Require(CopyDroppedFiles({windows}, destination, DropOperation::SymbolicLink), "directory permission retry failed");
    Require(linkElevations == 1 && linkFlags.back() == SYMBOLIC_LINK_FLAG_DIRECTORY, "directory flag lost"); cleaned();
    start({ERROR_ALREADY_EXISTS});
    Require(!CopyDroppedFiles({LR"(C:\source\file.txt)"}, destination, DropOperation::SymbolicLink, &cancelled) && !cancelled && linkElevations == 0, "collision elevated or ignored");
    start({ERROR_PRIVILEGE_NOT_HELD}, ERROR_CANCELLED);
    Require(!CopyDroppedFiles({LR"(C:\source\file.txt)"}, destination, DropOperation::SymbolicLink, &cancelled) && cancelled && linkElevations == 1, "UAC cancellation not propagated"); cleaned();
    start({ERROR_ALREADY_EXISTS, ERROR_ACCESS_DENIED}, ERROR_CANCELLED);
    Require(!CopyDroppedFiles({LR"(C:\source\first.txt)", LR"(C:\source\second.txt)"}, destination, DropOperation::SymbolicLink, &cancelled) && !cancelled, "cancellation hid other failure"); cleaned();
    start({ERROR_PRIVILEGE_NOT_HELD, ERROR_ALREADY_EXISTS});
    Require(!CopyDroppedFiles({LR"(C:\source\file.txt)"}, destination, DropOperation::SymbolicLink, &cancelled) && !cancelled && linkTargets.size() == 2, "elevated failure retried or hidden"); cleaned();
    start({ERROR_ACCESS_DENIED}, ERROR_FILE_NOT_FOUND);
    Require(!CopyDroppedFiles({LR"(C:\source\file.txt)"}, destination, DropOperation::SymbolicLink, &cancelled) && !cancelled, "launch failure ignored"); cleaned();
    wchar_t hash[65];
    Require(LinkRequestHash(L"abc", hash) && std::wstring_view(hash) == L"13e228567e8249fce53337f25d7970de3bd68ab2653424c7b8f9fd05e33caedf", "UTF16 SHA256 mismatch");
    const std::vector<SymbolicLinkRequest> links{{LR"(C:\destination\日本 語.txt)", LR"(\\server\share\source.txt)", false}};
    std::unique_ptr<wchar_t[]> data;
    size_t length = 0;
    {
        AllocationFailure fail;
        Require(SerializeLinkRequests(links, data, length) == ERROR_NOT_ENOUGH_MEMORY && !data && !length,
            "link serialization did not report allocation failure");
    }
    Require(SerializeLinkRequests(links, data, length) == ERROR_SUCCESS, "request serialization failed");
    const std::wstring payload(data.get(), length);
    int records = 0;
    Require(VisitLinkRequests(payload, [&](const wchar_t* target, const wchar_t* source, wchar_t flag) {
        Require(target == links.front().target && source == links.front().source && flag == L'0', "request fields changed");
        ++records;
    }) && records == 1, "request roundtrip failed");
    const auto valid = [](std::wstring_view input) {
        return VisitLinkRequests(input, [](const wchar_t*, const wchar_t*, wchar_t) {});
    };
    Require(!valid(payload + std::wstring(L"bad\0", 4)), "malformed tail accepted");
    auto invalid = payload; invalid[invalid.size() - 2] = L'3';
    Require(!valid(invalid), "invalid directory flag accepted");
    Require(!valid(payload.substr(0, payload.size() - 1)), "unterminated request accepted");
    Require(SerializeLinkRequests(std::initializer_list<SymbolicLinkRequest>{{L"relative", LR"(C:\source)", false}}, data, length) == ERROR_INVALID_DATA, "relative destination accepted");
    Require(SerializeLinkRequests(std::initializer_list<SymbolicLinkRequest>{{LR"(C:\target)", std::wstring(L"C:\\bad\0tail", 11), false}}, data, length) == ERROR_INVALID_DATA, "embedded null accepted");
    Require(!valid(std::wstring(kLinkRequestLimit, L'x')), "oversized request accepted");
    Require(RunSymbolicLinkWorker(nullptr, nullptr) == ERROR_INVALID_DATA, "invalid worker arguments accepted");
}

void RunShortcutElevationTests() {
    using namespace native_tabbar;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Require(SUCCEEDED(initialized), "shortcut COM initialization");
    struct Reset {
        ~Reset() { observeShortcutNotification = false; denyShortcutReservation = false; testLinkWorkerLauncher = nullptr; CoUninitialize(); }
    } reset;
    testLinkWorkerLauncher = TestLinkWorker;
    linkLaunchResult = ERROR_SUCCESS; linkElevations = 0; linkTargets.clear();
    const std::wstring source = LR"(C:\Windows)", target = UserDataFile(L"Windows.lnk"), directory = UserDataDirectory();
    Require(GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES, "shortcut fixture collision");
    struct Cleanup { std::wstring path; ~Cleanup() { DeleteFileW(path.c_str()); } } cleanup{target};
    observeShortcutNotification = true; shortcutNotifications = 0;
    denyShortcutReservation = true;
    Require(CopyDroppedFiles({source}, directory, DropOperation::Shortcut), "shortcut permission retry failed");
    Require(shortcutNotifications == 1 && shortcutNotificationValid && notifiedShortcut == target, "completed shortcut did not notify Shell of final path");
    Require(linkElevations == 1 && linkTargets.empty(), "shortcut retry invoked symbolic link creation");
    Require(GetFileAttributesW(lastLinkRequestPath.c_str()) == INVALID_FILE_ATTRIBUTES, "shortcut request leaked");
    IShellLinkW* link = nullptr;
    Require(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))), "load shortcut COM");
    IPersistFile* persist = nullptr; HRESULT loaded = link->QueryInterface(IID_PPV_ARGS(&persist));
    if (SUCCEEDED(loaded)) { loaded = persist->Load(target.c_str(), STGM_READ); persist->Release(); }
    wchar_t resolved[MAX_PATH]{}; const HRESULT gotPath = link->GetPath(resolved, ARRAYSIZE(resolved), nullptr, SLGP_RAWPATH); link->Release();
    Require(SUCCEEDED(loaded) && SUCCEEDED(gotPath) && lstrcmpiW(resolved, source.c_str()) == 0, "elevated worker saved invalid shortcut");
    Require(!CopyDroppedFiles({source}, directory, DropOperation::Shortcut) && linkElevations == 1, "shortcut collision elevated");
    Require(DeleteFileW(target.c_str()) != FALSE, "shortcut cleanup failed");
    linkLaunchResult = ERROR_CANCELLED; denyShortcutReservation = true; bool cancelled = false;
    Require(!CopyDroppedFiles({source}, directory, DropOperation::Shortcut, &cancelled) && cancelled && linkElevations == 2, "shortcut UAC cancellation lost");
    Require(GetFileAttributesW(target.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(lastLinkRequestPath.c_str()) == INVALID_FILE_ATTRIBUTES, "cancelled shortcut left files");
    Require(shortcutNotifications == 1, "failed or cancelled shortcut sent a creation notification");
    Require(SaveShellShortcut(source, target) == ERROR_SUCCESS && shortcutNotifications == 2 && shortcutNotificationValid,
        "normal shortcut creation did not notify Shell");
    Require(ShortcutError(E_ACCESSDENIED) == ERROR_ACCESS_DENIED && ShortcutError(STG_E_ACCESSDENIED) == ERROR_ACCESS_DENIED, "shortcut error mapping lost HRESULT");
}


void RunFileOperationFailureMatrixTests() {
    using namespace native_tabbar;
    ReviewWindows windows;
    State state; g_state = &state; state.tabBar = windows.Add();
    struct Reset {
        ~Reset() {
            for (auto& job : g_state->fileJobs) if (job.valid()) job.wait();
            interceptFileOperation = false; fileOperationResult = 0; fileOperationAborted = false;
            testLinkWorkerLauncher = nullptr; g_state = nullptr;
        }
    } reset;
    interceptFileOperation = true; testLinkWorkerLauncher = TestLinkWorker; linkElevations = 0;
    const std::wstring destination = LR"(C:\target 日本語)";
    const std::vector<std::wstring> sources{LR"(C:\source A\同名.txt)", LR"(C:\source B\同名.txt)"};
    state.tabState.AddObservedLocation(destination);
    fileOperations = fileOperationResult = 0;
    fileOperationAborted = false;
    for (auto operation : {DropOperation::Copy, DropOperation::Move}) {
        for (auto pattern : {LR"(C:\source\*.txt)", LR"(\\server\share\a?.txt)", LR"(\\?\C:\source\*.txt)"}) {
            Require(!CopyDroppedFiles({sources[0], pattern}, destination, operation) && !fileOperations,
                "wildcard drop reached Shell file operation");
        }
        Require(!CopyDroppedFiles({LR"(\\?\C:relative)"}, destination, operation) &&
            !CopyDroppedFiles(sources, LR"(C:relative)", operation) &&
            !CopyDroppedFiles(sources, LR"(C:\target\*)", operation) && !fileOperations, "invalid destination accepted");
        Require(CopyDroppedFiles({LR"(\\?\C:\source\a.txt)", LR"(\\?\UNC\server\share\b.txt)"}, destination, operation),
            "extended literal path rejected");
        Require(observedFileSources == std::vector<std::wstring>{LR"(C:\source\a.txt)", LR"(\\server\share\b.txt)"},
            "extended sources reached legacy Shell unchanged");
        Require(CopyDroppedFiles(sources, LR"(\\?\C:\target 日本語)", operation) &&
            fileOperationDestination == destination + L"\\" && doubleTerminatedDestination &&
            CopyDroppedFiles(sources, LR"(\\?\UNC\server\share\dest\)", operation) &&
            fileOperationDestination == LR"(\\server\share\dest\)" && doubleTerminatedDestination,
            "extended destination rejected or malformed");
        fileOperations = 0;
        for (auto unsafe : {LR"(\\?\GLOBALROOT\Device\Volume)", LR"(\\?\UNC\server)", LR"(\\?\C:\dir\..\x)",
            LR"(\\?\C:\dir\file.)", LR"(\\?\C:\dir\file )", LR"(\\?\C:\dir\NUL.txt)", LR"(\\?\C:\dir\a?.txt)"}) {
            Require(!CopyDroppedFiles({sources[0], unsafe}, destination, operation) &&
                !CopyDroppedFiles(sources, unsafe, operation) && !fileOperations, "unsafe path reached Shell");
        }
        // Even with a trailing separator the folder name takes the result to MAX_PATH.
        // The nonexistent destination must fail binding, never reach the legacy hook.
        std::wstring missing = UserDataDirectory() + L"\\missing-";
        Require(missing.size() < MAX_PATH - 12, "test profile too long for boundary fixture");
        missing.resize(MAX_PATH - 12, L'x');
        const std::wstring folder = LR"(\\?\)" + UserDataDirectory() + LR"(\folder-name\)";
        bool cancelled = true;
        Require(!CopyDroppedFiles({folder}, missing, operation, &cancelled) &&
            !cancelled && !fileOperations, "trailing slash hid long destination from Shell dispatch");
    }
    struct Scenario { int code; bool aborted; int expected; };
    const Scenario scenarios[] = {
        {0, false, 1}, {0, true, 0}, {ERROR_CANCELLED, true, 0},
        {ERROR_ACCESS_DENIED, false, -1}, {ERROR_ALREADY_EXISTS, false, -1},
        {ERROR_FILE_NOT_FOUND, false, -1}
    };
    for (DWORD key : {DWORD(MK_CONTROL), DWORD(MK_SHIFT)}) {
        for (const auto& scenario : scenarios) {
            fileOperations = 0; fileOperationResult = scenario.code; fileOperationAborted = scenario.aborted;
            DWORD performed = DROPEFFECT_NONE;
            Require(HandleDroppedFiles(state.tabBar, sources, false, key, destination,
                DROPEFFECT_COPY | DROPEFFECT_MOVE, &performed), "copy/move matrix not accepted");
            const int outcome = state.fileJobs.back().take().value(); state.fileJobs.pop_back();
            Require(outcome == scenario.expected && fileOperations == 1, "copy/move result lost or retried");
            Require(observedFileSources == sources && fileOperationDestination == destination + L"\\" && doubleTerminatedDestination,
                "batch paths changed or truncated");
            Require(fileOperationKind == static_cast<UINT>(key == MK_CONTROL ? FO_COPY : FO_MOVE) &&
                performed == static_cast<DWORD>(key == MK_CONTROL ? DROPEFFECT_COPY : DROPEFFECT_MOVE), "copy/move operation changed");
            Require(observedFileFlags == (FOF_NOCONFIRMMKDIR | FOF_ALLOWUNDO), "Shell collision/cancel prompts or undo flags changed");
            Require(linkElevations == 0, "copy/move used link elevation helper");
            const int warnings = testWarnings;
            state.fileJobs.push_back(StartTestWorker<native_tabbar::DroppedFileJob>([outcome] { return outcome; }));
            state.fileJobs.back().wait();
            PollFileJobs();
            Require(testWarnings == warnings + (outcome < 0 ? 1 : 0) && state.fileJobs.empty(), "cancel incorrectly warned or failure hidden");
        }
    }
}

void RunLinkPartialFailureTests() {
    using namespace native_tabbar;
    Require(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "link matrix COM");
    struct Reset {
        ~Reset() { testLinkWorkerLauncher = nullptr; denyShortcutReservation = false; interceptSymbolicLink = false; CoUninitialize(); }
    } reset;
    testLinkWorkerLauncher = TestLinkWorker; linkElevations = 0; linkTargets.clear();
    const std::wstring directory = UserDataFile(L"link matrix 日本語"), first = directory + L"\\first.txt", second = directory + L"\\second.txt";
    Require(CreateDirectoryW(directory.c_str(), nullptr) != FALSE, "link matrix directory");
    auto write = [](const std::wstring& path) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(file != INVALID_HANDLE_VALUE, "link matrix source"); DWORD written = 0;
        const bool ok = WriteFile(file, "source-preserved", 16, &written, nullptr) != FALSE; CloseHandle(file);
        Require(ok && written == 16, "link matrix source bytes");
    };
    auto preserved = [&](const std::wstring& path) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        char bytes[17]{}; DWORD read = 0;
        const bool ok = file != INVALID_HANDLE_VALUE && ReadFile(file, bytes, 16, &read, nullptr);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        Require(ok && read == 16 && memcmp(bytes, "source-preserved", 16) == 0, "source or collision bytes changed");
    };
    write(first); write(second);
    struct Cleanup {
        std::wstring directory, first, second;
        ~Cleanup() { DeleteFileW((first + L".lnk").c_str()); DeleteFileW((second + L".lnk").c_str()); DeleteFileW(first.c_str()); DeleteFileW(second.c_str()); RemoveDirectoryW(directory.c_str()); }
    } cleanup{directory, first, second};
    const std::wstring folder = directory + L"\\folder";
    Require(CreateDirectoryW(folder.c_str(), nullptr) != FALSE, "shortcut directory");
    const bool created = CopyDroppedFiles({folder + L"\\", LR"(C:\)"}, directory, DropOperation::Shortcut);
    const bool misplaced = DeleteFileW((folder + L"\\.lnk").c_str()) != FALSE;
    const bool folderLink = DeleteFileW((folder + L".lnk").c_str()) != FALSE;
    const bool rootLink = DeleteFileW((directory + L"\\C.lnk").c_str()) != FALSE;
    RemoveDirectoryW(folder.c_str());
    Require(created && !misplaced && folderLink && rootLink, "root or trailing separator misplaced shortcut");
    linkLaunchResult = ERROR_CANCELLED; denyShortcutReservation = true; bool cancelled = false;
    Require(!CopyDroppedFiles({first, second}, directory, DropOperation::Shortcut, &cancelled) && cancelled,
        "partial shortcut UAC cancel lost");
    Require(GetFileAttributesW((first + L".lnk").c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW((second + L".lnk").c_str()) != INVALID_FILE_ATTRIBUTES && linkElevations == 1,
        "partial cancel rolled back successful shortcut or created cancelled shortcut");
    preserved(first); preserved(second);
    DeleteFileW((second + L".lnk").c_str());
    write(second + L".lnk"); // Existing destination is deliberately not a shortcut.
    denyShortcutReservation = true;
    Require(!CopyDroppedFiles({first, second}, directory, DropOperation::Shortcut, &cancelled) && !cancelled,
        "UAC cancel hid another shortcut collision");
    preserved(second + L".lnk"); preserved(first); preserved(second);
    WIN32_FIND_DATAW found{}; HANDLE search = FindFirstFileW((directory + L"\\*.tmp").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) FindClose(search);
    Require(search == INVALID_HANDLE_VALUE && GetFileAttributesW(lastLinkRequestPath.c_str()) == INVALID_FILE_ATTRIBUTES,
        "cancel leaked shortcut temporary or elevation request");
    interceptSymbolicLink = true; linkTargets.clear(); linkFlags.clear(); linkErrors = {ERROR_PRIVILEGE_NOT_HELD, ERROR_ACCESS_DENIED, ERROR_SUCCESS, ERROR_ACCESS_DENIED};
    linkLaunchResult = ERROR_SUCCESS; linkElevations = 0;
    Require(!CopyDroppedFiles({first, second}, directory, DropOperation::SymbolicLink, &cancelled) && !cancelled && linkElevations == 1 && linkTargets.size() == 4,
        "mixed elevated symbolic-link result hidden or repeated");
    preserved(first); preserved(second);
    Require(GetFileAttributesW(lastLinkRequestPath.c_str()) == INVALID_FILE_ATTRIBUTES, "failed elevation request leaked");
}


// Explicit opt-in only: real Shell dialogs and UAC, never called by the test suite.
int RunLiveFileOperation(int argc, wchar_t* argv[]) {
    if (argc > 1 && wcscmp(argv[1], native_tabbar::kLinkWorkerArgument) == 0)
        return (argc == 4 || argc == 5) ? static_cast<int>(native_tabbar::RunSymbolicLinkWorker(argv[2], argv[3], argc == 5 ? argv[4] : nullptr)) : ERROR_INVALID_PARAMETER;
    if (argc != 5) return ERROR_INVALID_PARAMETER;
    DropOperation operation;
    if (wcscmp(argv[2], L"copy") == 0) operation = DropOperation::Copy;
    else if (wcscmp(argv[2], L"move") == 0) operation = DropOperation::Move;
    else if (wcscmp(argv[2], L"shortcut") == 0) operation = DropOperation::Shortcut;
    else if (wcscmp(argv[2], L"symlink") == 0) operation = DropOperation::SymbolicLink;
    else if (wcscmp(argv[2], L"elevated-symlink") == 0) {
        // Force only the first failure, even on machines that allow unprivileged links.
        // The normal runas helper in a fresh process must create the actual link.
        if (TokenIsElevated()) return ERROR_INVALID_STATE;
        interceptSymbolicLink = true;
        linkErrors = {ERROR_PRIVILEGE_NOT_HELD};
        operation = DropOperation::SymbolicLink;
    }
    else return ERROR_INVALID_PARAMETER;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized)) return static_cast<int>(initialized);
    bool cancelled = false;
    const bool success = CopyDroppedFiles({argv[3]}, argv[4], operation, &cancelled);
    CoUninitialize();
    if (interceptSymbolicLink && success) {
        if (linkTargets.size() != 1) return ERROR_INVALID_STATE;
        const DWORD attributes = GetFileAttributesW(linkTargets.front().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return ERROR_INVALID_DATA;
    }
    const int outcome = success ? 0 : (cancelled ? 2 : 1);
    std::cout << "LIVE outcome=" << outcome << " (0=success, 1=failure, 2=cancelled)\n";
    return outcome;
}
