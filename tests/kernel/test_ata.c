/*
 * tests/kernel/test_ata.c — v0.5 G-C pure-logic host tests.
 *
 * Exercises the hardware-INDEPENDENT half of the ATA PIO driver — IDENTIFY-word
 * parsing (model string byte-swap + trim, total-sector dword), the LBA/request
 * validator, and the drive/head byte composition — on the host, with NO port
 * I/O. Like test_devices.c, this suite links NO kernel .c: everything under test
 * is a `static inline` in ata.h, so there is nothing to stub or fake (rule 3 — a
 * real test of real logic). The privileged mechanism (status polling, the 16-bit
 * PIO transfer in ata.c) is proven only in real QEMU by ata_selftest() +
 * tests/integration/ata_pio_test.py, never here.
 */

#include "../../kernel/drivers/ata.h"
#include <stdio.h>
#include <string.h>

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do {                         \
    tests_run++;                                      \
    if (!(cond)) {                                    \
        tests_failed++;                               \
        printf("FAIL: %s\n", msg);                    \
    }                                                 \
} while (0)

/* Encode an ASCII model string into IDENTIFY words 27..46 the way a real drive
 * does: 40 chars, space-padded, byte-SWAPPED within each word (char 2w in the
 * high byte, char 2w+1 in the low byte). Mirrors what ata_identify_model undoes. */
static void set_model(uint16_t *id, const char *s)
{
    char buf[40];
    for (int i = 0; i < 40; i++) {
        buf[i] = ' ';
    }
    for (int i = 0; i < 40 && s[i]; i++) {
        buf[i] = s[i];
    }
    for (int w = 0; w < 20; w++) {
        id[27 + w] = (uint16_t)(((uint16_t)(unsigned char)buf[2 * w] << 8) |
                                 (uint16_t)(unsigned char)buf[2 * w + 1]);
    }
}

int main(void)
{
    /* --- IDENTIFY model string: byte-swap + trailing-space trim --- */
    {
        uint16_t id[256] = {0};
        char model[41];

        set_model(id, "QEMU HARDDISK");
        ata_identify_model(id, model);
        CHECK(strcmp(model, "QEMU HARDDISK") == 0, "model extracted, embedded space kept, trailing trimmed");

        set_model(id, "VBOX HARDDISK");
        ata_identify_model(id, model);
        CHECK(strcmp(model, "VBOX HARDDISK") == 0, "a different model round-trips");

        /* Exactly 40 chars: nothing to trim, must not overrun. */
        set_model(id, "0123456789ABCDEFGHIJ0123456789abcdefghij");
        ata_identify_model(id, model);
        CHECK(strcmp(model, "0123456789ABCDEFGHIJ0123456789abcdefghij") == 0, "full 40-char model, no trim");
        CHECK(model[40] == '\0', "model always NUL-terminated at 40");

        /* All-spaces model trims to empty. */
        set_model(id, "");
        ata_identify_model(id, model);
        CHECK(model[0] == '\0', "all-space model trims to empty string");

        /* Single char, heavily padded. */
        set_model(id, "X");
        ata_identify_model(id, model);
        CHECK(strcmp(model, "X") == 0, "single-char model trims 39 trailing spaces");
    }

    /* --- IDENTIFY total sectors: little-endian dword from words 60/61 --- */
    {
        uint16_t id[256] = {0};

        id[60] = 0x0000; id[61] = 0x0001;
        CHECK(ata_identify_total_sectors_28(id) == 0x00010000u, "words 60/61 -> 0x00010000 (65536 sectors)");

        id[60] = 0x1234; id[61] = 0x0000;
        CHECK(ata_identify_total_sectors_28(id) == 0x00001234u, "low word only");

        id[60] = 0xFFFF; id[61] = 0x0FFF;
        CHECK(ata_identify_total_sectors_28(id) == 0x0FFFFFFFu, "max 28-bit sector count");

        id[60] = 0xCDEF; id[61] = 0x00AB;
        CHECK(ata_identify_total_sectors_28(id) == 0x00ABCDEFu, "word 61 is the high half");
    }

    /* --- LBA/request validation (count is the RESOLVED 1..256 count) --- */
    CHECK(ata_lba28_valid(0, 1, 100) == 1,   "lba 0, count 1, total 100 -> valid");
    CHECK(ata_lba28_valid(99, 1, 100) == 1,  "last sector -> valid");
    CHECK(ata_lba28_valid(100, 1, 100) == 0, "one sector past end -> invalid");
    CHECK(ata_lba28_valid(99, 2, 100) == 0,  "transfer spanning past end -> invalid");
    CHECK(ata_lba28_valid(0, 0, 100) == 0,   "zero count -> invalid (0 means 256 at the register; resolved before here)");
    CHECK(ata_lba28_valid(0, 256, 100000) == 1, "max 256-sector count -> valid");
    CHECK(ata_lba28_valid(0, 257, 100000) == 0, "count > 256 -> invalid");
    CHECK(ata_lba28_valid(50, 1, 0) == 1,       "unknown total (0): format-only check passes");
    CHECK(ata_lba28_valid(1u << 28, 1, 0) == 0, "lba == 2^28 -> invalid (outside 28-bit space)");
    CHECK(ata_lba28_valid((1u << 28) - 1, 1, 0) == 1, "max 28-bit lba, count 1 -> valid");
    CHECK(ata_lba28_valid((1u << 28) - 1, 2, 0) == 0, "transfer wrapping 2^28 -> invalid");
    CHECK(ata_lba28_valid((1u << 28) - 256, 256, 0) == 1, "256-sector transfer ending exactly at 2^28 -> valid");

    /* --- drive/head byte for 28-bit LBA --- */
    CHECK(ata_drivehead_lba28(0, 0) == 0xE0, "master, lba 0 -> 0xE0 (LBA + obsolete 1s)");
    CHECK(ata_drivehead_lba28(1, 0) == 0xF0, "slave -> bit 4 set -> 0xF0");
    CHECK(ata_drivehead_lba28(0, 0x0A000000u) == 0xEA, "lba bits 24-27 = 0xA -> low nibble 0xA");
    CHECK(ata_drivehead_lba28(0, 0x0F000000u) == 0xEF, "lba bits 24-27 = 0xF -> low nibble 0xF");
    CHECK(ata_drivehead_lba28(0, 0xFF000000u) == 0xEF, "only bits 24-27 of lba used (0xFF -> 0xF)");
    CHECK(ata_drivehead_lba28(1, 0x03000000u) == 0xF3, "slave + lba nibble 3 -> 0xF3");

    if (tests_failed == 0) {
        printf("test_ata: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_ata: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
