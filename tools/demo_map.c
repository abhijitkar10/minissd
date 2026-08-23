/*
 * demo_map.c — what the mapping table costs in DRAM, and what moving it onto
 * the flash costs in everything else.
 *
 * The mapping table is 4 bytes per logical page. That is nothing at the
 * sizes this simulator runs at and impossible at real ones: a 1 TB drive
 * with 4 KB pages has 256 million logical pages, so a fully resident table
 * wants a gigabyte of controller DRAM. Controllers have tens of megabytes.
 *
 * So the table goes on the flash, cut into map pages, with a directory in
 * RAM saying where each one is and a bounded cache of the pages themselves.
 * Part A measures what that trade actually costs at several cache sizes.
 * Part B works out what the same design would need for a real drive.
 *
 * Latency is measured per command through the NVMe path, so it includes
 * whatever else that command happened to trigger — a cache miss, a map page
 * write-back, a garbage collection. That is the honest way to see a tail.
 */

#include "nvme.h"
#include "metrics.h"

#include <stdlib.h>
#include <string.h>

/* 512-byte pages keep the simulated drive small while still giving the
 * mapping table enough map pages for a cache curve to mean anything. A
 * 512 B page holds 128 mappings, so a 32 MiB drive needs ~430 of them.
 * The DRAM ratios are structural and do not depend on that choice; Part B
 * redoes the arithmetic at a realistic 4 KB. */
#define BLOCKS     1024u
#define PAGES        64u
#define PGSIZE      512u
#define ENDURANCE 1000000u
#define OP           20u
#define QDEPTH       64u

#define HOST_MEM  (1024u * 1024u)
#define BUF_A      0x1000u
#define BUF_B      0x9000u

#define REWRITES  120000u

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

typedef struct {
    uint64_t dram_mapping, dram_total;
    double   hit_rate, waf;
    uint64_t map_reads, map_writes, compactions;
    uint32_t rd_p50, rd_p99, rd_max;
    uint32_t wr_p50, wr_p99, wr_max;
    double   rd_mean, wr_mean;
} row;

/* cache_pages of 0 means "keep the whole table resident". */
static int run(uint32_t cache_pages, uint8_t *host, row *out)
{
    nand_dev  nand;
    ftl_dev   ftl;
    nvme_ctrl ctrl;
    latency_rec rd, wr;

    if (nand_init(&nand, BLOCKS, PAGES, PGSIZE, ENDURANCE) != NAND_OK)
        return 0;
    if (ftl_init(&ftl, &nand, OP) != FTL_OK) { nand_free(&nand); return 0; }
    ftl_set_gc(&ftl, GC_GREEDY, 2);
    ftl_set_wl(&ftl, WL_DYNAMIC, 16);

    if (cache_pages > 0 &&
        ftl_set_map(&ftl, MAP_CACHED, cache_pages) != FTL_OK) {
        ftl_free(&ftl); nand_free(&nand);
        return 0;
    }
    if (nvme_init(&ctrl, &ftl, host, HOST_MEM, QDEPTH, 4096u) != NVME_OK) {
        ftl_free(&ftl); nand_free(&nand);
        return 0;
    }
    if (!lat_init(&rd, REWRITES) || !lat_init(&wr, REWRITES + 200000u))
        return 0;

    nvme_sqe cmd;

    /* Fill the drive once. Not measured: an empty drive cannot collect, so
     * including it would flatter every latency number. */
    for (uint32_t lba = 0; lba < ctrl.ns_size_lbas; lba++) {
        fill_pattern(host + BUF_A, PGSIZE, lba);
        nvme_build_rw(&cmd, NVME_CMD_WRITE, 1, 1, lba, 1, BUF_A, 0);
        if (nvme_execute(&ctrl, &cmd) != NVME_SC_SUCCESS) goto fail;
    }

    ctrl.lat_read  = &rd;
    ctrl.lat_write = &wr;
    uint64_t base_host = ftl.host_writes, base_flash = ftl.flash_writes;

    srand(41);
    for (uint32_t i = 0; i < REWRITES; i++) {
        uint32_t lba = (uint32_t)rand() % (uint32_t)ctrl.ns_size_lbas;
        if (i % 4 == 0) {
            nvme_build_rw(&cmd, NVME_CMD_READ, 2, 1, lba, 1, BUF_B, 0);
        } else {
            fill_pattern(host + BUF_A, PGSIZE, 700000u + i);
            nvme_build_rw(&cmd, NVME_CMD_WRITE, 2, 1, lba, 1, BUF_A, 0);
        }
        if (nvme_execute(&ctrl, &cmd) != NVME_SC_SUCCESS) goto fail;
    }

    out->waf = (double)(ftl.flash_writes - base_flash) /
               (double)(ftl.host_writes - base_host);
    out->dram_total = ftl_dram_bytes(&ftl, &out->dram_mapping, NULL, NULL);
    out->hit_rate   = ftl_map_hit_rate(&ftl);
    out->map_reads  = ftl.map_reads;
    out->map_writes = ftl.map_writes;
    out->compactions= ftl.map_compactions;
    out->rd_p50 = lat_pct(&rd, 50.0);  out->rd_p99 = lat_pct(&rd, 99.0);
    out->wr_p50 = lat_pct(&wr, 50.0);  out->wr_p99 = lat_pct(&wr, 99.0);
    out->rd_max = rd.max;              out->wr_max = wr.max;
    out->rd_mean = lat_mean(&rd);      out->wr_mean = lat_mean(&wr);

    lat_free(&rd); lat_free(&wr);
    nvme_free(&ctrl); ftl_free(&ftl); nand_free(&nand);
    return 1;

fail:
    fprintf(stderr, "workload failed at cache=%u\n", cache_pages);
    lat_free(&rd); lat_free(&wr);
    nvme_free(&ctrl); ftl_free(&ftl); nand_free(&nand);
    return 0;
}

