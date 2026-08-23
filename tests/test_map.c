/*
 * test_map.c — the mapping cache, and the latency recorder that measures
 * what it costs.
 *
 * The claim being tested is narrow and important: moving the mapping table
 * onto the flash must change where the table lives and nothing else. The
 * drive must store exactly the same thing, and the host must not be able to
 * tell the difference except by timing.
 */

#include "ftl.h"
#include "metrics.h"
#include "test.h"

#include <stdlib.h>
#include <string.h>

/* 256 blocks x 32 pages x 512 B. At 4-byte entries a 512 B map page holds
 * 128 mappings, so the table is 52 map pages — enough that a small cache is
 * genuinely small. */
#define T_BLOCKS  256u
#define T_PAGES    32u
#define T_PGSIZE  512u
#define T_ENDUR 1000000u
#define T_OP       20u

static void pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/* Run one workload and report what it cost. Everything except the mapping
 * configuration is identical between runs, including the address stream. */
typedef struct {
    double   hit_rate;
    uint64_t map_reads, map_writes, map_evictions, map_compactions;
    uint64_t dram, dram_mapping;
    double   waf;
    uint32_t final_hash;
    int      violations;
} map_run;

/* A fingerprint of everything the host can see: for every logical page,
 * whether it is mapped and, if so, its contents.
 *
 * Deliberately not a fingerprint of the physical addresses. Those legitimately
 * differ between the two modes, because the map region takes blocks out of
 * the spare pool and the collector therefore makes different choices. What
 * must not differ is the data. */
static uint32_t hash_contents(ftl_dev *f)
{
    uint8_t page[T_PGSIZE];
    uint32_t h = 2166136261u;

    for (uint32_t lpn = 0; lpn < f->num_logical_pages; lpn++) {
        ftl_status st = ftl_read(f, lpn, page);
        h ^= (st == FTL_OK) ? 1u : 2u;
        h *= 16777619u;
        if (st != FTL_OK)
            continue;
        for (size_t i = 0; i < sizeof page; i++) {
            h ^= page[i];
            h *= 16777619u;
        }
    }
    return h;
}

static int run_map(ftl_map_mode mode, uint32_t cache_pages, uint32_t ops,
                   int random_addresses, map_run *out)
{
    nand_dev nand;
    ftl_dev  ftl;
    uint8_t  buf[T_PGSIZE];

    if (nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR) != NAND_OK)
        return 0;
    if (ftl_init(&ftl, &nand, T_OP) != FTL_OK) { nand_free(&nand); return 0; }
    if (ftl_set_map(&ftl, mode, cache_pages) != FTL_OK) goto fail;

    for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
        pattern(buf, sizeof buf, lpn);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto fail;
    }

    srand(17);
    for (uint32_t i = 0; i < ops; i++) {
        uint32_t lpn = random_addresses
            ? (uint32_t)rand() % ftl.num_logical_pages
            : i % ftl.num_logical_pages;
        pattern(buf, sizeof buf, 900000u + i);
        if (ftl_write(&ftl, lpn, buf) != FTL_OK) goto fail;
    }

    out->hit_rate       = ftl_map_hit_rate(&ftl);
    out->map_reads      = ftl.map_reads;
    out->map_writes     = ftl.map_writes;
    out->map_evictions  = ftl.map_evictions;
    out->map_compactions= ftl.map_compactions;
    out->waf            = ftl_waf(&ftl);
    out->dram           = ftl_dram_bytes(&ftl, &out->dram_mapping, NULL, NULL);
    out->violations     = ftl_check(&ftl, stdout);
    out->final_hash     = hash_contents(&ftl);   /* after the counters */

    ftl_free(&ftl);
    nand_free(&nand);
    return 1;

fail:
    ftl_free(&ftl);
    nand_free(&nand);
    return 0;
}

