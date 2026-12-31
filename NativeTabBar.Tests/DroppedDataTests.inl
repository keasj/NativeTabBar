// Included by RuntimeTests.cpp to share its Win32 hooks and fixtures.
using native_tabbar::ValidateShellIdList;

void TestShellIdListBounds() {
    Require(!ValidateShellIdList(nullptr, 0), "null CIDA accepted");
    const UINT offsets[] = { 1, 12, 14 };
    std::vector<BYTE> data(16, 0);
    memcpy(data.data(), offsets, sizeof(offsets));
    Require(ValidateShellIdList(data.data(), data.size()), "valid empty PIDLs rejected");
    for (SIZE_T size = 0; size < data.size(); ++size) {
        Require(!ValidateShellIdList(data.data(), size), "truncated CIDA accepted");
    }
    UINT invalid = 0xffffffff;
    memcpy(data.data(), &invalid, sizeof(invalid));
    Require(!ValidateShellIdList(data.data(), data.size()), "overflowing CIDA count accepted");
    memcpy(data.data(), offsets, sizeof(offsets));
    memcpy(data.data() + 8, &invalid, sizeof(invalid));
    Require(!ValidateShellIdList(data.data(), data.size()), "out-of-range child offset accepted");
    invalid = 4;
    memcpy(data.data() + 8, &invalid, sizeof(invalid));
    Require(!ValidateShellIdList(data.data(), data.size()), "header-overlapping PIDL accepted");
    memcpy(data.data(), offsets, sizeof(offsets));
    data[14] = 1;
    Require(!ValidateShellIdList(data.data(), data.size()), "undersized PIDL item accepted");
    data[14] = 2;
    Require(!ValidateShellIdList(data.data(), data.size()), "unterminated PIDL accepted");
    data[14] = 255;
    Require(!ValidateShellIdList(data.data(), data.size()), "oversized PIDL item accepted");
    data[14] = 0;
    std::vector<BYTE> unaligned(17, 0);
    memcpy(unaligned.data() + 1, data.data(), data.size());
    Require(ValidateShellIdList(unaligned.data() + 1, data.size()), "unaligned CIDA rejected");
    std::cout << "PASS CIDA bounds, offsets, and PIDL termination\n";
}

void RunSharedPidlValidationTests() {
    const UINT count = 100000;
    const UINT header = sizeof(UINT) * (count + 2);
    std::vector<BYTE> bytes(header + count * sizeof(USHORT) + sizeof(USHORT), 0);
    memcpy(bytes.data(), &count, sizeof(count));
    const USHORT itemSize = sizeof(USHORT);
    for (UINT i = 0; i < count; ++i)
        memcpy(bytes.data() + header + i * sizeof(USHORT), &itemSize, sizeof(itemSize));
    for (int layout : {0, 1, 2}) {
        for (UINT i = 0; i <= count; ++i) {
            const UINT offset = header + (layout == 0 ? 0 : (layout == 1 ? i : count - i) * sizeof(USHORT));
            memcpy(bytes.data() + sizeof(UINT) * (i + 1), &offset, sizeof(offset));
        }
        const ULONGLONG started = GetTickCount64();
        Require(ValidateShellIdList(bytes.data(), bytes.size()), "valid shared PIDL was rejected");
        const ULONGLONG elapsed = GetTickCount64() - started;
        std::cout << "Shared PIDL layout " << layout << " validation ms: " << elapsed << '\n';
        Require(elapsed < 2000, "shared PIDL validation repeated full suffix scans");
        const USHORT invalid = 1;
        memcpy(bytes.data() + bytes.size() - sizeof(USHORT), &invalid, sizeof(invalid));
        Require(!ValidateShellIdList(bytes.data(), bytes.size()), "invalid shared PIDL terminator was accepted");
        const USHORT terminator = 0;
        memcpy(bytes.data() + bytes.size() - sizeof(USHORT), &terminator, sizeof(terminator));
    }
    // A validated parent must not hide an invalid child offset.
    const UINT invalidOffset = static_cast<UINT>(bytes.size() - 1);
    memcpy(bytes.data() + sizeof(UINT) * (count + 1), &invalidOffset, sizeof(invalidOffset));
    Require(!ValidateShellIdList(bytes.data(), bytes.size()), "truncated child after cached parent was accepted");
}

