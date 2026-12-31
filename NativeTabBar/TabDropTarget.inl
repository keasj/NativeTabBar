using native_tabbar::IsFolderPath;
using native_tabbar::ResolveDroppedFolderPath;

DWORD DefaultDropEffect(const DroppedPaths& files, std::wstring_view destination) {
    const auto driveNumber = [](std::wstring_view path) {
        if (path.size() < 3) return -1;
        const wchar_t* drive = path.data();
        if (native_tabbar::IsExtendedDrivePath(path)) drive += 4;
        const int number = PathGetDriveNumberW(drive);
        return number >= 0 && (drive[2] == L'\\' || drive[2] == L'/') ? number : -1;
    };
    const int destinationDrive = driveNumber(destination);
    if (files.empty() || destinationDrive < 0) return DROPEFFECT_COPY;
    for (const auto& source : files)
        if (driveNumber(source) != destinationDrive) return DROPEFFECT_COPY;
    return DROPEFFECT_MOVE;
}

std::optional<DropOperation> ChooseDropOperation(HWND hwnd, POINTL point, DWORD allowed) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return std::nullopt;
    AppendMenuW(menu, MF_STRING | ((allowed & DROPEFFECT_COPY) ? 0 : MF_GRAYED), 1, UiText(L"コピー", L"Copy"));
    AppendMenuW(menu, MF_STRING | ((allowed & DROPEFFECT_MOVE) ? 0 : MF_GRAYED), 2, UiText(L"移動", L"Move"));
    AppendMenuW(menu, MF_STRING | ((allowed & DROPEFFECT_LINK) ? 0 : MF_GRAYED), 3, UiText(L"シンボリックリンク", L"Symbolic link"));
    AppendMenuW(menu, MF_STRING | ((allowed & DROPEFFECT_LINK) ? 0 : MF_GRAYED), 4, UiText(L"ショートカット", L"Shortcut"));
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 5, UiText(L"キャンセル", L"Cancel"));
    UINT command = ModalPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, hwnd);
    DestroyMenu(menu);
    switch (command) {
    case 1: return DropOperation::Copy;
    case 2: return DropOperation::Move;
    case 3: return DropOperation::SymbolicLink;
    case 4: return DropOperation::Shortcut;
    default: return std::nullopt;
    }
}

DropInput CaptureDropInput(DWORD keys) {
    DropInput input{keys, (GetKeyState(VK_MENU) & 0x8000) != 0};
    if (GetKeyState(VK_CONTROL) & 0x8000) input.keys |= MK_CONTROL;
    if (GetKeyState(VK_SHIFT) & 0x8000) input.keys |= MK_SHIFT;
    return input;
}

