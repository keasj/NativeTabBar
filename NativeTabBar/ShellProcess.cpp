#include "ShellExplorer.h"
#include "WideText.h"
#include "DiagnosticLog.h"
#include <wrl/wrappers/corewrappers.h>
#ifdef NATIVE_TABBAR_TESTS
#include "BackgroundWorker.h"
#endif

namespace native_tabbar {
ShellExplorer::Operations::Operations() noexcept = default;
ShellExplorer::Operations::~Operations() = default;
ShellExplorer::Locations::Locations() noexcept = default;
ShellExplorer::Locations::~Locations() = default;

namespace {
#ifdef NATIVE_TABBAR_TESTS
std::atomic<bool> testHoldProcessExit{false};
#endif
DWORD ShellProcessExitStatus(HANDLE process, DWORD timeout) {
    const DWORD result = WaitForSingleObject(process, timeout);
#ifdef NATIVE_TABBAR_TESTS
    if (testHoldProcessExit.load()) return WAIT_TIMEOUT;
#endif
    return result;
}

// Reserve storage before creating a process. A failed termination retains both
// handles without allocating on the failure path. No new helper is admitted
// while an earlier helper's exit remains unknown; active requests may finish.
class ShellProcessLease final {
    struct Retained {
        HANDLE process = nullptr;
        HANDLE job = nullptr;
        ~Retained() { if (job) CloseHandle(job); if (process) CloseHandle(process); }
    };
    inline static SRWLOCK mutex_ = SRWLOCK_INIT;
    struct Node : Retained { Node* next = nullptr; };
    inline static Node* retained_ = nullptr;
    static auto Lock() { return Microsoft::WRL::Wrappers::SRWLock::LockExclusive(&mutex_); }
    std::unique_ptr<Node> entry_;
public:
    ShellProcessLease() {
        auto lock = Lock();
        for (Node** slot = &retained_; *slot;) {
            Node* node = *slot;
            if (ShellProcessExitStatus(node->process, 0) != WAIT_OBJECT_0) { slot = &node->next; continue; }
            *slot = node->next;
            delete node;
        }
        if (!retained_) entry_.reset(new (std::nothrow_t{}) Node);
    }
    static void CloseRegistry() {
        auto lock = Lock();
        while (retained_) {
            Node* node = retained_;
            retained_ = node->next;
            delete node;
        }
    }
    explicit operator bool() const { return entry_ != nullptr; }
    void Retain(HANDLE& process, HANDLE& job) {
        auto lock = Lock();
        entry_->process = process;
        entry_->job = job;
        entry_->next = retained_;
        retained_ = entry_.release();
        process = nullptr;
        job = nullptr;
    }
    ShellProcessLease(const ShellProcessLease&) = delete;
    ShellProcessLease& operator=(const ShellProcessLease&) = delete;
};

void StopShellProcess(HANDLE& process, HANDLE& job, DWORD code, ShellProcessLease& lease) {
    if (!TerminateProcess(process, code)) {
        DiagnosticEvent(L"shell-process-terminate", GetLastError());
        if (!TerminateJobObject(job, code)) DiagnosticEvent(L"shell-job-terminate", GetLastError());
    }
    const DWORD status = ShellProcessExitStatus(process, 1000);
    if (status != WAIT_OBJECT_0) {
        DiagnosticEvent(L"shell-process-exit-unconfirmed", status == WAIT_FAILED ? GetLastError() : status);
        lease.Retain(process, job);
    }
}

} // namespace

// Only these two handles are inherited, including when multiple workers start concurrently.
std::pair<bool, ShellOutput> RunShellProcess(const wchar_t* operation, HWND window, std::wstring_view input, const std::atomic<bool>* cancelled) {
    if (cancelled && cancelled->load()) return {};
    if (input.size() > (kMaximumShellBytes - sizeof(DWORD)) / sizeof(wchar_t)) return {};
    ShellProcessLease lease;
    if (!lease) return {};
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE readPipe = nullptr, writePipe = nullptr;
    HANDLE mapping = nullptr, job = nullptr;
    PROCESS_INFORMATION process{};
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
    std::unique_ptr<BYTE[]> attributeBuffer;
    auto close = [&]() {
        // Also cover exceptions after process creation (for example output allocation).
        if (process.hProcess && WaitForSingleObject(process.hProcess, 0) != WAIT_OBJECT_0)
            StopShellProcess(process.hProcess, job, ERROR_PROCESS_ABORTED, lease);
        if (process.hThread) CloseHandle(process.hThread);
        if (process.hProcess) CloseHandle(process.hProcess);
        if (attributes) DeleteProcThreadAttributeList(attributes);
        if (job) CloseHandle(job);
        if (mapping) CloseHandle(mapping);
        if (readPipe) CloseHandle(readPipe);
        if (writePipe) CloseHandle(writePipe);
    };
    struct Cleanup { decltype(close)& action; ~Cleanup() { action(); } } cleanup{close};
    DWORD bytes = static_cast<DWORD>(input.size() * sizeof(wchar_t));
    mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0, bytes + sizeof(DWORD), nullptr);
    if (!mapping) return {};
    void* mapped = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0);
    if (!mapped) { return {}; }
    memcpy(mapped, &bytes, sizeof(bytes));
    if (bytes) memcpy(static_cast<BYTE*>(mapped) + sizeof(bytes), input.data(), bytes);
    UnmapViewOfFile(mapped);

    // Avoid committing two 32K-character buffers for every title and icon lookup.
    const auto prepare = [&](auto& module, auto& command) {
        DWORD length = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
#ifdef NATIVE_TABBAR_TESTS
        // Live regression runs the exact release payload's Shell workers.
        DWORD testLength = GetEnvironmentVariableW(L"NATIVE_TABBAR_TEST_SHELL_EXECUTABLE", command, ARRAYSIZE(command));
        if (testLength >= ARRAYSIZE(command)) return false;
        if (testLength) { wcscpy_s(module, command); length = testLength; }
#endif
        return length && length < ARRAYSIZE(module) &&
            FormatWide(command, L"\"%s\" --native-shell-operation %s %llx %llx", module, operation,
                static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(window)),
                static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(mapping)));
    };
    wchar_t module[512], command[512];
    struct LaunchBuffers { wchar_t module[32768], command[32768]; };
    std::unique_ptr<LaunchBuffers> buffers;
    if (!prepare(module, command)) {
        buffers.reset(new (std::nothrow_t{}) LaunchBuffers);
        if (!buffers || !prepare(buffers->module, buffers->command)) return {};
    }

    if (!CreatePipe(&readPipe, &writePipe, &security, 4096) || !SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0)) { return {}; }
    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    attributeBuffer.reset(new (std::nothrow_t{}) BYTE[attributeSize]);
    if (!attributeBuffer) return {};
    attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.get());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize)) { attributes = nullptr; return {}; }
    HANDLE inherited[] = {writePipe, mapping};
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr)) { return {}; }
    job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) { return {}; }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_FORCEOFFFEEDBACK;
    startup.StartupInfo.hStdOutput = writePipe;
    startup.StartupInfo.hStdError = writePipe;
    startup.lpAttributeList = attributes;
    if (!CreateProcessW(buffers ? buffers->module : module, buffers ? buffers->command : command, nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process)) {
        DiagnosticEvent(L"shell-process-create", GetLastError()); return {};
    }
    buffers.reset();
    if (!AssignProcessToJobObject(job, process.hProcess) || ResumeThread(process.hThread) == static_cast<DWORD>(-1)) {
        StopShellProcess(process.hProcess, job, ERROR_PROCESS_ABORTED, lease);
        return {};
    }
    CloseHandle(writePipe); writePipe = nullptr;
    ShellOutput output;
    const ULONGLONG helperStarted = GetTickCount64();
    const ULONGLONG deadline = helperStarted + 4000;
    bool exited = false;
    DWORD error = ERROR_SUCCESS;
    for (;;) {
        if (cancelled && cancelled->load()) { error = ERROR_CANCELLED; break; }
        if (GetTickCount64() >= deadline) { error = WAIT_TIMEOUT; break; }
        DWORD available = 0;
        if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &available, nullptr)) {
            const DWORD pipeError = GetLastError();
            if (pipeError != ERROR_BROKEN_PIPE) error = pipeError;
            if (!exited) exited = WaitForSingleObject(process.hProcess, 0) == WAIT_OBJECT_0;
            if (exited || error != ERROR_SUCCESS) break;
        }
        if (available) {
            char buffer[4096]; DWORD received = 0;
            if (!ReadFile(readPipe, buffer, min(available, static_cast<DWORD>(sizeof(buffer))), &received, nullptr) ||
                !output.Append(buffer, received)) { error = GetLastError(); break; }
            continue;
        }
        if (exited) break;
        if (GetTickCount64() >= deadline) { error = WAIT_TIMEOUT; break; }
        DWORD wait = WaitForSingleObject(process.hProcess, 5);
        if (wait == WAIT_FAILED) { error = GetLastError(); break; }
        exited = wait == WAIT_OBJECT_0;
    }
    DWORD exitCode = 1;
    if (!exited) {
        StopShellProcess(process.hProcess, job, error, lease);
    } else if (!GetExitCodeProcess(process.hProcess, &exitCode) && error == ERROR_SUCCESS) error = GetLastError();
    const bool ok = error == ERROR_SUCCESS;
    if (!ok || exitCode != 0) DiagnosticEvent(operation, ok ? exitCode : error);
    if (DiagnosticsEnabled()) {
        wchar_t detail[256];
        if (FormatWide(detail, L"%s:%llu", operation, GetTickCount64() - helperStarted))
            ShellNavigationTrace(L"helper-ms", window, detail);
        if ((EqualWideText(operation, L"navigate") || !ok || !exited || exitCode != 0) &&
            FormatWide(detail, L"%s child=%lu ok=%d exited=%d exitCode=%lu cancelled=%d", operation,
                process.dwProcessId, int(ok), int(exited), exitCode, int(cancelled && cancelled->load())))
            ShellNavigationTrace(L"helper-result", window, detail);
    }
    return {ok && exited && exitCode == 0, std::move(output)};
}

