/*
 * kernel/arch/x86_64/cpu/idt.c
 *
 * See idt.h. Table construction and all 33 handlers (32 exceptions +
 * timer). Uses GCC's __attribute__((interrupt)) rather than
 * hand-written assembly stubs — verified, via a real compile checked
 * into this project's own history, that it generates correct iretq-
 * based entry/exit code (including automatically discarding the pushed
 * error code for the vectors that have one) under this exact kernel's
 * compiler flags. `lidt` itself (one instruction) is the only
 * remaining assembly, done via inline asm rather than a separate .asm
 * file, for the same reason.
 *
 * Gate descriptor layout is the standard x86_64 16-byte IDT entry per
 * the Intel SDM.
 *
 * v0.3 real-QEMU finding: this file previously shared ONE handler
 * function across all no-error-code vectors and ONE across all
 * error-code vectors, and discarded the frame entirely. That satisfied
 * Stage E's original "one fixed line, then halt" scope — but it made
 * genuine diagnosis of a real reported fault (unhandled exception with
 * error code, immediately after the Stage F preemption demo starts)
 * impossible: there was no way to know WHICH of ~10 error-code vectors
 * had actually fired. Fixed by giving every vector its own named
 * handler (macro-generated, not hand-duplicated 32 times) that reports
 * its own identity, plus the full frame (RIP/CS/RFLAGS/RSP) and, for a
 * Page Fault specifically, CR2 — the actual faulting address.
 */

#include "idt.h"
#include "preempt.h"
#include "../../../drivers/serial.h"
#include "../../../include/kernel.h"
#include "../../../include/fpu.h"
#include "../mm/vmm.h"
#include "syscall.h"
#include <stdint.h>

/*
 * GCC's __attribute__((interrupt)) frame layout, verified via a real
 * compile + disassembly (not assumed): reading frame->ip/cs/flags in a
 * test function showed GCC generating offsets 0, 8, 16 for those three
 * fields respectively, relative to the frame pointer it passes in —
 * exactly the sequential 8-byte-field layout below. sp/ss follow the
 * same pattern (offsets 24, 32), matching the standard IA-32e interrupt
 * stack frame push order (RIP, CS, RFLAGS, RSP, SS). In LONG MODE the
 * CPU pushes all five UNCONDITIONALLY and they are ALWAYS meaningful —
 * RSP/SS carry the real interrupted stack pointer and segment even with
 * no privilege change (unlike legacy protected mode, where they'd be
 * pushed only on a ring transition). That's precisely why the fault
 * dump below prints frame->sp: in the Stage F double-fault post-mortem
 * the interrupted RSP was the smoking gun (a garbage stack from an
 * unset synthetic-frame rsp — see thread.c / preempt.h). GCC's
 * generated iretq correctly pops all five, matching what the CPU
 * pushed, so the exception path round-trips regardless.
 */
struct interrupt_frame {
    uint64_t ip;
    uint64_t cs;
    uint64_t flags;
    uint64_t sp;
    uint64_t ss;
};

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  ist;
    uint8_t  type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed));

struct idtr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

#define IDT_ENTRIES 256
#define IDT_GATE_INTERRUPT_64 0x8E /* present=1, DPL=0, type=64-bit interrupt gate */
#define IDT_GATE_INTERRUPT_64_DPL3 0xEE /* present=1, DPL=3, type=64-bit interrupt gate:
                                         * a DPL-3 gate is the ONLY kind ring 3 may
                                         * invoke with `int` without taking a #GP. Used
                                         * for the syscall entry gate (vector 0x80),
                                         * introduced as F-C's ring-3 return doorway and
                                         * generalized into the F-D syscall dispatcher. */

static struct idt_entry idt[IDT_ENTRIES];

/*
 * Vector name table — purely for readable diagnostics, matches
 * exception_vector_has_error_code()'s classification below. Index by
 * vector number, 0-31.
 */