HRESULT StartDroppedFiles(const DroppedPaths& dropped, bool folderDropZone, DWORD keyState,
    std::wstring_view dropDestination, DWORD allowed, DWORD* performed, const DropInput* input,
    std::optional<DropOperation> menuChoice, bool hasReservedSlot) {
    if (performed) *performed = DROPEFFECT_NONE;
    if (!g_state || dropped.empty() || g_state->closeAfterFileJobs) return E_ABORT;
    if (folderDropZone) {
        ControlPanelTrace(L"FolderDrop data-ready count=%llu", static_cast<unsigned long long>(dropped.size()));
        const DWORD addedEffect = (allowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : (allowed & DROPEFFECT_COPY);
        if (!addedEffect) return E_ABORT;
        bool handled = false;
        for (std::wstring_view rawPath : dropped) {
            if (rawPath.empty() || rawPath.size() > (8 * 1024 * 1024 - sizeof(DWORD)) / sizeof(wchar_t)) continue;
            if (g_state->queuedFolders.size() >= 64) { ++g_state->rejectedFolderDrops; continue; }
            // Namespace aliases need only lexical normalization. Filesystem and
            // shortcut resolution can block, so leave them to the Shell helper.
            if (rawPath.rfind(L"::", 0) != 0 && rawPath.rfind(L"shell:", 0) != 0) {
                if (!g_state->queuedFolders.Append(rawPath)) continue;
                handled = true;
                continue;
            }
            native_tabbar::SharedTextBuffer<wchar_t> path;
            if (!native_tabbar::ShellExplorer::NormalizeLocation(rawPath, path)) continue;
            if (!g_state->pendingTabs && g_state->queuedFolders.empty()) {
                native_tabbar::TabState proposed = g_state->tabState;
                if (!proposed.AddObservedLocation(path.View()) || !BeginTabChange(std::move(proposed))) continue;
            } else if (!g_state->queuedFolders.Append(path.View())) continue;
            handled = true;
        }
        if (handled) PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        if (handled && performed) *performed = addedEffect;
        return handled ? S_OK : E_ABORT;
    }

    if (g_state->tabState.ActiveIndex() >= g_state->tabState.Paths().size()) return E_ABORT;
    // Own the destination before opening a modal menu or invoking Shell code.
    native_tabbar::SharedTextBuffer<wchar_t> destination;
    if (!destination.Assign(dropDestination.empty()
        ? g_state->tabState.Paths()[g_state->tabState.ActiveIndex()] : dropDestination)) return E_OUTOFMEMORY;
    DropOperation operation = DropOperation::Copy;
    bool controlPressed = (keyState & MK_CONTROL) != 0 || (!input && (GetKeyState(VK_CONTROL) & 0x8000) != 0);
    bool shiftPressed = (keyState & MK_SHIFT) != 0 || (!input && (GetKeyState(VK_SHIFT) & 0x8000) != 0);
    bool altPressed = input ? input->alt : (GetKeyState(VK_MENU) & 0x8000) != 0;
    if (menuChoice) operation = *menuChoice;
    else if (controlPressed && shiftPressed) operation = DropOperation::Shortcut;
    else if (altPressed) operation = DropOperation::SymbolicLink;
    else if (shiftPressed) operation = DropOperation::Move;
    else if (controlPressed) operation = DropOperation::Copy;
    else if (DefaultDropEffect(dropped, destination.View()) == DROPEFFECT_MOVE) operation = DropOperation::Move;
    DWORD selectedEffect = operation == DropOperation::Copy ? DROPEFFECT_COPY :
        (operation == DropOperation::Move ? DROPEFFECT_MOVE : DROPEFFECT_LINK);
    if (!menuChoice && (allowed & selectedEffect) == 0 &&
        !controlPressed && !shiftPressed && !altPressed) {
        selectedEffect = (allowed & DROPEFFECT_COPY) ? DROPEFFECT_COPY :
            ((allowed & DROPEFFECT_MOVE) ? DROPEFFECT_MOVE : (allowed & DROPEFFECT_LINK));
        operation = selectedEffect == DROPEFFECT_COPY ? DropOperation::Copy :
            (selectedEffect == DROPEFFECT_MOVE ? DropOperation::Move : DropOperation::Shortcut);
    }
    if (!selectedEffect || (allowed & selectedEffect) == 0) return E_ABORT;
    if (g_state->closeAfterFileJobs || (!hasReservedSlot && g_state->fileJobs.size() + g_state->asyncDrops.size() >= 16) || g_state->fileJobs.size() >= 16) return E_ABORT;
    HANDLE closing = nullptr;
    if (operation == DropOperation::SymbolicLink || operation == DropOperation::Shortcut) {
        if (!g_state->linkShutdown.Get()) g_state->linkShutdown.Attach(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        closing = g_state->linkShutdown.Get();
        if (!closing) return HRESULT_FROM_WIN32(GetLastError());
    }
    auto entry = g_state->fileJobs.push_back();
    if (!entry.slot) return E_OUTOFMEMORY;
    entry->kind = operation;
    const DWORD startError = entry->tryStart([dropped, destination, operation, closing]() noexcept {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(initialized)) return -1;
        struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
        bool cancelled = false;
        return CopyDroppedFiles(dropped, destination.View(), operation, &cancelled, closing) ? 1 : (cancelled ? 0 : -1);
    });
    if (startError != ERROR_SUCCESS) {
        g_state->fileJobs.erase(entry);
        return HRESULT_FROM_WIN32(startError);
    }
    if (performed) *performed = selectedEffect;
    return S_OK;
}

bool HandleDroppedFiles(HWND hwnd, const DroppedPaths& dropped, bool folderDropZone, DWORD keyState = 0,
    std::wstring_view dropDestination = {},
    DWORD allowed = DROPEFFECT_COPY | DROPEFFECT_MOVE | DROPEFFECT_LINK, DWORD* performed = nullptr, const DropInput* input = nullptr,
    std::optional<DropOperation> menuChoice = std::nullopt) {
    const HRESULT result = StartDroppedFiles(dropped, folderDropZone, keyState, dropDestination, allowed, performed, input, menuChoice, false);
    if (FAILED(result) && result != E_ABORT)
        ModalMessageBox(hwnd, UiText(L"ファイル操作を開始できませんでした。", L"Could not start the file operation."), L"NativeTabBar", MB_OK | MB_ICONWARNING);
    return SUCCEEDED(result);
}

DWORD SelectDropEffect(DWORD allowed, DWORD keys = 0, bool folderZone = false, DWORD preferred = DROPEFFECT_COPY) {
    if (folderZone) return (allowed & DROPEFFECT_LINK) ? DROPEFFECT_LINK : (allowed & DROPEFFECT_COPY);
    if ((keys & MK_RBUTTON) == 0) {
        DWORD requested = ((keys & MK_CONTROL) && (keys & MK_SHIFT)) || (GetKeyState(VK_MENU) & 0x8000) ? DROPEFFECT_LINK :
            ((keys & MK_SHIFT) ? DROPEFFECT_MOVE : ((keys & MK_CONTROL) ? DROPEFFECT_COPY : DROPEFFECT_NONE));
        if (requested) return allowed & requested;
    }
    if ((allowed & preferred) != 0) return preferred;
    if ((allowed & DROPEFFECT_COPY) != 0) return DROPEFFECT_COPY;
    if ((allowed & DROPEFFECT_MOVE) != 0) return DROPEFFECT_MOVE;
    if ((allowed & DROPEFFECT_LINK) != 0) return DROPEFFECT_LINK;
    return DROPEFFECT_NONE;
}

IDataObjectAsyncCapability* AsyncCapability(IDataObject* data) {
    IDataObjectAsyncCapability* capability = nullptr;
    if (!data || FAILED(data->QueryInterface(IID_PPV_ARGS(&capability)))) return nullptr;
    DropComRelease<IDataObjectAsyncCapability> release{capability};
    BOOL enabled = FALSE;
    if (FAILED(capability->GetAsyncMode(&enabled)) || !enabled) return nullptr;
    IDataObjectAsyncCapability* result = capability; capability = nullptr;
    return result;
}

// The destination handles the move. Tell the source not to delete the originals.
// A failed notification must not cause an accepted move to be retried.
void NotifyOptimizedMove(IDataObject* data) {
    HGLOBAL value = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DWORD));
    if (!value) return;
    DropMedium medium;
    medium.value.tymed = TYMED_HGLOBAL;
    medium.value.hGlobal = value;
    FORMATETC format{static_cast<CLIPFORMAT>(RegisterClipboardFormatW(CFSTR_PERFORMEDDROPEFFECT)),
        nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    const HRESULT notified = data->SetData(&format, &medium.value, TRUE);
    if (SUCCEEDED(notified)) medium.value = {};
    else native_tabbar::DiagnosticEvent(L"drop-effect-notification", notified);
}

