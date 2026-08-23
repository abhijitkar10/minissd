/*
 * demo_wl.c — what wear levelling buys, and what it costs.
 *
 * Flash blocks die after a fixed number of erases. A collector that only
 * ever reclaims whichever blocks hold data being rewritten will wear those
 * blocks out while blocks holding cold data sit untouched at zero erases.
 * The drive then loses capacity while most of its endurance is still unused.
 *
 * The workload here is deliberately skewed: 90% of writes land in 10% of the
 * address space. That is much closer to real life than uniform random, and
 * it is the case wear levelling exists for. Under a uniform workload every
 * block is hot and there is nothing to level.
 *
 * Two measurements:
 *
 *   Part A  how evenly the drive wears, and what that evenness costs in
 *           write amplification.
 *   Part B  the number that actually matters - how many host writes the
 *           drive accepts before it loses its first block for good.
 */

#include "ftl.h"

#include <stdlib.h>
#include <string.h>

#define BLOCKS      256u
#define PAGES        64u
#define PGSIZE     1024u

#define HOT_SHARE     10u   /* the hot region is 1/10th of the drive ... */
#define HOT_ODDS      90u   /* ... and takes 90% of the writes */

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/* Skewed address picker: mostly hot, occasionally anywhere. */
static uint32_t pick_lpn(uint32_t logical)
{
    uint32_t hot = logical / HOT_SHARE;
    if (hot == 0) hot = 1;
    if ((uint32_t)rand() % 100u < HOT_ODDS)
        return (uint32_t)rand() % hot;
    return (uint32_t)rand() % logical;
}

/* Fill once, then rewrite `passes` times over. */
static int run_spread(ftl_wl_policy wl, uint32_t op, uint32_t passes,
                      uint8_t *buf)
{
    nand_dev nand;
    ftl_dev  ftl;

    if (nand_init(&nand, BLOCKS, PAGES, PGSIZE, 1000000u) != NAND_OK)
        return 1;
    if (ftl_init(&ftl, &nand, op) != FTL_OK) { nand_free(&nand); return 1; }
    ftl_set_gc(&ftl, GC_GREEDY, 2);
    ftl_set_wl(&ftl, wl, 16);

    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
        fill_pattern(buf, PGSIZE, lpn);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto fail;
    }

    uint64_t base_host  = ftl.host_writes;
    uint64_t base_flash = ftl.flash_writes;

    srand(31);
    uint32_t rewrites = ftl.num_logical_pages * passes;
    for (uint32_t i = 0; i < rewrites; i++) {
        fill_pattern(buf, PGSIZE, 2000000u + i);
        if (ftl_write(&ftl, pick_lpn(ftl.num_logical_pages), buf) != FTL_OK)
            goto fail;
    }

    uint32_t emin, emax;
    uint32_t spread = ftl_erase_spread(&ftl, &emin, &emax);
    double waf = (double)(ftl.flash_writes - base_flash) /
                 (double)(ftl.host_writes - base_host);
    int violations = ftl_check(&ftl, stderr);

    /* Blocks that have never been erased are pure wasted endurance. */
    uint32_t untouched = 0;
    for (uint32_t b = 0; b < BLOCKS; b++)
        if (nand_erase_count(&nand, b) == 0) untouched++;

    printf("  %-8s %6u/%-6u %7u  %7.2f  %7.3f  %11llu  %10llu  %6u  %s\n",
           ftl_wl_policy_name(wl), emin, emax, spread,
           ftl_erase_stddev(&ftl), waf,
           (unsigned long long)ftl.gc_pages_copied,
           (unsigned long long)ftl.wl_pages_copied, untouched,
           violations == 0 ? "ok" : "BAD");

    ftl_free(&ftl);
    nand_free(&nand);
    return violations;

fail:
    fprintf(stderr, "workload failed\n");
    ftl_free(&ftl);
    nand_free(&nand);
    return 1;
}

