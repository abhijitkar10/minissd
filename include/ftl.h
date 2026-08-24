/*
 * ftl.h — the Flash Translation Layer.
 *
 * This is the layer that makes flash look like a normal disk.
 *
 * The computer thinks it is writing to a fixed address and that it can
 * overwrite that address whenever it likes. Flash cannot do that: a page is
 * writable once, and only a whole block can be erased. So the FTL keeps a
 * private table. When the host writes logical page 500, the FTL programs
 * some fresh physical page, then records "logical 500 now lives at physical
 * 91204". The old physical page is not erased; it is just marked dead.
 *
 * Two names worth fixing in your head:
 *
 *   LPN — logical page number. What the host asks for. 0 .. capacity-1.
 *   PPA — physical page address. Where it really is on the chip.
 *         Encoded as block * pages_per_block + page.
 *
 * This is a PAGE-MAPPED FTL: every logical page gets its own table entry.
 * That gives the best performance and the simplest code, and it costs the
 * most memory — 4 bytes per logical page, so about 1 GB of table for a 1 TB
 * drive. Phase 6 fixes that with a mapping cache. For now the simple version
 * is the right one, because it is the version whose behaviour you can
 * predict exactly.
 *
 * Dead pages are reclaimed by garbage collection (see ftl_gc below). A page
 * cannot be erased on its own, so reclaiming means picking a block, copying
 * whatever is still live in it somewhere else, and erasing the whole thing.
 * Those copies are writes the host never asked for, which is where write
 * amplification above 1.0 comes from.
 */

#ifndef MINISSD_FTL_H
#define MINISSD_FTL_H

#include "nand.h"

/* Sentinels. A PPA is a 32-bit page index, so this caps a modelled drive at
 * 4 billion pages (16 TB at 4 KB pages) — far past anything we simulate. */
#define FTL_PPA_NONE   0xFFFFFFFFu
#define FTL_NO_BLOCK   0xFFFFFFFFu

/* Written into every page's spare bytes. Exactly NAND_OOB_SIZE bytes.
 *
 * The host never sees this. It exists so that after a power cut the firmware
 * can scan the flash, read the LPN sitting beside each page, and rebuild the
 * whole mapping table without any help. `seq` counts writes, so when the
 * same LPN turns up on two pages the higher `seq` is the newer one. Phase 7
 * uses both fields; they are written from phase 2 so the data is already
 * there when that phase arrives. */
#define FTL_OOB_MAGIC  0x4453534Du   /* "MSSD" little-endian */

/* What a physical page holds. Once the mapping table itself lives on flash
 * (phase 6), a page can be either user data or a slice of that table, and
 * anything walking the flash has to be able to tell them apart. */
#define FTL_PAGE_DATA  0u
#define FTL_PAGE_MAP   1u

typedef struct {
    uint32_t magic;
    uint32_t id;     /* data: the logical page number. map: the map index. */
    uint32_t seq;    /* write order. 32 bits is 4 billion page writes. */
    uint32_t kind;   /* FTL_PAGE_DATA or FTL_PAGE_MAP */
} ftl_oob;

/* How garbage collection chooses which block to sacrifice.
 *
 * The choice is the entire content of the policy, and it is measurable, so
 * all three are implemented and compared rather than argued about.
 *
 *   GREEDY  the block with the fewest live pages. Least copying per block
 *           reclaimed, so the best write amplification. Costs a scan of the
 *           per-block counters, and it ignores how old the data is, so cold
 *           data can sit in one block forever and never get its erase count
 *           raised. That becomes phase 4's problem.
 *   FIFO    the block written longest ago. No scan needed, spreads erases
 *           naturally, but happily reclaims a block that is still almost
 *           entirely live.
 *   RANDOM  a uniformly random used block. The honest baseline: any policy
 *           that cannot beat coin-flipping is not a policy.
 */
/* How the firmware spreads erases across blocks.
 *
 * Every block dies after a fixed number of erases. Left alone, a collector
 * keeps reclaiming whichever blocks hold data that changes often, and never
 * touches blocks holding data that does not. Part of the drive then wears out
 * while the rest is still nearly new, and the drive is dead either way.
 *
 *   WL_NONE     take whatever block was freed most recently. Phase 3's
 *               behaviour, kept as the "before" measurement.
 *   WL_DYNAMIC  when opening a block, take the least-erased free one. Costs
 *               a scan of the free list and nothing else. It only levels
 *               blocks that get freed, so cold data still never moves.
 *   WL_STATIC   dynamic, plus: when the gap between the most- and
 *               least-erased block grows too wide, forcibly reclaim the
 *               least-erased block in use. That evicts cold data into the
 *               rotation and puts a young block back to work. It is the only
 *               mechanism that touches data nobody is writing to, and it is
 *               not free — those copies are pure extra write amplification.
 */
