/*
 * test_ftl.c — does the translation layer keep its promises?
 *
 * The promise is small and absolute: whatever the host last wrote to a
 * logical page is what it reads back, no matter where the data physically
 * moved. Most of these tests are variations on proving that.
 *
 * After anything interesting, ftl_check() runs. It walks the mapping table,
 * the live-page marks, the per-block counters and the free list, and
 * confirms they all still agree. A mapping bug caught there names itself;
 * the same bug caught three operations later looks like random corruption.
 */

#include "ftl.h"
#include "test.h"

#include <stdlib.h>
#include <string.h>

/* 16 blocks x 8 pages x 64 B. With 25% over-provisioning: 4 spare blocks,
 * 12 blocks of advertised capacity, so 96 logical pages over 128 physical.
 * Small enough that a test can fill the whole drive and count every page. */
#define T_BLOCKS   16u
#define T_PAGES     8u
#define T_PGSIZE   64u
#define T_ENDUR   100u
#define T_OP       25u

#define T_LOGICAL   96u   /* (16 - 4) * 8 */
#define T_PHYSICAL 128u   /* 16 * 8      */

static void pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/* Every test that touches the mapping ends with this. */
#define CHECK_CONSISTENT(f)                                                  \
    do {                                                                     \
        int v_ = ftl_check((f), stdout);                                      \
        tests_run++;                                                          \
        if (v_ != 0) {                                                        \
            tests_failed++;                                                   \
            printf("   FAIL  %s:%d  in %s\n"                                  \
                   "         ftl_check found %d inconsistencies\n",           \
                   __FILE__, __LINE__, current_case, v_);                     \
        }                                                                     \
    } while (0)

