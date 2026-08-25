; kernel/arch/x86_64/cpu/gdt_flush.asm
;
; v0.4 F-A: load the kernel GDT and switch onto our own selectors.
;
; Distinct file stem from gdt.c on purpose (ADR-0011: same-stem .c/.asm
; objects collide in a flat build dir). Selector values are passed in from
; C (gdt.h GDT_SEL_*) so this file never hardcodes them — C stays the
; single source of truth.

bits 64
section .text

global gdt_flush
global tss_flush

; void gdt_flush(const struct gdtr *gdtr_ptr, uint64_t code_sel,
;                uint64_t data_sel);
;   rdi = gdtr_ptr   rsi = code_sel   rdx = data_sel
;
; lgdt installs the table but does NOT change any segment register — the
; CPU keeps using the old (Limine) selectors until we reload them. Data
; segments reload with a plain mov; CS cannot be moved into directly, so it
; is reloaded with a far return (retfq pops RIP then CS).
gdt_flush:
    lgdt    [rdi]

    mov     ax, dx              ; data_sel (low 16 bits)
    mov     ds, ax
    mov     es, ax
    mov     fs, ax
    mov     gs, ax
    mov     ss, ax

    ; Far return to reload CS. Stack (top first) must be: RIP then CS.
    lea     rax, [rel .reload_cs]
    push    rsi                 ; CS  = code_sel
    push    rax                 ; RIP = .reload_cs
    retfq

.reload_cs:
    ret

; void tss_flush(uint16_t tss_selector);   di = selector (0x28)
tss_flush:
    mov     ax, di
    ltr     ax
    ret