/* Write until the first block dies of old age. */
static int run_lifetime(ftl_wl_policy wl, uint32_t op, uint32_t endurance,
                        uint8_t *buf, uint64_t *baseline)
{
    nand_dev nand;
    ftl_dev  ftl;

    if (nand_init(&nand, BLOCKS, PAGES, PGSIZE, endurance) != NAND_OK)
        return 1;
    if (ftl_init(&ftl, &nand, op) != FTL_OK) { nand_free(&nand); return 1; }
    ftl_set_gc(&ftl, GC_GREEDY, 2);
    ftl_set_wl(&ftl, wl, 16);

    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
        fill_pattern(buf, PGSIZE, lpn);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) break;
    }

    srand(37);
    for (uint64_t i = 0; i < 20000000u; i++) {
        if (ftl.bad_blocks_found > 0)
            break;
        fill_pattern(buf, PGSIZE, (uint32_t)i + 3000000u);
        if (ftl_write(&ftl, pick_lpn(ftl.num_logical_pages), buf) != FTL_OK)
            break;
    }

    uint32_t emin, emax;
    (void)ftl_erase_spread(&ftl, &emin, &emax);

    double relative = (*baseline == 0) ? 1.0
                    : (double)ftl.host_writes / (double)*baseline;
    if (*baseline == 0)
        *baseline = ftl.host_writes;

    printf("  %-8s %14llu  %8.2fx  %6u/%-6u  %10llu\n",
           ftl_wl_policy_name(wl),
           (unsigned long long)ftl.host_writes, relative, emin, emax,
           (unsigned long long)ftl.wl_pages_copied);

    ftl_free(&ftl);
    nand_free(&nand);
    return 0;
}

int main(void)
{
    uint8_t *buf = malloc(PGSIZE);
    if (buf == NULL)
        return 1;

    printf("MiniSSD phase 4 - wear levelling\n\n");
    printf("  %u MiB drive, %u blocks x %u pages x %u B, 14%% "
           "over-provisioning\n",
           BLOCKS * PAGES * PGSIZE / (1024u * 1024u), BLOCKS, PAGES, PGSIZE);
    printf("  skewed workload: %u%% of writes land in %u%% of the addresses\n\n",
           HOT_ODDS, 100u / HOT_SHARE);

    int rc = 0;
    const ftl_wl_policy policies[] = { WL_NONE, WL_DYNAMIC, WL_STATIC };

    printf("  Part A - how evenly the drive wears, after 4 passes\n\n");
    printf("  policy    erase min/max  spread   stddev      WAF  "
           "total copied  cold moved  unworn  check\n");
    printf("  --------  -------------  ------  -------  -------  "
           "------------  ----------  ------  -----\n");
    for (size_t i = 0; i < sizeof policies / sizeof policies[0]; i++)
        rc |= run_spread(policies[i], 14, 4, buf);

    printf("\n  Part B - host writes accepted before the first block died\n");
    printf("           (endurance cut to 60 erases so this finishes)\n\n");
    printf("  policy     host writes  vs baseline  erase min/max  cold moved\n");
    printf("  --------  ------------  -----------  -------------  ----------\n");
    uint64_t baseline = 0;
    for (size_t i = 0; i < sizeof policies / sizeof policies[0]; i++)
        rc |= run_lifetime(policies[i], 14, 60, buf, &baseline);

    printf("\n  Reading these tables:\n\n");
    printf("  'unworn' counts blocks that have never been erased even once.\n");
    printf("  Every one of those is endurance the drive paid for and is not\n");
    printf("  using. Dynamic levelling alone cannot fix them: a block holding\n");
    printf("  cold data is never freed, so it never comes up for reuse.\n\n");
    printf("  Static levelling is the only mechanism that moves data nobody\n");
    printf("  asked to move, which is why it is the only one that flattens\n");
    printf("  the spread properly.\n\n");
    printf("  The surprise is in the 'total copied' column. Static moves tens\n");
    printf("  of thousands of cold pages, yet its write amplification barely\n");
    printf("  moves. The copying is not extra - it substitutes. Emptying a\n");
    printf("  cold block hands the collector a block that costs nothing to\n");
    printf("  reclaim later, so collection does correspondingly less work.\n");
    printf("  Levelling pays for itself here; on a workload with less skew it\n");
    printf("  would not.\n\n");
    printf("  Part B is the honest bottom line. Evenness is a proxy; what a\n");
    printf("  drive owner cares about is how long the drive lasts.\n");

    free(buf);
    return rc;
}
