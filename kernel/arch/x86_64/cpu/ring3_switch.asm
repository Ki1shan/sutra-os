; kernel/arch/x86_64/cpu/ring3_switch.asm
;
; v0.4 F-C: the ring 0 <-> ring 3 transition mechanism. See usermode.h for
; scope and the reasoning, and usermode.c for the C driver that uses this.
;
; Distinct file stem from usermode.c on purpose (ADR-0011: same-stem .c/.asm
; objects would collide at the same build/ path). Selector values are passed
; in from C (usermode.c, from gdt.h's GDT_SEL_*) so this file never hardcodes
; them — C stays the single source of truth, exactly as gdt_flush.asm does.
;
; NOT host-testable and NOT yet proven on real hardware: this is pure
; privileged mechanism (iretq to CPL 3, a DPL-3 int gate, the TSS RSP0 stack
; switch). It is proven only by a real QEMU boot via ring3_selftest(), the
; same standing boundary every piece of privileged asm in this project has
; (entry.asm, gdt_flush.asm, timer_isr.asm).

bits 64

section .text

global ring3_enter
global ring3_return
global ring3_user_stub
global ring3_user_stub_end

; ---------------------------------------------------------------------------
; void ring3_enter(uint64_t entry_va, uint64_t user_stack_top,
;                  uint64_t user_cs,  uint64_t user_ss,
;                  struct ring3_report *report);
;   rdi = entry_va   rsi = user_stack_top   rdx = user_cs
;   rcx = user_ss    r8  = report pointer
;
; Saves a resume context (callee-saved regs + the caller's RSP + the current
; kernel data selector + the report pointer) into g_r3, then iretqs to CPL 3.
; This is the "setjmp" half; ring3_return is the "longjmp" half — together they
; make this function appear to return normally to its C caller once the user
; code executes `int 0x80`. Because the callee-saved registers and RSP are
; restored on the way back, the System V ABI contract for a plain call is
; honoured: the caller sees a normal void function that preserved rbx/rbp/
; r12-r15/rsp.
; ---------------------------------------------------------------------------
ring3_enter:
    ; --- save resume context into g_r3 -------------------------------------
    ; On entry rsp points directly at the return address (nothing pushed yet),
    ; so saving rsp here lets ring3_return restore it and `ret` to the caller.
    mov     [rel g_r3 + 0],  rsp
    mov     [rel g_r3 + 8],  rbx
    mov     [rel g_r3 + 16], rbp
    mov     [rel g_r3 + 24], r12
    mov     [rel g_r3 + 32], r13
    mov     [rel g_r3 + 40], r14
    mov     [rel g_r3 + 48], r15

    ; Capture the CURRENT (kernel) data selector at runtime rather than
    ; hardcoding it — same single-source-of-truth discipline as
    ; arch_read_current_cs/ss(). ring3_return restores ds/es/fs/gs from this,
    ; because the CPU does NOT reload them on the ring 3 -> ring 0 crossing.
    mov     ax, ds
    mov     [rel g_r3 + 56], ax
    mov     [rel g_r3 + 64], r8      ; report pointer, for ring3_return to fill

    ; --- switch data segments to the user data selector --------------------
    mov     ax, cx                   ; user_ss (user data selector | RPL 3)
    mov     ds, ax
    mov     es, ax
    mov     fs, ax
    mov     gs, ax

    ; --- build the iretq frame and drop to CPL 3 ---------------------------
    ; iretq pops RIP, CS, RFLAGS, RSP, SS (RIP first / lowest). Because the
    ; target CS has RPL 3 > current CPL 0, this is an inter-privilege return:
    ; the CPU also pops and loads RSP/SS, entering ring 3 on the user stack.
    push    rcx                      ; SS     = user_ss
    push    rsi                      ; RSP    = user_stack_top
    push    0x2                      ; RFLAGS = reserved bit 1 only (IF=0)
    push    rdx                      ; CS     = user_cs
    push    rdi                      ; RIP    = entry_va
    iretq

; ---------------------------------------------------------------------------
; void ring3_return(void);   — target of the DPL-3 int 0x80 gate.
;
; Entered at CPL 0 on the TSS.RSP0 stack, with the CPU having pushed the
; ring-3 frame: [rsp+0]=RIP [rsp+8]=CS [rsp+16]=RFLAGS [rsp+24]=RSP [rsp+32]=SS
; (a software `int` pushes NO error code). We are abandoning ring 3, so we do
; NOT iretq back; instead we restore the saved kernel context and `ret`, which
; makes ring3_enter return to its caller.
;
; Hand-written rather than __attribute__((interrupt)) precisely because it does
; a longjmp, not an iretq — the compiler-generated epilogue cannot do that.
; ---------------------------------------------------------------------------
ring3_return:
    ; --- capture the CPU-pushed ring-3 frame into *report ------------------
    ; rax/rcx/rdx are scratch here (caller-saved; ring3_enter's C caller does
    ; not expect them preserved). Do this BEFORE restoring rsp.
    mov     rdx, [rel g_r3 + 64]     ; report pointer
    mov     rax, [rsp + 8]           ; ring-3 CS  (low 2 bits == 3 proves CPL 3)
    mov     [rdx + 0],  rax
    mov     rax, [rsp + 24]          ; ring-3 RSP (points at the pushed sentinel)
    mov     [rdx + 8],  rax
    mov     rax, [rsp + 32]          ; ring-3 SS
    mov     [rdx + 16], rax

    ; --- restore kernel data segments --------------------------------------
    mov     ax, [rel g_r3 + 56]
    mov     ds, ax
    mov     es, ax
    mov     fs, ax
    mov     gs, ax

    ; --- longjmp back into ring3_enter's caller ----------------------------
    mov     rbx, [rel g_r3 + 8]
    mov     rbp, [rel g_r3 + 16]
    mov     r12, [rel g_r3 + 24]
    mov     r13, [rel g_r3 + 32]
    mov     r14, [rel g_r3 + 40]
    mov     r15, [rel g_r3 + 48]
    mov     rsp, [rel g_r3 + 0]      ; back on the kernel stack (-> return addr)
    ret

; ---------------------------------------------------------------------------
; The user-mode stub. Copied byte-for-byte by the C driver into RING3_STUB_VA
; and reached via iretq, so it must be position-independent AND
; address-independent: no RIP-relative references, no absolute data addresses,
; no calls. It writes a sentinel to its own (USER-mapped) stack to prove a
; ring-3 memory write works, then takes the int 0x80 doorway back to ring 0.
; Control never returns here after the int (ring3_return longjmps to the
; kernel), so no trailing guard is needed.
; ---------------------------------------------------------------------------
ring3_user_stub:
    mov     eax, 0xB0DDF00D          ; RING3_SENTINEL (zero-extended into rax)
    push    rax                      ; write it to the USER stack
    int     0x80                     ; ring 3 -> ring 0 doorway
ring3_user_stub_end:

section .bss
align 8
; Resume slot for the enter/return pair. Single instance => single-shot /
; non-reentrant, which is exactly F-C's scope (one excursion, interrupts
; masked). Layout (byte offsets):
;   0: caller RSP   8: rbx  16: rbp  24: r12  32: r13  40: r14  48: r15
;  56: kernel data selector (low word used)   64: report pointer
g_r3:   resq 9
