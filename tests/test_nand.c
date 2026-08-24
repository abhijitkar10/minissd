/*
 * test_nand.c — does the flash model actually behave like flash?
 *
 * Every rule stated in nand.h gets at least one test that proves the rule is
 * enforced. If one of these ever fails, some layer above is about to be
 * built on a lie.
 */

#include "nand.h"
#include "test.h"

#include <stdlib.h>
#include <string.h>

/* A deliberately tiny chip: 8 blocks x 4 pages x 64 bytes = 2 KiB. Small
 * enough to fill completely inside a test, which is the whole point. */
#define T_BLOCKS   8u
#define T_PAGES    4u
#define T_PGSIZE  64u
#define T_ENDUR    5u   /* blocks die after 5 erases, so wear-out is testable */

/* Fill a buffer with a repeatable pattern derived from a seed, so we can
 * check that the exact bytes we wrote are the bytes we read back. */
static void pattern(uint8_t *buf, size_t len, uint8_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 31u + i * 7u);
}

static int is_all(const uint8_t *buf, size_t len, uint8_t v)
{
    for (size_t i = 0; i < len; i++)
        if (buf[i] != v) return 0;
    return 1;
}

int main(void)
{
    nand_dev dev;
    uint8_t  wbuf[T_PGSIZE], rbuf[T_PGSIZE];
    uint8_t  woob[NAND_OOB_SIZE], roob[NAND_OOB_SIZE];

    printf("MiniSSD phase 1 — NAND flash model\n");

    /* ------------------------------------------------------------------ */
    TEST_CASE("a fresh chip is erased and healthy");
    CHECK_STATUS(nand_init(&dev, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK(nand_total_pages(&dev) == (uint64_t)T_BLOCKS * T_PAGES);
    for (uint32_t b = 0; b < T_BLOCKS; b++) {
        CHECK(nand_is_bad(&dev, b) == 0);
        CHECK(nand_erase_count(&dev, b) == 0);
        CHECK(nand_next_page(&dev, b) == 0);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("reading a page nobody wrote is an error, not garbage");
    memset(rbuf, 0x11, sizeof rbuf);
    CHECK_STATUS(nand_read(&dev, 0, 0, rbuf, NULL), NAND_ERR_NOT_PROGRAMMED);
    CHECK(is_all(rbuf, sizeof rbuf, 0xFF));   /* erased flash reads as 0xFF */

    /* ------------------------------------------------------------------ */
    TEST_CASE("program then read gives back the same bytes and spare bytes");
    pattern(wbuf, sizeof wbuf, 3);
    pattern(woob, sizeof woob, 9);
    CHECK_STATUS(nand_program(&dev, 0, 0, wbuf, woob), NAND_OK);
    CHECK(nand_next_page(&dev, 0) == 1);
    memset(rbuf, 0, sizeof rbuf);
    memset(roob, 0, sizeof roob);
    CHECK_STATUS(nand_read(&dev, 0, 0, rbuf, roob), NAND_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    CHECK(memcmp(woob, roob, sizeof woob) == 0);

    /* ------------------------------------------------------------------ */
    TEST_CASE("rule 1: a page cannot be programmed twice");
    CHECK_STATUS(nand_program(&dev, 0, 0, wbuf, woob), NAND_ERR_NOT_ERASED);
    /* and the original data survived the rejected write */
    memset(rbuf, 0, sizeof rbuf);
    CHECK_STATUS(nand_read(&dev, 0, 0, rbuf, NULL), NAND_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);

    /* ------------------------------------------------------------------ */
    TEST_CASE("rule 3: pages inside a block must be written in order");
    CHECK_STATUS(nand_program(&dev, 0, 3, wbuf, NULL), NAND_ERR_OUT_OF_ORDER);
    CHECK(nand_next_page(&dev, 0) == 1);      /* rejected write changed nothing */
    CHECK_STATUS(nand_program(&dev, 0, 1, wbuf, NULL), NAND_OK);
    CHECK_STATUS(nand_program(&dev, 0, 2, wbuf, NULL), NAND_OK);
    CHECK_STATUS(nand_program(&dev, 0, 3, wbuf, NULL), NAND_OK);
    TEST_CASE("a full block rejects further writes");
    CHECK_STATUS(nand_program(&dev, 0, 4, wbuf, NULL), NAND_ERR_BOUNDS);

    /* ------------------------------------------------------------------ */
    TEST_CASE("rule 2: erase clears the whole block, not one page");
    CHECK_STATUS(nand_erase(&dev, 0), NAND_OK);
    CHECK(nand_erase_count(&dev, 0) == 1);
    CHECK(nand_next_page(&dev, 0) == 0);
    for (uint32_t p = 0; p < T_PAGES; p++)
        CHECK_STATUS(nand_read(&dev, 0, p, rbuf, NULL),
                     NAND_ERR_NOT_PROGRAMMED);
    /* after erasing, page 0 is writable again */
    pattern(wbuf, sizeof wbuf, 77);
    CHECK_STATUS(nand_program(&dev, 0, 0, wbuf, NULL), NAND_OK);
    CHECK_STATUS(nand_read(&dev, 0, 0, rbuf, NULL), NAND_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);

    /* ------------------------------------------------------------------ */
    TEST_CASE("blocks are independent of each other");
    pattern(wbuf, sizeof wbuf, 5);
    CHECK_STATUS(nand_program(&dev, 1, 0, wbuf, NULL), NAND_OK);
    CHECK_STATUS(nand_erase(&dev, 0), NAND_OK);
    CHECK_STATUS(nand_read(&dev, 1, 0, rbuf, NULL), NAND_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    CHECK(nand_erase_count(&dev, 1) == 0);

    /* ------------------------------------------------------------------ */
    TEST_CASE("out-of-range addresses are refused");
    CHECK_STATUS(nand_program(&dev, T_BLOCKS, 0, wbuf, NULL), NAND_ERR_BOUNDS);
    CHECK_STATUS(nand_read(&dev, 0, T_PAGES, rbuf, NULL), NAND_ERR_BOUNDS);
    CHECK_STATUS(nand_erase(&dev, T_BLOCKS + 99), NAND_ERR_BOUNDS);
    CHECK(nand_is_bad(&dev, T_BLOCKS) == 1);  /* a block that isn't there */

    /* ------------------------------------------------------------------ */
    TEST_CASE("a bad block refuses every operation");
    nand_mark_bad(&dev, 2);
    CHECK(nand_is_bad(&dev, 2) == 1);
    CHECK_STATUS(nand_program(&dev, 2, 0, wbuf, NULL), NAND_ERR_BAD_BLOCK);
    CHECK_STATUS(nand_read(&dev, 2, 0, rbuf, NULL), NAND_ERR_BAD_BLOCK);
    CHECK_STATUS(nand_erase(&dev, 2), NAND_ERR_BAD_BLOCK);

    /* ------------------------------------------------------------------ */
    TEST_CASE("rule 4: a block wears out after its rated erase count");
    /* block 3 is untouched; erase it until it dies */
    for (uint32_t i = 1; i < T_ENDUR; i++) {
        CHECK_STATUS(nand_erase(&dev, 3), NAND_OK);
        CHECK(nand_is_bad(&dev, 3) == 0);
    }
    CHECK_STATUS(nand_erase(&dev, 3), NAND_ERR_WORN_OUT);
    CHECK(nand_is_bad(&dev, 3) == 1);
    CHECK(nand_erase_count(&dev, 3) == T_ENDUR);
    CHECK_STATUS(nand_program(&dev, 3, 0, wbuf, NULL), NAND_ERR_BAD_BLOCK);

    /* ------------------------------------------------------------------ */
    TEST_CASE("the whole chip holds distinct data page by page");
    nand_free(&dev);
    CHECK_STATUS(nand_init(&dev, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    for (uint32_t b = 0; b < T_BLOCKS; b++)
        for (uint32_t p = 0; p < T_PAGES; p++) {
            pattern(wbuf, sizeof wbuf, (uint8_t)(b * T_PAGES + p));
            CHECK_STATUS(nand_program(&dev, b, p, wbuf, NULL), NAND_OK);
        }
    for (uint32_t b = 0; b < T_BLOCKS; b++)
        for (uint32_t p = 0; p < T_PAGES; p++) {
            pattern(wbuf, sizeof wbuf, (uint8_t)(b * T_PAGES + p));
            CHECK_STATUS(nand_read(&dev, b, p, rbuf, NULL), NAND_OK);
            CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
        }

    /* ------------------------------------------------------------------ */
    TEST_CASE("spare bytes can be read on their own, written or not");
    /* This is the primitive power-loss recovery is built on. Unlike a full
     * read it must not refuse an unprogrammed page: firmware coming up after
     * a crash does not know which pages were written, and reading 0xFF is
     * how it finds out. */
    {
        nand_dev scan;
        CHECK_STATUS(nand_init(&scan, 4, 4, T_PGSIZE, T_ENDUR), NAND_OK);

        /* An erased page hands back all ones, and says nothing went wrong. */
        memset(roob, 0x5A, sizeof roob);
        CHECK_STATUS(nand_read_oob(&scan, 0, 0, roob), NAND_OK);
        CHECK(is_all(roob, sizeof roob, 0xFF));

        pattern(wbuf, sizeof wbuf, 3);
        pattern(woob, sizeof woob, 8);
        CHECK_STATUS(nand_program(&scan, 0, 0, wbuf, woob), NAND_OK);

        memset(roob, 0, sizeof roob);
        CHECK_STATUS(nand_read_oob(&scan, 0, 0, roob), NAND_OK);
        CHECK(memcmp(woob, roob, sizeof woob) == 0);

        /* Cheaper than a full read, because there is less to move. */
        uint64_t before = scan.stat_busy_us;
        CHECK_STATUS(nand_read_oob(&scan, 0, 0, roob), NAND_OK);
        CHECK(scan.stat_busy_us - before == NAND_READ_OOB_US);
        CHECK(NAND_READ_OOB_US < NAND_READ_US);

        /* Bad blocks and addresses that do not exist are still refused. */
        nand_mark_bad(&scan, 1);
        CHECK_STATUS(nand_read_oob(&scan, 1, 0, roob), NAND_ERR_BAD_BLOCK);
        CHECK(is_all(roob, sizeof roob, 0xFF));
        CHECK_STATUS(nand_read_oob(&scan, 99, 0, roob), NAND_ERR_BOUNDS);
        CHECK_STATUS(nand_read_oob(&scan, 0, 99, roob), NAND_ERR_BOUNDS);

        nand_free(&scan);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("counters and simulated busy time add up");
    uint64_t pages = nand_total_pages(&dev);
    CHECK(dev.stat_programs == pages);
    CHECK(dev.stat_reads    == pages);
    CHECK(dev.stat_erases   == 0);
    CHECK(dev.stat_busy_us  == pages * NAND_PROGRAM_US + pages * NAND_READ_US);

    printf("\n");
    nand_stats_print(&dev, stdout);

    nand_stats_reset(&dev);
    CHECK(dev.stat_busy_us == 0);
    CHECK(dev.stat_programs == 0);

    /* ------------------------------------------------------------------ */
    TEST_CASE("bad geometry is rejected instead of crashing");
    nand_dev tiny;
    CHECK_STATUS(nand_init(&tiny, 0, 4, 64, 10), NAND_ERR_BOUNDS);
    CHECK_STATUS(nand_init(&tiny, 4, 0, 64, 10), NAND_ERR_BOUNDS);
    CHECK_STATUS(nand_init(&tiny, 4, 4,  0, 10), NAND_ERR_BOUNDS);
    CHECK_STATUS(nand_init(&tiny, 4, 4, 64,  0), NAND_ERR_BOUNDS);

    nand_free(&dev);
    nand_free(&dev);   /* freeing twice must be safe */

    TEST_REPORT();
    return tests_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