/* What the same design would need for a drive of a given size. */
static void project(uint64_t capacity_bytes, uint32_t page_size,
                    uint32_t op_percent, uint32_t cache_pages)
{
    uint64_t logical  = capacity_bytes / page_size;
    uint64_t physical = logical * (100u + op_percent) / 100u;
    uint32_t per_map  = page_size / 4u;
    uint64_t map_pages = (logical + per_map - 1u) / per_map;

    uint64_t full   = logical * 4u;
    uint64_t gtd    = map_pages * 4u;
    uint64_t cache  = (uint64_t)cache_pages * (page_size + 13u);
    uint64_t cached = gtd + cache;
    uint64_t bitmap = (physical + 7u) / 8u;

    printf("  %6llu GB  %8llu  %10.1f MiB  %8.1f MiB  %7.1f MiB  %6.1fx  "
           "%8.3f%%\n",
           (unsigned long long)(capacity_bytes / (1024ull * 1024 * 1024)),
           (unsigned long long)map_pages,
           (double)full / (1024.0 * 1024.0),
           (double)cached / (1024.0 * 1024.0),
           (double)bitmap / (1024.0 * 1024.0),
           (double)full / (double)cached,
           100.0 * (double)cache_pages / (double)map_pages);
}

int main(void)
{
    uint8_t *host = calloc(HOST_MEM, 1);
    if (host == NULL)
        return 1;

    printf("MiniSSD phase 6 - the mapping table\n\n");
    printf("  %u MiB drive, %u blocks x %u pages x %u B, %u%% "
           "over-provisioning\n",
           BLOCKS * PAGES * PGSIZE / (1024u * 1024u), BLOCKS, PAGES,
           PGSIZE, OP);
    printf("  filled once, then %u random operations (3 writes per read)\n\n",
           REWRITES);

    printf("  Part A - measured: keeping the table in RAM against paging it\n\n");

    row rows[5];
    const uint32_t caches[] = { 0u, 4u, 16u, 64u, 256u };
    const size_t ncaches = sizeof caches / sizeof caches[0];
    int ok[5];

    for (size_t i = 0; i < ncaches; i++) {
        memset(&rows[i], 0, sizeof rows[i]);
        ok[i] = run(caches[i], host, &rows[i]);
    }

    printf("   cache  mapping DRAM  hit rate  map rd/op  map wr/op  "
           "compactions    WAF\n");
    printf("   -----  ------------  --------  ---------  ---------  "
           "-----------  -----\n");
    for (size_t i = 0; i < ncaches; i++) {
        if (!ok[i]) continue;
        double per = (double)REWRITES;
        if (caches[i] == 0)
            printf("   %5s  %9llu B   %7.2f%%  %9s  %9s  %11s  %5.3f\n",
                   "all", (unsigned long long)rows[i].dram_mapping, 100.0,
                   "-", "-", "-", rows[i].waf);
        else
            printf("   %5u  %9llu B   %7.2f%%  %9.2f  %9.2f  %11llu  %5.3f\n",
                   caches[i], (unsigned long long)rows[i].dram_mapping,
                   100.0 * rows[i].hit_rate,
                   (double)rows[i].map_reads / per,
                   (double)rows[i].map_writes / per,
                   (unsigned long long)rows[i].compactions, rows[i].waf);
    }

    printf("\n   command latency, microseconds of simulated flash time\n\n");
    printf("   cache   read p50  read p99  read max    write p50  write p99  "
           "write max\n");
    printf("   -----   --------  --------  --------    ---------  ---------  "
           "---------\n");
    for (size_t i = 0; i < ncaches; i++) {
        if (!ok[i]) continue;
        char name[8];
        if (caches[i] == 0) snprintf(name, sizeof name, "all");
        else                snprintf(name, sizeof name, "%u", caches[i]);
        printf("   %5s   %8u  %8u  %8u    %9u  %9u  %9u\n",
               name, rows[i].rd_p50, rows[i].rd_p99, rows[i].rd_max,
               rows[i].wr_p50, rows[i].wr_p99, rows[i].wr_max);
    }

    printf("\n  Part B - projected: what this design needs for a real drive\n");
    printf("           (4 KB pages, 14%% over-provisioning, 4096-page cache)\n\n");
    printf("   capacity  map pages   table in RAM     paged   live bitmap  "
           "saving   coverage\n");
    printf("   --------  ---------  -------------  --------  -----------  "
           "------  ---------\n");
    project(128ull * 1024 * 1024 * 1024, 4096, 14, 4096);
    project(256ull * 1024 * 1024 * 1024, 4096, 14, 4096);
    project(512ull * 1024 * 1024 * 1024, 4096, 14, 4096);
    project(1024ull * 1024 * 1024 * 1024, 4096, 14, 4096);
    project(4096ull * 1024 * 1024 * 1024, 4096, 14, 4096);

    printf("\n  Reading these tables:\n\n");
    printf("  Part A is the trade. A resident table never misses, so it has\n");
    printf("  no map traffic at all. Paging it cuts the DRAM sharply and\n");
    printf("  buys back flash reads on every miss and flash writes whenever\n");
    printf("  a modified map page is evicted - which means a read can cause\n");
    printf("  a write. The WAF column moves too, because the map region\n");
    printf("  takes its blocks out of the spare pool and the collector is\n");
    printf("  left with less room.\n\n");
    printf("  The hit rate is generous and it is worth knowing why: a single\n");
    printf("  host write touches the same map page three times - read the\n");
    printf("  old mapping, clear it, write the new one - so two of those are\n");
    printf("  hits no matter how small the cache is. 'map rd/op' is the\n");
    printf("  honest cost measure, and it falls steadily with cache size.\n\n");
    printf("  The read median moves in steps rather than smoothly, because a\n");
    printf("  read only has three possible costs: 50 us if the mapping is\n");
    printf("  cached, 100 us if it has to be fetched, and 600 us if fetching\n");
    printf("  it first forced a modified map page out to flash. The median\n");
    printf("  sits on whichever of those three the workload lands on most,\n");
    printf("  so it jumps between plateaus instead of drifting.\n\n");
    printf("  The write tail is the garbage collector. A write costs 500 us\n");
    printf("  when it just programs a page, and tens of milliseconds when it\n");
    printf("  is the unlucky one that had to reclaim a block first. That gap\n");
    printf("  between p50 and p99 is what a user actually feels, and it is\n");
    printf("  invisible in an average.\n\n");
    printf("  Part B is why any of this matters. At 1 TB a resident table\n");
    printf("  wants a gigabyte of controller DRAM, which no controller has.\n");
    printf("  The paged design needs about seventeen megabytes for the same\n");
    printf("  drive, and the directory that makes it possible is only one\n");
    printf("  megabyte of that.\n\n");
    printf("  The live-page bitmap column is the next thing that would have\n");
    printf("  to move. It is one bit per physical page, which is already\n");
    printf("  eight times cheaper than the byte-per-page version this\n");
    printf("  project started with, and it is still the largest structure\n");
    printf("  left in RAM at 1 TB. Paging it is the same exercise again.\n");

    free(host);
    return 0;
}