int main(void)
{
    nand_dev nand;
    ftl_dev  ftl;
    uint8_t  wbuf[T_PGSIZE], rbuf[T_PGSIZE];

    printf("MiniSSD phase 6 - mapping cache and latency\n");

    /* ------------------------------------------------------------------ */
    TEST_CASE("the latency recorder reports percentiles, not just averages");
    {
        latency_rec rec;
        CHECK(lat_init(&rec, 1000) == 1);
        /* 99 fast samples and one very slow one: the mean barely moves, the
         * p99 tells the truth. This is the whole reason for the module. */
        for (uint32_t i = 0; i < 99; i++)
            lat_add(&rec, 500);
        lat_add(&rec, 40000);

        CHECK(rec.seen == 100);
        CHECK(rec.min == 500);
        CHECK(rec.max == 40000);
        CHECK(lat_pct(&rec, 50.0) == 500);
        CHECK(lat_pct(&rec, 99.0) == 500);
        CHECK(lat_pct(&rec, 100.0) == 40000);
        CHECK(lat_mean(&rec) > 500.0 && lat_mean(&rec) < 1000.0);

        lat_reset(&rec);
        CHECK(rec.seen == 0);
        for (uint32_t i = 1; i <= 100; i++)
            lat_add(&rec, i);
        CHECK(lat_pct(&rec, 50.0) == 50);
        CHECK(lat_pct(&rec, 99.0) == 99);
        CHECK(lat_pct(&rec, 1.0) == 1);
        lat_free(&rec);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("switching the table onto flash is only allowed before writes");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    pattern(wbuf, sizeof wbuf, 1);
    CHECK_FTL(ftl_write(&ftl, 0, wbuf), FTL_OK);
    CHECK_FTL(ftl_set_map(&ftl, MAP_CACHED, 8), FTL_ERR_BOUNDS);
    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("the table is cut into map pages and the full copy is released");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    uint32_t free_before = ftl.free_count;
    CHECK_FTL(ftl_set_map(&ftl, MAP_CACHED, 8), FTL_OK);

    CHECK(ftl.entries_per_map == T_PGSIZE / 4u);
    CHECK(ftl.num_map_pages ==
          (ftl.num_logical_pages + ftl.entries_per_map - 1u) /
          ftl.entries_per_map);
    CHECK(ftl.l2p == NULL);                 /* actually released, not hidden */
    CHECK(ftl.cmt_slots == 8);
    CHECK(ftl.free_count < free_before);    /* the map region came from spare */
    CHECK(ftl.map_half_blocks >= 1);

    /* The blocks it took are marked reserved, so collection can never pick
     * one as a victim and erase the mapping table. */
    uint32_t reserved = 0;
    for (uint32_t b = 0; b < T_BLOCKS; b++)
        if (ftl.block_reserved[b]) reserved++;
    CHECK(reserved == ftl.map_half_blocks * 2u);
    CHECK(free_before - ftl.free_count == reserved);

    /* ------------------------------------------------------------------ */
    TEST_CASE("a page written before its map page existed still reads back");
    pattern(wbuf, sizeof wbuf, 55);
    CHECK_FTL(ftl_write(&ftl, 1000, wbuf), FTL_OK);
    CHECK_FTL(ftl_read(&ftl, 1000, rbuf), FTL_OK);
    CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
    CHECK(ftl_lookup(&ftl, 1000) != FTL_PPA_NONE);
    CHECK(ftl_lookup(&ftl, 1001) == FTL_PPA_NONE);
    CHECK_CONSISTENT_MAP(&ftl);

    TEST_CASE("evicting a modified map page writes it out - a read can write");
    {
        /* Touch more distinct map pages than the cache can hold. Each new
         * one evicts an older one, and the older ones are dirty because
         * they were just written to. */
        uint64_t writes_before = ftl.map_writes;
        for (uint32_t i = 0; i < 20; i++) {
            pattern(wbuf, sizeof wbuf, 200 + i);
            CHECK_FTL(ftl_write(&ftl, i * ftl.entries_per_map, wbuf), FTL_OK);
        }
        CHECK(ftl.map_evictions > 0);
        CHECK(ftl.map_writes > writes_before);

        /* Now read them all back, in the same order. Every one is a cache
         * miss, so every one costs a flash read. */
        uint64_t reads_before = ftl.map_reads;
        for (uint32_t i = 0; i < 20; i++) {
            pattern(wbuf, sizeof wbuf, 200 + i);
            CHECK_FTL(ftl_read(&ftl, i * ftl.entries_per_map, rbuf), FTL_OK);
            CHECK(memcmp(wbuf, rbuf, sizeof wbuf) == 0);
        }
        CHECK(ftl.map_reads > reads_before);
    }
    CHECK_CONSISTENT_MAP(&ftl);

    TEST_CASE("flushing writes every modified map page back");
    CHECK_FTL(ftl_flush_map(&ftl), FTL_OK);
    for (uint32_t s = 0; s < ftl.cmt_slots; s++)
        CHECK(ftl.cmt_dirty[s] == 0);
    ftl_free(&ftl);
    nand_free(&nand);

    /* ------------------------------------------------------------------ */
    TEST_CASE("the cache changes where the table lives, and nothing else");
    /* Identical drive, identical address stream, identical everything —
     * except that one run keeps the table in RAM and the other on flash.
     * The resulting mapping must be byte for byte the same. */
    {
        map_run full, cached;
        CHECK(run_map(MAP_FULL,   0, 4000, 1, &full)   == 1);
        CHECK(run_map(MAP_CACHED, 8, 4000, 1, &cached) == 1);

        CHECK(full.violations == 0);
        CHECK(cached.violations == 0);

        /* The host cannot tell the two modes apart by reading. */
        CHECK(full.final_hash == cached.final_hash);
        printf("   contents fingerprint %08x in both modes\n",
               full.final_hash);

        /* It can tell them apart by counting writes. The map region came out
         * of the spare blocks, so the collector has less room and copies
         * more. That is the real price of the memory saving, alongside the
         * misses, and it should never come out cheaper. */
        CHECK(cached.waf >= full.waf);
        printf("   WAF %.3f resident vs %.3f cached "
               "(the map region costs spare capacity)\n",
               full.waf, cached.waf);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("the saving is real, and the miss cost is real too");
    {
        map_run full, cached;
        CHECK(run_map(MAP_FULL,   0, 4000, 1, &full)   == 1);
        CHECK(run_map(MAP_CACHED, 8, 4000, 1, &cached) == 1);

        CHECK(cached.dram_mapping < full.dram_mapping);
        CHECK(cached.dram < full.dram);
        CHECK(cached.map_reads > 0);        /* misses cost flash reads */
        CHECK(full.map_reads == 0);         /* nothing to miss */

        printf("   mapping DRAM %llu B resident vs %llu B cached (%.1fx less)"
               "\n",
               (unsigned long long)full.dram_mapping,
               (unsigned long long)cached.dram_mapping,
               (double)full.dram_mapping / (double)cached.dram_mapping);
        printf("   hit rate %.2f%%, %llu map reads, %llu map writes, "
               "%llu compactions\n",
               100.0 * cached.hit_rate,
               (unsigned long long)cached.map_reads,
               (unsigned long long)cached.map_writes,
               (unsigned long long)cached.map_compactions);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("a bigger cache hits more often, with diminishing returns");
    {
        map_run c2, c8, c32;
        CHECK(run_map(MAP_CACHED,  2, 4000, 1, &c2)  == 1);
        CHECK(run_map(MAP_CACHED,  8, 4000, 1, &c8)  == 1);
        CHECK(run_map(MAP_CACHED, 32, 4000, 1, &c32) == 1);

        printf("   cache  2 pages: hit %.2f%%  reads %llu  DRAM %llu B\n",
               100.0 * c2.hit_rate, (unsigned long long)c2.map_reads,
               (unsigned long long)c2.dram_mapping);
        printf("   cache  8 pages: hit %.2f%%  reads %llu  DRAM %llu B\n",
               100.0 * c8.hit_rate, (unsigned long long)c8.map_reads,
               (unsigned long long)c8.dram_mapping);
        printf("   cache 32 pages: hit %.2f%%  reads %llu  DRAM %llu B\n",
               100.0 * c32.hit_rate, (unsigned long long)c32.map_reads,
               (unsigned long long)c32.dram_mapping);

        CHECK(c8.hit_rate  > c2.hit_rate);
        CHECK(c32.hit_rate > c8.hit_rate);
        CHECK(c8.map_reads  < c2.map_reads);
        CHECK(c32.map_reads < c8.map_reads);
        /* All three store the same thing. */
        CHECK(c2.final_hash == c8.final_hash);
        CHECK(c8.final_hash == c32.final_hash);
    }

    TEST_CASE("sequential access barely misses; random access is the hard case");
    {
        map_run seq, rnd;
        CHECK(run_map(MAP_CACHED, 4, 6000, 0, &seq) == 1);
        CHECK(run_map(MAP_CACHED, 4, 6000, 1, &rnd) == 1);
        printf("   sequential %.2f%% hit, random %.2f%% hit\n",
               100.0 * seq.hit_rate, 100.0 * rnd.hit_rate);
        CHECK(seq.hit_rate > rnd.hit_rate);
        CHECK(seq.hit_rate > 0.98);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("the log compacts when it fills, and the data survives");
    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    CHECK_FTL(ftl_set_map(&ftl, MAP_CACHED, 2), FTL_OK);
    {
        /* A tiny cache and scattered writes force constant eviction, which
         * fills the map log and eventually makes it compact. */
        uint32_t *expect = malloc(ftl.num_logical_pages * sizeof(uint32_t));
        CHECK(expect != NULL);
        if (expect == NULL) { TEST_REPORT(); return 1; }
        for (uint32_t i = 0; i < ftl.num_logical_pages; i++)
            expect[i] = UINT32_MAX;

        srand(23);
        for (uint32_t i = 0; i < 40000; i++) {
            uint32_t lpn = (uint32_t)rand() % ftl.num_logical_pages;
            pattern(wbuf, sizeof wbuf, i + 1u);
            if (ftl_write(&ftl, lpn, wbuf) != FTL_OK) { CHECK(0); break; }
            expect[lpn] = i + 1u;
        }
        CHECK(ftl.map_compactions > 0);

        uint32_t bad = 0;
        for (uint32_t lpn = 0; lpn < ftl.num_logical_pages; lpn++) {
            ftl_status st = ftl_read(&ftl, lpn, rbuf);
            if (expect[lpn] == UINT32_MAX) {
                if (st != FTL_ERR_UNMAPPED) bad++;
            } else {
                pattern(wbuf, sizeof wbuf, expect[lpn]);
                if (st != FTL_OK || memcmp(wbuf, rbuf, sizeof wbuf) != 0)
                    bad++;
            }
        }
        CHECK(bad == 0);
        printf("   %llu compactions, %llu map writes, every page still correct\n",
               (unsigned long long)ftl.map_compactions,
               (unsigned long long)ftl.map_writes);
        free(expect);
    }
    CHECK_CONSISTENT_MAP(&ftl);

    printf("\n");
    ftl_stats_print(&ftl, stdout);
    ftl_free(&ftl);
    nand_free(&nand);

    TEST_REPORT();
    return tests_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
