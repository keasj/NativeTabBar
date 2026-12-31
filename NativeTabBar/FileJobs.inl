// No result means the read or file operation is still pending.
std::optional<HRESULT> PollAsyncDrop(AsyncDrop& job) {
    if (job.read.valid()) {
        if (g_state->closeAfterFileJobs) job.marshal->CancelRead();
        if (!job.read.ready()) return std::nullopt;
        AsyncDrop::ReadResult paths = job.read.take().value_or(std::nullopt);
        const bool cancelled = job.marshal->cancelled;
        if (paths) job.marshal.Reset();
        if (cancelled) return E_ABORT;
        if (!paths) return E_FAIL;
        if (FAILED(paths->status)) return paths->status;
        if (paths->empty()) return DV_E_FORMATETC;
        if (!IsWindow(job.window) || job.window != g_state->tabBar) return E_ABORT;
        const HRESULT started = StartDroppedFiles(*paths, job.folderZone, job.input.keys,
            job.destination.View(), job.allowed, &job.performed, &job.input, job.menuChoice, true);
        if (FAILED(started)) return started;
        if (job.folderZone) return S_OK;
        job.operation = std::move(g_state->fileJobs.back());
        g_state->fileJobs.pop_back();
    }
    if (!job.operation.valid() || !job.operation.ready()) return std::nullopt;
    const int operation = job.operation.take().value_or(-1);
    return operation > 0 ? S_OK : (operation == 0 ? E_ABORT : E_FAIL);
}

bool PollAsyncDrops() {
    if (!g_state || g_state->pollingDrops) return false;
    g_state->pollingDrops = true;
    struct PollGuard { ~PollGuard() { g_state->pollingDrops = false; } } guard;
    bool failed = false;
    for (auto it = g_state->asyncDrops.begin(); it != g_state->asyncDrops.end();) {
        AsyncDrop& job = **it;
        const auto outcome = PollAsyncDrop(job);
        if (!outcome) { ++it; continue; }
        const HRESULT result = *outcome;
        if (SUCCEEDED(result) && !job.folderZone && job.performed == DROPEFFECT_MOVE)
            NotifyOptimizedMove(job.data);
        failed = failed || (FAILED(result) && result != E_ABORT);
        // Optimized moves never authorize the source to delete originals again.
        if (job.performed == DROPEFFECT_MOVE) job.performed = DROPEFFECT_NONE;
        job.Finish(result);
        it = g_state->asyncDrops.erase(it);
        if (IsWindow(g_state->tabBar)) InvalidateRect(g_state->tabBar, nullptr, FALSE);
        POINT cursor{};
        if (g_state->asyncDrops.empty() && GetCursorPos(&cursor) && WindowFromPoint(cursor) == g_state->tabBar)
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
    }
    return failed;
}

void PollFileJobs() {
    UiDiagnosticDuration duration(L"PollFileJobs");
    if (!g_state) return;
    if (g_state->pollingDrops || g_state->pollingFileJobs || g_state->modalDepth != 0) return;
    g_state->pollingFileJobs = true;
    struct PollGuard { ~PollGuard() { g_state->pollingFileJobs = false; } } guard;
    bool failed = PollAsyncDrops();
    if (g_state->rejectedFolderDrops != 0) {
        const size_t rejected = g_state->rejectedFolderDrops;
        g_state->rejectedFolderDrops = 0;
        wchar_t warning[256];
        native_tabbar::FormatWide(warning, L"%llu%s", static_cast<unsigned long long>(rejected), UiText(
            L" 件を追加できませんでした。フォルダー追加の待機上限（64 件）に達しています。処理完了後に再度追加してください。",
            L" item(s) could not be added because the folder queue limit (64) was reached. Try again after pending additions finish."));
        ModalMessageBox(g_state->tabBar, warning, L"NativeTabBar", MB_OK | MB_ICONWARNING);
    }
    if (g_state->cancelledFolderDrops != 0) {
        const size_t cancelled = g_state->cancelledFolderDrops;
        g_state->cancelledFolderDrops = 0;
        wchar_t warning[256];
        native_tabbar::FormatWide(warning, L"%llu%s", static_cast<unsigned long long>(cancelled), UiText(
            L" 件の待機中フォルダー追加を取り消しました。先行する追加処理に失敗しました。必要な項目を再度追加してください。",
            L" queued folder addition(s) were cancelled because an earlier addition failed. Add the required items again."));
        ModalMessageBox(g_state->tabBar, warning, L"NativeTabBar", MB_OK | MB_ICONWARNING);
    }
    for (auto it = g_state->fileJobs.begin(); it != g_state->fileJobs.end();) {
        if (!it->ready()) { ++it; continue; }
        if (it->take().value_or(-1) < 0) failed = true;
        it = g_state->fileJobs.erase(it);
    }
    if (failed) ModalMessageBox(g_state->tabBar,
        UiText(L"ファイル操作を完了できませんでした。作成先やアクセス権限を確認してください。",
               L"Could not complete the file operation. Check the destination and access permissions."),
        L"NativeTabBar", MB_OK | MB_ICONWARNING);
    if (g_state->closeAfterFileJobs && g_state->fileJobs.empty() && g_state->asyncDrops.empty()) PostMessageW(g_state->messageWindow, WM_CLOSE, 0, 0);
}