static const char *const exception_names[32] = {
    "Divide Error",                    /* 0 */
    "Debug",                           /* 1 */
    "NMI",                             /* 2 */
    "Breakpoint",                      /* 3 */
    "Overflow",                        /* 4 */
    "BOUND Range Exceeded",            /* 5 */
    "Invalid Opcode",                  /* 6 */
    "Device Not Available",            /* 7 */
    "Double Fault",                    /* 8 */
    "Coprocessor Segment Overrun",     /* 9 */
    "Invalid TSS",                     /* 10 */
    "Segment Not Present",             /* 11 */
    "Stack-Segment Fault",             /* 12 */
    "General Protection Fault",        /* 13 */
    "Page Fault",                      /* 14 */
    "Reserved",                        /* 15 */
    "x87 FPU Error",                   /* 16 */
    "Alignment Check",                 /* 17 */
    "Machine Check",                   /* 18 */
    "SIMD FP Exception",               /* 19 */
    "Virtualization Exception",        /* 20 */
    "Control Protection Exception",    /* 21 */
    "Reserved",                        /* 22 */
    "Reserved",                        /* 23 */
    "Reserved",                        /* 24 */
    "Reserved",                        /* 25 */
    "Reserved",                        /* 26 */
    "Reserved",                        /* 27 */
    "Hypervisor Injection Exception",  /* 28 */
    "VMM Communication Exception",     /* 29 */
    "Security Exception",              /* 30 */
    "Reserved",                        /* 31 */
};

/*
 * Shared reporting core — the actual diagnostic logic lives in exactly
 * one place, called from 32 tiny vector-specific wrappers below (so we
 * know WHICH vector fired, which the wrappers alone provide — this
 * function does not and cannot infer that from the frame itself).
 */
static void report_fault_and_halt(int vector, struct interrupt_frame *frame,
                                   int has_error_code, uint64_t error_code)
{
    serial_write("\n[FAULT] ===== unhandled CPU exception =====\n");
    serial_write("[FAULT] vector      = ");
    serial_write_dec64((uint64_t)vector);
    serial_write(" (");
    serial_write(exception_names[vector]);
    serial_write(")\n");

    serial_write("[FAULT] error_code  = ");
    if (has_error_code) {
        serial_write_hex64(error_code);
        serial_write("\n");
    } else {
        serial_write("(vector has no error code)\n");
    }

    serial_write("[FAULT] RIP         = ");
    serial_write_hex64(frame->ip);
    serial_write("\n[FAULT] CS          = ");
    serial_write_hex64(frame->cs);
    serial_write("\n[FAULT] RFLAGS      = ");
    serial_write_hex64(frame->flags);
    serial_write("\n[FAULT] RSP(interrupted) = ");
    serial_write_hex64(frame->sp);
    serial_write("\n");

    if (vector == 14) { /* Page Fault: CR2 holds the actual faulting address */
        uint64_t cr2;
        __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));
        serial_write("[FAULT] CR2 (faulting address) = ");
        serial_write_hex64(cr2);
        serial_write("\n");
    }

    serial_write("[FAULT] ===================================\n");
    serial_write("[FAULT] halting — no recovery attempted, see ADR-0011 for why\n");

    extern void vga_fill_rect(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    vga_fill_rect(0, 0, 1920, 1080, 0xFF0000);
    arch_halt_forever();
}

__attribute__((interrupt)) void spurious_isr(struct interrupt_frame *frame)
{
    (void)frame;
    serial_write("[idt] Spurious interrupt 0xFF ignored.\n");
}

/*
 * Macro-generated, vector-specific handlers — NOT 32 hand-duplicated
 * copies to keep in sync by hand. Each one's only job is supplying its
 * own vector number to the shared reporter above.
 *
 * Which macro (NOERR vs ERR) each vector uses is the single source of
 * truth for "does this vector push an error code," per the Intel SDM:
 * vectors 8, 10, 11, 12, 13, 14, 17, 21, 29, 30 do; everything else
 * doesn't. This list previously also existed as a separate
 * exception_vector_has_error_code() function — removed once it became
 * clear that having both a function AND this invocation list was
 * exactly the kind of "two sources of truth that can silently drift
 * apart" this project fixed elsewhere (see preempt.h's CS comment for
 * the other instance of that same class of bug). This list alone is
 * authoritative now.
 */
#define DEFINE_EXC_HANDLER_NOERR(N) \
    __attribute__((interrupt)) \
    static void exception_handler_##N(struct interrupt_frame *frame) \
    { \
        report_fault_and_halt(N, frame, 0, 0); \
    }

#define DEFINE_EXC_HANDLER_ERR(N) \
    __attribute__((interrupt)) \
    static void exception_handler_##N(struct interrupt_frame *frame, uint64_t error_code) \
    { \
        report_fault_and_halt(N, frame, 1, error_code); \
    }

