.686
.model flat
option casemap:none

extern ___security_cookie:dword

.code
; MSVC passes the decoded cookie in ECX and expects the other registers intact.
@__security_check_cookie@4 proc
    cmp ecx, ___security_cookie
    jne bad_cookie
    ret
bad_cookie:
    mov ecx, 2                  ; FAST_FAIL_STACK_COOKIE_CHECK_FAILURE
    int 29h
@__security_check_cookie@4 endp

; Loader fallback for systems without CFG, as in StackCookieCheck.asm.
_NativeGuardCheck proc
    ret
_NativeGuardCheck endp

; Unlike x64, x86 callers expect the probe to allocate EAX bytes as well.
; Touch each guard page in order, then move the return address to the new stack.
__chkstk proc
    push ecx
    lea ecx, [esp+8]
    cmp eax, ecx
    jae overflow
probe:
    cmp eax, 1000h
    jb tail_probe
    sub ecx, 1000h
    test byte ptr [ecx], 0
    sub eax, 1000h
    jmp probe
tail_probe:
    sub ecx, eax
    test byte ptr [ecx], 0
    mov eax, esp
    mov esp, ecx
    mov ecx, [eax]
    push dword ptr [eax+4]
    ret
overflow:
    mov ecx, 8                  ; FAST_FAIL_RANGE_CHECK_FAILURE
    int 29h
__chkstk endp

; Logical right shift of EDX:EAX by CL, including counts >= 32.
__aullshr proc
    cmp cl, 32
    jae high_word
    shrd eax, edx, cl
    shr edx, cl
    ret
high_word:
    mov eax, edx
    xor edx, edx
    cmp cl, 64
    jae clear_result
    shr eax, cl
    ret
clear_result:
    xor eax, eax
    ret
__aullshr endp

end
