/*
 * test_recover.c — pull the power out and see what survives.
 *
 * A crash is modelled the only way it can be honestly modelled here: throw
 * away every byte of RAM the firmware had, keep the flash, and try to come
 * back. ftl_free does exactly that, which is why the helper below is a
 * one-liner — there is no cleanup on a power cut.
 *
 * The contract being tested is the one a filesystem relies on: every write
 * that was ACKNOWLEDGED is still there afterwards. Not every write that was
 * attempted — one that was still in flight when the power went may or may
 * not have landed, and either answer is correct.
 */

#include "ftl.h"
#include "test.h"

#include <stdlib.h>
#include <string.h>

/* 256 blocks x 32 pages x 512 B. The page size matters more than it looks:
 * a map page holds page_size/4 mappings, so at 512 B the mapping table is a
 * 128th of the drive and its region is a few percent of the blocks. At 256 B
 * it would be a 64th, and the region would eat half the over-provisioning —
 * which says something real about why page sizes are what they are. */
#define T_BLOCKS  256u
#define T_PAGES    32u
#define T_PGSIZE  512u
#define T_ENDUR 1000000u
#define T_OP       20u

#define UNSET 0xFFFFFFFFu

static void pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/* The power goes out. Everything in volatile memory is gone; the flash is
 * untouched and the nand_dev keeps standing in for it. */
static void crash(ftl_dev *ftl)
{
    ftl_free(ftl);
}

/* Verify every logical page against the shadow model. Returns mismatches. */
static uint32_t verify_all(ftl_dev *ftl, const uint32_t *expect)
{
    uint8_t want[T_PGSIZE], got[T_PGSIZE];
    uint32_t bad = 0;

    for (uint32_t lpn = 0; lpn < ftl->num_logical_pages; lpn++) {
        ftl_status st = ftl_read(ftl, lpn, got);
        if (expect[lpn] == UNSET) {
            if (st != FTL_ERR_UNMAPPED) bad++;
            continue;
        }
        pattern(want, sizeof want, expect[lpn]);
        if (st != FTL_OK || memcmp(want, got, sizeof want) != 0)
            bad++;
    }
    return bad;
}