// Only negotiate at Drop. Holding an IDataObject reference alone does not allow
// extraction after Drop returns; StartOperation/EndOperation own that lifetime.
HRESULT BeginAsyncDrop(IDataObject* data, IDataObjectAsyncCapability* capability, HWND window,
    bool folderZone, native_tabbar::SharedTextBuffer<wchar_t> destination, DropInput input, DWORD allowed,
    std::optional<DropOperation> menuChoice = std::nullopt) {
    if (!g_state || g_state->closeAfterFileJobs || g_state->asyncDrops.size() + g_state->fileJobs.size() >= 16) return E_ABORT;
    std::unique_ptr<AsyncDrop> job(new (std::nothrow_t{}) AsyncDrop);
    if (!job) return E_OUTOFMEMORY;
    job->data = data; data->AddRef();
    job->capability = capability; capability->AddRef();
    job->window = window; job->folderZone = folderZone; job->allowed = allowed;
    job->destination = std::move(destination);
    job->menuChoice = menuChoice;
    job->input = input;
    HRESULT result = job->MarshalSource();
    if (FAILED(result)) return result;
    // Marshaling can reenter the UI and admit other jobs.
    if (g_state->closeAfterFileJobs || g_state->asyncDrops.size() + g_state->fileJobs.size() >= 16) return E_ABORT;
    auto entry = g_state->asyncDrops.push_back(std::move(job));
    if (!entry.slot) return E_OUTOFMEMORY;
    AsyncDrop& pending = **entry;
    result = capability->StartOperation(nullptr);
    if (FAILED(result)) { g_state->asyncDrops.erase(entry); return result; }
    pending.started = true;
    // StartOperation can pump WM_CLOSE before there is a read to cancel.
    result = g_state->closeAfterFileJobs ? E_ABORT : HRESULT_FROM_WIN32(pending.StartRead());
    if (SUCCEEDED(result)) {
        PostMessageW(g_state->messageWindow, kProcessExplorerMessage, 0, 0);
        InvalidateRect(window, nullptr, FALSE);
        POINT cursor{};
        if (GetCursorPos(&cursor) && WindowFromPoint(cursor) == window) SetCursor(LoadCursorW(nullptr, IDC_APPSTARTING));
        return S_OK;
    }
    auto rejected = std::move(*entry);
    g_state->asyncDrops.erase(entry);
    rejected->Finish(result);
    return result;
}

