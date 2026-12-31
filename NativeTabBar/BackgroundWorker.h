#pragma once

#include "DiagnosticLog.h"
#include <optional>
#include <memory>
#include <utility>
#include <type_traits>
#include <wrl/client.h>

namespace native_tabbar {

#ifdef NATIVE_TABBAR_TESTS
inline thread_local auto createWorkerEvent = ::CreateEventW;
inline thread_local auto submitWorkerCallback = ::TrySubmitThreadpoolCallback;
#else
inline constexpr auto createWorkerEvent = ::CreateEventW;
inline constexpr auto submitWorkerCallback = ::TrySubmitThreadpoolCallback;
#endif

// ComPtr manages the lifetime of these in-process states without allocating a control block.
class WorkerSharedState {
public:
    ULONG AddRef() noexcept { return InterlockedIncrement(&references_); }
    ULONG Release() noexcept {
        ULONG remaining = InterlockedDecrement(&references_);
        if (!remaining) delete this;
        return remaining;
    }
protected:
    virtual ~WorkerSharedState() = default;
private:
    LONG references_ = 1;
};

// Copies share the same completion event. The last owner joins the callback,
// including destruction of its captures, before releasing that event.
class BackgroundWorker {
public:
    template<class Function>
    [[nodiscard]] DWORD tryStart(Function&& function) {
        static_assert(std::is_nothrow_constructible_v<std::decay_t<Function>, Function&&>,
            "Worker captures must transfer without allocating");
        Microsoft::WRL::ComPtr<Completion> completion;
        completion.Attach(new (std::nothrow_t{}) Completion);
        if (!completion) return ERROR_OUTOFMEMORY;
        completion->event = createWorkerEvent(nullptr, TRUE, FALSE, nullptr);
        if (!completion->event) return GetLastError();

        using Callback = Invocation<std::decay_t<Function>>;
        Callback* context = new (std::nothrow_t{}) Callback{completion->event, std::forward<Function>(function)};
        if (!context) return ERROR_OUTOFMEMORY;
        // On success, the callback owns context and can finish before submission returns.
        if (!submitWorkerCallback(Callback::Run, context, nullptr)) {
            const DWORD error = GetLastError();
            delete context;
            return error;
        }
        completion->submitted = true;
        completion_ = std::move(completion);
        return ERROR_SUCCESS;
    }

    bool valid() const { return static_cast<bool>(completion_); }
    bool ready(DWORD timeout = 0) const { return valid() && WaitForSingleObject(completion_->event, timeout) == WAIT_OBJECT_0; }
    void wait() const { WaitForSingleObject(completion_->event, INFINITE); }
    HANDLE completionEvent() const { return completion_->event; }

private:
    struct Completion : WorkerSharedState {
        HANDLE event = nullptr;
        bool submitted = false;
        ~Completion() {
            if (submitted) WaitForSingleObject(event, INFINITE);
            if (event) CloseHandle(event);
        }
    };
    template<class Function>
    struct Invocation {
        HANDLE event;
        Function function;

        template<class Work>
        Invocation(HANDLE completed, Work&& work) noexcept
            : event(completed), function(std::forward<Work>(work)) {}

