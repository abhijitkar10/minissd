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
 * What this layer does NOT do yet: reclaim dead pages. Once the free blocks
 * run out it returns FTL_ERR_NO_SPACE, even though most of the drive may be
 * dead pages. Fixing that is garbage collection, phase 3.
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

typedef struct {
    uint32_t magic;
    uint32_t lpn;
    uint64_t seq;
} ftl_oob;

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
     * page_live[ppa] is 1 while some LPN still points at that page.
     * block_live[blk] is how many of that block's pages are still live. */
    uint8_t  *page_live;
    uint32_t *block_live;

    /* Free blocks, as a stack. Phase 4 replaces the pick policy. */
    uint32_t *free_blocks;
    uint32_t  free_count;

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

const char *ftl_strerror(ftl_status st);
void ftl_stats_print(const ftl_dev *ftl, FILE *out);

#endif /* MINISSD_FTL_H */