ShellProcessSession::~ShellProcessSession() { ShellProcessLease::CloseRegistry(); }

#ifdef NATIVE_TABBAR_TESTS
bool TestShellTransport() {
    const std::wstring payload(65536, L'X');
    // First use of CreatePipe, CreateProcess and debug output opens process-wide
    // handles. Validate the cold launch, then measure repeated transfers.
    const auto echo = [&]() {
        auto response = RunShellProcess(L"test-echo", nullptr, payload);
        return response.first && response.second.size() == payload.size() * sizeof(wchar_t) &&
            memcmp(response.second.data(), payload.data(), response.second.size()) == 0;
    };
    if (!echo()) return false;
    DWORD before = 0, after = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &before) || !echo()) return false;
    std::atomic<bool> cancelled{false};
    BackgroundJob<std::pair<bool, ShellOutput>> cancelledRequest;
    if (cancelledRequest.tryStart([&]() {
        return RunShellProcess(L"test-stall", nullptr, {}, &cancelled);
    }) != ERROR_SUCCESS) return false;
    Sleep(100);
    ULONGLONG cancelledAt = GetTickCount64();
    cancelled = true;
    const auto cancelledResult = cancelledRequest.take();
    if (!cancelledResult || cancelledResult->first || GetTickCount64() - cancelledAt >= 2000) return false;
    cancelledRequest = {}; // Release the completed worker's event before counting.
    ULONGLONG started = GetTickCount64();
    auto timeout = RunShellProcess(L"test-stall", nullptr, {});
    ULONGLONG elapsed = GetTickCount64() - started;
    if (!GetProcessHandleCount(GetCurrentProcess(), &after)) return false;
    if (timeout.first || elapsed < 3900 || elapsed >= 7000 || after > before + 2) return false;
    // Simulate an unconfirmed exit even though the owned test child is killed.
    // Verify admission is blocked and resumes only after confirmed exit.
    struct ResetExit { ~ResetExit() { testHoldProcessExit = false; } } reset;
    testHoldProcessExit = true;
    auto unconfirmed = RunShellProcess(L"test-stall", nullptr, {});
    auto blocked = RunShellProcess(L"test-echo", nullptr, payload);
    testHoldProcessExit = false;
    return !unconfirmed.first && !blocked.first && echo() &&
        GetProcessHandleCount(GetCurrentProcess(), &after) && after <= before + 2;
}
#endif
ShellTextResult RunShellTextOperation(const wchar_t* operation, HWND window, std::wstring_view input,
    const std::atomic<bool>* cancelled) {
    auto response = RunShellProcess(operation, window, input, cancelled);
    ShellTextResult result;
    if (!response.first || response.second.size() % sizeof(wchar_t)) return result;
    if (!response.second.empty()) {
        wchar_t* buffer = result.text.Allocate(response.second.size() / sizeof(wchar_t));
        if (!buffer) return result;
        memcpy(buffer, response.second.data(), response.second.size());
    }
    result.succeeded = true;
    return result;
}

} // namespace native_tabbar
