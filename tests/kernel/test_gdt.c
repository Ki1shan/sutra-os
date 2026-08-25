/*
 * tests/kernel/test_gdt.c
 *
 * Host test for v0.4 F-A GDT/TSS descriptor ENCODING (gdt.h). These are
 * pure arithmetic functions, so they run identically on the host and in
 * the kernel — exactly what makes them worth testing here. The hardware
 * side (lgdt / segment reload / ltr in gdt.c + gdt_flush.asm) is NOT
 * testable on the host and is proven only by a real QEMU boot; this suite
 * deliberately does not pretend otherwise.
 *
 * What is checked:
 *   1. The four segment descriptors equal the canonical, independently
 *      known 64-bit flat descriptor values (0x00AF9A.., 0x00CF92.., ...).
 *   2. Individual fields land in the exact bit positions the CPU reads
 *      (access byte, DPL, L bit, granularity), so a wrong shift can't hide
 *      behind a coincidentally-correct whole word.
 *   3. The 16-byte TSS system descriptor round-trips: base and limit
 *      reconstruct from the encoded fields, and the type/access byte is
 *      0x89 (available 64-bit TSS).
 */

#include <stdio.h>
#include <stdint.h>

#include "../../kernel/arch/x86_64/cpu/gdt.h"

static int failures = 0;
static int checks   = 0;

#define CHECK(cond, msg)                                                   \
    do {                                                                   \
        checks++;                                                          \
        if (cond) {                                                        \
            printf("  ok   %s\n", (msg));                                  \
        } else {                                                           \
            printf("  FAIL %s\n", (msg));                                  \
            failures++;                                                    \
        }                                                                  \
    } while (0)

int main(void)
{
    printf("test_gdt: GDT/TSS descriptor encoding\n");

    /* --- 1. canonical whole-descriptor values ------------------------- */
    /* base=0, limit=0xFFFFF (4 GiB with G=1). These constants are the
     * textbook flat long-mode descriptors; if an encoder shift is wrong,
     * the whole word won't match. */
    uint64_t kcode = gdt_encode_descriptor(0, 0xFFFFF, 0x9A, 0xA);
    uint64_t kdata = gdt_encode_descriptor(0, 0xFFFFF, 0x92, 0xC);
    uint64_t ucode = gdt_encode_descriptor(0, 0xFFFFF, 0xFA, 0xA);
    uint64_t udata = gdt_encode_descriptor(0, 0xFFFFF, 0xF2, 0xC);

    CHECK(kcode == 0x00AF9A000000FFFFULL, "kernel code == canonical 0x00AF9A000000FFFF");
    CHECK(kdata == 0x00CF92000000FFFFULL, "kernel data == canonical 0x00CF92000000FFFF");
    CHECK(ucode == 0x00AFFA000000FFFFULL, "user   code == canonical 0x00AFFA000000FFFF");
    CHECK(udata == 0x00CFF2000000FFFFULL, "user   data == canonical 0x00CFF2000000FFFF");
    CHECK(gdt_encode_descriptor(0, 0, 0, 0) == 0ULL, "null descriptor encodes to 0");

    /* --- 2. field placement (the CPU reads these exact bit ranges) ---- */
    CHECK(((kcode >> 40) & 0xFF) == 0x9A, "kcode access byte at bits 47:40");
    CHECK(((kcode >> 48) & 0x0F) == 0x0F, "kcode limit[19:16] nibble at bits 51:48");
    CHECK(((kcode >> 52) & 0x0F) == 0x0A, "kcode flags nibble at bits 55:52");
    CHECK(((kcode >> 53) & 0x01) == 1,    "kcode L bit (64-bit) set");
    CHECK(((kcode >> 54) & 0x01) == 0,    "kcode D/B bit clear when L set");
    CHECK(((kcode >> 55) & 0x01) == 1,    "kcode G bit set");

    /* DPL lives in access bits 6:5 → overall bits 46:45. */
    CHECK((((kcode >> 40) & 0xFF) >> 5 & 0x3) == 0, "kernel code DPL == 0");
    CHECK((((ucode >> 40) & 0xFF) >> 5 & 0x3) == 3, "user   code DPL == 3");
    CHECK((((udata >> 40) & 0xFF) >> 5 & 0x3) == 3, "user   data DPL == 3");

    /* --- 3. TSS system descriptor round-trip -------------------------- */
    struct gdt_tss_descriptor d;
    const uint64_t tss_base  = 0x1122334455667788ULL;
    const uint32_t tss_limit = 0x67; /* 103 == sizeof(64-bit TSS) - 1 */
    gdt_encode_tss_descriptor(&d, tss_base, tss_limit);

    /* Hand-computed reference (see gdt.h bit layout). */
    CHECK(d.low  == 0x5500896677880067ULL, "TSS descriptor low  == hand-computed");
    CHECK(d.high == 0x11223344ULL,          "TSS descriptor high == base[63:32]");

    CHECK(((d.low >> 40) & 0xFF) == 0x89, "TSS access byte == 0x89 (available 64-bit TSS)");
    CHECK(((d.low >> 52) & 0x0F) == 0x00, "TSS granularity nibble == 0 (byte-granular)");

    uint64_t base_rt =  ((d.low >> 16) & 0xFFFFULL)
                     | (((d.low >> 32) & 0xFFULL)  << 16)
                     | (((d.low >> 56) & 0xFFULL)  << 24)
                     |  ((d.high & 0xFFFFFFFFULL)   << 32);
    uint32_t limit_rt = (uint32_t)((d.low & 0xFFFFULL)
                     | (((d.low >> 48) & 0xFULL) << 16));

    CHECK(base_rt  == tss_base,  "TSS base reconstructs from descriptor fields");
    CHECK(limit_rt == tss_limit, "TSS limit reconstructs from descriptor fields");

    printf("test_gdt: %d checks, %d failure(s)\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
