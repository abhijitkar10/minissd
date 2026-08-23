/*
 * demo_fill.c — fill a drive until it gives up, and print what happened.
 *
 * Collection is switched OFF here on purpose. This is the "before" number:
 * with nothing reclaiming dead pages, the drive dies the moment it runs out
 * of free blocks, even though a large share of it is dead pages that could
 * be reused. This program measures exactly how large that share is.
 *
 * tools/demo_gc.c is the "after". Run both.
 */

#include "ftl.h"

#include <stdlib.h>
#include <string.h>

#define BLOCKS      256u
#define PAGES        64u
#define PGSIZE     4096u
#define ENDURANCE  3000u

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/* Run one drive to exhaustion. Returns 0 on success. */
static int run_one(uint32_t op_percent, uint8_t *buf)
{
    nand_dev nand;
    ftl_dev  ftl;

    if (nand_init(&nand, BLOCKS, PAGES, PGSIZE, ENDURANCE) != NAND_OK) {
        fprintf(stderr, "nand_init failed\n");
        return 1;
    }
    if (ftl_init(&ftl, &nand, op_percent) != FTL_OK) {
        fprintf(stderr, "ftl_init failed\n");
        nand_free(&nand);
        return 1;
    }
    /* A trigger of 0 means never collect. */
    if (ftl_set_gc(&ftl, GC_GREEDY, 0) != FTL_OK) {
        fprintf(stderr, "ftl_set_gc failed\n");
        ftl_free(&ftl);
        nand_free(&nand);
        return 1;
    }

    /* Step 1: write every logical address once, in order. This is the best
     * case for any SSD — a clean sequential fill. */
    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
        fill_pattern(buf, PGSIZE, lpn);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) {
            fprintf(stderr, "sequential fill failed at lpn %u\n", lpn);
            ftl_free(&ftl);
            nand_free(&nand);
            return 1;
        }
    }
    uint64_t sequential = ftl.host_writes;

    /* Step 2: keep overwriting random addresses. Every one of these consumes
     * a fresh physical page and kills the old one. Nothing is reclaimed. */
    srand(7);
    uint32_t seed = 1000000u;
    while (1) {
        uint32_t lpn = (uint32_t)rand() % ftl.num_logical_pages;
        fill_pattern(buf, PGSIZE, seed++);
        ftl_status st = ftl_write(&ftl, lpn, buf);
        if (st == FTL_ERR_NO_SPACE)
            break;
        if (st != FTL_OK) {
            fprintf(stderr, "unexpected: %s\n", ftl_strerror(st));
            ftl_free(&ftl);
            nand_free(&nand);
            return 1;
        }
    }

    /* Verify the drive is still correct before trusting any of its numbers. */
    int violations = ftl_check(&ftl, stderr);

    /* Find the block a greedy garbage collector would pick first: the one
     * with the fewest live pages, because that is the least copying per
     * block reclaimed. Its live count predicts what phase 3 will cost.
     * Reclaiming a block means copying its live pages elsewhere, so each
     * PAGES-page block only yields (PAGES - live) usable pages, and the
     * write amplification that implies is PAGES / (PAGES - live). */
    uint32_t best_victim = PAGES;
    for (uint32_t b = 0; b < BLOCKS; b++)
        if (ftl.block_live[b] < best_victim)
            best_victim = ftl.block_live[b];

    double predicted_waf = (best_victim < PAGES)
        ? (double)PAGES / (double)(PAGES - best_victim)
        : 0.0;

    double wasted = 1.0 - ftl_utilisation(&ftl);

    printf("  %3u%%  %10llu  %10llu  %8.3f  %9.1f%%  %8u  %8.2f  %s\n",
           op_percent,
           (unsigned long long)sequential,
           (unsigned long long)(ftl.host_writes - sequential),
           ftl_waf(&ftl),
           100.0 * wasted,
           best_victim,
           predicted_waf,
           violations == 0 ? "ok" : "INCONSISTENT");

    ftl_free(&ftl);
    nand_free(&nand);
    return violations == 0 ? 0 : 1;
}

int main(void)
{
    uint8_t *buf = malloc(PGSIZE);
    if (buf == NULL)
        return 1;

    printf("MiniSSD - filling a %u MiB drive with collection switched OFF\n\n",
           BLOCKS * PAGES * PGSIZE / (1024u * 1024u));
    printf("  %u blocks x %u pages x %u B\n\n", BLOCKS, PAGES, PGSIZE);
    printf("   OP    seq writes  overwrites       WAF   dead space  "
           "best vic  pred WAF  check\n");
    printf("  ----  ----------  ----------  --------  -----------  "
           "--------  --------  -----\n");

    int rc = 0;
    const uint32_t ops[] = { 7u, 14u, 28u };
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++)
        rc |= run_one(ops[i], buf);

    printf("\n  Reading this table:\n\n");
    printf("  WAF is 1.000 everywhere because nothing is copied yet. Every\n");
    printf("  host write cost exactly one flash program.\n\n");
    printf("  'dead space' is the share of the drive holding pages that are\n");
    printf("  dead but cannot be reused, because a page is only reusable\n");
    printf("  after the whole block around it is erased. That is the space\n");
    printf("  garbage collection wins back in phase 3.\n\n");
    printf("  'best vic' is the fewest live pages in any one block - the\n");
    printf("  block a greedy collector would reclaim first. It is never zero\n");
    printf("  here, because random overwrites scatter dead pages evenly\n");
    printf("  instead of emptying any single block. So phase 3 will have to\n");
    printf("  copy live data to reclaim anything, and 'pred WAF' is the\n");
    printf("  amplification that implies for the very first collection.\n");
    printf("  Phase 3's job is to beat that number. Run 'make demo' and\n");
    printf("  compare with the table from demo_gc, which has collection on.\n");

    free(buf);
    return rc;
}
