/*
 * tests/kernel/test_elf_bss.c
 *
 * v0.8 desktop. Proves elf_bss_split() — the pure boundary arithmetic that lets
 * elf_load() demand-page a PT_LOAD segment's zero-fill BSS tail instead of
 * eagerly committing a physical frame per page. This is what stops the AI
 * service's ~591MB .bss from OOM-ing the loader.
 *
 * The security/behavioral contract this locks in:
 *  - Every page holding file bytes (and the page straddling p_filesz) is in the
 *    eager-commit prefix [.., commit_end) — never demand-paged, so file data is
 *    always present and correct.
 *  - Only a WRITABLE segment's pure-BSS tail is demand-paged. A read-only
 *    segment commits everything (a fault there can't be write-serviced).
 *  - The commit prefix and the demand window exactly tile the segment with no
 *    gap and no overlap: commit_end == demand_lo, demand_hi == end_page.
 *  - No demand window (demand_lo==demand_hi==0) => commit everything to end_page.
 *
 * Build/run (Makefile `test` target):
 *   gcc -Wall -Wextra -Ikernel/include -o build/test_elf_bss tests/kernel/test_elf_bss.c
 */
#include <stdio.h>
#include <stdint.h>

/* elf_bss_split lives in elf.h, which pulls in process.h. Both are freestanding
 * (stdint only), so include the real header — one source of truth with elf.c. */
#include "../../kernel/proc/elf.h"

static int tests_run = 0;
static int tests_failed = 0;
#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { tests_failed++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

#define PAGE 4096ULL

int main(void) {
    uint64_t commit_end, dlo, dhi;

    /* 1. Writable segment, filesz < memsz, page-aligned vaddr. filesz spans one
     * full page; the BSS tail is the rest and must be demand-paged. */
    elf_bss_split(0x400000, PAGE, 4 * PAGE, 1, &commit_end, &dlo, &dhi);
    CHECK(commit_end == 0x400000 + PAGE, "W: commit_end at end of file page");
    CHECK(dlo == 0x400000 + PAGE, "W: demand starts right after file pages");
    CHECK(dhi == 0x400000 + 4 * PAGE, "W: demand ends at segment end");
    CHECK(dlo == commit_end, "W: prefix and demand window tile with no gap");

    /* 2. filesz ends mid-page: the straddling page holds file bytes, so it MUST
     * be committed. Demand window starts at the NEXT page boundary. */
    elf_bss_split(0x400000, PAGE + 100, 4 * PAGE, 1, &commit_end, &dlo, &dhi);
    CHECK(commit_end == 0x400000 + 2 * PAGE, "W: straddling file page is committed");
    CHECK(dlo == 0x400000 + 2 * PAGE, "W: demand starts after straddling page");
    CHECK(dhi == 0x400000 + 4 * PAGE, "W: demand still ends at segment end");

    /* 3. Read-only segment: never demand-paged even with a BSS tail. */
    elf_bss_split(0x400000, PAGE, 4 * PAGE, 0, &commit_end, &dlo, &dhi);
    CHECK(commit_end == 0x400000 + 4 * PAGE, "RO: commits the whole segment");
    CHECK(dlo == 0 && dhi == 0, "RO: no demand window");

    /* 4. No BSS at all (filesz == memsz): nothing to demand-page. */
    elf_bss_split(0x400000, 3 * PAGE, 3 * PAGE, 1, &commit_end, &dlo, &dhi);
    CHECK(commit_end == 0x400000 + 3 * PAGE, "no-BSS: commit whole segment");
    CHECK(dlo == 0 && dhi == 0, "no-BSS: no demand window");

    /* 5. filesz == 0 (pure .bss segment, page-aligned vaddr): the entire segment
     * is demand-paged, nothing committed. This is the AI-service shape. */
    elf_bss_split(0x10000000, 0, 600ULL * 1024 * 1024, 1, &commit_end, &dlo, &dhi);
    CHECK(commit_end == 0x10000000, "pure-BSS: commit prefix is empty");
    CHECK(dlo == 0x10000000, "pure-BSS: demand covers from segment start");
    CHECK(dhi == 0x10000000 + ((600ULL * 1024 * 1024 + 0xFFF) & ~0xFFFULL),
          "pure-BSS: demand covers the whole ~600MB, page-aligned up");

    /* 6. Tiny writable segment fully inside one page (filesz==memsz<PAGE): the
     * single page holds file data, no demand window. */
    elf_bss_split(0x400000, 200, 200, 1, &commit_end, &dlo, &dhi);
    CHECK(commit_end == 0x400000 + PAGE, "tiny: rounds up to one committed page");
    CHECK(dlo == 0 && dhi == 0, "tiny: no demand window");

    /* 7. Sub-page file, sub-page-more BSS but still within ONE page after
     * rounding: filesz=100, memsz=200 both land in page 0 => no pure-BSS page. */
    elf_bss_split(0x400000, 100, 200, 1, &commit_end, &dlo, &dhi);
    CHECK(commit_end == 0x400000 + PAGE, "sub-page BSS: stays in the file page");
    CHECK(dlo == 0 && dhi == 0, "sub-page BSS: no demand window");

    printf("\n%d tests, %d failed\n", tests_run, tests_failed);
    return tests_failed ? 1 : 0;
}