class GuardedDropData final : public ReviewDropData {
public:
    int reads = 0, queries = 0, refs = 1;
    bool cida = false;
    bool threeItems = false;
    std::atomic<bool>* cancelOnCida = nullptr;
    HGLOBAL memory = nullptr;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
        ++queries;
        if (cida) return format->cfFormat == RegisterClipboardFormatW(CFSTR_SHELLIDLIST) ? S_OK : DV_E_FORMATETC;
        return ReviewDropData::QueryGetData(format);
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
        ++reads;
        if (cida) {
            if (format->cfFormat != RegisterClipboardFormatW(CFSTR_SHELLIDLIST)) return DV_E_FORMATETC;
            if (cancelOnCida) *cancelOnCida = true;
            memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, threeItems ? 22 : 16);
            if (threeItems) {
                // Desktop parent and three empty relative PIDLs share the same terminator.
                const UINT header[] = {3, 20, 20, 20, 20};
                void* bytes = GlobalLock(memory);
                memcpy(bytes, header, sizeof(header));
                GlobalUnlock(memory);
            }
            medium->tymed = TYMED_HGLOBAL; medium->hGlobal = memory; medium->pUnkForRelease = nullptr;
            return S_OK;
        }
        const HRESULT result = ReviewDropData::GetData(format, medium);
        if (SUCCEEDED(result)) memory = medium->hGlobal;
        return result;
    }
};