HRESULT BindFolderDropTarget(HWND owner, const wchar_t* path, IDropTarget** target) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    DropTaskFree<ITEMIDLIST_ABSOLUTE> freePidl{pidl};
    HRESULT result = SHParseDisplayName(path, nullptr, &pidl, 0, nullptr);
    if (FAILED(result)) return result;
    IShellFolder* parent = nullptr;
    DropComRelease<IShellFolder> releaseParent{parent};
    PCUITEMID_CHILD child = nullptr;
    result = SHBindToParent(pidl, IID_PPV_ARGS(&parent), &child);
    if (FAILED(result)) return result;
    return parent->GetUIObjectOf(owner, 1, &child, IID_IDropTarget, nullptr, reinterpret_cast<void**>(target));
}

// The Shell owns the drag session on one OLE STA, including the context menu
// and the final Release. Only marshaled data objects cross the apartment boundary.
class ShellDropSession {
public:
    enum class Action { Enter, Over, Leave, Drop };
    ShellDropSession(HWND owner, decltype(&BindFolderDropTarget) bind) : owner_(owner), bind_(bind) {}
    ~ShellDropSession() { if (thread_) Call(Action::Leave); }
    bool Active() const { return thread_ != nullptr; }
    bool Busy() const { return busy_; }

    HRESULT Call(Action action, IDataObject* data = nullptr, const wchar_t* path = nullptr,
        DWORD keys = 0, POINTL point = {}, DWORD* effect = nullptr) {
        if (busy_) return E_PENDING;
        // Enter starts a session. Every other request needs an existing worker.
        if (action == Action::Enter ? Active() : !Active()) {
            if (effect) *effect = DROPEFFECT_NONE;
            return E_UNEXPECTED;
        }
        busy_ = true;
        struct Reset { bool& flag; ~Reset() { flag = false; } } reset{busy_};
        ScopedModalGuard modal;
        Request request{action, path, keys, point, effect ? *effect : 0};
        if (effect) *effect = DROPEFFECT_NONE;
        if (data) {
            HRESULT hr = CoMarshalInterThreadInterfaceInStream(IID_IDataObject, data, &request.source.stream);
            if (FAILED(hr)) return hr;
        }
        if (action == Action::Enter) {
            requestEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!requestEvent_) return HRESULT_FROM_WIN32(GetLastError());
            completed_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (completed_) thread_ = CreateThread(nullptr, 0, Run, this, 0, nullptr);
            if (!thread_) {
                const HRESULT error = HRESULT_FROM_WIN32(GetLastError());
                CloseHandles();
                return error;
            }
        } else if (!requestEvent_ || !completed_) {
            return E_UNEXPECTED;
        }
        request_ = &request;
        SetEvent(requestEvent_);
        const bool last = action == Action::Drop || action == Action::Leave;
        WaitForUiCompletion(last ? thread_ : completed_);
        if (last || (action == Action::Enter && !request.entered)) {
            if (!last) WaitForUiCompletion(thread_);
            CloseHandles();
        }
        if (effect && SUCCEEDED(request.result)) *effect = request.effect;
        return request.result;
    }