int main(void)
{
    nand_dev nand;
    ftl_dev  ftl;
    uint8_t  wbuf[T_PGSIZE], rbuf[T_PGSIZE];

    printf("MiniSSD phase 2 - page-mapped FTL\n");

    /* ------------------------------------------------------------------ */
    TEST_CASE("capacity is physical size minus the over-provisioned share");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    CHECK(ftl.op_blocks == 4);
    CHECK(ftl.num_logical_pages  == T_LOGICAL);
    CHECK(ftl.num_physical_pages == T_PHYSICAL);
    CHECK(ftl.free_count == T_BLOCKS);        /* all blocks start free */
    CHECK(ftl.host_writes == 0);
    CHECK(ftl_waf(&ftl) == 0.0);              /* undefined before any write */
    CHECK_CONSISTENT(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("a page the host never wrote reads back as zeros");
    memset(rbuf, 0xAB, sizeof rbuf);
    CHECK_FTL(ftl_read(&ftl, 0, rbuf), FTL_ERR_UNMAPPED);
    for (size_t i = 0; i < sizeof rbuf; i++)
        if (rbuf[i] != 0) { CHECK(rbuf[i] == 0); break; }

    /* ------------------------------------------------------------------ */
    TEST_CASE("write then read gives back the same bytes");
    pattern(wbuf, sizeof wbuf, 42);
    CHECK_FTL(ftl_write(&ftl, 7, wbuf), FTL_OK);
    memset(rbuf, 0, sizeof rbuf);
    CHECK_FTL(ftl_read(&ftl, 7, rbuf), FTL_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    CHECK(ftl.l2p[7] != FTL_PPA_NONE);
    CHECK(ftl.page_live[ftl.l2p[7]] == 1);
    CHECK_CONSISTENT(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("writes land in one block, in order, never reusing a page");
    /* Flash forbids programming pages out of order inside a block, so the
     * FTL can only ever append. This proves it does. */
    uint32_t first = ftl.l2p[7];
    for (uint32_t i = 0; i < 5; i++) {
        pattern(wbuf, sizeof wbuf, 100 + i);
        CHECK_FTL(ftl_write(&ftl, 10 + i, wbuf), FTL_OK);
        CHECK(ftl.l2p[10 + i] == first + 1 + i);
    }
    CHECK_CONSISTENT(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("overwriting moves the data and kills the old copy");
    uint32_t before = ftl.l2p[7];
    pattern(wbuf, sizeof wbuf, 999);
    CHECK_FTL(ftl_write(&ftl, 7, wbuf), FTL_OK);
    uint32_t after = ftl.l2p[7];
    CHECK(after != before);                  /* it physically moved */
    CHECK(ftl.page_live[before] == 0);       /* old copy is dead */
    CHECK(ftl.page_live[after]  == 1);
    memset(rbuf, 0, sizeof rbuf);
    CHECK_FTL(ftl_read(&ftl, 7, rbuf), FTL_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);   /* host sees the new data */
    CHECK(ftl.discarded_pages == 1);
    CHECK_CONSISTENT(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("nothing is amplified yet: WAF is exactly 1.0");
    /* Every host write cost exactly one flash program. It stays this way
     * until garbage collection starts copying live data around, in phase 3. */
    CHECK(ftl.host_writes == ftl.flash_writes);
    CHECK(ftl_waf(&ftl) == 1.0);

    /* ------------------------------------------------------------------ */
    TEST_CASE("trim forgets a page without touching the flash");
    uint64_t writes_before = ftl.flash_writes;
    CHECK_FTL(ftl_trim(&ftl, 7), FTL_OK);
    CHECK(ftl.flash_writes == writes_before);      /* no flash work at all */
    CHECK(ftl.l2p[7] == FTL_PPA_NONE);
    CHECK(ftl.page_live[after] == 0);
    memset(rbuf, 0xAB, sizeof rbuf);
    CHECK_FTL(ftl_read(&ftl, 7, rbuf), FTL_ERR_UNMAPPED);
    CHECK(rbuf[0] == 0);
    CHECK_CONSISTENT(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("addresses past the advertised capacity are refused");
    CHECK_FTL(ftl_write(&ftl, T_LOGICAL, wbuf), FTL_ERR_BOUNDS);
    CHECK_FTL(ftl_read(&ftl, T_LOGICAL + 500, rbuf), FTL_ERR_BOUNDS);
    CHECK_FTL(ftl_trim(&ftl, T_LOGICAL), FTL_ERR_BOUNDS);

    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("every logical page holds its own distinct data");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    for (uint32_t lpn = 0; lpn < T_LOGICAL; lpn++) {
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
    }
    for (uint32_t lpn = 0; lpn < T_LOGICAL; lpn++) {
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_read(&ftl, lpn, rbuf), FTL_OK);
        CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    }
    CHECK(ftl.flash_writes == T_LOGICAL);
    CHECK(ftl_waf(&ftl) == 1.0);
    CHECK_CONSISTENT(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("the drive runs out of space even though it is full of garbage");
    /* This is the whole reason phase 3 exists, so it gets asserted, not
     * assumed. The drive is now full of live data. Rewriting one address
     * over and over cannot free anything, because a dead page can only be
     * reclaimed by erasing the block around it. So each rewrite eats a fresh
     * page until the last one is gone. */
    uint32_t spare_pages = T_PHYSICAL - T_LOGICAL;   /* 32 */
    for (uint32_t i = 0; i < spare_pages; i++) {
        pattern(wbuf, sizeof wbuf, 5000 + i);
        CHECK_FTL(ftl_write(&ftl, 0, wbuf), FTL_OK);
    }
    CHECK(ftl.flash_writes == T_PHYSICAL);           /* every page used once */
    CHECK(ftl_waf(&ftl) == 1.0);                     /* still no amplification */

    pattern(wbuf, sizeof wbuf, 6000);
    CHECK_FTL(ftl_write(&ftl, 0, wbuf), FTL_ERR_NO_SPACE);
    CHECK(ftl.free_count == 0);

    /* And yet a quarter of the drive is dead pages waiting to be reclaimed. */
    CHECK(ftl.discarded_pages == spare_pages);
    CHECK(ftl_utilisation(&ftl) == (double)T_LOGICAL / (double)T_PHYSICAL);

    /* Better still: at least one block is now entirely dead, so phase 3
     * could reclaim it without copying a single page. */
    uint32_t empty_blocks = 0;
    for (uint32_t b = 0; b < T_BLOCKS; b++)
        if (ftl.block_live[b] == 0) empty_blocks++;
    CHECK(empty_blocks >= 1);
    printf("   note: %u block(s) hold nothing live - free reclaim for phase 3\n",
           empty_blocks);

    TEST_CASE("reads still work correctly on a full drive");
    for (uint32_t lpn = 1; lpn < T_LOGICAL; lpn++) {
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_read(&ftl, lpn, rbuf), FTL_OK);
        CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    }
    pattern(wbuf, sizeof wbuf, 5000 + spare_pages - 1);   /* last write to lpn 0 */
    CHECK_FTL(ftl_read(&ftl, 0, rbuf), FTL_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    CHECK_CONSISTENT(&ftl);

    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("bad blocks are skipped and cost capacity, not correctness");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    nand_mark_bad(&nand, 0);      /* factory-bad before the FTL ever starts */
    nand_mark_bad(&nand, 5);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    CHECK(ftl.free_count == T_BLOCKS - 2);
    CHECK(ftl.bad_blocks_found == 2);
    for (uint32_t lpn = 0; lpn < 40; lpn++) {
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
        CHECK(ftl.l2p[lpn] / T_PAGES != 0);   /* never landed in block 0 */
        CHECK(ftl.l2p[lpn] / T_PAGES != 5);   /* nor in block 5 */
    }
    for (uint32_t lpn = 0; lpn < 40; lpn++) {
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_read(&ftl, lpn, rbuf), FTL_OK);
        CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    }
    CHECK_CONSISTENT(&ftl);
    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("random hammering: the host always reads back its last write");
    /* The one test that matters. A shadow array remembers what each logical
     * page should contain. Random writes, trims and reads run until the
     * drive is full, then every address is verified. If the mapping is ever
     * wrong by one page, this catches it. */
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);

    uint32_t expect[T_LOGICAL];        /* seed last written, or NONE */
    for (uint32_t i = 0; i < T_LOGICAL; i++)
        expect[i] = FTL_PPA_NONE;

    srand(1);                          /* fixed seed: failures reproduce */
    uint32_t seed = 0;
    int out_of_space = 0;
    int mismatches = 0;

    for (uint32_t step = 0; step < 100000 && !out_of_space; step++) {
        uint32_t lpn = (uint32_t)rand() % T_LOGICAL;
        int roll = rand() % 100;

        if (roll < 60) {                        /* write */
            seed++;
            pattern(wbuf, sizeof wbuf, seed);
            ftl_status st = ftl_write(&ftl, lpn, wbuf);
            if (st == FTL_ERR_NO_SPACE) { out_of_space = 1; break; }
            if (st != FTL_OK) { CHECK_FTL(st, FTL_OK); break; }
            expect[lpn] = seed;
        } else if (roll < 70) {                 /* trim */
            CHECK_FTL(ftl_trim(&ftl, lpn), FTL_OK);
            expect[lpn] = FTL_PPA_NONE;
        } else {                                /* read and verify */
            ftl_status st = ftl_read(&ftl, lpn, rbuf);
            if (expect[lpn] == FTL_PPA_NONE) {
                if (st != FTL_ERR_UNMAPPED) mismatches++;
            } else {
                pattern(wbuf, sizeof wbuf, expect[lpn]);
                if (st != FTL_OK || memcmp(wbuf, rbuf, sizeof wbuf) != 0)
                    mismatches++;
            }
        }
    }

    CHECK(out_of_space == 1);      /* it should end by filling up, not by luck */
    CHECK(mismatches == 0);

    /* Final sweep: check every single address, not just the sampled ones. */
    for (uint32_t lpn = 0; lpn < T_LOGICAL; lpn++) {
        ftl_status st = ftl_read(&ftl, lpn, rbuf);
        if (expect[lpn] == FTL_PPA_NONE) {
            CHECK_FTL(st, FTL_ERR_UNMAPPED);
        } else {
            pattern(wbuf, sizeof wbuf, expect[lpn]);
            CHECK_FTL(st, FTL_OK);
            CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
        }
    }
    CHECK_CONSISTENT(&ftl);
    printf("   survived %llu host writes before running out of space\n",
           (unsigned long long)ftl.host_writes);

    printf("\n");
    ftl_stats_print(&ftl, stdout);
    printf("\n");
    nand_stats_print(&nand, stdout);

    ftl_free(&ftl);
    nand_free(&nand);

    TEST_REPORT();
    return tests_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
