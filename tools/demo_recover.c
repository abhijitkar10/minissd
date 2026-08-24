/*
 * demo_recover.c — how long a drive takes to come back after a power cut,
 * and why real firmware refuses to do it this way.
 *
 * Recovery here is a full scan: read the spare bytes of every written page
 * on the drive, and for each logical page keep the physical copy with the
 * highest sequence number. It is simple, it needs nothing written in
 * advance, and it is correct even if the power went out in the middle of a
 * garbage collection.
 *
 * It is also linear in the size of the drive, which is fine at 8 MiB and
 * catastrophic at a terabyte. Part 3 works out how catastrophic.
 */

#include "ftl.h"

#include <stdlib.h>
#include <string.h>

#define BLOCKS     512u
#define PAGES       32u
#define PGSIZE     512u
#define ENDURANCE 1000000u
#define OP          20u

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/* Fill the drive to `fill_pct` of its capacity, rewrite a bit to leave stale
 * copies lying about, then pull the power and bring it back. */
static int run(uint32_t fill_pct, uint32_t rewrites, int narrate)
{
    nand_dev nand;
    ftl_dev  ftl;
    uint8_t  buf[PGSIZE];

    if (nand_init(&nand, BLOCKS, PAGES, PGSIZE, ENDURANCE) != NAND_OK)
        return 1;
    if (ftl_init(&ftl, &nand, OP) != FTL_OK) { nand_free(&nand); return 1; }
    ftl_set_gc(&ftl, GC_GREEDY, 2);

    uint32_t logical = ftl.num_logical_pages;
    uint32_t to_write = (uint32_t)((uint64_t)logical * fill_pct / 100u);

    uint32_t *expect = malloc((size_t)logical * sizeof(uint32_t));
    if (expect == NULL) return 1;
    for (uint32_t i = 0; i < logical; i++) expect[i] = UINT32_MAX;

    uint32_t seed = 0;
    for (uint32_t lpn = 0; lpn < to_write; lpn++) {
        fill_pattern(buf, PGSIZE, ++seed);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto fail;
        expect[lpn] = seed;
    }
    srand(53);
    for (uint32_t i = 0; i < rewrites && to_write > 0; i++) {
        uint32_t lpn = (uint32_t)rand() % to_write;
        fill_pattern(buf, PGSIZE, ++seed);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto fail;
        expect[lpn] = seed;
    }

    uint64_t live = 0;
    for (uint32_t i = 0; i < logical; i++)
        if (expect[i] != UINT32_MAX) live++;

    /* The power goes out. Every byte the firmware held in RAM is gone. */
    ftl_free(&ftl);

    if (ftl_recover(&ftl, &nand, OP, MAP_FULL, 0) != FTL_OK) {
        fprintf(stderr, "recovery failed\n");
        free(expect);
        nand_free(&nand);
        return 1;
    }

    /* Recovery is only worth timing if it was also correct. */
    uint32_t bad = 0;
    uint8_t want[PGSIZE];
    for (uint32_t lpn = 0; lpn < logical; lpn++) {
        ftl_status st = ftl_read(&ftl, lpn, buf);
        if (expect[lpn] == UINT32_MAX) {
            if (st != FTL_ERR_UNMAPPED) bad++;
            continue;
        }
        fill_pattern(want, PGSIZE, expect[lpn]);
        if (st != FTL_OK || memcmp(want, buf, PGSIZE) != 0) bad++;
    }
    int violations = ftl_check(&ftl, stderr);

    if (narrate) {
        printf("   the drive held %llu live logical pages when the power "
               "went\n", (unsigned long long)live);
        printf("   the scan read spare bytes from %llu pages across %llu "
               "blocks\n",
               (unsigned long long)ftl.rec_pages_scanned,
               (unsigned long long)ftl.rec_blocks_scanned);
        printf("   it found %llu data pages, of which %llu were stale copies\n",
               (unsigned long long)ftl.rec_data_pages,
               (unsigned long long)ftl.rec_stale_pages);
        printf("   every stale copy is an overwrite, or a relocation the\n");
        printf("   collector never got to finish - the sequence numbers say\n");
        printf("   which one the host was promised\n");
        printf("   it cost %.1f ms of flash time, and %u of %u pages came\n"
               "   back wrong\n\n",
               (double)ftl.rec_us / 1000.0, bad, logical);
    } else {
        printf("  %5u%%  %10llu  %11llu  %10llu  %9.1f  %s\n",
               fill_pct,
               (unsigned long long)live,
               (unsigned long long)ftl.rec_pages_scanned,
               (unsigned long long)ftl.rec_stale_pages,
               (double)ftl.rec_us / 1000.0,
               (bad == 0 && violations == 0) ? "ok" : "BAD");
    }

    free(expect);
    ftl_free(&ftl);
    nand_free(&nand);
    return (bad == 0 && violations == 0) ? 0 : 1;

fail:
    fprintf(stderr, "workload failed\n");
    free(expect);
    ftl_free(&ftl);
    nand_free(&nand);
    return 1;
}

