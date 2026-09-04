#ifndef BUDDY_MSR_H
#define BUDDY_MSR_H

#include <stdint.h>

#define MSR_APIC_BASE       0x1B
#define MSR_EFER            0xC0000080
#define MSR_STAR            0xC0000081
#define MSR_LSTAR           0xC0000082
#define MSR_FMASK           0xC0000084
#define MSR_FS_BASE         0xC0000100
#define MSR_GS_BASE         0xC0000101
#define MSR_KERNEL_GS_BASE  0xC0000102

static inline void wrmsr(uint32_t msr, uint64_t value) {
#ifndef HOST_TEST
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)));
#else
    (void)msr; (void)value;
#endif
}

static inline uint64_t rdmsr(uint32_t msr) {
#ifndef HOST_TEST
    uint32_t low, high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
#else
    (void)msr;
    return 0;
#endif
}

#endif
