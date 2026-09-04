void _start(void) {
    __asm__ volatile (
        // sys_write(1, "CHILD RUNNING\n", 14)
        "mov $1, %%eax\n"
        "mov $1, %%edi\n"
        "lea msg(%%rip), %%rsi\n"
        "mov $14, %%edx\n"
        "int $0x80\n"
        
        // sys_exit(42)
        "mov $60, %%eax\n"
        "mov $42, %%edi\n"
        "int $0x80\n"
        
        "hang: jmp hang\n"
        "msg: .ascii \"CHILD RUNNING\\n\"\n"
        : : : "eax", "edi", "esi", "edx"
    );
}