typedef enum {
    WL_NONE = 0,
    WL_DYNAMIC,
    WL_STATIC
} ftl_wl_policy;

typedef enum {
    GC_GREEDY = 0,
    GC_FIFO,
    GC_RANDOM
} ftl_gc_policy;

/* Where the mapping table lives.
 *
 * The table is 4 bytes per logical page. That is fine at these sizes and
 * ruinous at real ones: a 1 TB drive with 4 KB pages has 256 million logical
 * pages, so a fully resident table needs a gigabyte of controller DRAM. No
 * SSD controller has that.
 *
 *   MAP_FULL    the whole table in RAM. Fastest, and what phases 2 to 5
 *               used. Kept as the baseline to measure against.
 *   MAP_CACHED  the table lives on the flash itself, cut into map pages of
 *               page_size/4 entries each. RAM holds a small directory
 *               saying where each map page currently is, plus a bounded
 *               cache of the map pages themselves. A lookup that misses the
 *               cache costs a flash read; evicting a modified map page
 *               costs a flash write.
 *
 * This is the shape real firmware uses. The interesting number is not that
 * it saves memory - obviously it does - but what the misses cost.
 */
typedef enum {
    MAP_FULL = 0,
    MAP_CACHED
} ftl_map_mode;

typedef enum {
    FTL_OK = 0,
    FTL_ERR_BOUNDS,     /* logical page number past the drive's capacity */
    FTL_ERR_UNMAPPED,   /* read of an address the host never wrote */
    FTL_ERR_NO_SPACE,   /* no free block left (phase 3 is the fix) */
    FTL_ERR_NOMEM,
    FTL_ERR_FLASH       /* the chip refused an operation; see ftl_dev.last_nand */
} ftl_status;

typedef struct {
    nand_dev *nand;             /* the chip underneath; not owned */

    uint32_t  num_logical_pages;  /* the capacity the host is told about */
    uint32_t  num_physical_pages;
    uint32_t  op_blocks;          /* blocks held back as spare capacity */

    /* The mapping table. l2p[lpn] is a PPA, or FTL_PPA_NONE. */
    uint32_t *l2p;

    /* Reverse bookkeeping, needed to decide what is safe to erase later.
     * One bit per physical page says whether something still points at it,
     * and a count per block says how many of those bits are set.
     *
     * A bit rather than a byte because this array scales with the size of
     * the drive: at 4 KB pages a byte each would cost 256 MB of controller
     * DRAM per terabyte, and a bit costs 32 MB. Use ftl_page_is_live() and
     * do not touch the words directly. */
    uint32_t *page_live;
    uint32_t *block_live;

    /* Free blocks, as a stack. Phase 4 replaces the pick policy.
     * block_free[b] mirrors membership so the victim scan and the
     * consistency check do not have to search the list. */
    uint32_t *free_blocks;
    uint8_t  *block_free;
    uint32_t  free_count;

    /* The write sequence number in force when each block was opened. Only
     * the FIFO victim policy reads it. */
    uint64_t *block_opened;

    /* The one block currently being filled, and how far into it we are.
     * Flash forces sequential programming inside a block, so a plain write
     * pointer is the only legal way to fill one. */
    uint32_t  open_block;
    uint32_t  open_page;

    uint64_t  seq;              /* increments on every page programmed */

    /* Counters. host_* is what the host asked for, flash_* is what the chip
     * actually did. Write amplification is the ratio of the two. */
    uint64_t  host_writes;
    uint64_t  host_reads;
    uint64_t  flash_writes;
    uint64_t  flash_reads;
    uint64_t  discarded_pages;  /* pages that went dead due to overwrite/trim */
    uint32_t  bad_blocks_found;

    /* Garbage collection. */
    ftl_gc_policy gc_policy;
    uint32_t  gc_trigger;         /* collect when free blocks drop to this */
    int       gc_running;         /* guards against re-entering collection */
    uint64_t  gc_rng;             /* private RNG, so GC_RANDOM is repeatable */

    uint64_t  gc_blocks_reclaimed;
    uint64_t  gc_pages_copied;    /* live pages moved; the cost of collecting */
    uint64_t  gc_pages_free;      /* dead pages reclaimed without copying */
    uint64_t  gc_fallbacks;       /* times a policy picked a fully-live block */
    uint8_t  *gc_buf;             /* one page of scratch, for moving data */

    /* ---- the mapping table --------------------------------------------
     *
     * In MAP_FULL, l2p holds everything and the rest of this is unused.
     *
     * In MAP_CACHED, l2p is NULL. The table is stored on flash in map pages.
     * map_ppa is the directory: one entry per map page saying which physical
     * page currently holds it. The map region is a pair of block ranges used
     * as a log: writes append to the active half, and when it fills, every
     * live map page is copied into the other half and the active half flips.
     * A log needs somewhere to compact into, and two halves is the least
     * bookkeeping that guarantees it.
     */
    ftl_map_mode map_mode;
    uint32_t  entries_per_map;    /* page_size / 4 */
    uint32_t  num_map_pages;
    uint32_t *map_ppa;            /* the directory: map page -> physical page */

    uint32_t *map_blocks;         /* both halves, back to back */
    uint32_t  map_half_blocks;
    uint8_t   map_active_half;
    uint32_t  map_wp_block;       /* write pointer within the active half */
    uint32_t  map_wp_page;
    uint8_t  *block_reserved;     /* 1 for blocks belonging to the map region */
    uint8_t  *map_scratch;        /* one page, for compaction and checking */

    /* The cache of resident map pages. */
    uint32_t  cmt_slots;
    uint32_t *cmt_mpn;            /* which map page each slot holds */
    uint32_t *cmt_entries;        /* slots * entries_per_map mappings */
    uint8_t  *cmt_dirty;
    uint64_t *cmt_used;           /* last-used stamp, for LRU */
    uint64_t  cmt_clock;

    /* What the last recovery cost. Zero on a drive that was never
     * recovered. */
    uint64_t  rec_blocks_scanned;
    uint64_t  rec_pages_scanned;   /* spare-area reads issued */
    uint64_t  rec_data_pages;      /* live and stale data pages found */
    uint64_t  rec_stale_pages;     /* data pages superseded by a newer copy */
    uint64_t  rec_map_pages;
    uint64_t  rec_us;              /* simulated flash time the scan took */

    uint64_t  map_hits, map_misses;
    uint64_t  map_reads, map_writes;   /* flash operations on map pages */
    uint64_t  map_evictions, map_compactions;

    /* Wear levelling. */
    ftl_wl_policy wl_policy;
    uint32_t  wl_threshold;       /* erase-count gap that triggers a migration */
    uint64_t  wl_migrations;      /* young blocks forcibly recycled */
    uint64_t  wl_pages_copied;    /* cold pages moved; the price of levelling */

    nand_status last_nand;      /* last chip error, for diagnosis */
} ftl_dev;

