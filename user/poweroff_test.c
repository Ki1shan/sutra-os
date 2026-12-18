/*
 * user/poweroff_test.c — Phase 1 ACPI-shutdown verification payload.
 *
 * Used as INIT.ELF by tests/integration/acpi_poweroff_test.py. Freestanding,
 * standalone, same shape as child.c:
 *
 *   1. sys_write a marker so the test knows ring 3 is alive.
 *   2. SYS_POWEROFF (40) — kernel routes to acpi_shutdown(), which must parse
 *      \_S5_ from the DSDT and write SLP_TYP|SLP_EN to PM1a. If it works, the
 *      VM powers off and QEMU exits on its own.
 *   3. If we are still running, print a failure marker and hang — the test
 *      treats "still alive after N seconds" as the failure it is.
 */
void _start(void) {
    __asm__ volatile (
        // sys_write(1, "POWEROFF REQUESTED\n", 19)
        "mov $1, %%eax\n"
        "mov $1, %%edi\n"
        "lea msg(%%rip), %%rsi\n"
        "mov $19, %%edx\n"
        "int $0x80\n"

        // SYS_POWEROFF (40)
        "mov $40, %%eax\n"
        "int $0x80\n"

        // Still here: shutdown failed. Say so, then hang.
        "mov $1, %%eax\n"
        "mov $1, %%edi\n"
        "lea fail(%%rip), %%rsi\n"
        "mov $36, %%edx\n"
        "int $0x80\n"

        "hang: jmp hang\n"
        "msg: .ascii \"POWEROFF REQUESTED\\n\"\n"
        "fail: .ascii \"POWEROFF RETURNED - SHUTDOWN FAILED\\n\"\n"
        : : : "eax", "edi", "esi", "edx"
    );
}