private:
    struct Request {
        Action action;
        const wchar_t* path;
        DWORD keys;
        POINTL point;
        DWORD effect;
        native_tabbar::DropMarshal source{};
        HRESULT result = E_FAIL;
        bool entered = false;
    };
    void CloseHandles() {
        if (thread_) CloseHandle(thread_);
        if (requestEvent_) CloseHandle(requestEvent_);
        if (completed_) CloseHandle(completed_);
        thread_ = requestEvent_ = completed_ = nullptr;
    }
    HRESULT Dispatch(Request& call, Microsoft::WRL::ComPtr<IDropTarget>& target) {
        Microsoft::WRL::ComPtr<IDataObject> data;
        if (call.source.stream) {
            const HRESULT hr = CoUnmarshalInterface(call.source.stream, IID_PPV_ARGS(&data));
            call.source.consumed = SUCCEEDED(hr);
            if (FAILED(hr)) {
                if (target && call.action == Action::Drop) target->DragLeave();
                return hr;
            }
        }
        switch (call.action) {
        case Action::Enter: {
            if (FAILED(bind_(owner_, call.path, &target)) || !target) {
                call.effect = DROPEFFECT_NONE;
                return S_OK;
            }
            const HRESULT hr = target->DragEnter(data.Get(), call.keys, call.point, &call.effect);
            if (FAILED(hr)) target.Reset();
            return hr;
        }
        case Action::Over: return target ? target->DragOver(call.keys, call.point, &call.effect) : E_UNEXPECTED;
        case Action::Drop: return target ? target->Drop(data.Get(), call.keys, call.point, &call.effect) : E_UNEXPECTED;
        case Action::Leave: return target ? target->DragLeave() : S_OK;
        }
        return E_UNEXPECTED;
    }
    static DWORD WINAPI Run(void* context) {
        auto& self = *static_cast<ShellDropSession*>(context);
        const HRESULT initialized = OleInitialize(nullptr);
        Microsoft::WRL::ComPtr<IDropTarget> target;
        for (;;) {
            DWORD wake = MsgWaitForMultipleObjectsEx(1, &self.requestEvent_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (wake == WAIT_OBJECT_0) {
                Request& call = *self.request_;
                call.result = SUCCEEDED(initialized) ? self.Dispatch(call, target) : initialized;
                if (call.action == Action::Leave || call.action == Action::Drop) break;
                const bool failedEnter = call.action == Action::Enter && !target;
                call.entered = target.Get() != nullptr;
                SetEvent(self.completed_);
                if (failedEnter) break;
            } else {
                MSG msg{};
                if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
        }
        target.Reset();
        if (SUCCEEDED(initialized)) OleUninitialize();
        return 0;
    }
    HWND owner_;
    decltype(&BindFolderDropTarget) bind_;
    HANDLE thread_ = nullptr, requestEvent_ = nullptr, completed_ = nullptr;
    Request* request_ = nullptr;
    bool busy_ = false;
};

class TabDropTarget final : public IDropTarget {
public:
    explicit TabDropTarget(HWND hwnd, decltype(&BindFolderDropTarget) bind = BindFolderDropTarget) : hwnd_(hwnd), shell_(hwnd, bind) {}
    ~TabDropTarget() { ClearDrag(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (object == nullptr) return E_POINTER;
        *object = nullptr;
        if (iid == IID_IUnknown || iid == IID_IDropTarget) {
            *object = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG remaining = --references_;
        if (remaining == 0) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD keys, POINTL point, DWORD* effect) override {
        if (!effect) return E_POINTER;
        if (shell_.Busy()) { *effect = DROPEFFECT_NONE; return E_PENDING; }
        ClearDrag();
        const DWORD allowed = *effect; *effect = DROPEFFECT_NONE;
        rightDrag_ = (keys & MK_RBUTTON) != 0;
        dragData_ = data;
        if (dragData_) dragData_->AddRef();
        return Hover(allowed, keys, point, effect);
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD keys, POINTL point, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const DWORD allowed = *effect; *effect = DROPEFFECT_NONE;
        if (shell_.Busy()) return E_PENDING;
        rightDrag_ = rightDrag_ || (keys & MK_RBUTTON) != 0;
        return Hover(allowed, keys, point, effect);
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override { return shell_.Busy() ? E_PENDING : ClearDrag(); }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD keyState, POINTL point, DWORD* effect) override {
        if (effect == nullptr) return E_POINTER;
        DWORD allowed = *effect;
        *effect = DROPEFFECT_NONE;
        if (shell_.Busy()) return E_PENDING;
        struct Cleanup { TabDropTarget* target; ~Cleanup() { target->ClearDrag(); } } cleanup{this};
        if (data == nullptr) return E_INVALIDARG;
        if (!allowed) return S_OK;
        POINT clientPoint{ point.x, point.y };
        ScreenToClient(hwnd_, &clientPoint);
        bool folderZone = IsFolderDropZone(hwnd_, clientPoint);
        if (folderZone && (rightDrag_ || (keyState & MK_RBUTTON) != 0 || !CanAcceptFolderDrop(hwnd_, clientPoint))) return S_OK;
        if (!folderZone && !IsDropZone(hwnd_, clientPoint, false)) {
            return S_OK;
        }
        if (folderZone) ControlPanelTrace(L"FolderDrop accepted");
        // Snapshot the target before calling the provider, which may reenter the UI.
        native_tabbar::SharedTextBuffer<wchar_t> destination;
        if (!folderZone && g_state) {
            RECT client{};
            GetClientRect(hwnd_, &client);
            size_t index = HitTestTab(LayoutTabs(client.right, DisplayedTabPaths().size(), GetDpiForWindow(hwnd_)), clientPoint);
            if (index >= g_state->tabState.Paths().size()) return S_OK;
            if (!destination.Assign(g_state->tabState.Paths()[index])) return E_OUTOFMEMORY;
        }
        std::optional<DropOperation> menuChoice;
        const bool rightDrop = rightDrag_ || (keyState & MK_RBUTTON);
        if (rightDrop && (keyState & MK_SHIFT)) {
            LeaveShellTarget();
            if (!g_state || hwnd_ != g_state->tabBar || g_state->closeAfterFileJobs) return S_OK;
            menuChoice = ChooseDropOperation(hwnd_, point, allowed);
            if (!menuChoice || !g_state || hwnd_ != g_state->tabBar || g_state->closeAfterFileJobs) return S_OK;
        } else if (rightDrop) {
            ScopedModalGuard modal;
            if (!g_state || hwnd_ != g_state->tabBar || g_state->closeAfterFileJobs) return S_OK;
            if (!shell_.Active() || shellPath_.View() != destination.View()) {
                DWORD feedback = DROPEFFECT_NONE;
                HRESULT result = EnterShellTarget(destination, data, allowed, keyState, point, &feedback);
                if (FAILED(result) || !feedback) return result;
            }
            if (g_state->closeAfterFileJobs || hwnd_ != g_state->tabBar) return S_OK;
            *effect = allowed;
            return shell_.Call(ShellDropSession::Action::Drop, data, nullptr, keyState, point, effect);
        }
        const DropInput input = CaptureDropInput(keyState);
        IDataObjectAsyncCapability* capability = AsyncCapability(data);
        DropComRelease<IDataObjectAsyncCapability> releaseCapability{capability};
        DroppedPaths paths;
        if (!capability) {
            if (!g_state || g_state->synchronousDropRead || g_state->closeAfterFileJobs) return E_ABORT;
            ScopedModalGuard modal;
            AsyncDrop request;
            request.data = data;
            data->AddRef();
            const HRESULT marshaled = request.MarshalSource();
            if (FAILED(marshaled)) return marshaled;
            if (g_state->synchronousDropRead || g_state->closeAfterFileJobs) return E_ABORT;
            const DWORD error = request.StartRead();
            if (error != ERROR_SUCCESS) return HRESULT_FROM_WIN32(error);
            g_state->synchronousDropRead = request.marshal.Get();
            WaitForUiCompletion(request.read.completionEvent());
            g_state->synchronousDropRead = nullptr;
            if (g_state->closeAfterFileJobs) return E_ABORT;
            auto result = request.read.take();
            if (!result || !*result) return E_FAIL;
            paths = std::move(**result);
            if (FAILED(paths.status)) return paths.status;
            if (paths.empty()) return DV_E_FORMATETC;
        }
        if (!g_state || hwnd_ != g_state->tabBar || !IsWindow(hwnd_)) return S_OK;
        if (capability) {
            const HRESULT result = BeginAsyncDrop(data, capability, hwnd_, folderZone, destination, input, allowed, menuChoice);
            // Do not return MOVE: NativeTabBar owns removal of the originals.
            if (SUCCEEDED(result)) *effect = folderZone ? SelectDropEffect(allowed, keyState, true) : DROPEFFECT_NONE;
            return result;
        }
        HandleDroppedFiles(hwnd_, paths, folderZone, input.keys, destination.View(), allowed, effect, &input, menuChoice);
        if (!folderZone && *effect == DROPEFFECT_MOVE) {
            // We own the entire filesystem move. Never ask the source to delete
            // originals when Drop returns (the STA operation may still be running).
            *effect = DROPEFFECT_NONE;
            NotifyOptimizedMove(data);
        }
        return S_OK;
    }

private:
    HRESULT LeaveShellTarget() {
        shellPath_ = {};
        if (!shell_.Active()) return S_OK;
        const HRESULT result = shell_.Call(ShellDropSession::Action::Leave);
        if (FAILED(result)) native_tabbar::DiagnosticEvent(L"drop-target-leave", result);
        return result;
    }

    HRESULT EnterShellTarget(native_tabbar::SharedTextBuffer<wchar_t> path, IDataObject* data, DWORD allowed, DWORD keys, POINTL point, DWORD* effect) {
        LeaveShellTarget();
        *effect = allowed;
        HRESULT result = shell_.Call(ShellDropSession::Action::Enter, data, path.c_str(), keys | MK_RBUTTON, point, effect);
        if (SUCCEEDED(result) && shell_.Active()) shellPath_ = std::move(path);
        else LeaveShellTarget();
        return result;
    }

    HRESULT ClearDrag() {
        const HRESULT result = LeaveShellTarget();
        rightDrag_ = false;
        IDataObject* data = dragData_; dragData_ = nullptr;
        if (data) data->Release();
        return result;
    }
    HRESULT Hover(DWORD allowed, DWORD keys, POINTL point, DWORD* effect) {
        POINT clientPoint{point.x, point.y}; ScreenToClient(hwnd_, &clientPoint);
        if (rightDrag_ && (keys & MK_SHIFT)) {
            LeaveShellTarget();
            if (!g_state || hwnd_ != g_state->tabBar || g_state->closeAfterFileJobs ||
                !IsDropZone(hwnd_, clientPoint, false)) return S_OK;
            keys |= MK_RBUTTON;
        } else if (rightDrag_) {
            ScopedModalGuard modal;
            if (!allowed || !dragData_ || !g_state || hwnd_ != g_state->tabBar ||
                g_state->closeAfterFileJobs || !IsDropZone(hwnd_, clientPoint, false)) {
                LeaveShellTarget();
                return S_OK;
            }
            RECT client{};
            GetClientRect(hwnd_, &client);
            const auto& paths = DisplayedTabPaths();
            size_t index = HitTestTab(LayoutTabs(client.right, paths.size(), GetDpiForWindow(hwnd_)), clientPoint);
            if (index >= paths.size()) { LeaveShellTarget(); return S_OK; }
            if (!shell_.Active() || shellPath_.View() != paths[index]) {
                native_tabbar::SharedTextBuffer<wchar_t> path;
                if (!path.Assign(paths[index])) { ClearDrag(); return E_OUTOFMEMORY; }
                return EnterShellTarget(std::move(path), dragData_, allowed, keys, point, effect);
            }
            *effect = allowed;
            return shell_.Call(ShellDropSession::Action::Over, nullptr, nullptr, keys, point, effect);
        }
        if (IsFolderDropZone(hwnd_, clientPoint) && !CanAcceptFolderDrop(hwnd_, clientPoint)) return S_OK;
        // Do not call an external data provider while hovering outside a target.
        if (!allowed || (!IsDropZone(hwnd_, clientPoint, false) && !IsFolderDropZone(hwnd_, clientPoint))) return S_OK;
        // Feedback is provisional. Validate the actual format when reading the drop.
        if (dragData_) *effect = SelectDropEffect(allowed, keys, IsFolderDropZone(hwnd_, clientPoint));
        return S_OK;
    }
    IDataObject* dragData_ = nullptr;
    bool rightDrag_ = false;
    ULONG references_ = 1;
    HWND hwnd_{};
    ShellDropSession shell_;
    native_tabbar::SharedTextBuffer<wchar_t> shellPath_;
};
