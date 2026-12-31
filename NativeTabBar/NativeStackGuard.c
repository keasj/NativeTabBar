#include <windows.h>
#include <intrin.h>
#include <stdint.h>

// The dispatcher supplies the establisher frame, while MSVC encodes the local
// cookie against the frame pointer when the function has established one.
static unsigned FrameOffset(const BYTE* unwind) {
    const unsigned version = unwind[0] & 7;
    if (version == 1 || version == 2)
        return (unwind[3] & 15) ? unwind[3] & 0xf0 : 0;
    if (version != 3) __fastfail(FAST_FAIL_INVALID_ARG);

    // Windows x64 UNWIND_INFO_V3: skip IP offsets and epilog descriptors
    // to reach the prolog winding-operation descriptors in the shared pool.
    const BYTE* payload = unwind + 4;
    const size_t length = unwind[2] * 2u;
    const unsigned operations = unwind[3] & 31;
    const unsigned epilogs = unwind[3] >> 5;
    const BOOL large = (unwind[0] & 0x40) != 0;
    size_t pos = large ? 1 + operations * 2 : operations;
    for (unsigned i = 0; i < epilogs; ++i) {
        if (pos + 3 > length) __fastfail(FAST_FAIL_INVALID_ARG);
        const unsigned descriptor = payload[pos];
        const unsigned count = descriptor >> 3;
        pos += 3;
        if (count) pos += (descriptor & 2) ? 4 + count * 2 : 3 + count;
    }
    for (unsigned i = 0; i < operations; ++i) {
        if (pos >= length) __fastfail(FAST_FAIL_INVALID_ARG);
        const BYTE op = payload[pos];
        size_t size;
        if (!op) {
            if (pos + 2 > length) __fastfail(FAST_FAIL_INVALID_ARG);
            return payload[pos + 1] & 0xf0;
        }
        if (op == 1 || (op & 7) == 5 || (op & 15) == 9) size = 5;
        else if (op == 2 || (op & 7) == 6 || (op & 15) == 10) size = 3;
        else if (op == 3 || (op & 63) == 32) size = 2;
        else if ((op & 7) == 4 || (op & 7) == 7 || (op & 15) == 8) size = 1;
        else { __fastfail(FAST_FAIL_INVALID_ARG); return 0; }
        pos += size;
        if (pos > length) __fastfail(FAST_FAIL_INVALID_ARG);
    }
    return 0;
}

extern void __cdecl __security_check_cookie(uintptr_t cookie);

static void CheckFrameCookie(void* frame, const DISPATCHER_CONTEXT* dispatcher, const LONG* data) {
    const uintptr_t establisher = (uintptr_t)frame;
    uintptr_t base = establisher;
    if (data[0] & 4) {
        const uintptr_t alignment = (ULONG)data[2];
        if (!alignment || (alignment & (alignment - 1))) __fastfail(FAST_FAIL_INVALID_ARG);
        base = (establisher + (intptr_t)data[1]) & ~(alignment - 1);
    }
    const BYTE* unwind = (const BYTE*)(dispatcher->ImageBase + dispatcher->FunctionEntry->UnwindData);
    const uintptr_t stored = *(const uintptr_t*)(base + (intptr_t)(data[0] & ~7L));
    __security_check_cookie(stored ^ (establisher + FrameOffset(unwind)));
}

EXCEPTION_DISPOSITION __cdecl __GSHandlerCheck(EXCEPTION_RECORD* record, void* frame,
    CONTEXT* context, DISPATCHER_CONTEXT* dispatcher) {
    (void)record;
    (void)context;
    CheckFrameCookie(frame, dispatcher, (const LONG*)dispatcher->HandlerData);
    return ExceptionContinueSearch;
}