/* Set up an FTL over an already-initialised chip.
 *
 * op_percent is over-provisioning: the share of physical blocks held back
 * and never counted in the advertised capacity. Real drives ship with 7% to
 * 28%. Spare capacity is what makes garbage collection cheap in phase 3, so
 * this knob is the one you will sweep to produce the project's main graph.
 * At least one block is always held back, otherwise there would be nowhere
 * to write. */
ftl_status ftl_init(ftl_dev *ftl, nand_dev *nand, uint32_t op_percent);

/* Choose the victim policy and when collection kicks in.
 *
 * trigger is the number of free blocks at or below which a host write
 * collects first. The default is 2 — one block to copy live pages into, one
 * still in hand. A trigger of 0 disables collection entirely, which is how
 * the phase-2 behaviour stays testable and how the "before" column of any
 * measurement gets produced. */
ftl_status ftl_set_gc(ftl_dev *ftl, ftl_gc_policy policy, uint32_t trigger);

/* Choose the wear-levelling policy.
 *
 * threshold only matters for WL_STATIC: it is how far the most-erased block
 * may run ahead of the least-erased one before the firmware starts forcing
 * cold data to move. Too small and the drive copies cold data constantly for
 * no reason; too large and blocks are already dying before anything happens.
 * The default is 16. */
ftl_status ftl_set_wl(ftl_dev *ftl, ftl_wl_policy policy, uint32_t threshold);

/* Move the mapping table onto the flash, keeping cache_pages of it in RAM.
 *
 * Must be called immediately after ftl_init, before anything is written: it
 * takes blocks for the map region out of the free pool, and it cannot move
 * a table that already has entries in it.
 *
 * The blocks it takes come out of the over-provisioned share, not out of the
 * advertised capacity, which is what a real drive does and which means the
 * cost shows up as slightly worse garbage collection rather than a smaller
 * drive. */
ftl_status ftl_set_map(ftl_dev *ftl, ftl_map_mode mode, uint32_t cache_pages);

/* Write every modified map page back to flash. This is what a clean
 * shutdown does. ftl_recover is what happens when there was not one. */
ftl_status ftl_flush_map(ftl_dev *ftl);

