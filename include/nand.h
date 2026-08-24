/*
 * nand.h — a software model of a NAND flash chip.
 *
 * This is the lowest layer of MiniSSD. Everything above it (the Flash
 * Translation Layer, the NVMe front end) is only allowed to touch flash
 * through these functions.
 *
 * The point of this layer is to be ANNOYING in exactly the ways real flash
 * is annoying, so that the layers above it have to be written correctly:
 *
 *   1. A page can be programmed (written) only once. To write it again you
 *      must erase it first.
 *   2. Erase works on a whole block, never on a single page.
 *   3. Inside a block, pages must be programmed in order: 0, 1, 2, ...
 *      This is a real constraint on modern 3D TLC NAND.
 *   4. Blocks wear out. After a fixed number of erases a block goes bad and
 *      refuses all further use.
 *
 * Every page also has a small out-of-band (OOB) area: spare bytes that sit
 * next to the data and are written in the same operation. Real firmware
 * stores the logical address there, so that after a power cut it can scan
 * the flash and rebuild its mapping table. We will need that in a later
 * phase, so the OOB exists from day one.
 */

#ifndef MINISSD_NAND_H
#define MINISSD_NAND_H

#include <stdint.h>
#include <stdio.h>

/* ---- Default geometry -------------------------------------------------
 * These are only defaults for demo programs. nand_init() takes the geometry
 * as parameters, so tests can use a tiny chip that fits in a few kilobytes.
 */
#define NAND_DEF_BLOCKS           1024u
#define NAND_DEF_PAGES_PER_BLOCK    64u
#define NAND_DEF_PAGE_SIZE        4096u
#define NAND_DEF_MAX_ERASES       3000u   /* typical TLC endurance */

/* Spare bytes per page, for firmware metadata. Fixed size, kept simple. */
#define NAND_OOB_SIZE               16u

/* ---- Timing model ------------------------------------------------------
 * Microseconds per operation. Roughly typical for TLC NAND. The chip does
 * not really sleep; it just adds these to a busy-time counter so the layers
 * above can report latency without waiting in real time.
 */
#define NAND_READ_US                50u
#define NAND_READ_OOB_US            30u   /* spare area only: less to move */
#define NAND_PROGRAM_US            500u
#define NAND_ERASE_US             3000u

typedef enum {
    NAND_OK = 0,
    NAND_ERR_BOUNDS,          /* block or page number does not exist */
    NAND_ERR_NOT_ERASED,      /* page already holds data */
    NAND_ERR_OUT_OF_ORDER,    /* pages must be programmed low to high */
    NAND_ERR_NOT_PROGRAMMED,  /* read of a page that was never written */
    NAND_ERR_BAD_BLOCK,       /* block was marked bad */
    NAND_ERR_WORN_OUT,        /* erase limit reached; block is now bad */
    NAND_ERR_NOMEM            /* allocation failed in nand_init */
} nand_status;

typedef enum {
    PAGE_ERASED = 0,
    PAGE_PROGRAMMED = 1
} page_state;

/* Per-block bookkeeping the chip itself keeps. */
typedef struct {
    uint32_t erase_count;   /* how many times this block has been erased */
    uint32_t next_page;     /* the only page that may be programmed next */
    uint8_t  bad;           /* 1 once the block is unusable */
} nand_block_meta;

typedef struct {
    /* geometry */
    uint32_t num_blocks;
    uint32_t pages_per_block;
    uint32_t page_size;
    uint32_t max_erases;

    /* storage: one flat array each, indexed by absolute page number */
    uint8_t         *data;   /* num_pages * page_size          */
    uint8_t         *oob;    /* num_pages * NAND_OOB_SIZE      */
    uint8_t         *state;  /* num_pages, holds page_state    */
    nand_block_meta *meta;   /* num_blocks                     */

    /* statistics, for the metrics we report later */
    uint64_t stat_reads;
    uint64_t stat_programs;
    uint64_t stat_erases;
    uint64_t stat_busy_us;   /* simulated time the chip was busy */
} nand_dev;

/* Set up a chip. Returns NAND_OK or NAND_ERR_BOUNDS / NAND_ERR_NOMEM.
 * The chip starts fully erased. */
nand_status nand_init(nand_dev *dev,
                      uint32_t num_blocks,
                      uint32_t pages_per_block,
                      uint32_t page_size,
                      uint32_t max_erases);

/* Release everything. Safe to call twice. */
void nand_free(nand_dev *dev);

/* Read one page. buf must hold page_size bytes. oob may be NULL if the
 * caller does not care about the spare bytes; otherwise NAND_OOB_SIZE bytes.
 * On any error buf and oob are filled with 0xFF, which is what erased flash
 * physically reads as. */
nand_status nand_read(nand_dev *dev, uint32_t blk, uint32_t page,
                      void *buf, void *oob);

/* Read only a page's spare bytes.
 *
 * This exists because it is what firmware doing power-loss recovery actually
 * does: it walks the whole drive looking at metadata, and dragging the full
 * page contents along would be pointless traffic. It is charged less
 * simulated time than a full read for the same reason.
 *
 * It differs from nand_read in one important way. Reading an unprogrammed
 * page here is not an error - it hands back 0xFF, which is what erased flash
 * physically reads as, and returns NAND_OK. Firmware coming up after a crash
 * has no idea which pages were written; finding out is the whole point of
 * the scan, and it finds out exactly this way. */
nand_status nand_read_oob(nand_dev *dev, uint32_t blk, uint32_t page,
                          void *oob);

/* Program (write) one page, together with its spare bytes. oob may be NULL,
 * in which case the spare area is left erased. */
nand_status nand_program(nand_dev *dev, uint32_t blk, uint32_t page,
                         const void *buf, const void *oob);

/* Erase one whole block. Increments its erase count. When the count reaches
 * max_erases the block is marked bad and NAND_ERR_WORN_OUT is returned. */
nand_status nand_erase(nand_dev *dev, uint32_t blk);

/* Queries. Out-of-range block numbers return 0 / 1 (treated as bad). */
uint32_t nand_erase_count(const nand_dev *dev, uint32_t blk);
uint32_t nand_next_page(const nand_dev *dev, uint32_t blk);
int      nand_is_bad(const nand_dev *dev, uint32_t blk);
void     nand_mark_bad(nand_dev *dev, uint32_t blk);

/* Total pages on the chip. */
uint64_t nand_total_pages(const nand_dev *dev);

/* Human-readable form of a status code, for error messages and tests. */
const char *nand_strerror(nand_status st);

/* Counters. */
void nand_stats_reset(nand_dev *dev);
void nand_stats_print(const nand_dev *dev, FILE *out);

#endif /* MINISSD_NAND_H */
