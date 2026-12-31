#pragma once

#include "DiagnosticLog.h"
#include <algorithm>
#include <iterator>
#include <memory>
#include <new>
#include <utility>
#include <wrl/wrappers/corewrappers.h>

namespace native_tabbar {

inline constexpr UINT kWinEventMessage = WM_APP + 4;

struct QueuedWinEvent {
    DWORD event;
    HWND window;
    LONG object;
    LONG child;
    DWORD thread;
    DWORD time;
    ULONGLONG received;

    // WinEvent timestamps are DWORDs even when the queue clock is 64-bit.
    DWORD receiptDelay() const { return static_cast<DWORD>(received) - time; }
};

class WinEventQueue {
public:
    bool Push(QueuedWinEvent event) noexcept {
        if (count_ == capacity_) {
            if (capacity_ > SIZE_MAX / sizeof(QueuedWinEvent) / 2) return false;
            const size_t nextCapacity = capacity_ ? capacity_ * 2 : 32;
            std::unique_ptr<QueuedWinEvent[]> next(new (std::nothrow_t{}) QueuedWinEvent[nextCapacity]);
            if (!next) return false;
            for (size_t i = 0; i < count_; ++i) next[i] = items_[(head_ + i) % capacity_];
            items_ = std::move(next);
            capacity_ = nextCapacity;
            head_ = 0;
        }
        items_[(head_ + count_) % capacity_] = event;
        ++count_;
        return true;
    }
    bool Take(QueuedWinEvent& event) noexcept {
        if (!count_) return false;
        event = items_[head_];
        head_ = (head_ + 1) % capacity_;
        --count_;
        return true;
    }
    // Only used while holding the relay lock, immediately after a successful Push.
    void UndoPush() noexcept { --count_; }
    void Clear() noexcept {
        items_.reset();
        head_ = count_ = capacity_ = 0;
    }
private:
    std::unique_ptr<QueuedWinEvent[]> items_;
    size_t head_ = 0, count_ = 0, capacity_ = 0;
};

// Receiving on the UI thread can delay WinEvents while that thread still
// services posted Shell-query completions. The receiver never touches State;
// all existing Explorer decisions remain serialized through MessageProc.
class WinEventRelay {
public:
    WinEventRelay() = default;
    WinEventRelay(const WinEventRelay&) = delete;
    WinEventRelay& operator=(const WinEventRelay&) = delete;
    ~WinEventRelay() { Stop(); }
    bool Start(HWND target, DWORD flags = WINEVENT_SKIPOWNPROCESS) {
        if (worker_) return false;
        target_ = target;
        flags_ = flags;
        installed_ = false;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_ && ready_) worker_ = CreateThread(nullptr, 0, Receive, this, 0, nullptr);
        if (worker_) {
            HANDLE startup[] = {ready_, worker_};
            if (WaitForMultipleObjects(ARRAYSIZE(startup), startup, FALSE, INFINITE) == WAIT_OBJECT_0 && installed_)
                return true;
        }
        Stop();
        return false;
    }
    void Stop() {
        if (worker_) {
            SetEvent(stop_);
            WaitForSingleObject(worker_, INFINITE);
            CloseHandle(worker_);
            worker_ = nullptr;
        }
        if (ready_) { CloseHandle(ready_); ready_ = nullptr; }
        if (stop_) { CloseHandle(stop_); stop_ = nullptr; }
        if (target_) {
            MSG message{};
            while (PeekMessageW(&message, target_, kWinEventMessage, kWinEventMessage, PM_REMOVE)) {}
            auto lock = queueMutex_.LockExclusive();
            events_.Clear();
            target_ = nullptr;
        }
    }
    bool Take(QueuedWinEvent& event) {
        auto lock = queueMutex_.LockExclusive();
        return events_.Take(event);
    }
private:
    static DWORD WINAPI Receive(void* context) {
        static_cast<WinEventRelay*>(context)->Run();
        return 0;
    }
    void Run() {
        MSG message{};
        PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE);
        if (!BindReceiver()) {
            SetEvent(ready_);
            return;
        }
        HWINEVENTHOOK hooks[] = {
            SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, Forward, 0, 0, flags_),
            SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE, nullptr, Forward, 0, 0, flags_),
            SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, Forward, 0, 0, flags_),
            SetWinEventHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, nullptr, Forward, 0, 0, flags_)
        };
        installed_ = std::all_of(std::begin(hooks), std::end(hooks),
            [](HWINEVENTHOOK hook) { return hook != nullptr; });
        SetEvent(ready_);
        if (installed_) {
            while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT &&
                MsgWaitForMultipleObjectsEx(1, &stop_, INFINITE, QS_ALLINPUT,
                MWMO_INPUTAVAILABLE) == WAIT_OBJECT_0 + 1) {
                while (WaitForSingleObject(stop_, 0) == WAIT_TIMEOUT &&
                    PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
            }
        }
        for (HWINEVENTHOOK hook : hooks) if (hook) UnhookWinEvent(hook);
        UnbindReceiver();
    }
    static void CALLBACK Forward(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child,
        DWORD thread, DWORD time) {
        if (event >= EVENT_OBJECT_CREATE && (object != OBJID_WINDOW || child != CHILDID_SELF)) return;
        const DWORD savedError = GetLastError();
        auto* receiver = static_cast<WinEventRelay*>(TlsGetValue(receiverSlot_));
        SetLastError(savedError);
        if (!receiver) return;
        WinEventRelay& relay = *receiver;
        auto lock = relay.queueMutex_.LockExclusive();
        if (!relay.events_.Push({event, window, object, child, thread, time, GetTickCount64()})) {
            lock.Unlock();
            native_tabbar::DiagnosticEvent(L"win-event-dropped", event);
            return;
        }
        if (!PostMessageW(relay.target_, kWinEventMessage, 0, 0)) {
            const DWORD error = GetLastError();
            relay.events_.UndoPush();
            lock.Unlock();
            native_tabbar::DiagnosticEvent(L"win-event-post", error);
        }
    }
    // Each receiver holds the shared slot from before hook installation through unhook.
    bool BindReceiver() {
        auto lock = Microsoft::WRL::Wrappers::SRWLock::LockExclusive(&slotMutex_);
        if (!receiverCount_) {
            receiverSlot_ = TlsAlloc();
            if (receiverSlot_ == TLS_OUT_OF_INDEXES) return false;
        }
        if (!TlsSetValue(receiverSlot_, this)) {
            if (!receiverCount_) TlsFree(receiverSlot_);
            return false;
        }
        ++receiverCount_;
        return true;
    }
    static void UnbindReceiver() {
        auto lock = Microsoft::WRL::Wrappers::SRWLock::LockExclusive(&slotMutex_);
        // Run returns directly to the thread entry point after removing its hooks.
        if (--receiverCount_ == 0) {
            TlsFree(receiverSlot_);
            receiverSlot_ = TLS_OUT_OF_INDEXES;
        }
    }
    inline static SRWLOCK slotMutex_ = SRWLOCK_INIT;
    inline static DWORD receiverSlot_ = TLS_OUT_OF_INDEXES;
    inline static unsigned receiverCount_ = 0;
    Microsoft::WRL::Wrappers::SRWLock queueMutex_;
    WinEventQueue events_;
    HWND target_{};
    HANDLE stop_{};
    HANDLE worker_{};
    HANDLE ready_{};
    DWORD flags_{};
    bool installed_{};
};

} // namespace native_tabbar
