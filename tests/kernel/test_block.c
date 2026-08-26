/*
 * tests/kernel/test_block.c — v0.5 G-D block-layer pure-logic host tests.
 *
 * The block layer (kernel/fs/block.h) is the seam between a storage driver and a
 * filesystem. Its range-validation + dispatch logic is pure, so it is tested
 * here on the host against a RAM-backed mock block_device — NO real driver, NO
 * hardware (rule 3). The privileged transfer behind ->read/->write is a real
 * driver's job and is proven only in QEMU. This suite proves the seam rejects
 * out-of-range / zero-length / no-driver requests BEFORE they reach a driver,
 * and otherwise dispatches faithfully.
 */
#include "../../kernel/fs/block.h"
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

/* ---- a RAM-backed mock block device: 8 sectors of 512 bytes ---- */
#define MOCK_SECTORS 8u
static uint8_t mock_store[MOCK_SECTORS * 512u];
static int     mock_read_calls;
static int     mock_write_calls;
static uint32_t mock_last_lba;
static uint32_t mock_last_count;

static int mock_read(struct block_device *dev, uint32_t lba, uint32_t count, void *buf)
{
    (void)dev;
    mock_read_calls++;
    mock_last_lba = lba;
    mock_last_count = count;
    memcpy(buf, &mock_store[lba * 512u], count * 512u);
    return 0;
}
static int mock_write(struct block_device *dev, uint32_t lba, uint32_t count, const void *buf)
{
    (void)dev;
    mock_write_calls++;
    mock_last_lba = lba;
    mock_last_count = count;
    memcpy(&mock_store[lba * 512u], buf, count * 512u);
    return 0;
}
/* A driver whose read/write always fail, to prove errors propagate. */
static int failing_rw(struct block_device *dev, uint32_t lba, uint32_t count, void *buf)
{
    (void)dev; (void)lba; (void)count; (void)buf;
    return -1;
}

static void reset_mock(void)
{
    memset(mock_store, 0, sizeof(mock_store));
    mock_read_calls = mock_write_calls = 0;
    mock_last_lba = mock_last_count = 0xFFFFFFFFu;
}

int main(void)
{
    struct block_device dev = {
        .read = mock_read, .write = mock_write,
        .sector_size = 512, .total_sectors = MOCK_SECTORS,
        .name = "mock", .drvdata = NULL,
    };

    /* ---- block_range_valid: the pure predicate ---- */
    CHECK(block_range_valid(&dev, 0, 1) == 1,             "lba 0 count 1 -> valid");
    CHECK(block_range_valid(&dev, 7, 1) == 1,             "last sector -> valid");
    CHECK(block_range_valid(&dev, 0, MOCK_SECTORS) == 1,  "whole device in one go -> valid");
    CHECK(block_range_valid(&dev, 8, 1) == 0,             "lba == total_sectors -> invalid");
    CHECK(block_range_valid(&dev, 7, 2) == 0,             "transfer spanning past the end -> invalid");
    CHECK(block_range_valid(&dev, 0, 0) == 0,             "zero count -> invalid");
    CHECK(block_range_valid(&dev, 0, MOCK_SECTORS + 1) == 0, "count one past capacity -> invalid");
    CHECK(block_range_valid(NULL, 0, 1) == 0,             "NULL device -> invalid");
    /* Overflow guard: lba+count must not wrap uint32. */
    CHECK(block_range_valid(&dev, 0xFFFFFFFFu, 2) == 0,   "lba+count overflow -> invalid (no wrap)");

    /* ---- block_read: valid request dispatches and copies ---- */
    reset_mock();
    for (unsigned s = 0; s < MOCK_SECTORS; s++) {
        memset(&mock_store[s * 512u], (int)(0x10 + s), 512);
    }
    {
        uint8_t buf[512];
        memset(buf, 0, sizeof(buf));
        int rc = block_read(&dev, 3, 1, buf);
        CHECK(rc == 0,                          "block_read of a valid sector returns 0");
        CHECK(mock_read_calls == 1,             "driver ->read called exactly once");
        CHECK(mock_last_lba == 3 && mock_last_count == 1, "driver received the exact lba/count");
        CHECK(buf[0] == 0x13 && buf[511] == 0x13, "bytes from the right sector were copied through");
    }

    /* ---- block_read: multi-sector dispatch passes count through verbatim ---- */
    reset_mock();
    {
        uint8_t buf[512 * 4];
        int rc = block_read(&dev, 2, 4, buf);
        CHECK(rc == 0,                          "multi-sector read returns 0");
        CHECK(mock_last_lba == 2 && mock_last_count == 4, "multi-sector count passed through unmodified");
    }

    /* ---- block_read: out-of-range never reaches the driver ---- */
    reset_mock();
    {
        uint8_t buf[512];
        int rc = block_read(&dev, 8, 1, buf);
        CHECK(rc == -1,                 "out-of-range read returns -1");
        CHECK(mock_read_calls == 0,     "out-of-range read did NOT call the driver (caught at the seam)");
    }
    reset_mock();
    {
        uint8_t buf[512];
        int rc = block_read(&dev, 7, 2, buf);
        CHECK(rc == -1,                 "spanning-past-end read returns -1");
        CHECK(mock_read_calls == 0,     "spanning read did NOT reach the driver");
    }

    /* ---- block_write: symmetric behavior ---- */
    reset_mock();
    {
        uint8_t buf[512];
        memset(buf, 0xAB, sizeof(buf));
        int rc = block_write(&dev, 5, 1, buf);
        CHECK(rc == 0,                          "valid write returns 0");
        CHECK(mock_write_calls == 1,            "driver ->write called once");
        CHECK(mock_store[5 * 512] == 0xAB && mock_store[5 * 512 + 511] == 0xAB,
              "written bytes landed in the right sector");
        int rc2 = block_write(&dev, 8, 1, buf);
        CHECK(rc2 == -1 && mock_write_calls == 1, "out-of-range write returns -1 and did not reach the driver");
    }

    /* ---- driver error propagates through the seam ---- */
    {
        struct block_device bad = {
            .read = failing_rw, .write = (int (*)(struct block_device *, uint32_t, uint32_t, const void *))failing_rw,
            .sector_size = 512, .total_sectors = MOCK_SECTORS, .name = "bad", .drvdata = NULL,
        };
        uint8_t buf[512];
        CHECK(block_read(&bad, 0, 1, buf) == -1,  "driver read error propagates as -1");
        CHECK(block_write(&bad, 0, 1, buf) == -1, "driver write error propagates as -1");
    }

    /* ---- missing driver function pointer is rejected, not a NULL deref ---- */
    {
        struct block_device nofn = {
            .read = NULL, .write = NULL,
            .sector_size = 512, .total_sectors = MOCK_SECTORS, .name = "nofn", .drvdata = NULL,
        };
        uint8_t buf[512];
        CHECK(block_read(&nofn, 0, 1, buf) == -1,  "NULL ->read is rejected (no crash)");
        CHECK(block_write(&nofn, 0, 1, buf) == -1, "NULL ->write is rejected (no crash)");
    }

    if (tests_failed == 0) {
        printf("test_block: %d/%d checks passed\n", tests_run, tests_run);
        return 0;
    }
    printf("test_block: %d/%d checks FAILED\n", tests_failed, tests_run);
    return 1;
}
