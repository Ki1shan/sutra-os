/*
 * kernel/arch/x86_64/linker.ld
 *
 * v0.1 memory layout, updated for the framebuffer-console repair:
 *   - Adds a .limine_requests output section (base revision tag +
 *     framebuffer request now live in a named section instead of just
 *     floating in .data — see kernel_main.c comment: not protocol-
 *     required, done for developer discoverability).
 *   - Adds explicit PHDRS to split text/rodata/data into separate
 *     PT_LOAD segments with correct permissions (RX / R / RW), fixing
 *     the "LOAD segment with RWX permissions" linker warning from a
 *     single combined default segment. This is a permissions-only
 *     change — it does not move where anything is loaded or alter
 *     addresses, so it carries very low risk to the already-working
 *     boot path (handoff doc explicitly allows this fix "if it can be
 *     fixed cleanly without destabilizing the v0.1 boot path").
 *   - Still no relocation machinery: not a PIE kernel.
 */

OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)

ENTRY(_start)

KERNEL_VMA = 0xffffffff80000000;

PHDRS
{
    text   PT_LOAD FLAGS(5); /* R + X */
    rodata PT_LOAD FLAGS(4); /* R only */
    data   PT_LOAD FLAGS(6); /* R + W */
}

SECTIONS
{
    . = KERNEL_VMA;

    .text : ALIGN(4K)
    {
        *(.text .text.*)
    } :text

    .rodata : ALIGN(4K)
    {
        *(.rodata .rodata.*)
    } :rodata

    /*
     * .limine_requests is writable: the bootloader writes back into
     * both the base revision tag (3rd word -> 0 on success, see
     * ADR-0006) and framebuffer_request.response (the pointer Limine
     * fills in). It must live in the RW segment, not rodata.
     */
    .data : ALIGN(4K)
    {
        *(.limine_requests)
        *(.data .data.*)
    } :data

    .bss : ALIGN(4K)
    {
        *(COMMON)
        *(.bss .bss.*)
    } :data

    /DISCARD/ :
    {
        *(.comment)
        *(.note .note.*)
        *(.eh_frame)
    }
}
