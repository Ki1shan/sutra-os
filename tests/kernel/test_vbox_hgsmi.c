/*
 * tests/kernel/test_vbox_hgsmi.c — host unit tests for the pure HGSMI/VBVA wire
 * format in vbox_hgsmi.h. The packed struct sizes and the one-at-a-time checksum
 * are what the VirtualBox host parses byte-for-byte, so a layout or arithmetic
 * drift here is a silently-rejected command in the VM. All hardware-independent;
 * the real VRAM/port-I/O mechanism in vbox_hgsmi.c is proven only in VirtualBox.
 *   cc -std=c11 -Wall -Wextra -Ikernel/drivers -o /tmp/test_vbox_hgsmi \
 *       tests/kernel/test_vbox_hgsmi.c && /tmp/test_vbox_hgsmi
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "../../kernel/drivers/vbox_hgsmi.h"

static int tests_run = 0;
static int tests_failed = 0;

#define CHECK(cond, msg) do { \
    tests_run++; \
    if (!(cond)) { tests_failed++; printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    else { printf("PASS: %s\n", msg); } \
} while (0)

static void test_struct_layout(void)
{
    printf("\n-- packed wire struct sizes (host must parse these exactly) --\n");
    CHECK(sizeof(struct hgsmi_buffer_header) == 16, "buffer header is 16 bytes");
    CHECK(sizeof(struct hgsmi_buffer_tail) == 8, "buffer tail is 8 bytes");
    CHECK(sizeof(struct vbva_mouse_pointer_shape) == 24, "pointer-shape head is 24 bytes (before data[])");
    CHECK(sizeof(struct vbva_cursor_position) == 12, "cursor position is 12 bytes");
    CHECK(sizeof(struct vbva_report_input_mapping) == 16, "input mapping is 16 bytes");
    CHECK(sizeof(struct vbva_caps) == 8, "caps is 8 bytes");
}

/* Independent recompute of exactly the byte ranges the host hashes, to prove
 * hgsmi_checksum binds (offset || 16-byte header || 4-byte tail-reserved). */
static uint32_t ref_checksum(uint32_t off, const uint8_t *hdr16, const uint8_t *tail4)
{
    uint32_t h = 0;
    const uint8_t *o = (const uint8_t *)&off;
    for (int i = 0; i < 4; i++) { h += o[i]; h += h << 10; h ^= h >> 6; }
    for (int i = 0; i < 16; i++) { h += hdr16[i]; h += h << 10; h ^= h >> 6; }
    for (int i = 0; i < 4; i++) { h += tail4[i]; h += h << 10; h ^= h >> 6; }
    h += h << 3; h ^= h >> 11; h += h << 15;
    return h;
}

static void test_format_and_checksum(void)
{
    printf("\n-- hgsmi_format stamps header/tail + checksum over the right bytes --\n");

    uint8_t vram[512];
    memset(vram, 0xAB, sizeof vram);  /* poison so we see exactly what format writes */

    uint32_t off = 64u;
    uint32_t data_size = 8u;
    /* caller writes payload first */
    memset(vram + off + sizeof(struct hgsmi_buffer_header), 0x11, data_size);

    hgsmi_format(vram + off, off, HGSMI_CH_VBVA, VBVA_MOUSE_POINTER_SHAPE, data_size);

    struct hgsmi_buffer_header *h = (struct hgsmi_buffer_header *)(vram + off);
    CHECK(h->data_size == data_size, "header data_size set");
    CHECK(h->flags == HGSMI_BUFFER_HEADER_F_SEQ_SINGLE, "header flags = SEQ_SINGLE");
    CHECK(h->channel == HGSMI_CH_VBVA, "header channel = VBVA");
    CHECK(h->channel_info == VBVA_MOUSE_POINTER_SHAPE, "header channel_info = pointer shape");
    CHECK(h->reserved1 == 0 && h->reserved2 == 0, "header reserved dwords zeroed");

    struct hgsmi_buffer_tail *t =
        (struct hgsmi_buffer_tail *)(vram + off + sizeof(*h) + data_size);
    CHECK(t->reserved == 0, "tail reserved zeroed");

    uint32_t expect = ref_checksum(off, (const uint8_t *)h, (const uint8_t *)t);
    CHECK(t->checksum == expect, "checksum matches independent recompute over offset|header|tail4");

    /* Total footprint accounting. */
    CHECK(hgsmi_buffer_bytes(data_size) == 16u + data_size + 8u, "buffer_bytes = 16 + data + 8");
}

static void test_checksum_sensitivity(void)
{
    printf("\n-- checksum reacts to every bound input (no silent collisions) --\n");

    uint8_t vram[256];
    memset(vram, 0, sizeof vram);
    uint32_t off = 32u, ds = 4u;

    hgsmi_format(vram + off, off, HGSMI_CH_VBVA, VBVA_CURSOR_POSITION, ds);
    struct hgsmi_buffer_tail *t0 =
        (struct hgsmi_buffer_tail *)(vram + off + 16 + ds);
    uint32_t base = t0->checksum;

    /* Different channel_info -> different checksum (header byte changed). */
    hgsmi_format(vram + off, off, HGSMI_CH_VBVA, VBVA_MOUSE_POINTER_SHAPE, ds);
    CHECK(t0->checksum != base, "changing command id changes checksum");

    /* Different submit offset -> different checksum (offset is bound in). */
    uint8_t vram2[256];
    memset(vram2, 0, sizeof vram2);
    hgsmi_format(vram2 + off + 16u, off + 16u, HGSMI_CH_VBVA, VBVA_CURSOR_POSITION, ds);
    struct hgsmi_buffer_tail *t2 =
        (struct hgsmi_buffer_tail *)(vram2 + off + 16u + 16 + ds);
    hgsmi_format(vram2 + off, off, HGSMI_CH_VBVA, VBVA_CURSOR_POSITION, ds);
    /* recompute base-at-off on vram2 to compare same payload at two offsets */
    struct hgsmi_buffer_tail *t2b =
        (struct hgsmi_buffer_tail *)(vram2 + off + 16 + ds);
    CHECK(t2->checksum != t2b->checksum, "same payload at a different offset checksums differently");
}

int main(void)
{
    test_struct_layout();
    test_format_and_checksum();
    test_checksum_sensitivity();
    printf("\n=== %d/%d tests passed ===\n", tests_run - tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
