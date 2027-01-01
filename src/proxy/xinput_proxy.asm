; Pure x64 tail-jump proxy stubs for System32\xinput1_3.dll ordinals.
; Preserves all integer/XMM arguments and stack layout verbatim.
; If a pointer is still NULL on the very first call (before the init thread runs),
; saves volatile arg registers, calls HvfResolveXInputOrdinal(ord), restores them,
; and tail-jumps to the real function.

EXTERN g_orig_ord2:QWORD
EXTERN g_orig_ord3:QWORD
EXTERN g_orig_ord4:QWORD
EXTERN g_orig_ord5:QWORD
EXTERN g_orig_ord6:QWORD
EXTERN g_orig_ord7:QWORD
EXTERN g_orig_ord8:QWORD
EXTERN g_orig_ord100:QWORD
EXTERN g_orig_ord101:QWORD
EXTERN g_orig_ord102:QWORD
EXTERN g_orig_ord103:QWORD

EXTERN HvfResolveXInputOrdinal:PROC

.code

MAKE_STUB MACRO StubName, PtrSym, OrdVal
PUBLIC StubName
StubName PROC
    mov rax, QWORD PTR [PtrSym]
    test rax, rax
    jz StubName&_lazy
    jmp rax
StubName&_lazy:
    sub rsp, 48h
    mov [rsp+20h], rcx
    mov [rsp+28h], rdx
    mov [rsp+30h], r8
    mov [rsp+38h], r9
    mov ecx, OrdVal
    call HvfResolveXInputOrdinal
    mov rcx, [rsp+20h]
    mov rdx, [rsp+28h]
    mov r8,  [rsp+30h]
    mov r9,  [rsp+38h]
    add rsp, 48h
    jmp rax
StubName ENDP
ENDM

MAKE_STUB Proxy_Ord2,   g_orig_ord2,   2
MAKE_STUB Proxy_Ord3,   g_orig_ord3,   3
MAKE_STUB Proxy_Ord4,   g_orig_ord4,   4
MAKE_STUB Proxy_Ord5,   g_orig_ord5,   5
MAKE_STUB Proxy_Ord6,   g_orig_ord6,   6
MAKE_STUB Proxy_Ord7,   g_orig_ord7,   7
MAKE_STUB Proxy_Ord8,   g_orig_ord8,   8
MAKE_STUB Proxy_Ord100, g_orig_ord100, 100
MAKE_STUB Proxy_Ord101, g_orig_ord101, 101
MAKE_STUB Proxy_Ord102, g_orig_ord102, 102
MAKE_STUB Proxy_Ord103, g_orig_ord103, 103

END