DEFINE_EXC_HANDLER_NOERR(0)
DEFINE_EXC_HANDLER_NOERR(1)
DEFINE_EXC_HANDLER_NOERR(2)
DEFINE_EXC_HANDLER_NOERR(3)
DEFINE_EXC_HANDLER_NOERR(4)
DEFINE_EXC_HANDLER_NOERR(5)
DEFINE_EXC_HANDLER_NOERR(6)

/*
 * Vector 7 (#NM, Device Not Available) is the second exception this kernel
 * RESOLVES rather than halts on (vector 14/#PF was the first). With lazy
 * FPU (Phase 3, ADR-0010 revisit; see include/fpu.h), CR0.TS is set at
 * every context switch, so a thread's FIRST x87/SSE instruction traps
 * here. fpu_handle_nm() saves the previous owner's state, restores this
 * thread's state (fninit on first use), publishes the new owner, clears
 * TS, and returns — the iretq below re-executes the faulting instruction
 * against the now-valid state. Like #PF, recovery is the designed path,
 * not a weakening: every other unexpected #NM (e.g. one with no current
 * thread) is loudly fatal inside fpu_handle_nm().
 */
__attribute__((interrupt))
static void exception_handler_7(struct interrupt_frame *frame)
{
    (void)frame;
    fpu_handle_nm();
}

DEFINE_EXC_HANDLER_ERR(8)
DEFINE_EXC_HANDLER_NOERR(9)
DEFINE_EXC_HANDLER_ERR(10)
DEFINE_EXC_HANDLER_ERR(11)
DEFINE_EXC_HANDLER_ERR(12)
DEFINE_EXC_HANDLER_ERR(13)

/*
 * Vector 14 (#PF) is the one exception v0.4 can RESOLVE rather than merely
 * report. It reads the faulting address from CR2 (the only place the CPU
 * records it) and asks the VMM to service it. If the VMM installs a mapping,
 * we return — the CPU re-executes the faulting instruction against the now-
 * valid page (iretq restores the pre-fault RIP). If the VMM declines, we
 * fall through to the exact same report_fault_and_halt() path every other
 * vector uses, so an unexpected page fault stays every bit as loud and fatal
 * as it was in v0.3.
 *
 * This is a root-cause evolution, not a weakening of the v0.3 behavior:
 * recovery is opt-in and entirely VMM-gated (vmm_service_page_fault() returns
 * 1 only for an address it has been explicitly armed to satisfy; every other
 * fault returns 0). v0.4 F-F adds a SECOND opt-in path, equally gated: a
 * ring-3 fault (PF_USER) during an active excursion is terminated rather than
 * halted (see the body). A kernel-mode fault, or any fault outside those two
 * explicitly-armed cases, still falls through to report_fault_and_halt() — as
 * loud and fatal as it was in v0.3. Hand-written rather than macro-generated
 * (unlike the other 31 vectors) precisely because it is the only vector with
 * real dispatch logic — keeping it in the DEFINE_EXC_HANDLER_ERR list would
 * hide that. The signature matches what that macro would have produced, so
 * exception_handler_14 still slots into exception_handlers[] unchanged.
 */
__attribute__((interrupt))
static void exception_handler_14(struct interrupt_frame *frame, uint64_t error_code)
{
    uint64_t cr2;
    __asm__ volatile ("mov %%cr2, %0" : "=r"(cr2));

    if (vmm_service_page_fault(cr2, error_code)) {
        /* Rate-limit this line. Demand paging a large region (the ~1.3GB resident
         * model buffer is ~325k pages) fires one #PF per page; printing each to
         * serial was minutes of pure serial I/O and buried real events. Keep the
         * first few (proof demand paging works) and periodic milestones after, so
         * the flood is ~a dozen lines, not 325k, without losing the signal. */
        static uint64_t serviced;
        uint64_t n = serviced++;
        if (n < 8u || (n & 0xFFFFu) == 0u) {
            serial_write("[#PF] serviced on demand, CR2=");
            serial_write_hex64(cr2);
            serial_write(" — retrying faulting instruction\n");
        }
        return; /* iretq: re-run the faulting instruction against the new mapping */
    }

    /*
     * v0.4 F-F: a fault taken IN RING 3 (PF_USER set) during a controlled
     * excursion is not fatal to the kernel. syscall_handle_user_fault() records
     * and reports it and returns 1 (only while a ring-3 excursion is active);
     * we then longjmp out of the excursion via ring3_terminate_from_fault(),
     * which restores the kernel context ring3_enter() saved and returns into
     * its caller. The faulting "process" is abandoned, the kernel survives, and
     * the scheduler / other work continues — this is the core F-F guarantee: a
     * bad userspace program cannot crash or halt the kernel.
     *
     * Everything else stays exactly as loud and fatal as before: a KERNEL-mode
     * fault (PF_USER clear) is a real kernel bug and must not be swallowed, and
     * a user-flagged fault with no excursion active (handler returns 0) also
     * falls through. ring3_terminate_from_fault() does not return.
     */
    if ((error_code & PF_USER) &&
        syscall_handle_user_fault(cr2, error_code, frame->ip)) {
        ring3_terminate_from_fault();
    }

    report_fault_and_halt(14, frame, 1, error_code);
}

