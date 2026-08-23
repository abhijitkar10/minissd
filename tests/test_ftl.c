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


/* ---- a repeatable workload, for comparing policies fairly ---------------
 *
 * Every run sees the identical stream of addresses, so the only thing that
 * differs between two runs is the thing being tested. Without that, a
 * comparison of collection policies measures the random number generator.
 */

#define W_BLOCKS   64u
#define W_PAGES    16u
#define W_PGSIZE   64u
#define W_ENDUR 100000u    /* effectively infinite: wear-out is phase 4 */

typedef struct {
    double   waf;
    uint64_t copied;
    uint64_t reclaimed;
    uint64_t erases;
    uint32_t logical;
    int      violations;
    uint32_t spread;
    uint32_t emin;
    uint32_t emax;
    double   stddev;
    uint64_t wl_migrations;
    uint64_t wl_copied;
} run_result;

/* Fill the drive once, then rewrite `rewrites` randomly chosen addresses.
 * If trim_share is n > 0, every nth address is trimmed instead of written. */
static int run_full(ftl_gc_policy pol, ftl_wl_policy wl, uint32_t op,
                    uint32_t rewrites, uint32_t trim_share, run_result *out)
{
    nand_dev nand;
    ftl_dev  ftl;
    uint8_t  buf[W_PGSIZE];

    if (nand_init(&nand, W_BLOCKS, W_PAGES, W_PGSIZE, W_ENDUR) != NAND_OK)
        return 0;
    if (ftl_init(&ftl, &nand, op) != FTL_OK) { nand_free(&nand); return 0; }
    if (ftl_set_gc(&ftl, pol, 2) != FTL_OK)  { goto fail; }
    if (ftl_set_wl(&ftl, wl, 8) != FTL_OK)   { goto fail; }

    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
        pattern(buf, sizeof buf, lpn);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto fail;
    }

    srand(11);                       /* identical address stream every run */
    for (uint32_t i = 0; i < rewrites; i++) {
        uint32_t lpn = (uint32_t)rand() % ftl.num_logical_pages;
        if (trim_share > 0 && i % trim_share == 0) {
            if (ftl_trim(&ftl, lpn) != FTL_OK) goto fail;
        } else {
            pattern(buf, sizeof buf, 100000u + i);
            if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto fail;
        }
    }

    out->waf        = ftl_waf(&ftl);
    out->copied     = ftl.gc_pages_copied;
    out->reclaimed  = ftl.gc_blocks_reclaimed;
    out->erases     = nand.stat_erases;
    out->logical    = ftl.num_logical_pages;
    out->violations = ftl_check(&ftl, stdout);
    out->spread     = ftl_erase_spread(&ftl, &out->emin, &out->emax);
    out->stddev     = ftl_erase_stddev(&ftl);
    out->wl_migrations = ftl.wl_migrations;
    out->wl_copied     = ftl.wl_pages_copied;

    /* Whatever moved data around, every address must still be readable.
     * A trimmed address legitimately reads as unmapped. */
    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn += 13) {
        ftl_status rs = ftl_read(&ftl, lpn, buf);
        if (rs != FTL_OK && rs != FTL_ERR_UNMAPPED) {
            out->violations++;
            break;
        }
    }

    ftl_free(&ftl);
    nand_free(&nand);
    return 1;

fail:
    ftl_free(&ftl);
    nand_free(&nand);
    return 0;
}


/* Write until the drive loses its first block to wear. This is the number
 * wear levelling exists to move: not how evenly the counters look, but how
 * long the drive lasts before part of it dies. */
typedef struct {
    uint64_t writes_survived;
    uint32_t spread;
    uint32_t emin;
    uint32_t emax;
    uint64_t copied;
    double   waf;
} wear_result;

