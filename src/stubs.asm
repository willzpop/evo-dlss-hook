; evo-dlss-hook: assembly stubs.
;
; 1. version.dll forwarders: EVO imports VERSION.dll, so this DLL (named
;    version.dll, placed in the EVO folder) is loaded at start-up. Every export
;    jumps to the real %SystemRoot%\System32\version.dll function in g_verFns;
;    VerEnsureReal loads it on first use.
;
; 2. NGX pre-hooks: the hooked exports of NVIDIA's nvngx_dlss.dll /
;    nvngx_dlssnr.dll point (through their export table) at these stubs. A stub
;    runs its C++ pre-function with the original register arguments, then
;    JUMPS to the original export (eax = 0), or returns Success (eax = 1) or
;    Fail (eax = 2) without calling it. The original is only ever entered with a
;    jmp, so it sees the NGX core's return address (nvngx_dlssnr.dll rejects
;    calls whose return address is not in a module named *nvngx.dll).
OPTION CASEMAP:NONE
EXTERN VerEnsureReal:PROC

.data
PUBLIC g_verFns
PUBLIC g_ngxFns
g_verFns QWORD 16 DUP (0)
g_ngxFns QWORD 16 DUP (0)

.code

FWD MACRO procName, idx
procName PROC
    mov rax, QWORD PTR [g_verFns + idx*8]
    test rax, rax
    jz @F
    jmp rax
@@:
    push rcx
    push rdx
    push r8
    push r9
    sub rsp, 104
    movdqu XMMWORD PTR [rsp+32], xmm0
    movdqu XMMWORD PTR [rsp+48], xmm1
    movdqu XMMWORD PTR [rsp+64], xmm2
    movdqu XMMWORD PTR [rsp+80], xmm3
    call VerEnsureReal
    movdqu xmm0, XMMWORD PTR [rsp+32]
    movdqu xmm1, XMMWORD PTR [rsp+48]
    movdqu xmm2, XMMWORD PTR [rsp+64]
    movdqu xmm3, XMMWORD PTR [rsp+80]
    add rsp, 104
    pop r9
    pop r8
    pop rdx
    pop rcx
    mov rax, QWORD PTR [g_verFns + idx*8]
    test rax, rax
    jz @F
    jmp rax
@@:
    xor eax, eax
    ret
procName ENDP
ENDM

PRE MACRO procName, idx, preFn
LOCAL handled, failed
procName PROC
    push rcx
    push rdx
    push r8
    push r9
    sub rsp, 104
    movdqu XMMWORD PTR [rsp+32], xmm0
    movdqu XMMWORD PTR [rsp+48], xmm1
    movdqu XMMWORD PTR [rsp+64], xmm2
    movdqu XMMWORD PTR [rsp+80], xmm3
    call preFn
    movdqu xmm0, XMMWORD PTR [rsp+32]
    movdqu xmm1, XMMWORD PTR [rsp+48]
    movdqu xmm2, XMMWORD PTR [rsp+64]
    movdqu xmm3, XMMWORD PTR [rsp+80]
    add rsp, 104
    pop r9
    pop r8
    pop rdx
    pop rcx
    cmp eax, 1
    je handled
    cmp eax, 2
    je failed
    mov rax, QWORD PTR [g_ngxFns + idx*8]
    test rax, rax
    jz failed
    jmp rax
handled:
    mov eax, 1
    ret
failed:
    mov eax, 0BAD00000h
    ret
procName ENDP
ENDM

; --- version.dll (indices match kVerNames in hook.cpp) ---
FWD Fwd_GetFileVersionInfoA, 0
FWD Fwd_GetFileVersionInfoByHandle, 1
FWD Fwd_GetFileVersionInfoExA, 2
FWD Fwd_GetFileVersionInfoExW, 3
FWD Fwd_GetFileVersionInfoSizeA, 4
FWD Fwd_GetFileVersionInfoSizeExA, 5
FWD Fwd_GetFileVersionInfoSizeExW, 6
FWD Fwd_GetFileVersionInfoSizeW, 7
FWD Fwd_GetFileVersionInfoW, 8
FWD Fwd_VerFindFileA, 9
FWD Fwd_VerFindFileW, 10
FWD Fwd_VerInstallFileA, 11
FWD Fwd_VerInstallFileW, 12
FWD Fwd_VerQueryValueA, 13
FWD Fwd_VerQueryValueW, 14

; --- NGX hooks (indices match the NGX_* enum in hook.cpp) ---
EXTERN SrCreateFeaturePre:PROC
EXTERN SrEvaluatePre:PROC
EXTERN SrReleaseFeaturePre:PROC
EXTERN NrInitExtPre:PROC
EXTERN NrCreateFeaturePre:PROC
EXTERN NrEvaluatePre:PROC
EXTERN NrReleaseFeaturePre:PROC

PUBLIC Hook_SR_CreateFeature
PUBLIC Hook_NR_Init_Ext
PUBLIC Hook_NR_CreateFeature
PUBLIC Hook_NR_EvaluateFeature
PUBLIC Hook_NR_ReleaseFeature
PUBLIC Hook_SR_EvaluateFeature
PUBLIC Hook_SR_ReleaseFeature

PRE Hook_SR_CreateFeature, 0, SrCreateFeaturePre
PRE Hook_SR_EvaluateFeature, 5, SrEvaluatePre
PRE Hook_SR_ReleaseFeature, 6, SrReleaseFeaturePre
PRE Hook_NR_Init_Ext, 1, NrInitExtPre
PRE Hook_NR_CreateFeature, 2, NrCreateFeaturePre
PRE Hook_NR_EvaluateFeature, 3, NrEvaluatePre
PRE Hook_NR_ReleaseFeature, 4, NrReleaseFeaturePre

END
