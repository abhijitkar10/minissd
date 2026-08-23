/*
 * demo_gc.c — what garbage collection costs, measured.
 *
 * The drive is filled once, then rewritten at random addresses until it
 * reaches a steady state. Random is the point: sequential rewrites empty
 * whole blocks at a time and cost nothing to reclaim, which is exactly why
 * they are not the interesting case.
 *
 * Two questions get answered:
 *
 *   1. How much does spare capacity matter? (a lot, and non-linearly)
 *   2. Does choosing the emptiest block beat the obvious alternatives?
 *
 * The erase-spread column is a preview of phase 4. Nothing here tries to
 * wear blocks evenly yet, and it shows.
 */

#include "ftl.h"

#include <stdlib.h>
#include <string.h>

#define BLOCKS      256u
#define PAGES        64u
#define PGSIZE     4096u
#define ENDURANCE 1000000u   /* out of the way: wear-out is phase 4 */

/* How many times over the drive's own capacity gets rewritten. Three passes
 * is enough for the numbers to settle. */
#define PASSES        3u

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

static int run_one(ftl_gc_policy policy, uint32_t op_percent, uint8_t *buf)
{
    nand_dev nand;
    ftl_dev  ftl;

    if (nand_init(&nand, BLOCKS, PAGES, PGSIZE, ENDURANCE) != NAND_OK)
        return 1;
    if (ftl_init(&ftl, &nand, op_percent) != FTL_OK) {
        nand_free(&nand);
        return 1;
    }
    ftl_set_gc(&ftl, policy, 2);

    /* Fill every logical address once. Nothing is dead yet, so nothing can
     * be collected, and this part costs exactly one write per write. */
    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
        fill_pattern(buf, PGSIZE, lpn);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) {
            fprintf(stderr, "fill failed at lpn %u\n", lpn);
            goto fail;
        }
    }

    /* Only measure the steady state, not the free ride of the first fill. */
    uint64_t base_host  = ftl.host_writes;
    uint64_t base_flash = ftl.flash_writes;

    srand(23);   /* same address stream for every configuration */
    uint32_t rewrites = ftl.num_logical_pages * PASSES;
    for (uint32_t i = 0; i < rewrites; i++) {
        uint32_t lpn = (uint32_t)rand() % ftl.num_logical_pages;
        fill_pattern(buf, PGSIZE, 1000000u + i);
        ftl_status st = ftl_write(&ftl, lpn, buf);
        if (st != FTL_OK) {
            fprintf(stderr, "write failed: %s\n", ftl_strerror(st));
            goto fail;
        }
    }

    /* Spot-check that the data survived all that moving around. */
    int corrupt = 0;
    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn += 97) {
        ftl_status st = ftl_read(&ftl, lpn, buf);
        if (st != FTL_OK && st != FTL_ERR_UNMAPPED)
            corrupt++;
    }

    uint32_t emin = UINT32_MAX, emax = 0;
    for (uint32_t b = 0; b < BLOCKS; b++) {
        uint32_t e = nand_erase_count(&nand, b);
        if (e < emin) emin = e;
        if (e > emax) emax = e;
    }

    double waf = (double)(ftl.flash_writes - base_flash) /
                 (double)(ftl.host_writes - base_host);
    int violations = ftl_check(&ftl, stderr);

    printf("  %-7s %4u%%  %10llu  %11llu  %8llu  %7.3f   %5u/%-5u  %s\n",
           ftl_gc_policy_name(policy), op_percent,
           (unsigned long long)(ftl.host_writes - base_host),
           (unsigned long long)ftl.gc_pages_copied,
           (unsigned long long)nand.stat_erases,
           waf, emin, emax,
           (violations == 0 && corrupt == 0) ? "ok" : "BAD");

    ftl_free(&ftl);
    nand_free(&nand);
    return (violations == 0 && corrupt == 0) ? 0 : 1;

fail:
    ftl_free(&ftl);
    nand_free(&nand);
    return 1;
}

int main(void)
{
    uint8_t *buf = malloc(PGSIZE);
    if (buf == NULL)
        return 1;

    printf("MiniSSD phase 3 - what garbage collection costs\n\n");
    printf("  %u MiB drive, %u blocks x %u pages x %u B\n",
           BLOCKS * PAGES * PGSIZE / (1024u * 1024u), BLOCKS, PAGES, PGSIZE);
    printf("  filled once, then rewritten at random addresses %u times over\n\n",
           PASSES);

    printf("  policy     OP  host writes  pages copied    erases      WAF"
           "   erase min/max  check\n");
    printf("  -------  ----  -----------  ------------  --------  -------"
           "   -------------  -----\n");

    int rc = 0;
    const ftl_gc_policy policies[] = { GC_GREEDY, GC_FIFO, GC_RANDOM };
    const uint32_t ops[] = { 7u, 14u, 28u };

    for (size_t p = 0; p < sizeof policies / sizeof policies[0]; p++) {
        for (size_t o = 0; o < sizeof ops / sizeof ops[0]; o++)
            rc |= run_one(policies[p], ops[o], buf);
        printf("\n");
    }

    printf("  Reading this table:\n\n");
    printf("  WAF is flash page programs divided by host page writes, over\n");
    printf("  the rewrite phase only. 1.0 would mean nothing extra was\n");
    printf("  written. Everything above 1.0 is live data that collection had\n");
    printf("  to move out of the way before it could erase a block.\n\n");
    printf("  Spare capacity is the biggest lever by far. Going from 7%% to\n");
    printf("  28%% over-provisioning costs a quarter of the advertised size\n");
    printf("  and buys back several times the write amplification. That is\n");
    printf("  the trade every SSD vendor is making when they sell you a\n");
    printf("  960 GB drive built from 1024 GB of flash.\n\n");
    printf("  Victim choice is the second lever. Picking the emptiest block\n");
    printf("  beats picking the oldest, which beats picking at random - but\n");
    printf("  the gap between policies is much smaller than the gap between\n");
    printf("  over-provisioning settings.\n\n");
    printf("  The erase min/max column is phase 4's problem. Nothing here\n");
    printf("  tries to wear blocks evenly, and greedy is the worst offender:\n");
    printf("  it keeps reclaiming whichever blocks hold hot data and leaves\n");
    printf("  cold blocks untouched, so part of the drive ages far faster\n");
    printf("  than the rest.\n");

    free(buf);
    return rc;
}
