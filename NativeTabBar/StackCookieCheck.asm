option casemap:none

extern __security_cookie:qword
extern __report_gsfailure:proc

.code
; Compiler-generated x64 callers can keep live values in volatile registers.
; Leave all registers, including the return value, intact on success.
__security_check_cookie proc
    cmp rcx, __security_cookie
    jne invalid_cookie
    cmp word ptr [__security_cookie + 6], 0
    jne invalid_cookie
    ret
invalid_cookie:
    jmp __report_gsfailure
__security_check_cookie endp

; Default indirect-call ABI on hosts where the loader does not install CFG.
NativeGuardCheck proc
    ret
NativeGuardCheck endp

NativeGuardDispatch proc
    jmp rax
NativeGuardDispatch endp

end