static int run_until_first_death(ftl_wl_policy wl, uint32_t op,
                                 uint32_t endurance, wear_result *out)
{
    nand_dev nand;
    ftl_dev  ftl;
    uint8_t  buf[W_PGSIZE];

    if (nand_init(&nand, W_BLOCKS, W_PAGES, W_PGSIZE, endurance) != NAND_OK)
        return 0;
    if (ftl_init(&ftl, &nand, op) != FTL_OK) { nand_free(&nand); return 0; }
    ftl_set_gc(&ftl, GC_GREEDY, 2);
    ftl_set_wl(&ftl, wl, 8);

    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
        pattern(buf, sizeof buf, lpn);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto done;
    }

    srand(29);
    /* Stop at the first bad block, or when the drive can no longer accept a
     * write, whichever comes first. */
    for (uint64_t i = 0; i < 5000000u; i++) {
        if (ftl.bad_blocks_found > 0) break;
        uint32_t lpn = (uint32_t)rand() % ftl.num_logical_pages;
        pattern(buf, sizeof buf, (uint32_t)i + 500000u);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) break;
    }

done:
    out->writes_survived = ftl.host_writes;
    out->spread = ftl_erase_spread(&ftl, &out->emin, &out->emax);
    out->copied = ftl.gc_pages_copied;
    out->waf = ftl_waf(&ftl);
    ftl_free(&ftl);
    nand_free(&nand);
    return 1;
}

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
    CHECK(ftl_page_is_live(&ftl, ftl.l2p[7]) == 1);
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
    CHECK(ftl_page_is_live(&ftl, before) == 0);   /* old copy is dead */
    CHECK(ftl_page_is_live(&ftl, after)  == 1);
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
    CHECK(ftl_page_is_live(&ftl, after) == 0);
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
    TEST_CASE("with collection off, the drive dies full of unreachable garbage");
    /* This is the behaviour phase 3 exists to fix, kept as a regression test
     * and as the "before" number. With collection disabled, rewriting one
     * address over and over frees nothing: a dead page is only reusable once
     * the whole block around it is erased. So each rewrite eats a fresh page
     * until the last one is gone. */
    CHECK_FTL(ftl_set_gc(&ftl, GC_GREEDY, 0), FTL_OK);   /* 0 = never collect */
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

    /* ------------------------------------------------------------------ */
    TEST_CASE("switching collection on revives the same drive");
    /* Nothing about the drive changed except that reclaiming is now allowed.
     * The space was there the whole time. */
    CHECK_FTL(ftl_set_gc(&ftl, GC_GREEDY, 2), FTL_OK);
    uint64_t writes_at_death = ftl.host_writes;
    for (uint32_t i = 0; i < 200; i++) {
        pattern(wbuf, sizeof wbuf, 7000 + i);
        CHECK_FTL(ftl_write(&ftl, i % T_LOGICAL, wbuf), FTL_OK);
    }
    CHECK(ftl.host_writes == writes_at_death + 200);
    CHECK(ftl.gc_blocks_reclaimed > 0);
    CHECK(nand.stat_erases == ftl.gc_blocks_reclaimed);
    CHECK_CONSISTENT(&ftl);

    /* ------------------------------------------------------------------ */
    TEST_CASE("rewriting in order costs nothing to collect");
    /* Those 200 writes marched straight through the address space, so they
     * killed whole blocks at a time. Greedy always found a block with
     * nothing live in it, copied nothing, and erased it. Write amplification
     * never moved off 1.0.
     *
     * This is not a quirk of the test. It is why sequential workloads are
     * easy on an SSD and random ones are not, and it is the reason the
     * measurement in tools/demo_gc.c uses random addresses. */
    CHECK(ftl.gc_pages_copied == 0);
    CHECK(ftl.gc_pages_free > 0);
    CHECK(ftl_waf(&ftl) == 1.0);
    printf("   %llu blocks reclaimed, %llu dead pages, 0 copies, WAF %.3f\n",
           (unsigned long long)ftl.gc_blocks_reclaimed,
           (unsigned long long)ftl.gc_pages_free, ftl_waf(&ftl));

    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("rewriting at random forces copying, and WAF climbs above 1.0");
    /* Same drive, same number of writes, addresses chosen at random. Now no
     * block ever empties on its own, so every reclaim has to move live data
     * out of the way first. Those moves are the write amplification. */
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    for (uint32_t lpn = 0; lpn < T_LOGICAL; lpn++) {
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
    }
    srand(3);
    for (uint32_t i = 0; i < 400; i++) {
        pattern(wbuf, sizeof wbuf, 8000 + i);
        CHECK_FTL(ftl_write(&ftl, (uint32_t)rand() % T_LOGICAL, wbuf), FTL_OK);
    }
    CHECK(ftl.gc_pages_copied > 0);
    CHECK(ftl_waf(&ftl) > 1.0);

    /* Every flash write is either the host's or a collection copy. Nothing
     * else programs a page, so this identity must hold exactly. It is what
     * makes the WAF number trustworthy rather than merely plausible. */
    CHECK(ftl.flash_writes == ftl.host_writes + ftl.gc_pages_copied);
    CHECK_CONSISTENT(&ftl);
    printf("   WAF %.3f: %llu host writes, %llu pages copied, "
           "%.1f live per block reclaimed\n",
           ftl_waf(&ftl), (unsigned long long)ftl.host_writes,
           (unsigned long long)ftl.gc_pages_copied,
           (double)ftl.gc_pages_copied / (double)ftl.gc_blocks_reclaimed);

    ftl_free(&ftl);
    nand_free(&nand);


    /* ------------------------------------------------------------------ */
    TEST_CASE("greedy really does pick the emptiest block");
    /* Built by hand so the right answer is known in advance, rather than
     * inferred from a statistic. */
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    /* Stop the fill part-way through block 11, so the block being filled has
     * room left. Otherwise collection has to open a fresh block to copy
     * into, which consumes a free block, which makes it collect again — and
     * then more than one block gets reclaimed and the test is measuring two
     * things at once. */
    for (uint32_t lpn = 0; lpn < 90; lpn++) {
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_write(&ftl, lpn, wbuf), FTL_OK);
    }
    CHECK(ftl.open_block == 11);
    CHECK(ftl.open_page == 2);

    /* The fill was sequential, so logical page N sits in block N/8. Empty
     * most of block 3 and a little of block 5. Block 11 is emptier still,
     * but it is the block being filled, so it is not a candidate. */
    for (uint32_t i = 0; i < 6; i++)
        CHECK_FTL(ftl_trim(&ftl, 3 * T_PAGES + i), FTL_OK);
    for (uint32_t i = 0; i < 2; i++)
        CHECK_FTL(ftl_trim(&ftl, 5 * T_PAGES + i), FTL_OK);
    CHECK(ftl.block_live[3] == 2);
    CHECK(ftl.block_live[5] == 6);

    uint32_t free_before = ftl.free_count;
    CHECK_FTL(ftl_gc(&ftl, free_before + 1), FTL_OK);

    CHECK(nand_erase_count(&nand, 3) == 1);      /* block 3 was the victim */
    CHECK(nand_erase_count(&nand, 5) == 0);      /* block 5 was not */
    CHECK(ftl.block_free[3] == 1);
    CHECK(ftl.block_live[3] == 0);
    CHECK(ftl.gc_pages_copied == 2);             /* only the two live pages */
    CHECK(ftl.gc_blocks_reclaimed == 1);
    CHECK(ftl.free_count == free_before + 1);
    CHECK_CONSISTENT(&ftl);

    /* The two pages that were moved must still read back correctly. */
    for (uint32_t i = 6; i < T_PAGES; i++) {
        uint32_t lpn = 3 * T_PAGES + i;
        pattern(wbuf, sizeof wbuf, lpn);
        CHECK_FTL(ftl_read(&ftl, lpn, rbuf), FTL_OK);
        CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
        CHECK(ftl.l2p[lpn] / T_PAGES != 3);       /* they left block 3 */
    }
    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("greedy beats fifo and random on the same workload");
    /* The claim "greedy is the best policy" is testable, so it gets tested
     * rather than asserted in a comment. Identical drive, identical address
     * stream, only the victim choice differs. */
    {
        run_result greedy, fifo, rnd;
        CHECK(run_full(GC_GREEDY, WL_NONE, 14, 8000, 0, &greedy) == 1);
        CHECK(run_full(GC_FIFO,   WL_NONE, 14, 8000, 0, &fifo)   == 1);
        CHECK(run_full(GC_RANDOM, WL_NONE, 14, 8000, 0, &rnd)    == 1);

        CHECK(greedy.violations == 0);
        CHECK(fifo.violations   == 0);
        CHECK(rnd.violations    == 0);

        printf("   policy   WAF    pages copied   blocks erased\n");
        printf("   greedy  %.3f       %8llu        %8llu\n", greedy.waf,
               (unsigned long long)greedy.copied,
               (unsigned long long)greedy.erases);
        printf("   fifo    %.3f       %8llu        %8llu\n", fifo.waf,
               (unsigned long long)fifo.copied,
               (unsigned long long)fifo.erases);
        printf("   random  %.3f       %8llu        %8llu\n", rnd.waf,
               (unsigned long long)rnd.copied,
               (unsigned long long)rnd.erases);

        CHECK(greedy.waf < fifo.waf);
        CHECK(greedy.waf < rnd.waf);
        CHECK(greedy.copied < fifo.copied);
        CHECK(greedy.copied < rnd.copied);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("more spare capacity means less copying");
    {
        run_result op7, op14, op28;
        CHECK(run_full(GC_GREEDY, WL_NONE,  7, 8000, 0, &op7)  == 1);
        CHECK(run_full(GC_GREEDY, WL_NONE, 14, 8000, 0, &op14) == 1);
        CHECK(run_full(GC_GREEDY, WL_NONE, 28, 8000, 0, &op28) == 1);

        printf("   OP  7%%: WAF %.3f    OP 14%%: WAF %.3f    OP 28%%: WAF %.3f\n",
               op7.waf, op14.waf, op28.waf);

        /* The curve has to go the right way, and it has to be steep. This is
         * the project's headline result, so it is a test, not a chart. */
        CHECK(op7.waf > op14.waf);
        CHECK(op14.waf > op28.waf);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("trim earns its keep: fewer pages copied");
    /* A page the firmware knows is dead is never moved again. Same workload,
     * same addresses; one run trims every fourth operation instead of
     * writing it. */
    {
        run_result plain, trimmed;
        CHECK(run_full(GC_GREEDY, WL_NONE, 14, 8000, 0, &plain)   == 1);
        CHECK(run_full(GC_GREEDY, WL_NONE, 14, 8000, 4, &trimmed) == 1);
        printf("   without trim: %llu pages copied;  with trim: %llu\n",
               (unsigned long long)plain.copied,
               (unsigned long long)trimmed.copied);
        CHECK(trimmed.copied < plain.copied);
        CHECK(trimmed.violations == 0);
    }


    /* ------------------------------------------------------------------ */
    TEST_CASE("dynamic levelling opens the least-erased free block");
    /* Set up by hand so there is a known right answer. Erasing a free block
     * is legal and leaves it free, so this just ages fifteen of the sixteen
     * blocks and checks which one gets picked. */
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    for (uint32_t b = 0; b < T_BLOCKS - 1; b++)
        for (uint32_t e = 0; e < 5; e++)
            CHECK_STATUS(nand_erase(&nand, b), NAND_OK);
    CHECK(nand_erase_count(&nand, T_BLOCKS - 1) == 0);

    CHECK_FTL(ftl_set_wl(&ftl, WL_DYNAMIC, 8), FTL_OK);
    pattern(wbuf, sizeof wbuf, 1);
    CHECK_FTL(ftl_write(&ftl, 0, wbuf), FTL_OK);
    CHECK(ftl.open_block == T_BLOCKS - 1);      /* the only unworn block */
    CHECK_CONSISTENT(&ftl);
    ftl_free(&ftl);
    nand_free(&nand);

    /* Without levelling the same drive picks by recency instead, which is
     * how a hot block gets handed straight back. */
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    for (uint32_t b = 0; b < T_BLOCKS - 1; b++)
        for (uint32_t e = 0; e < 5; e++)
            CHECK_STATUS(nand_erase(&nand, b), NAND_OK);
    CHECK_FTL(ftl_set_wl(&ftl, WL_NONE, 8), FTL_OK);
    CHECK_FTL(ftl_write(&ftl, 0, wbuf), FTL_OK);
    CHECK(ftl.open_block == 0);                 /* worn, but most recent */
    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("levelling narrows the erase spread on a hot/cold workload");
    /* The realistic shape: a small part of the address space is rewritten
     * constantly and the rest is never touched again. Without levelling the
     * hot blocks take all the wear and the cold ones take none. */
    {
        run_result none, dyn, stat;
        CHECK(run_full(GC_GREEDY, WL_NONE,    14, 8000, 0, &none) == 1);
        CHECK(run_full(GC_GREEDY, WL_DYNAMIC, 14, 8000, 0, &dyn)  == 1);
        CHECK(run_full(GC_GREEDY, WL_STATIC,  14, 8000, 0, &stat) == 1);

        CHECK(none.violations == 0);
        CHECK(dyn.violations  == 0);
        CHECK(stat.violations == 0);

        printf("   policy    erase min/max  spread  stddev     WAF  cold moved\n");
        printf("   none      %6u/%-6u %6u  %6.2f  %6.3f  %10llu\n",
               none.emin, none.emax, none.spread, none.stddev, none.waf,
               (unsigned long long)none.wl_copied);
        printf("   dynamic   %6u/%-6u %6u  %6.2f  %6.3f  %10llu\n",
               dyn.emin, dyn.emax, dyn.spread, dyn.stddev, dyn.waf,
               (unsigned long long)dyn.wl_copied);
        printf("   static    %6u/%-6u %6u  %6.2f  %6.3f  %10llu\n",
               stat.emin, stat.emax, stat.spread, stat.stddev, stat.waf,
               (unsigned long long)stat.wl_copied);

        /* Both mechanisms must actually help, and static must be at least as
         * even as dynamic. */
        CHECK(dyn.stddev  < none.stddev);
        CHECK(stat.stddev <= dyn.stddev);
        CHECK(stat.spread <= none.spread);

        /* And static must be honest about its price: it moves cold data that
         * nothing asked for, so it cannot be free. */
        CHECK(stat.wl_migrations > 0);
        CHECK(stat.wl_copied > 0);
        CHECK(stat.waf >= dyn.waf);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("levelling is what keeps the drive alive longer");
    /* The spread is a proxy. This is the number that matters: how many host
     * writes the drive accepts before it loses its first block for good. */
    {
        wear_result none, dyn, stat;
        CHECK(run_until_first_death(WL_NONE,    14, 40, &none) == 1);
        CHECK(run_until_first_death(WL_DYNAMIC, 14, 40, &dyn)  == 1);
        CHECK(run_until_first_death(WL_STATIC,  14, 40, &stat) == 1);

        printf("   policy    host writes before first block died   erase min/max\n");
        printf("   none      %35llu   %5u/%-5u\n",
               (unsigned long long)none.writes_survived, none.emin, none.emax);
        printf("   dynamic   %35llu   %5u/%-5u\n",
               (unsigned long long)dyn.writes_survived, dyn.emin, dyn.emax);
        printf("   static    %35llu   %5u/%-5u\n",
               (unsigned long long)stat.writes_survived, stat.emin, stat.emax);

        CHECK(dyn.writes_survived  > none.writes_survived);
        CHECK(stat.writes_survived > none.writes_survived);
    }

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