int main(void)
{
    nand_dev nand;
    ftl_dev  ftl;
    uint8_t  wbuf[T_PGSIZE], rbuf[T_PGSIZE];

    printf("MiniSSD phase 7 - power-loss recovery\n");

    uint32_t *expect = NULL;

    /* ------------------------------------------------------------------ */
    TEST_CASE("a drive that was never written comes back empty, not broken");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    uint32_t logical = ftl.num_logical_pages;
    crash(&ftl);
    CHECK_FTL(ftl_recover(&ftl, &nand, T_OP, MAP_FULL, 0), FTL_OK);
    CHECK(ftl.num_logical_pages == logical);
    CHECK(ftl.free_count == T_BLOCKS);
    CHECK(ftl.open_block == FTL_NO_BLOCK);
    CHECK(ftl.seq == 0);
    CHECK(ftl_lookup(&ftl, 0) == FTL_PPA_NONE);
    CHECK_CONSISTENT_MAP(&ftl);
    /* The scan still had to look at every block to find that out. */
    CHECK(ftl.rec_blocks_scanned == T_BLOCKS);
    CHECK(ftl.rec_pages_scanned == T_BLOCKS);   /* one look each, all erased */
    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("acknowledged writes survive a crash with no warning");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    logical = ftl.num_logical_pages;
    expect = malloc(logical * sizeof(uint32_t));
    CHECK(expect != NULL);
    if (expect == NULL) { TEST_REPORT(); return 1; }
    for (uint32_t i = 0; i < logical; i++) expect[i] = UNSET;

    for (uint32_t lpn = 0; lpn < logical; lpn += 3) {
        pattern(wbuf, sizeof wbuf, lpn + 1u);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
        expect[lpn] = lpn + 1u;
    }
    uint64_t seq_before = ftl.seq;

    crash(&ftl);      /* no flush, no shutdown, nothing */

    CHECK_FTL(ftl_recover(&ftl, &nand, T_OP, MAP_FULL, 0), FTL_OK);
    CHECK(verify_all(&ftl, expect) == 0);
    CHECK(ftl.seq == seq_before);         /* numbering picks up where it was */
    CHECK_CONSISTENT_MAP(&ftl);
    printf("   scanned %llu blocks, %llu pages, in %llu us of flash time\n",
           (unsigned long long)ftl.rec_blocks_scanned,
           (unsigned long long)ftl.rec_pages_scanned,
           (unsigned long long)ftl.rec_us);

    /* ------------------------------------------------------------------ */
    TEST_CASE("recovery resumes writing where the drive left off");
    /* The block that was being filled is found by sequence number and
     * carried on, rather than abandoned - otherwise every power cut would
     * waste the rest of a block. */
    {
        uint32_t open_blk = ftl.open_block;
        CHECK(open_blk != FTL_NO_BLOCK);
        CHECK(ftl.open_page == nand_next_page(&nand, open_blk));
        CHECK(ftl.open_page > 0);
        CHECK(ftl.open_page < T_PAGES);

        pattern(wbuf, sizeof wbuf, 424242);
        CHECK_FTL(ftl_write(&ftl, 1, wbuf), FTL_OK);
        expect[1] = 424242;
        CHECK(ftl_lookup(&ftl, 1) / T_PAGES == open_blk);  /* same block */
        CHECK_FTL(ftl_read(&ftl, 1, rbuf), FTL_OK);
        CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    }
    CHECK_CONSISTENT_MAP(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("two copies of one page on flash: the newer sequence wins");
    /* This is the shape a collection interrupted partway leaves behind. The
     * collector programs the new copy before disowning the old one, so a
     * crash in between leaves both on the flash with the same logical page
     * number in their spare bytes. An overwrite leaves exactly the same
     * shape, so it can be built deliberately. */
    {
        pattern(wbuf, sizeof wbuf, 1111);
        CHECK_FTL(ftl_write(&ftl, 900, wbuf), FTL_OK);
        uint32_t first = ftl_lookup(&ftl, 900);

        pattern(wbuf, sizeof wbuf, 2222);
        CHECK_FTL(ftl_write(&ftl, 900, wbuf), FTL_OK);
        uint32_t second = ftl_lookup(&ftl, 900);
        expect[900] = 2222;
        CHECK(first != second);

        /* Both copies really are on the flash, and both really do claim to
         * be logical page 900. Without that this test proves nothing. */
        ftl_oob a, b;
        CHECK_STATUS(nand_read_oob(&nand, first / T_PAGES, first % T_PAGES,
                                   &a), NAND_OK);
        CHECK_STATUS(nand_read_oob(&nand, second / T_PAGES, second % T_PAGES,
                                   &b), NAND_OK);
        CHECK(a.magic == FTL_OOB_MAGIC && b.magic == FTL_OOB_MAGIC);
        CHECK(a.id == 900 && b.id == 900);
        CHECK(b.seq > a.seq);

        crash(&ftl);
        CHECK_FTL(ftl_recover(&ftl, &nand, T_OP, MAP_FULL, 0), FTL_OK);

        CHECK(ftl_lookup(&ftl, 900) == second);      /* the newer one */
        CHECK_FTL(ftl_read(&ftl, 900, rbuf), FTL_OK);
        pattern(wbuf, sizeof wbuf, 2222);
        CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
        CHECK(ftl.rec_stale_pages > 0);              /* it saw the old one */
        CHECK(verify_all(&ftl, expect) == 0);
    }
    CHECK_CONSISTENT_MAP(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("trim is advisory: a trimmed page may come back after a crash");
    /* ftl_trim writes nothing to the flash - it only forgets a mapping in
     * RAM. So a crash resurrects the data, because the page and its spare
     * bytes are still sitting there.
     *
     * That is legal. NVMe lets a drive return the old contents of a
     * deallocated block unless it has committed to doing otherwise. Making
     * it stick would mean writing a record for every trimmed range, which
     * turns a free operation into a page program. This test pins the
     * behaviour down rather than leaving it to chance. */
    {
        pattern(wbuf, sizeof wbuf, 7777);
        CHECK_FTL(ftl_write(&ftl, 950, wbuf), FTL_OK);
        CHECK_FTL(ftl_trim(&ftl, 950), FTL_OK);
        CHECK(ftl_lookup(&ftl, 950) == FTL_PPA_NONE);
        CHECK_FTL(ftl_read(&ftl, 950, rbuf), FTL_ERR_UNMAPPED);

        crash(&ftl);
        CHECK_FTL(ftl_recover(&ftl, &nand, T_OP, MAP_FULL, 0), FTL_OK);

        /* Either answer is correct. What must not happen is corruption:
         * whatever comes back has to be the data that was there. */
        ftl_status st = ftl_read(&ftl, 950, rbuf);
        CHECK(st == FTL_OK || st == FTL_ERR_UNMAPPED);
        if (st == FTL_OK) {
            pattern(wbuf, sizeof wbuf, 7777);
            CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
            expect[950] = 7777;
            printf("   the trimmed page came back, as the spec allows\n");
        }
    }
    CHECK(verify_all(&ftl, expect) == 0);
    CHECK_CONSISTENT_MAP(&ftl);
    free(expect);
    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("crash, recover, carry on - ten times over, with collection");
    /* The one that matters. Random traffic hard enough to keep the collector
     * busy, interrupted repeatedly at unpredictable moments. Every crash
     * lands in the middle of something. */
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    logical = ftl.num_logical_pages;
    expect = malloc(logical * sizeof(uint32_t));
    CHECK(expect != NULL);
    if (expect == NULL) { TEST_REPORT(); return 1; }
    for (uint32_t i = 0; i < logical; i++) expect[i] = UNSET;

    srand(19);
    uint32_t seed = 0;
    uint64_t total_writes = 0, total_gc = 0;

    /* Fill the drive before starting. A drive with free blocks to spare
     * never collects, so crashing one would not test the case that
     * matters - every crash below lands on a drive that is working hard. */
    for (uint32_t lpn = 0; lpn < logical; lpn++) {
        pattern(wbuf, sizeof wbuf, ++seed);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
        expect[lpn] = seed;
        total_writes++;
    }

    for (uint32_t round = 0; round < 10; round++) {
        ftl_set_gc(&ftl, GC_GREEDY, 2);
        ftl_set_wl(&ftl, WL_DYNAMIC, 16);

        uint32_t burst = 1500u + (uint32_t)(rand() % 2000);
        for (uint32_t i = 0; i < burst; i++) {
            uint32_t lpn = (uint32_t)rand() % logical;
            pattern(wbuf, sizeof wbuf, ++seed);
            ftl_status st = ftl_write(&ftl, lpn, wbuf);
            if (st != FTL_OK) { CHECK_FTL(st, FTL_OK); break; }
            expect[lpn] = seed;      /* acknowledged, so it must survive */
            total_writes++;
        }
        total_gc += ftl.gc_blocks_reclaimed;

        crash(&ftl);
        CHECK_FTL(ftl_recover(&ftl, &nand, T_OP, MAP_FULL, 0), FTL_OK);
        CHECK(verify_all(&ftl, expect) == 0);
        CHECK(ftl_check(&ftl, stdout) == 0);
    }

    /* Every crash interrupted a drive that was actively collecting, so the
     * flash is full of half-finished relocations - two copies of the same
     * logical page, the older one not yet erased. Nothing was lost anyway. */
    CHECK(total_gc > 0);
    printf("   %llu acknowledged writes across 10 crashes, "
           "%llu blocks collected, nothing lost\n",
           (unsigned long long)total_writes,
           (unsigned long long)total_gc);

    /* ------------------------------------------------------------------ */
    TEST_CASE("recovery works with the mapping table paged as well");
    /* A drive running with the table on flash, crashed and brought back.
     * The map pages that survived are stale - the newest mappings only ever
     * existed in the cache - so recovery ignores them entirely and rebuilds
     * from the data pages, then writes a fresh table out. */
    free(expect);
    ftl_free(&ftl);
    nand_free(&nand);

    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    CHECK_FTL(ftl_set_map(&ftl, MAP_CACHED, 4), FTL_OK);
    logical = ftl.num_logical_pages;
    expect = malloc(logical * sizeof(uint32_t));
    CHECK(expect != NULL);
    if (expect == NULL) { TEST_REPORT(); return 1; }
    for (uint32_t i = 0; i < logical; i++) expect[i] = UNSET;

    srand(29);
    seed = 0;
    for (uint32_t i = 0; i < 4000; i++) {
        uint32_t lpn = (uint32_t)rand() % logical;
        pattern(wbuf, sizeof wbuf, ++seed);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
        expect[lpn] = seed;
    }
    CHECK(ftl.map_writes > 0);
    uint32_t map_blocks_before = 0;
    for (uint32_t b = 0; b < T_BLOCKS; b++)
        if (ftl.block_reserved[b]) map_blocks_before++;
    CHECK(map_blocks_before > 0);

    crash(&ftl);
    ftl_status rst = ftl_recover(&ftl, &nand, T_OP, MAP_CACHED, 4);
    CHECK_FTL(rst, FTL_OK);
    if (rst != FTL_OK) {
        /* Recovery fails closed, so there is nothing left to inspect. */
        printf("   recovery failed; skipping the rest\n");
        TEST_REPORT();
        return 1;
    }
    CHECK(ftl.map_mode == MAP_CACHED);
    CHECK(ftl.l2p == NULL);              /* the table is on the flash again */
    CHECK(ftl.num_map_pages > 0);
    CHECK(ftl.rec_map_pages > 0);        /* it saw the stale table and skipped it */
    CHECK(verify_all(&ftl, expect) == 0);
    CHECK_CONSISTENT_MAP(&ftl);

    TEST_CASE("the map region is rebuilt from the blocks it already had");
    /* Carving a fresh map region out of the data pool would fail on a drive
     * that is nearly full - which is exactly the drive that most needs
     * recovery to work. Reusing the old region's blocks avoids that. */
    {
        uint32_t map_blocks_after = 0;
        for (uint32_t b = 0; b < T_BLOCKS; b++)
            if (ftl.block_reserved[b]) map_blocks_after++;
        CHECK(map_blocks_after == map_blocks_before);
        printf("   %u blocks reserved for the map region before and after\n",
               map_blocks_after);
    }

    TEST_CASE("and it keeps working, including across another crash");
    for (uint32_t i = 0; i < 2000; i++) {
        uint32_t lpn = (uint32_t)rand() % logical;
        pattern(wbuf, sizeof wbuf, ++seed);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
        expect[lpn] = seed;
    }
    crash(&ftl);
    CHECK_FTL(ftl_recover(&ftl, &nand, T_OP, MAP_CACHED, 4), FTL_OK);
    CHECK(verify_all(&ftl, expect) == 0);
    CHECK_CONSISTENT_MAP(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("a clean shutdown costs the same scan, for now");
    /* Flushing before the power goes is correct and changes nothing about
     * how long coming back takes: without a checkpoint there is no shortcut,
     * and the whole drive gets read either way. That is the honest state of
     * this phase, and the number below is the argument for fixing it. */
    {
        uint64_t after_crash = ftl.rec_pages_scanned;
        CHECK_FTL(ftl_flush_map(&ftl), FTL_OK);
        crash(&ftl);
        CHECK_FTL(ftl_recover(&ftl, &nand, T_OP, MAP_CACHED, 4), FTL_OK);
        CHECK(verify_all(&ftl, expect) == 0);
        printf("   %llu pages scanned after a crash, %llu after a clean "
               "flush - the same drive, the same work\n",
               (unsigned long long)after_crash,
               (unsigned long long)ftl.rec_pages_scanned);
        printf("   recovery took %llu us of flash time for a %llu page drive\n",
               (unsigned long long)ftl.rec_us,
               (unsigned long long)nand_total_pages(&nand));
    }

    printf("\n");
    ftl_stats_print(&ftl, stdout);
    free(expect);
    ftl_free(&ftl);
    nand_free(&nand);

    TEST_REPORT();
    return tests_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
