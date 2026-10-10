/*
 * tests/kernel/test_vbox_vmmdev.c — host unit test for the pure VMMDev wire
 * format (vbox_vmmdev.h). No hardware: just struct layout + the fill helper,
 * the parts that must be byte-exact for the host to accept the request.
 *
 *   cc -std=c11 -Wall -Wextra -Ikernel/drivers \
 *      -o /tmp/test_vbox_vmmdev tests/kernel/test_vbox_vmmdev.c && /tmp/test_vbox_vmmdev
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vbox_vmmdev.h"

static int pass;
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s (line %d)\n", #c, __LINE__); } else { pass++; } } while (0)

int main(void)
{
    /* 1-6: exact sizes and field offsets the host reads. */
    CHECK(sizeof(struct vmmdev_request_header) == 24);
    CHECK(sizeof(struct vmmdev_mouse_status) == 36);
    CHECK(offsetof(struct vmmdev_request_header, size) == 0);
    CHECK(offsetof(struct vmmdev_request_header, request_type) == 8);
    CHECK(offsetof(struct vmmdev_request_header, rc) == 12);
    CHECK(offsetof(struct vmmdev_request_header, requestor) == 20);
    CHECK(offsetof(struct vmmdev_mouse_status, mouse_features) == 24);
    CHECK(offsetof(struct vmmdev_mouse_status, pointer_pos_x) == 28);
    CHECK(offsetof(struct vmmdev_mouse_status, pointer_pos_y) == 32);

    /* 10-19: the SET request the driver sends is filled byte-exact. */
    struct vmmdev_mouse_status m;
    memset(&m, 0xAB, sizeof(m)); /* poison: helper must overwrite every field */
    vmmdev_init_mouse_status(&m, VMMDEVREQ_SET_MOUSE_STATUS,
                             VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE | VMMDEV_MOUSE_NEW_PROTOCOL);
    CHECK(m.header.size == 36);
    CHECK(m.header.version == 0x10001u);
    CHECK(m.header.request_type == 2u);           /* SET_MOUSE_STATUS */
    CHECK(m.header.rc == 0);
    CHECK(m.header.reserved1 == 0);
    CHECK(m.header.requestor == 0xFFFFFFFFu);     /* VMMDEV_REQUESTOR_LEGACY */
    CHECK(m.mouse_features == 0x11u);             /* CAN_ABSOLUTE(1) | NEW_PROTOCOL(0x10) */
    CHECK(m.pointer_pos_x == 0);
    CHECK(m.pointer_pos_y == 0);

    /* 20-21: GET request carries the right type and no stale features. */
    vmmdev_init_mouse_status(&m, VMMDEVREQ_GET_MOUSE_STATUS, 0);
    CHECK(m.header.request_type == 1u);           /* GET_MOUSE_STATUS */
    CHECK(m.mouse_features == 0u);

    /* 22: constant sanity — the handshake bit the whole feature depends on. */
    CHECK(VMMDEV_MOUSE_GUEST_CAN_ABSOLUTE == 1u);

    /* 23-30: ReportGuestInfo — the request that unlocks the host dispatcher.
     * Must be byte-exact or the host stays locked and every later request -37s. */
    CHECK(sizeof(struct vmmdev_guest_info) == 32);
    CHECK(offsetof(struct vmmdev_guest_info, interface_version) == 24);
    CHECK(offsetof(struct vmmdev_guest_info, os_type) == 28);
    struct vmmdev_guest_info g;
    memset(&g, 0xAB, sizeof(g));
    vmmdev_init_guest_info(&g);
    CHECK(g.header.size == 32);
    CHECK(g.header.request_type == 50u);          /* REPORT_GUEST_INFO */
    CHECK(g.header.requestor == 0xFFFFFFFFu);
    CHECK(g.interface_version == 0x00010004u);    /* == VMMDEV_VERSION, host IS_OK */
    CHECK(g.os_type == 0x53100u);                 /* LINUX26(0x53000) | X64(0x100) */

    /* 31-40: GetDisplayChangeRequest2 — the host's wanted window size, what makes
     * the desktop auto-fit instead of scrolling. Byte-exact vs VBox VMMDev.h. */
    CHECK(sizeof(struct vmmdev_display_change_request2) == 44);
    CHECK(offsetof(struct vmmdev_display_change_request2, xres) == 24);
    CHECK(offsetof(struct vmmdev_display_change_request2, yres) == 28);
    CHECK(offsetof(struct vmmdev_display_change_request2, bpp) == 32);
    CHECK(offsetof(struct vmmdev_display_change_request2, event_ack) == 36);
    CHECK(offsetof(struct vmmdev_display_change_request2, display) == 40);
    struct vmmdev_display_change_request2 d;
    memset(&d, 0xAB, sizeof(d));
    vmmdev_init_display_change(&d, VMMDEV_EVENT_DISPLAY_CHANGE_REQUEST);
    CHECK(d.header.size == 44);
    CHECK(d.header.request_type == 54u);          /* GET_DISPLAY_CHANGE_REQUEST2 */
    CHECK(d.event_ack == 4u);                     /* BIT(2): latch pending request */
    CHECK(d.xres == 0 && d.yres == 0 && d.bpp == 0 && d.display == 0);

    printf("%d/39 checks passed\n", pass);
    return pass == 39 ? 0 : 1;
}