DEFINE_EXC_HANDLER_NOERR(15)
DEFINE_EXC_HANDLER_NOERR(16)
DEFINE_EXC_HANDLER_ERR(17)
DEFINE_EXC_HANDLER_NOERR(18)
DEFINE_EXC_HANDLER_NOERR(19)
DEFINE_EXC_HANDLER_NOERR(20)
DEFINE_EXC_HANDLER_ERR(21)
DEFINE_EXC_HANDLER_NOERR(22)
DEFINE_EXC_HANDLER_NOERR(23)
DEFINE_EXC_HANDLER_NOERR(24)
DEFINE_EXC_HANDLER_NOERR(25)
DEFINE_EXC_HANDLER_NOERR(26)
DEFINE_EXC_HANDLER_NOERR(27)
DEFINE_EXC_HANDLER_NOERR(28)
DEFINE_EXC_HANDLER_ERR(29)
DEFINE_EXC_HANDLER_ERR(30)
DEFINE_EXC_HANDLER_NOERR(31)

static void *const exception_handlers[32] = {
    (void *)exception_handler_0,  (void *)exception_handler_1,  (void *)exception_handler_2,  (void *)exception_handler_3,
    (void *)exception_handler_4,  (void *)exception_handler_5,  (void *)exception_handler_6,  (void *)exception_handler_7,
    (void *)exception_handler_8,  (void *)exception_handler_9,  (void *)exception_handler_10, (void *)exception_handler_11,
    (void *)exception_handler_12, (void *)exception_handler_13, (void *)exception_handler_14, (void *)exception_handler_15,
    (void *)exception_handler_16, (void *)exception_handler_17, (void *)exception_handler_18, (void *)exception_handler_19,
    (void *)exception_handler_20, (void *)exception_handler_21, (void *)exception_handler_22, (void *)exception_handler_23,
    (void *)exception_handler_24, (void *)exception_handler_25, (void *)exception_handler_26, (void *)exception_handler_27,
    (void *)exception_handler_28, (void *)exception_handler_29, (void *)exception_handler_30, (void *)exception_handler_31,
};

/*
 * v0.3 Stage E scope note: this file previously had an inert
 * `timer_handler` here. Stage F replaces vector 32's target with
 * kernel/arch/x86_64/cpu/timer_isr.asm — hand-written assembly, not the
 * interrupt attribute, since real preemption needs the ability to
 * resume a DIFFERENT thread's saved state, which the compiler-generated
 * epilogue cannot do.
 */
extern void timer_isr_entry(void); /* kernel/arch/x86_64/cpu/timer_isr.asm */

static void set_gate(int vector, void *handler, uint16_t selector, uint8_t type_attr)
{
    uint64_t addr = (uint64_t)(uintptr_t)handler;

    idt[vector].offset_low  = (uint16_t)(addr & 0xFFFF);
    idt[vector].selector    = selector;
    idt[vector].ist         = 0;
    idt[vector].type_attr   = type_attr;
    idt[vector].offset_mid  = (uint16_t)((addr >> 16) & 0xFFFF);
    idt[vector].offset_high = (uint32_t)((addr >> 32) & 0xFFFFFFFF);
    idt[vector].reserved    = 0;
}

