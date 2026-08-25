; kernel/arch/x86_64/cpu/ring3_switch.asm
;
; v0.4 F-C -> F-D: the ring 0 <-> ring 3 transition mechanism and the syscall
; trap entry. See syscall.h / usermode.h for scope, and usermode.c for the C
; driver that uses this.
;
; F-C proved the CPU mechanics (iretq to CPL 3, the TSS RSP0 stack switch, a
; DPL-3 int gate) with a handler that unconditionally longjmp'd back. F-D keeps
; ring3_enter unchanged in spirit and REPLACES that handler with syscall_entry:
; a real trap frame + C dispatcher, behind the SAME int 0x80 gate. The two live
; together — ring3_enter drops to ring 3 (setjmp half); syscall_entry either
; returns to ring 3 (iretq) or unwinds back to ring3_enter's caller (longjmp
; half, on sys_exit). F-C's report-capture handler (ring3_return) and its bare
; sentinel stub are gone; their proof is preserved in git history (commit
; 3eba3fb).
;
; Distinct file stem from usermode.c / syscall.c on purpose (ADR-0011:
; same-stem .c/.asm objects would collide at the same build/ path). Selector
; values and syscall numbers stay defined in C headers; this file hardcodes
; only the two syscall numbers INSIDE the user program (which is itself the
; test payload, so its numbers ARE the thing under test, and they are asserted
; against syscall.h's SYS_WRITE/SYS_EXIT by the dispatcher at runtime).
;
; NOT host-testable and proven only by a real QEMU boot via usermode_selftest():
; this is pure privileged mechanism, the same standing boundary as entry.asm,
; gdt_flush.asm, and timer_isr.asm.

bits 64

section .text

global ring3_enter
global syscall_entry
global syscall_user_prog
global syscall_user_prog_end

; The C dispatcher (kernel/arch/x86_64/cpu/syscall.c). Declaring it extern is
; what lets NASM size the `call` below as a fixed 5-byte rel32 with a
; relocation; without it the unresolved symbol destabilizes instruction sizing
; and every subsequent label shifts mid-assembly.
extern syscall_dispatch

; ---------------------------------------------------------------------------
; void ring3_enter(uint64_t entry_va, uint64_t user_stack_top,
;                  uint64_t user_cs,  uint64_t user_ss);
;   rdi = entry_va   rsi = user_stack_top   rdx = user_cs   rcx = user_ss
;
; Saves a resume context (callee-saved regs + the caller's RSP + the current
; kernel data selector) into g_r3, then iretqs to CPL 3. This is the "setjmp"
; half; syscall_entry's TERMINATE path is the "longjmp" half — together they
; make this function appear to return normally to its C caller once the user
; program executes sys_exit. Because the callee-saved registers and RSP are
; restored on the way back, the System V ABI contract for a plain call is
; honoured: the caller sees a normal void function that preserved rbx/rbp/
; r12-r15/rsp.
;
; Single-shot / non-reentrant by design (one static resume slot): F-D performs
; exactly one excursion with interrupts masked. Per-thread kernel stacks and a
; reentrant syscall entry are F-E/F-F concerns.
; ---------------------------------------------------------------------------
ring3_enter:
    ; --- save resume context into g_r3 -------------------------------------
    ; On entry rsp points directly at the return address (nothing pushed yet),
    ; so saving rsp here lets the TERMINATE path restore it and `ret` to the
    ; caller.
    mov     [rel g_r3 + 0],  rsp
    mov     [rel g_r3 + 8],  rbx
    mov     [rel g_r3 + 16], rbp
    mov     [rel g_r3 + 24], r12
    mov     [rel g_r3 + 32], r13
    mov     [rel g_r3 + 40], r14
    mov     [rel g_r3 + 48], r15

    ; Capture the CURRENT (kernel) data selector at runtime rather than
    ; hardcoding it — same single-source-of-truth discipline as
    ; arch_read_current_cs/ss(). The TERMINATE path restores ds/es/fs/gs from
    ; this, because the CPU does NOT reload them on the ring 3 -> ring 0
    ; crossing.
    mov     ax, ds
    mov     [rel g_r3 + 56], ax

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
; void syscall_entry(void);   — target of the DPL-3 int 0x80 gate (F-D).
;
; Entered at CPL 0 on the TSS.RSP0 stack, with the CPU having pushed the ring-3
; frame: [rsp+0]=RIP [rsp+8]=CS [rsp+16]=RFLAGS [rsp+24]=RSP [rsp+32]=SS (a
; software `int` pushes NO error code). Builds a struct syscall_frame by pushing
; the 15 GPRs, calls the C dispatcher, then either returns to ring 3 (iretq) or
; unwinds the whole excursion (longjmp via g_r3).
;
; Hand-written rather than __attribute__((interrupt)) precisely because BOTH of
; its exits are things the compiler epilogue cannot express: a GPR-restoring
; iretq that must first pick the return value out of the frame, and a longjmp.
; ---------------------------------------------------------------------------
syscall_entry:
    ; --- build the trap frame (reverse of struct syscall_frame field order) -
    ; r15 pushed first lands highest (just under the CPU frame); rax pushed last
    ; lands at rsp+0, so `mov rdi, rsp` yields a struct syscall_frame* with rax
    ; at offset 0. See syscall.h — this push order IS the struct layout.
    push    r15
    push    r14
    push    r13
    push    r12
    push    r11
    push    r10
    push    r9
    push    r8
    push    rbp
    push    rdi
    push    rsi
    push    rdx
    push    rcx
    push    rbx
    push    rax

    ; rsp is now 16-byte aligned: TSS.RSP0 (16-aligned) - 40 (CPU frame)
    ; - 120 (15 GPRs) = RSP0 - 160, still 16-aligned — exactly what System V
    ; requires immediately before a `call`.
    mov     rdi, rsp                 ; struct syscall_frame *f
    call    syscall_dispatch         ; -> SYSCALL_RESUME (0) / SYSCALL_TERMINATE
    test    eax, eax
    jnz     .terminate

    ; --- RESUME: hand the frame back to ring 3 -----------------------------
    ; Restore the 15 GPRs in exact reverse of the push order. `pop rax` first
    ; picks up the value syscall_dispatch wrote into the frame's rax slot (the
    ; syscall's return value), overwriting the dispatch verdict `call` left in
    ; rax. ds/es/fs/gs are deliberately left as-is: they still hold the user
    ; data selector, and iretq to CPL 3 keeps selectors that are accessible
    ; there — reloading a kernel (DPL-0) selector would make the CPU null them
    ; out on the return instead.
    pop     rax
    pop     rbx
    pop     rcx
    pop     rdx
    pop     rsi
    pop     rdi
    pop     rbp
    pop     r8
    pop     r9
    pop     r10
    pop     r11
    pop     r12
    pop     r13
    pop     r14
    pop     r15
    iretq                            ; pops RIP/CS/RFLAGS/RSP/SS -> back to ring 3

.terminate:
    ; --- TERMINATE: abandon ring 3, longjmp into ring3_enter's caller -------
    ; The on-stack trap frame is discarded (rsp is reloaded from g_r3). Restore
    ; kernel data segments first — the CPU did not reload them on the ring 3 ->
    ; ring 0 crossing, so they still hold the user data selector — then the
    ; callee-saved registers and the caller's rsp, and `ret`, so ring3_enter
    ; appears to return normally. Matches F-C's proven return discipline.
    mov     ax, [rel g_r3 + 56]
    mov     ds, ax
    mov     es, ax
    mov     fs, ax
    mov     gs, ax
    mov     rbx, [rel g_r3 + 8]
    mov     rbp, [rel g_r3 + 16]
    mov     r12, [rel g_r3 + 24]
    mov     r13, [rel g_r3 + 32]
    mov     r14, [rel g_r3 + 40]
    mov     r15, [rel g_r3 + 48]
    mov     rsp, [rel g_r3 + 0]      ; back on the kernel stack (-> return addr)
    ret

; ---------------------------------------------------------------------------
; The ring-3 user program (F-D). Copied byte-for-byte by the C driver into
; RING3_STUB_VA and reached via iretq, so it must be position-independent AND
; address-independent. Unlike F-C's bare stub, it references a message string:
; `lea rsi, [rel .msg]` is RIP-relative, so the encoded displacement (a constant
; offset WITHIN this blob) is invariant under the byte-copy — an absolute data
; address would not be, and would break. It performs:
;     write(1, msg, len);  edi = eax;  exit(edi);
; so the exit code equals the byte count write returned — end-to-end proof the
; RESUME path delivered the return value back to ring 3. Control never returns
; after the exit int (syscall_entry longjmps to the kernel); .hang is an
; unreachable guard.
; ---------------------------------------------------------------------------
syscall_user_prog:
    mov     eax, 1                   ; SYS_WRITE
    mov     edi, 1                   ; fd = SYSCALL_STDOUT_FD
    lea     rsi, [rel .msg]          ; buf (RIP-relative; invariant under copy)
    mov     edx, .msg_end - .msg     ; len (assembler-computed, never hardcoded)
    int     0x80                     ; -> syscall_entry; byte count returned in rax
    mov     edi, eax                 ; exit code = bytes written (round-trip proof)
    mov     eax, 60                  ; SYS_EXIT
    int     0x80                     ; does not return to ring 3
.hang:
    jmp     .hang                    ; unreachable — sys_exit longjmps to the kernel
.msg:
    db      "hello from ring 3 via sys_write", 10
.msg_end:
syscall_user_prog_end:

section .bss
align 8
; Resume slot for the enter/terminate pair. Single instance => single-shot /
; non-reentrant, which is exactly F-D's scope (one excursion, interrupts
; masked). Layout (byte offsets):
;   0: caller RSP   8: rbx  16: rbp  24: r12  32: r13  40: r14  48: r15
;  56: kernel data selector (low word used)
; (F-C's offset-64 report pointer is gone — the dispatcher records evidence in
; syscall.c's static state instead of into a caller-supplied struct.)
g_r3:   resq 8