/* What a full scan would cost on a drive of a given size. */
static void project(uint64_t capacity_bytes, uint32_t page_size, uint32_t ways)
{
    uint64_t pages = capacity_bytes / page_size;
    double serial_s = (double)pages * NAND_READ_OOB_US / 1e6;
    double actual_s = serial_s / (double)ways;

    printf("  %6llu GB  %13llu  %12.0f s  %10.1f s  %9.1f min\n",
           (unsigned long long)(capacity_bytes / (1024ull * 1024 * 1024)),
           (unsigned long long)pages,
           serial_s, actual_s, actual_s / 60.0);
}

int main(void)
{
    printf("MiniSSD phase 7 - power-loss recovery\n\n");
    printf("  %u MiB drive, %u blocks x %u pages x %u B, %u%% "
           "over-provisioning\n\n",
           BLOCKS * PAGES * PGSIZE / (1024u * 1024u), BLOCKS, PAGES,
           PGSIZE, OP);

    int rc = 0;

    printf("  Part 1 - one crash, in detail\n\n");
    rc |= run(100u, 20000u, 1);

    printf("  Part 2 - what the scan costs as the drive fills up\n\n");
    printf("   full  live pages  pages scanned  stale found  scan (ms)  check\n");
    printf("  -----  ----------  -------------  -----------  ---------  -----\n");
    const uint32_t fills[] = { 10u, 25u, 50u, 75u, 100u };
    for (size_t i = 0; i < sizeof fills / sizeof fills[0]; i++)
        rc |= run(fills[i], 5000u, 0);

    printf("\n  Part 3 - the same approach on a real drive (4 KB pages)\n");
    printf("           assuming 16 NAND dies read in parallel\n\n");
    printf("  capacity     pages to read    serial time   16 ways in "
           "parallel\n");
    printf("  --------  ---------------  -------------  ----------  "
           "-----------\n");
    project(128ull * 1024 * 1024 * 1024, 4096, 16);
    project(512ull * 1024 * 1024 * 1024, 4096, 16);
    project(1024ull * 1024 * 1024 * 1024, 4096, 16);
    project(4096ull * 1024 * 1024 * 1024, 4096, 16);

    printf("\n  Reading these tables:\n\n");
    printf("  Part 2 shows the scan cost tracking how much has been written,\n");
    printf("  not how big the drive is. Pages are programmed in order within\n");
    printf("  a block, so the first page with no metadata in its spare bytes\n");
    printf("  is the end of that block and there is no reason to read past\n");
    printf("  it. An empty drive costs one read per block; a full one costs\n");
    printf("  one per page.\n\n");
    printf("  The stale column is the interesting one. Those are pages that\n");
    printf("  still carry a valid logical page number but have been\n");
    printf("  superseded - left behind by an overwrite, or by a relocation\n");
    printf("  the collector was partway through when the power went. The\n");
    printf("  sequence number is what settles it, and it is why a crash in\n");
    printf("  the middle of garbage collection is not a special case here.\n\n");
    printf("  Part 3 is why no shipping drive does this. Even reading 16\n");
    printf("  dies at once, a full scan of a 1 TB drive takes about eight\n");
    printf("  minutes - and it would happen after every unclean shutdown,\n");
    printf("  while the operating system waits. Real firmware writes a\n");
    printf("  checkpoint of its state periodically and only replays what\n");
    printf("  changed since, turning a whole-drive scan into a short one.\n");
    printf("  That is the obvious next thing to build, and this table is\n");
    printf("  the argument for it.\n");

    return rc;
}