void idt_init(void)
{
    /*
     * Read the REAL current CS at runtime — via arch_read_current_cs()
     * (preempt.h), the SAME function kernel/proc/thread.c's
     * thread_prepare_preemptive_entry() uses for its synthetic frame's
     * CS field. Never hardcoded — see preempt.h's comment for the real,
     * confirmed bug this fixed (two independent hardcoded 0x08 guesses
     * that only worked by coincidence if 0x08 happened to be right).
     */
    uint16_t current_cs = arch_read_current_cs();

    serial_write("[idt] runtime CS selector: ");
    serial_write_hex64(current_cs);
    serial_write("\n");

    for (int vector = 0; vector < 32; vector++) {
        set_gate(vector, exception_handlers[vector], current_cs, IDT_GATE_INTERRUPT_64);
    }

    set_gate(32, (void *)timer_isr_entry, current_cs, IDT_GATE_INTERRUPT_64); /* IRQ0 after pic_remap_and_mask()'s remap — Stage F preemptive entry point */

    /*
     * v0.4 F-D: the syscall entry point, behind the same DPL-3 int 0x80 gate
     * F-C introduced. It MUST be a DPL-3 gate — a ring-3 `int 0x80` against a
     * DPL-0 gate takes a #GP instead of entering the handler. syscall_entry is
     * hand-written asm (kernel/arch/x86_64/cpu/ring3_switch.asm) because it
     * builds a trap frame and then either iretqs back to ring 3 or longjmps
     * into ring3_enter's caller, neither of which the compiler interrupt
     * attribute can express. The gate's selector is the kernel CS, so the
     * handler runs at CPL 0. Only usermode_selftest() ever triggers it in F-D,
     * and only while other interrupts are masked.
     */
    set_gate(SYSCALL_VECTOR, (void *)syscall_entry, current_cs, IDT_GATE_INTERRUPT_64_DPL3);

    // V0.7: Spurious interrupt handler
    extern void spurious_isr(struct interrupt_frame *);
    set_gate(0xFF, (void *)spurious_isr, current_cs, IDT_GATE_INTERRUPT_64);
    serial_write("[idt] Spurious interrupt vector 0xFF registered.\n");

    /* Vectors 33-254 stay zeroed EXCEPT 0x80 (the syscall gate, set just
     * above) — idt[] is static, zero-initialized by default, so an interrupt
     * on any still-zero vector raises #GP against the IDT itself. v0.4 never
     * unmasks any hardware IRQ besides the timer (pic.c), and the only
     * software interrupt issued is the deliberate `int 0x80` from ring 3, so
     * no other vector should ever legitimately fire. */

    idt_load();

    serial_write("[idt] interrupt table loaded (32 exception vectors + timer IRQ)\n");
}

/*
 * v0.8 SMP: `lidt` only. IDTR is per-CPU register state, but the table itself
 * is a single shared read-only-at-runtime array, so an AP must point its own
 * IDTR at it — and must NOT re-run idt_init(), which would rewrite all 256
 * live gate descriptors underneath the BSP while the BSP is taking interrupts
 * through them. (The rewrite happens to be byte-identical today, so this is a
 * latent hazard rather than an observed fault; a CPU tearing through gates
 * another CPU is dispatching from is not something to leave standing.)
 */
void idt_load(void)
{
    struct idtr desc;
    desc.limit = (uint16_t)(sizeof(idt) - 1);
    desc.base  = (uint64_t)(uintptr_t)&idt[0];

    __asm__ volatile ("lidt %0" : : "m"(desc));
}

/*
 * v0.5 G-B: driver-facing IRQ-gate install path. See idt.h. A hardware IRQ n
 * lives at PIC-remapped vector 0x20 + n (the same mapping idt_init() uses for
 * the timer: IRQ0 -> vector 32/0x20). Installed at the runtime kernel CS via
 * the same arch_read_current_cs() idt_init() uses (never a hardcoded selector —
 * see preempt.h) behind a DPL-0 interrupt gate. This is a generic mechanism
 * only: no device knowledge lives here (rule 6). The caller (a driver) supplies
 * its own __attribute__((interrupt)) handler and is responsible for the ordering
 * in pic.h's safety rule — install the gate first, unmask the PIC line second,
 * both with interrupts globally masked so no IRQ can hit a half-written gate.
 */
void idt_install_irq_handler(uint8_t irq, void *handler)
{
    set_gate(0x20 + irq, handler, arch_read_current_cs(), IDT_GATE_INTERRUPT_64);
}
