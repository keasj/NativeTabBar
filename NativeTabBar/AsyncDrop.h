#pragma once

#include "BackgroundWorker.h"
#include "DroppedData.h"
#include "DroppedFileOperations.h"
#include <optional>
#include <wrl/wrappers/corewrappers.h>

namespace native_tabbar {

struct DropInput {
    DWORD keys = 0;
    bool alt = false;
};
struct DropMarshal : native_tabbar::WorkerSharedState {
    std::atomic<bool> cancelled{false};
    Microsoft::WRL::Wrappers::SRWLock cancellationMutex;
    DWORD readerThread = 0; // Protected until the cancellable COM scope exits.
    void CancelRead() {
        cancelled = true;
        HRESULT result = S_OK;
        {
            auto lock = cancellationMutex.LockExclusive();
            if (readerThread) result = CoCancelCall(readerThread, 0);
        }
        if (FAILED(result)) DiagnosticEvent(L"drop-cancel-call", result);
    }
    IStream* stream = nullptr;
    bool consumed = false; // Worker writes; UI reads only after its future is ready.
    ~DropMarshal() {
        if (!stream) return;
        if (!consumed) {
            LARGE_INTEGER start{};
            const HRESULT seek = stream->Seek(start, STREAM_SEEK_SET, nullptr);
            if (FAILED(seek)) DiagnosticEvent(L"drop-marshal-rewind", seek);
            const HRESULT released = CoReleaseMarshalData(stream);
            if (FAILED(released)) DiagnosticEvent(L"drop-marshal-release", released);
        }
        stream->Release();
    }
};

struct DroppedFileJob : BackgroundJob<int> {
    DropOperation kind = DropOperation::Copy;
    ULONGLONG startedAt = GetTickCount64();
};

struct AsyncDrop {
    ULONGLONG startedAt = GetTickCount64();
    using ReadResult = std::optional<DroppedPaths>;
    Microsoft::WRL::ComPtr<DropMarshal> marshal;
    IDataObject* data = nullptr; // UI apartment references; never used by the worker.
    IDataObjectAsyncCapability* capability = nullptr;
    native_tabbar::BackgroundJob<ReadResult> read;
    DroppedFileJob operation;
    native_tabbar::SharedTextBuffer<wchar_t> destination;
    DropInput input;
    std::optional<DropOperation> menuChoice;
    HWND window = nullptr;
    DWORD allowed = 0, performed = DROPEFFECT_NONE;
    bool folderZone = false, started = false;

    HRESULT MarshalSource() {
        marshal.Attach(new (std::nothrow_t{}) DropMarshal);
        if (!marshal) return E_OUTOFMEMORY;
        return CoMarshalInterThreadInterfaceInStream(IID_IDataObject, data, &marshal->stream);
    }

    DWORD StartRead() {
        return read.tryStart([source = marshal]() noexcept -> ReadResult {
            return ReadOnWorker(source.Get());
        });
    }

    void Finish(HRESULT result) noexcept {
        if (!started) return;
        started = false; // EndOperation may reenter the target.
        const HRESULT ended = capability->EndOperation(result, nullptr, SUCCEEDED(result) ? performed : DROPEFFECT_NONE);
        if (FAILED(ended)) native_tabbar::DiagnosticEvent(L"drop-end-operation", ended);
    }
    ~AsyncDrop() {
        Finish(E_ABORT);
        if (data) data->Release();
        if (capability) capability->Release();
    }

private:
    static ReadResult ReadOnWorker(DropMarshal* source) noexcept {
        const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (FAILED(initialized)) return std::nullopt;
        struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
        // Enable before entering COM; a later enable cannot cancel an existing call.
        const HRESULT enabled = CoEnableCallCancellation(nullptr);
        if (FAILED(enabled)) return std::nullopt;
        struct Cancellation {
            DropMarshal& marshal;
            ~Cancellation() {
                {
                    auto lock = marshal.cancellationMutex.LockExclusive();
                    marshal.readerThread = 0;
                }
                const HRESULT disabled = CoDisableCallCancellation(nullptr);
                if (FAILED(disabled)) DiagnosticEvent(L"drop-disable-cancellation", disabled);
            }
        } cancellation{*source};
        {
            auto lock = source->cancellationMutex.LockExclusive();
            source->readerThread = GetCurrentThreadId();
        }
        if (source->cancelled) return DroppedPaths{};
        IDataObject* proxy = nullptr;
        const HRESULT unmarshaled = CoUnmarshalInterface(source->stream, IID_PPV_ARGS(&proxy));
        source->consumed = SUCCEEDED(unmarshaled);
        DropComRelease<IDataObject> release{proxy};
        if (FAILED(unmarshaled)) return std::nullopt;
        if (source->cancelled) return DroppedPaths{};
        return ReadDroppedData(proxy, &source->cancelled);
    }
};

} // namespace native_tabbar