        static void CALLBACK Run(PTP_CALLBACK_INSTANCE instance, void* context) noexcept {
            std::unique_ptr<Invocation> call(static_cast<Invocation*>(context));
            SetEventWhenCallbackReturns(instance, call->event);
            CallbackMayRunLong(instance);
            if constexpr (std::is_nothrow_invocable_v<Function&>) {
                call->function();
            } else {
                try { call->function(); }
                catch (...) { DiagnosticEvent(L"worker-callback-exception", ERROR_UNHANDLED_EXCEPTION); }
            }
        }
    };
    Microsoft::WRL::ComPtr<Completion> completion_;
};

template<class T> class ResultPublisher;

// A Shell worker publishes its result before posting a message to the UI.
// Waiting for this event does not require the callback itself to have exited.
template<class T>
class WorkerResult {
public:
    WorkerResult() = default;
    WorkerResult(WorkerResult&&) noexcept = default;
    WorkerResult& operator=(WorkerResult&&) noexcept = default;
    bool valid() const { return static_cast<bool>(state_); }
    bool ready(DWORD timeout = 0) const { return valid() && WaitForSingleObject(state_->event, timeout) == WAIT_OBJECT_0; }
    HANDLE completionEvent() const { return state_->event; }
    // An empty optional denotes a failed, abandoned or already-consumed result.
    std::optional<T> take() {
        auto state = std::move(state_);
        if (!state || WaitForSingleObject(state->event, INFINITE) != WAIT_OBJECT_0) return std::nullopt;
        return std::move(state->value);
    }

private:
    friend class ResultPublisher<T>;
    struct State : WorkerSharedState {
        std::optional<T> value;
        HANDLE event = nullptr;
        ~State() { if (event) CloseHandle(event); }
    };
    explicit WorkerResult(Microsoft::WRL::ComPtr<State> state) : state_(std::move(state)) {}
    Microsoft::WRL::ComPtr<State> state_;
};

template<class T>
class ResultPublisher {
public:
    ResultPublisher() = default;
    ResultPublisher(ResultPublisher&&) noexcept = default;
    ~ResultPublisher() { if (state_) SetEvent(state_->event); }
    [[nodiscard]] DWORD open(WorkerResult<T>& result) {
        if (claimed_) return ERROR_INVALID_STATE;
        Microsoft::WRL::ComPtr<State> state;
        state.Attach(new (std::nothrow_t{}) State);
        if (!state) return ERROR_OUTOFMEMORY;
        state->event = createWorkerEvent(nullptr, TRUE, FALSE, nullptr);
        if (!state->event) return GetLastError();
        result = WorkerResult<T>(state);
        state_ = std::move(state);
        claimed_ = true;
        return ERROR_SUCCESS;
    }

    template<class Function>
    [[nodiscard]] static DWORD start(BackgroundWorker& worker, WorkerResult<T>& result, Function&& function) {
        static_assert(std::is_nothrow_constructible_v<std::decay_t<Function>, Function&&>,
            "Worker captures must transfer without allocating");
        ResultPublisher publisher;
        WorkerResult<T> pending;
        DWORD error = publisher.open(pending);
        if (error != ERROR_SUCCESS) return error;
        struct PublishTask {
            ResultPublisher publisher;
            std::decay_t<Function> function;
            void operator()() noexcept(noexcept(function(publisher))) { function(publisher); }
        };
        error = worker.tryStart(PublishTask{std::move(publisher), std::forward<Function>(function)});
        if (error == ERROR_SUCCESS) result = std::move(pending);
        return error;
    }

    void publish(T value) {
        state_->value.emplace(std::move(value));
        signal();
    }
    void fail() { signal(); }

private:
    bool claimed_ = false;
    using State = typename WorkerResult<T>::State;
    void signal() {
        SetEvent(state_->event);
        state_.Reset();
    }
    Microsoft::WRL::ComPtr<State> state_;
};

// The result is inspected only after the callback has returned.
template<class T>
class BackgroundJob {
public:
    BackgroundJob() = default;
    BackgroundJob(BackgroundJob&&) noexcept = default;
    BackgroundJob& operator=(BackgroundJob&&) noexcept = default;

    template<class Function>
    [[nodiscard]] DWORD tryStart(Function&& function) {
        static_assert(std::is_nothrow_constructible_v<std::decay_t<Function>, Function&&>,
            "Worker captures must transfer without allocating");
        Microsoft::WRL::ComPtr<Outcome> result;
        result.Attach(new (std::nothrow_t{}) Outcome);
        if (!result) return ERROR_OUTOFMEMORY;
        struct JobTask {
            Microsoft::WRL::ComPtr<Outcome> result;
            std::decay_t<Function> function;
            void operator()() noexcept(noexcept(function()) && std::is_nothrow_move_constructible_v<T>) {
                result->value.emplace(function());
            }
        };
        DWORD error = worker_.tryStart(JobTask{result, std::forward<Function>(function)});
        if (error == ERROR_SUCCESS) result_ = std::move(result);
        return error;
    }

    bool valid() const { return static_cast<bool>(result_); }
    bool ready(DWORD timeout = 0) const { return worker_.ready(timeout); }
    void wait() const { worker_.wait(); }
    HANDLE completionEvent() const { return worker_.completionEvent(); }
    std::optional<T> take() {
        auto result = std::move(result_);
        if (!result || !worker_.ready(INFINITE)) return std::nullopt;
        return std::move(result->value);
    }

private:
    struct Outcome : WorkerSharedState { std::optional<T> value; };
    Microsoft::WRL::ComPtr<Outcome> result_;
    BackgroundWorker worker_;
};

}
