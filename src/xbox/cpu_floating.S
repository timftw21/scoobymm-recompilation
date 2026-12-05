.intel_syntax noprefix
.text

# System V x86-64: arguments arrive in rdi, rsi, rdx, and the result in eax.
# FNSAVE/FRSTOR use the 108-byte environment in 64-bit mode without a 66 prefix.
# Do not restore XMM registers: the surrounding C++ owns the host ABI registers.
.globl xbox_fp_enter
.type xbox_fp_enter,@function
xbox_fp_enter:
    fnsave [rsi]
    stmxcsr dword ptr [rsi+108]
    frstor [rdi]
    ldmxcsr dword ptr [rdi+108]
    ret
.size xbox_fp_enter, .-xbox_fp_enter

.globl xbox_fp_leave
.type xbox_fp_leave,@function
xbox_fp_leave:
    fnsave [rdi]
    stmxcsr dword ptr [rdi+108]
    frstor [rsi]
    ldmxcsr dword ptr [rsi+108]
    ret
.size xbox_fp_leave, .-xbox_fp_leave

# Diagnostic snapshot preserves the resident state, including all 80-bit values.
.globl xbox_fp_snapshot
.type xbox_fp_snapshot,@function
xbox_fp_snapshot:
    fnsave [rdi]
    frstor [rdi]
    ret
.size xbox_fp_snapshot, .-xbox_fp_snapshot

.macro atomic_memory symbol,operation,part
.globl \symbol
.type \symbol,@function
\symbol:
    mov eax,esi
    \operation [rdi],\part
    ret
.size \symbol, .-\symbol
.endm
atomic_memory xbox_exchange8,xchg,al
atomic_memory xbox_exchange16,xchg,ax
atomic_memory xbox_exchange32,xchg,eax

.macro atomic_add symbol,part
.globl \symbol
.type \symbol,@function
\symbol:
    mov eax,esi
    lock xadd [rdi],\part
    ret
.size \symbol, .-\symbol
.endm
atomic_add xbox_fetch_add8,al
atomic_add xbox_fetch_add16,ax
atomic_add xbox_fetch_add32,eax

.macro atomic_compare symbol,part
.globl \symbol
.type \symbol,@function
\symbol:
    mov eax,esi
    lock cmpxchg [rdi],\part
    ret
.size \symbol, .-\symbol
.endm
atomic_compare xbox_compare_exchange8,dl
atomic_compare xbox_compare_exchange16,dx
atomic_compare xbox_compare_exchange32,edx
.section .note.GNU-stack,"",@progbits
