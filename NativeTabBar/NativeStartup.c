#include <windows.h>
#include <bcrypt.h>
#include <intrin.h>
#include <stdint.h>

// PE load configuration points at this symbol so Windows can seed it on load.
#ifdef _M_IX86
#define INITIAL_COOKIE ((uintptr_t)0xBB40E64Eu)
#define COOKIE_MASK UINTPTR_MAX
#else
#define INITIAL_COOKIE ((uintptr_t)0x00002B992DDFA232ULL)
#define COOKIE_MASK ((uintptr_t)0x0000FFFFFFFFFFFFULL)
#endif
uintptr_t __security_cookie = INITIAL_COOKIE;
uintptr_t __security_cookie_complement = ~INITIAL_COOKIE;

// LINK supplies the image-relative guard tables and their absolute counts.
extern const BYTE __guard_fids_table, __guard_fids_count, __guard_flags;
extern const BYTE __guard_iat_table, __guard_iat_count;
extern const BYTE __guard_longjmp_table, __guard_longjmp_count;
extern const BYTE __guard_eh_cont_table, __guard_eh_cont_count;
extern void NativeGuardCheck(void);
#ifdef _M_IX86
extern const BYTE __safe_se_handler_table, __safe_se_handler_count;
#else
extern void NativeGuardDispatch(void);
#endif

// Windows replaces these targets during image initialization when CFG is active.
// Keep the slots read-only after loading, like the load configuration itself.
#pragma section(".00cfg", read)
__declspec(allocate(".00cfg")) void (*const __guard_check_icall_fptr)(void) = NativeGuardCheck;
#ifndef _M_IX86
__declspec(allocate(".00cfg")) void (*const __guard_dispatch_icall_fptr)(void) = NativeGuardDispatch;
#endif

const IMAGE_LOAD_CONFIG_DIRECTORY _load_config_used = {
    .Size = sizeof(IMAGE_LOAD_CONFIG_DIRECTORY),
    .SecurityCookie = (ULONG_PTR)&__security_cookie,
#ifdef _M_IX86
    .SEHandlerTable = (ULONG_PTR)&__safe_se_handler_table,
    .SEHandlerCount = (ULONG_PTR)&__safe_se_handler_count,
#else
    .GuardCFDispatchFunctionPointer = (ULONG_PTR)&__guard_dispatch_icall_fptr,
#endif
    .GuardCFCheckFunctionPointer = (ULONG_PTR)&__guard_check_icall_fptr,
    .GuardCFFunctionTable = (ULONG_PTR)&__guard_fids_table,
    .GuardCFFunctionCount = (ULONG_PTR)&__guard_fids_count,
    .GuardFlags = (ULONG)(ULONG_PTR)&__guard_flags,
    .GuardAddressTakenIatEntryTable = (ULONG_PTR)&__guard_iat_table,
    .GuardAddressTakenIatEntryCount = (ULONG_PTR)&__guard_iat_count,
    .GuardLongJumpTargetTable = (ULONG_PTR)&__guard_longjmp_table,
    .GuardLongJumpTargetCount = (ULONG_PTR)&__guard_longjmp_count,
    .GuardEHContinuationTable = (ULONG_PTR)&__guard_eh_cont_table,
    .GuardEHContinuationCount = (ULONG_PTR)&__guard_eh_cont_count,
};

__declspec(safebuffers) void __cdecl __security_init_cookie(void) {
    uintptr_t cookie = __security_cookie & COOKIE_MASK;
    while (!cookie || cookie == INITIAL_COOKIE) {
        if (BCryptGenRandom(NULL, (PUCHAR)&cookie, sizeof(cookie), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            __fastfail(FAST_FAIL_GS_COOKIE_INIT);
        cookie &= COOKIE_MASK;
    }
    __security_cookie = cookie;
    __security_cookie_complement = ~cookie;
}

#ifndef _M_IX86
__declspec(noreturn) void __cdecl __report_gsfailure(uintptr_t cookie) {
    (void)cookie;
    __fastfail(FAST_FAIL_STACK_COOKIE_CHECK_FAILURE);
}
#endif

__declspec(noreturn) void __cdecl __report_rangecheckfailure(void) {
    __fastfail(FAST_FAIL_RANGE_CHECK_FAILURE);
}

extern int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int);

// No application object requires dynamic initialization before wWinMain.
__declspec(safebuffers) void WINAPI NativeTabBarStartup(void) {
    __security_init_cookie();
    int result = wWinMain(GetModuleHandleW(NULL), NULL, NULL, SW_SHOWDEFAULT);
    ExitProcess((UINT)result);
}