/* Bring a drive back up after an unclean shutdown, with nothing in RAM.
 *
 * Everything the firmware knew - the mapping table, which pages are still
 * live, which blocks are free, where it was writing - lived in volatile
 * memory and is gone. All that survives is the flash itself.
 *
 * The rebuild works because every page carries, in its spare bytes, the
 * logical page number it holds and a sequence number saying when it was
 * written. Scanning those recovers the mapping: for each logical page, the
 * physical copy with the highest sequence number is the current one, and
 * every earlier copy is garbage left behind by an overwrite or by a
 * collection that did not finish.
 *
 * That last part is what makes this safe across a crash in the middle of
 * garbage collection. The collector programs the new copy before it disowns
 * the old one, so a crash in between leaves two copies of the same logical
 * page on the flash - and the sequence numbers say without ambiguity which
 * one the host was promised.
 *
 * The drive comes up configured the way the arguments say, not the way it
 * was before: this layer has no superblock, so capacity and mapping mode are
 * assumed known. A real drive keeps them in a reserved area written at
 * format time.
 *
 * Takes an uninitialised ftl_dev and a nand_dev holding the surviving flash.
 * Erase counts are assumed to have survived with the chip; real firmware
 * stores them per block and recovers them the same way it recovers
 * everything else. */
ftl_status ftl_recover(ftl_dev *ftl, nand_dev *nand, uint32_t op_percent,
                       ftl_map_mode map_mode, uint32_t cache_pages);

/* Controller DRAM this configuration needs, in bytes, and where it goes.
 * Any of the out pointers may be NULL. */
uint64_t ftl_dram_bytes(const ftl_dev *ftl, uint64_t *out_mapping,
                        uint64_t *out_livemap, uint64_t *out_other);

/* Share of mapping lookups served from RAM. Returns 1.0 for MAP_FULL, which
 * is true: the whole table is resident. */
double ftl_map_hit_rate(const ftl_dev *ftl);

/* Erase counts across the whole chip, bad blocks included. Returns the
 * spread (max - min); min and max may be NULL. This is the number wear
 * levelling exists to shrink. */
uint32_t ftl_erase_spread(const ftl_dev *ftl, uint32_t *out_min,
                          uint32_t *out_max);

/* Standard deviation of erase counts. The spread is one pair of blocks; this
 * says whether the whole drive is wearing evenly or just the extremes are
 * close together. */
double ftl_erase_stddev(const ftl_dev *ftl);

void ftl_free(ftl_dev *ftl);

/* Write one logical page. buf holds page_size bytes. */
ftl_status ftl_write(ftl_dev *ftl, uint32_t lpn, const void *buf);

/* Read one logical page. On FTL_ERR_UNMAPPED the buffer is zero-filled,
 * which is what a real NVMe drive returns for a block never written. */
ftl_status ftl_read(ftl_dev *ftl, uint32_t lpn, void *buf);

/* Forget a logical page — the host says it no longer needs the data. This is
 * what the TRIM / NVMe Deallocate command does, and it is free performance:
 * a page the firmware knows is dead never gets copied during garbage
 * collection. */
ftl_status ftl_trim(ftl_dev *ftl, uint32_t lpn);

/* Reclaim blocks until at least want_free are free, or until no further
 * progress is possible. Host writes call this automatically; it is public so
 * that tests and measurement tools can force collection at a known moment.
 *
 * Returns FTL_OK if the target was reached, FTL_ERR_NO_SPACE if the drive is
 * so full that no block can be reclaimed for a net gain. */
ftl_status ftl_gc(ftl_dev *ftl, uint32_t want_free);

/* Write amplification: flash page programs divided by host page writes.
 * 1.0 means the drive wrote exactly what it was asked to. Returns 0 before
 * the first write. */
double ftl_waf(const ftl_dev *ftl);

/* Share of the drive's physical pages that currently hold live data. */
double ftl_utilisation(const ftl_dev *ftl);

/* Walk every structure and confirm they agree with each other. Returns the
 * number of violations found, and prints each one. Zero means consistent.
 * Tests call this after every phase of work; it is the cheapest way to catch
 * a mapping bug at the moment it happens rather than three operations later. */
int ftl_check(const ftl_dev *ftl, FILE *out);

/* Where does this logical page currently live? Returns FTL_PPA_NONE if it
 * has never been written. Works in either mapping mode and, in the cached
 * one, deliberately does not disturb the cache or the hit-rate counters —
 * it is for tests and for inspection, not for the data path. */
uint32_t ftl_lookup(const ftl_dev *ftl, uint32_t lpn);

/* Is this physical page still somebody's current copy? */
int ftl_page_is_live(const ftl_dev *ftl, uint32_t ppa);

const char *ftl_gc_policy_name(ftl_gc_policy p);
const char *ftl_wl_policy_name(ftl_wl_policy p);
const char *ftl_strerror(ftl_status st);
void ftl_stats_print(const ftl_dev *ftl, FILE *out);

#endif /* MINISSD_FTL_H */