void RunDropAcquisitionTests() {
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { g_state = nullptr; failDropRead = false; interceptFileOperation = false; fakeForeground = nullptr; useTestCursor = false; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.shellExplorer.SetTestTitle(L"C:\\Windows", L"Windows");
    GuardedDropData data;
    TabDropTarget target(state.tabBar, BindRecordingFolder);

    const wchar_t* cursorClass = L"CodexComputerUseCursorOverlay";
    WNDCLASSW cursorWindowClass{};
    cursorWindowClass.lpfnWndProc = DefWindowProcW;
    cursorWindowClass.hInstance = GetModuleHandleW(nullptr);
    cursorWindowClass.lpszClassName = cursorClass;
    Require(RegisterClassW(&cursorWindowClass) != 0, "cursor overlay class registration failed");
    HWND cursorOverlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        cursorClass, L"", WS_POPUP, 100, 160, 800, 640, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    struct CursorCleanup {
        HWND window; const wchar_t* name;
        ~CursorCleanup() { DestroyWindow(window); UnregisterClassW(name, GetModuleHandleW(nullptr)); }
    } cursorCleanup{cursorOverlay, cursorClass};
    Require(cursorOverlay != nullptr && SetLayeredWindowAttributes(cursorOverlay, 0, 128, LWA_ALPHA),
        "cursor overlay creation failed");
    HWND blocker = windows.Add();
    SetWindowPos(state.explorer, HWND_TOPMOST, 100, 200, 800, 600, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowPos(state.tabBar, HWND_TOPMOST, 100, 160, 800, 36, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowPos(blocker, HWND_TOPMOST, 200, 300, 300, 200, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowPos(cursorOverlay, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(blocker, SW_HIDE);
    Require(CanAcceptBackgroundDrop(state.tabBar), "input-transparent cursor overlay blocks background drop");
    SetWindowLongPtrW(cursorOverlay, GWL_EXSTYLE, GetWindowLongPtrW(cursorOverlay, GWL_EXSTYLE) & ~WS_EX_TRANSPARENT);
    Require(!CanAcceptBackgroundDrop(state.tabBar), "same class without input transparency bypasses obstruction");
    SetWindowLongPtrW(cursorOverlay, GWL_EXSTYLE, GetWindowLongPtrW(cursorOverlay, GWL_EXSTYLE) | WS_EX_TRANSPARENT);
    ShowWindow(blocker, SW_SHOWNOACTIVATE);
    fakeForeground = state.explorer;
    Require(!CanAcceptBackgroundDrop(state.tabBar), "active host behind another window accepted background drop");
    Require(CanAcceptBackgroundDrop(state.tabBar, blocker), "dragged source blocked its own absorption");
    SetWindowLongPtrW(blocker, GWL_EXSTYLE, GetWindowLongPtrW(blocker, GWL_EXSTYLE) | WS_EX_LAYERED);
    Require(SetLayeredWindowAttributes(blocker, 0, 0, LWA_ALPHA) != FALSE, "transparent blocker setup failed");
    Require(CanAcceptBackgroundDrop(state.tabBar), "fully transparent overlay blocked a drop");
    SetLayeredWindowAttributes(blocker, 0, 128, LWA_ALPHA);
    Require(!CanAcceptBackgroundDrop(state.tabBar), "visible translucent window accepted a drop");
    const LONG_PTR blockerStyle = GetWindowLongPtrW(blocker, GWL_EXSTYLE);
    SetWindowLongPtrW(blocker, GWL_EXSTYLE, blockerStyle | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW);
    Require(!CanAcceptBackgroundDrop(state.tabBar), "unrelated input-transparent window bypasses obstruction");
    SetWindowLongPtrW(blocker, GWL_EXSTYLE, blockerStyle);
    SetWindowLongPtrW(blocker, GWL_EXSTYLE, GetWindowLongPtrW(blocker, GWL_EXSTYLE) & ~WS_EX_LAYERED);
    SetWindowPos(blocker, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    Require(CanAcceptBackgroundDrop(state.tabBar), "window behind the host blocked a drop");
    SetWindowPos(blocker, HWND_TOPMOST, 200, 160, 300, 36, SWP_NOACTIVATE);
    Require(!CanAcceptBackgroundDrop(state.tabBar), "window covering only the bar accepted a drop");
    SetWindowPos(blocker, HWND_TOPMOST, 200, 300, 300, 200, SWP_NOACTIVATE);
    POINT blank{500, 10}; ClientToScreen(state.tabBar, &blank);
    DWORD blockedEffect = DROPEFFECT_COPY;
    Require(CanAcceptFolderDrop(state.tabBar, POINT{500, 10}), "exposed blank area rejected behind another window");
    target.DragEnter(&data, 0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_COPY, "exposed blank hover rejected behind another window");
    target.DragLeave();
    SetWindowPos(blocker, HWND_TOPMOST, 200, 160, 300, 36, SWP_NOACTIVATE);
    Require(CanAcceptFolderDrop(state.tabBar, POINT{500, 10}), "partially covered bar rejected exposed drop point");
    Require(!CanAcceptFolderDrop(state.tabBar, POINT{200, 10}), "covered drop point accepted folder drop");
    SetWindowPos(blocker, HWND_TOPMOST, 550, 160, 200, 36, SWP_NOACTIVATE);
    data.reads = data.queries = 0;
    blockedEffect = DROPEFFECT_COPY;
    target.DragEnter(&data, 0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE && data.reads == 0 && data.queries == 0,
        "covered blank area fetched drag data");
    blockedEffect = DROPEFFECT_COPY;
    target.Drop(&data, 0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE && data.reads == 0 && state.asyncDrops.empty(),
        "covered background Drop started acquisition");
    useTestCursor = true;
    testCursor = POINT{850, 170};
    Require(IsCursorInAbsorbZone(), "exposed absorption point rejected with another part of the bar covered");
    SetWindowPos(blocker, HWND_TOPMOST, 200, 300, 300, 200, SWP_NOACTIVATE);
    Require(IsCursorInAbsorbZone(), "exposed absorption point rejected with the Explorer body covered");
    SetWindowPos(blocker, HWND_TOPMOST, 800, 160, 100, 36, SWP_NOACTIVATE);
    Require(!IsCursorInAbsorbZone() && IsCursorInAbsorbZone(blocker),
        "absorption did not reject a covered point or exempt the dragged source");
    ShowWindow(blocker, SW_HIDE);
    fakeForeground = blocker;
    Require(CanAcceptBackgroundDrop(state.tabBar) && IsCursorInAbsorbZone(),
        "nonactive unobstructed host rejected absorption");
    blockedEffect = DROPEFFECT_COPY;
    target.DragEnter(&data, 0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_COPY, "nonactive foreground pair rejected folder hover");
    target.DragLeave();
    const DWORD allEffects = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK;
    const int readsBeforeRightDrag = data.reads;
    const int queriesBeforeRightDrag = data.queries;
    blockedEffect = allEffects;
    target.DragEnter(&data, MK_RBUTTON, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE, "background accepted right-drag hover");
    blockedEffect = allEffects;
    target.DragOver(0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE, "background lost remembered right-drag state");
    blockedEffect = allEffects;
    target.Drop(&data, 0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE && data.reads == readsBeforeRightDrag &&
        data.queries == queriesBeforeRightDrag && data.refs == 1 && state.asyncDrops.empty() &&
        state.tabState.Paths().size() == 1, "background right-drop acquired data or changed tabs");
    blockedEffect = allEffects;
    target.Drop(&data, MK_RBUTTON, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE && data.reads == readsBeforeRightDrag,
        "background accepted explicit right-drop without hover");
    POINT tabPoint{20, 10}; ClientToScreen(state.tabBar, &tabPoint);
    blockedEffect = allEffects;
    target.DragEnter(&data, MK_RBUTTON, {tabPoint.x, tabPoint.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_MOVE, "tab rejected right-drag hover");
    recordingFolder.failLeave = true;
    HRESULT leaveResult = target.DragLeave();
    Require(FAILED(leaveResult) && recordingFolder.refs == 1 && data.refs == 1,
        "throwing Shell DragLeave lost its failure or leaked references");
    blockedEffect = allEffects;
    target.DragEnter(&data, MK_RBUTTON, {tabPoint.x, tabPoint.y}, &blockedEffect);
    blockedEffect = allEffects;
    target.DragOver(0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE, "right-drag from tab accepted background hover");
    const int readsBeforeBackgroundDrop = data.reads;
    blockedEffect = allEffects;
    target.Drop(&data, 0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE && data.reads == readsBeforeBackgroundDrop &&
        data.refs == 1 && state.asyncDrops.empty() && state.tabState.Paths().size() == 1,
        "right-drop from tab acquired background data or changed tabs");
    blockedEffect = DROPEFFECT_COPY;
    target.DragEnter(&data, MK_LBUTTON, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_COPY, "right-drop state leaked into next left drag");
    SetWindowPos(blocker, HWND_TOPMOST, 550, 160, 200, 36, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    blockedEffect = DROPEFFECT_COPY;
    target.DragOver(0, {blank.x, blank.y}, &blockedEffect);
    Require(blockedEffect == DROPEFFECT_NONE, "DragOver ignored a stacking change");
    target.DragLeave();
    ShowWindow(blocker, SW_HIDE);
    ShowWindow(state.explorer, SW_HIDE);
    Require(!CanAcceptBackgroundDrop(state.tabBar), "hidden host accepted background drop");
    ShowWindow(state.tabBar, SW_HIDE);
    fakeForeground = nullptr; useTestCursor = false;
    data.reads = data.queries = 0;
    POINT outside{-10, -10}, inside{20,10};
    ClientToScreen(state.tabBar, &outside); ClientToScreen(state.tabBar, &inside);
    DWORD effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    target.DragEnter(&data, 0, {outside.x,outside.y}, &effect);
    Require(data.reads == 0 && data.queries == 0 && effect == DROPEFFECT_NONE, "non-target hover fetched external data");
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    target.DragOver(0, {inside.x,inside.y}, &effect);
    Require(data.reads == 0 && data.queries == 0 && effect == DROPEFFECT_COPY, "hover fetched paths or lost provisional feedback");
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    target.DragOver(MK_CONTROL, {inside.x,inside.y}, &effect);
    Require(data.reads == 0 && data.queries == 0 && effect == DROPEFFECT_COPY, "hover queried again or ignored Ctrl");
    target.DragLeave();
    Require(data.refs == 1, "DragLeave retained data object");
    effect = DROPEFFECT_COPY;
    target.DragEnter(&data, 0, {inside.x,inside.y}, &effect);
    Require(data.reads == 0 && data.queries == 0, "new drag blocked on the source before Drop");
    interceptFileOperation = true; fileOperations = 0;
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    target.Drop(&data, 0, {inside.x,inside.y}, &effect);
    for (auto& job : state.fileJobs) job.wait();
    PollFileJobs();
    Require(data.reads == 1 && data.refs == 1 && fileOperations == 1 && fileOperationKind == FO_MOVE && effect == DROPEFFECT_NONE,
        "Drop did not refresh data, release source or preserve target-owned move");
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    target.DragEnter(&data, MK_RBUTTON, {outside.x,outside.y}, &effect);
    effect = DROPEFFECT_COPY | DROPEFFECT_MOVE;
    target.DragOver(MK_CONTROL, {inside.x,inside.y}, &effect);
    Require(effect == DROPEFFECT_MOVE, "lazy acquisition lost right-drag state");
    target.DragLeave();
    {
        TabDropTarget abandoned(state.tabBar);
        effect = DROPEFFECT_COPY;
        abandoned.DragEnter(&data, 0, {outside.x,outside.y}, &effect);
    }
    Require(data.refs == 1, "target destruction retained drag source");
}

class PartialDropArray final : public IShellItemArray {
public:
    std::atomic<bool>* cancelOnFailure = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** value) override {
        *value = nullptr;
        if (iid != IID_IUnknown && iid != IID_IShellItemArray) return E_NOINTERFACE;
        *value = static_cast<IShellItemArray*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override { return --refs; }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD* count) override { *count = 3; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetItemAt(DWORD index, IShellItem** item) override {
        *item = nullptr;
        if (index == 1) {
            if (cancelOnFailure) *cancelOnFailure = true;
            return E_FAIL;
        }
        return SHCreateItemFromParsingName(L"C:\\Windows", nullptr, IID_PPV_ARGS(item));
    }
    HRESULT STDMETHODCALLTYPE BindToHandler(IBindCtx*, REFGUID, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPropertyStore(GETPROPERTYSTOREFLAGS, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPropertyDescriptionList(REFPROPERTYKEY, REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetAttributes(SIATTRIBFLAGS, SFGAOF, SFGAOF*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EnumItems(IEnumShellItems**) override { return E_NOTIMPL; }
    ULONG refs = 1;
};

void RunDropExceptionCleanupTests() {
    {
        std::wstring names;
        for (int i = 0; i < 4000; ++i) {
            names += L"C:\\日本\\" + std::to_wstring(i);
            names.push_back(0);
        }
        const auto read = [](const void* data, size_t bytes, BOOL wide, DWORD offset = sizeof(DROPFILES)) {
            HGLOBAL memory = GlobalAlloc(GHND, sizeof(DROPFILES) + bytes);
            Require(memory != nullptr, "HDROP allocation");
            auto drop = static_cast<DROPFILES*>(GlobalLock(memory));
            drop->pFiles = offset;
            drop->fWide = wide;
            memcpy(drop + 1, data, bytes);
            GlobalUnlock(memory);
            auto result = ReadDroppedFiles(static_cast<HDROP>(memory));
            Require(!GlobalFree(memory), "HDROP still locked");
            return result;
        };
        indexedDropQueries = 0;
        auto files = read(names.c_str(), (names.size() + 1) * sizeof(wchar_t), TRUE);
        Require(files.size() == 4000 && *files.begin() == L"C:\\日本\\0" &&
            files.begin()[3999] == L"C:\\日本\\3999", "large HDROP order or Unicode lost");
        Require(indexedDropQueries <= 2, "HDROP rescanned for each file");
        const char ansi[] = "C:\\one\0D:\\two\0";
        auto narrow = read(ansi, sizeof(ansi), FALSE);
        Require(narrow.size() == 2 && narrow.begin()[1] == L"D:\\two", "ANSI HDROP conversion");
        Require(read(ansi, sizeof(ansi), FALSE, MAXDWORD).empty(), "invalid HDROP offset accepted");
        Require(native_tabbar::ReadDropList(ansi, sizeof(ansi) - 1, nullptr).empty(), "missing final NUL accepted");
        Require(native_tabbar::ReadDropList(ansi, sizeof(ansi) - 2, nullptr).empty(), "partial HDROP accepted");
        const std::atomic<bool> stop{true};
        Require(native_tabbar::ReadDropList(ansi, sizeof(ansi), &stop).empty(), "cancelled HDROP read");
    }
    {
        constexpr size_t budget = 8 * 1024 * 1024;
        native_tabbar::DroppedPaths paths;
        Require(!paths.Prepare(budget / sizeof(std::wstring_view) + 1), "oversized drop array accepted");
        constexpr size_t chars = (budget - 3 * sizeof(std::wstring_view)) / sizeof(wchar_t);
        Require(paths.Prepare(3) && paths.Append(L"A"), "drop budget setup");
        Require(!paths.AllocateNext(chars - 2), "drop exceeded aggregate budget by a terminator");
        Require(paths.AllocateNext(chars - 3) && paths.size() == 2, "exact drop budget rejected");
        Require(!paths.Append(L"B") && paths.size() == 2, "exhausted drop budget accepted");
        Require(paths.Prepare(1) && paths.Append(L"C"), "drop budget not reset");
        Require(!paths.Append(L"D"), "drop exceeded reserved slots");
        const UINT count = static_cast<UINT>(budget / sizeof(std::wstring_view) + 1);
        std::vector<UINT> header(count + 2, 0);
        header[0] = count;
        HRESULT error = S_OK;
        Require(!ValidateShellIdList(header.data(), header.size() * sizeof(UINT), &error) &&
            error == E_OUTOFMEMORY, "oversized CIDA did not report the drop limit");
    }
    ReviewWindows windows;
    State state; g_state = &state;
    struct Reset { ~Reset() { failDropRead = false; failCidaSize = false; g_state = nullptr; } } reset;
    state.explorer = state.normalExplorer = windows.Add();
    state.tabBar = windows.Add(L"STATIC", state.explorer);
    state.tabState.AddObservedLocation(L"C:\\Windows");
    state.shellExplorer.SetTestTitle(L"C:\\Windows", L"Windows");
    GuardedDropData data;
    TabDropTarget target(state.tabBar);
    POINT inside{20,10}; ClientToScreen(state.tabBar, &inside);
    failDropRead = true;
    DWORD effect = DROPEFFECT_COPY;
    HRESULT result = target.DragEnter(&data, 0, {inside.x,inside.y}, &effect);
    Require(result == S_OK && effect == DROPEFFECT_COPY, "DragEnter tried to read the payload");
    Require(data.reads == 0 && !data.memory, "DragEnter acquired a medium");
    effect = DROPEFFECT_COPY;
    result = target.Drop(&data, MK_CONTROL, {inside.x,inside.y}, &effect);
    Require(result == E_OUTOFMEMORY && effect == DROPEFFECT_NONE && state.fileJobs.empty(), "failed Drop started work or leaked exception");
    Require(GlobalFlags(data.memory) == GMEM_INVALID_HANDLE && data.refs == 1, "failed Drop retained medium or source");
    failDropRead = false; failCidaSize = true; data.cida = true; dropUnlockCalls = 0;
    effect = DROPEFFECT_COPY;
    result = target.Drop(&data, MK_CONTROL, {inside.x,inside.y}, &effect);
    Require(result == E_OUTOFMEMORY && effect == DROPEFFECT_NONE && state.fileJobs.empty(), "CIDA exception escaped or started work");
    Require(dropUnlockCalls == 1 && GlobalFlags(data.memory) == GMEM_INVALID_HANDLE, "CIDA exception did not unlock and release medium");
    failCidaSize = false;
    data.threeItems = true;
    // A cancelled read must not ask the source for an alternate Shell format.
    const std::atomic<bool> cancelled{true};
    data.memory = nullptr;
    Require(ReadDroppedData(&data, &cancelled).empty() && !data.memory,
        "cancelled file drop queried the Shell fallback");
    for (int allocation = 0; allocation < 6; ++allocation) {
        cidaItemToFail = 3; // Force the CIDA fallback for each allocation site.
        DroppedPaths batch;
        {
            AllocationFailure fail(allocation);
            batch = ReadDroppedData(&data);
        }
        Require(batch.status == E_OUTOFMEMORY && batch.empty() && GlobalFlags(data.memory) == GMEM_INVALID_HANDLE,
            "CIDA allocation failure published a partial batch or retained its medium");
    }
    cidaItemToFail = 3;
    const auto complete = ReadDroppedData(&data);
    cidaItemToFail = 1;
    const auto partial = ReadDroppedData(&data);
    cidaItemToFail = -1;
    Require(complete.size() == 3, "complete three-item CIDA fixture failed");
    Require(partial.empty(), "partial CIDA was accepted");

    PartialDropArray array;
    dropArrayFixture = &array;
    struct ClearArray { ~ClearArray() { dropArrayFixture = nullptr; } } clearArray;
    Require(ReadDroppedData(&data).size() == 3, "incomplete array did not retry the full CIDA");
    std::atomic<bool> interrupted{false};
    array.cancelOnFailure = &interrupted;
    const int beforeRead = data.reads;
    const auto stopped = ReadDroppedData(&data, &interrupted);
    array.cancelOnFailure = nullptr;
    Require(interrupted && data.reads == beforeRead + 1 && stopped.empty() && array.refs == 1,
        "cancelled Shell array read retried GetData for CIDA");
    const int afterRead = data.reads;
    Require(ReadDroppedData(&data, &interrupted).empty() && data.reads == afterRead,
        "already cancelled drop queried the source");
    interrupted = false;
    data.cancelOnCida = &interrupted;
    const auto cancelledCida = ReadDroppedData(&data, &interrupted);
    data.cancelOnCida = nullptr;
    Require(interrupted && cancelledCida.empty() && GlobalFlags(data.memory) == GMEM_INVALID_HANDLE,
        "cancelled CIDA published paths or retained the medium");
    data.threeItems = false;
    effect = DROPEFFECT_MOVE;
    interceptFileOperation = true;
    result = target.Drop(&data, MK_SHIFT, {inside.x,inside.y}, &effect);
    for (auto& job : state.fileJobs) job.wait();
    interceptFileOperation = false;
    Require(result == DV_E_FORMATETC && effect == DROPEFFECT_NONE && state.fileJobs.empty() && array.refs == 1,
        "incomplete Shell array started a partial move");
}
