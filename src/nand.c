/*
 * nand.c — implementation of the NAND flash model. See include/nand.h for
 * the rules this layer enforces and why.
 */

#include "nand.h"

#include <stdlib.h>
#include <string.h>

/* Erased flash cells read as all ones. */
#define ERASED_BYTE 0xFFu

/* ---- small helpers ---------------------------------------------------- */

static int block_in_range(const nand_dev *dev, uint32_t blk)
{
    return dev != NULL && dev->meta != NULL && blk < dev->num_blocks;
}

static int page_in_range(const nand_dev *dev, uint32_t blk, uint32_t page)
{
    return block_in_range(dev, blk) && page < dev->pages_per_block;
}

/* Absolute page index, counting from page 0 of block 0. */
static uint64_t abs_page(const nand_dev *dev, uint32_t blk, uint32_t page)
{
    return (uint64_t)blk * dev->pages_per_block + page;
}

static uint8_t *page_data(nand_dev *dev, uint32_t blk, uint32_t page)
{
    return dev->data + abs_page(dev, blk, page) * dev->page_size;
}

static uint8_t *page_oob(nand_dev *dev, uint32_t blk, uint32_t page)
{
    return dev->oob + abs_page(dev, blk, page) * NAND_OOB_SIZE;
}

/* Fill the caller's buffers with 0xFF. Used on every read error so that a
 * caller who ignores the status code sees erased flash, not stale memory. */
static void fill_erased(const nand_dev *dev, void *buf, void *oob)
{
    if (buf != NULL && dev != NULL)
        memset(buf, ERASED_BYTE, dev->page_size);
    if (oob != NULL)
        memset(oob, ERASED_BYTE, NAND_OOB_SIZE);
}

/* ---- lifecycle -------------------------------------------------------- */

nand_status nand_init(nand_dev *dev,
                      uint32_t num_blocks,
                      uint32_t pages_per_block,
                      uint32_t page_size,
                      uint32_t max_erases)
{
    if (dev == NULL || num_blocks == 0 || pages_per_block == 0 ||
        page_size == 0 || max_erases == 0)
        return NAND_ERR_BOUNDS;

    memset(dev, 0, sizeof(*dev));
    dev->num_blocks      = num_blocks;
    dev->pages_per_block = pages_per_block;
    dev->page_size       = page_size;
    dev->max_erases      = max_erases;

    uint64_t pages = (uint64_t)num_blocks * pages_per_block;

    /* Refuse geometries whose byte count would not fit in size_t. Better a
     * clean error here than a silent wrap and a heap overflow later. */
    if (pages > (uint64_t)SIZE_MAX / page_size ||
        pages > (uint64_t)SIZE_MAX / NAND_OOB_SIZE)
        return NAND_ERR_BOUNDS;

    dev->data  = malloc((size_t)pages * page_size);
    dev->oob   = malloc((size_t)pages * NAND_OOB_SIZE);
    dev->state = calloc((size_t)pages, sizeof(uint8_t));
    dev->meta  = calloc(num_blocks, sizeof(nand_block_meta));

    if (dev->data == NULL || dev->oob == NULL ||
        dev->state == NULL || dev->meta == NULL) {
        nand_free(dev);
        return NAND_ERR_NOMEM;
    }

    /* A fresh chip is fully erased. */
    memset(dev->data, ERASED_BYTE, (size_t)pages * page_size);
    memset(dev->oob,  ERASED_BYTE, (size_t)pages * NAND_OOB_SIZE);
    /* state and meta are already zero: PAGE_ERASED, next_page 0, not bad. */

    return NAND_OK;
}

void nand_free(nand_dev *dev)
{
    if (dev == NULL)
        return;
    free(dev->data);
    free(dev->oob);
    free(dev->state);
    free(dev->meta);
    memset(dev, 0, sizeof(*dev));
}

/* ---- the three flash operations --------------------------------------- */

nand_status nand_read(nand_dev *dev, uint32_t blk, uint32_t page,
                      void *buf, void *oob)
{
    if (!page_in_range(dev, blk, page)) {
        fill_erased(dev, buf, oob);
        return NAND_ERR_BOUNDS;
    }
    if (dev->meta[blk].bad) {
        fill_erased(dev, buf, oob);
        return NAND_ERR_BAD_BLOCK;
    }

    uint64_t idx = abs_page(dev, blk, page);

    /* Real flash would hand back 0xFF or noise here. We return an error as
     * well, because in a simulator a read of never-written data is always a
     * firmware bug and we would rather see it immediately. */
    if (dev->state[idx] != PAGE_PROGRAMMED) {
        fill_erased(dev, buf, oob);
        return NAND_ERR_NOT_PROGRAMMED;
    }

    if (buf != NULL)
        memcpy(buf, page_data(dev, blk, page), dev->page_size);
    if (oob != NULL)
        memcpy(oob, page_oob(dev, blk, page), NAND_OOB_SIZE);

    dev->stat_reads++;
    dev->stat_busy_us += NAND_READ_US;
    return NAND_OK;
}

nand_status nand_read_oob(nand_dev *dev, uint32_t blk, uint32_t page,
                          void *oob)
{
    if (!page_in_range(dev, blk, page)) {
        if (oob != NULL)
            memset(oob, ERASED_BYTE, NAND_OOB_SIZE);
        return NAND_ERR_BOUNDS;
    }
    if (dev->meta[blk].bad) {
        if (oob != NULL)
            memset(oob, ERASED_BYTE, NAND_OOB_SIZE);
        return NAND_ERR_BAD_BLOCK;
    }

    /* No check on whether the page was programmed. An erased page reads as
     * all ones and the caller is expected to recognise that for itself. */
    if (oob != NULL)
        memcpy(oob, page_oob(dev, blk, page), NAND_OOB_SIZE);

    dev->stat_reads++;
    dev->stat_busy_us += NAND_READ_OOB_US;
    return NAND_OK;
}

nand_status nand_program(nand_dev *dev, uint32_t blk, uint32_t page,
                         const void *buf, const void *oob)
{
    if (!page_in_range(dev, blk, page))
        return NAND_ERR_BOUNDS;
    if (dev->meta[blk].bad)
        return NAND_ERR_BAD_BLOCK;

    uint64_t idx = abs_page(dev, blk, page);

    if (dev->state[idx] == PAGE_PROGRAMMED)
        return NAND_ERR_NOT_ERASED;
    if (page != dev->meta[blk].next_page)
        return NAND_ERR_OUT_OF_ORDER;

    if (buf != NULL)
        memcpy(page_data(dev, blk, page), buf, dev->page_size);
    if (oob != NULL)
        memcpy(page_oob(dev, blk, page), oob, NAND_OOB_SIZE);

    dev->state[idx] = PAGE_PROGRAMMED;
    dev->meta[blk].next_page = page + 1;

    dev->stat_programs++;
    dev->stat_busy_us += NAND_PROGRAM_US;
    return NAND_OK;
}

nand_status nand_erase(nand_dev *dev, uint32_t blk)
{
    if (!block_in_range(dev, blk))
        return NAND_ERR_BOUNDS;
    if (dev->meta[blk].bad)
        return NAND_ERR_BAD_BLOCK;

    uint64_t first = abs_page(dev, blk, 0);

    memset(dev->data  + first * dev->page_size,  ERASED_BYTE,
           (size_t)dev->pages_per_block * dev->page_size);
    memset(dev->oob   + first * NAND_OOB_SIZE,   ERASED_BYTE,
           (size_t)dev->pages_per_block * NAND_OOB_SIZE);
    memset(dev->state + first, PAGE_ERASED, dev->pages_per_block);

    dev->meta[blk].next_page = 0;
    dev->meta[blk].erase_count++;

    dev->stat_erases++;
    dev->stat_busy_us += NAND_ERASE_US;

    /* Endurance: the erase itself succeeded, but the block has now had all
     * the erases it is rated for. Retire it so nobody writes to it again. */
    if (dev->meta[blk].erase_count >= dev->max_erases) {
        dev->meta[blk].bad = 1;
        return NAND_ERR_WORN_OUT;
    }
    return NAND_OK;
}

/* ---- queries ---------------------------------------------------------- */

uint32_t nand_erase_count(const nand_dev *dev, uint32_t blk)
{
    return block_in_range(dev, blk) ? dev->meta[blk].erase_count : 0u;
}

uint32_t nand_next_page(const nand_dev *dev, uint32_t blk)
{
    return block_in_range(dev, blk) ? dev->meta[blk].next_page : 0u;
}

int nand_is_bad(const nand_dev *dev, uint32_t blk)
{
    /* A block that does not exist is not usable, so call it bad. */
    return block_in_range(dev, blk) ? (dev->meta[blk].bad != 0) : 1;
}

void nand_mark_bad(nand_dev *dev, uint32_t blk)
{
    if (block_in_range(dev, blk))
        dev->meta[blk].bad = 1;
}

uint64_t nand_total_pages(const nand_dev *dev)
{
    if (dev == NULL)
        return 0;
    return (uint64_t)dev->num_blocks * dev->pages_per_block;
}

const char *nand_strerror(nand_status st)
{
    switch (st) {
    case NAND_OK:                  return "ok";
    case NAND_ERR_BOUNDS:          return "block or page out of range";
    case NAND_ERR_NOT_ERASED:      return "page already programmed";
    case NAND_ERR_OUT_OF_ORDER:    return "pages must be programmed in order";
    case NAND_ERR_NOT_PROGRAMMED:  return "page was never programmed";
    case NAND_ERR_BAD_BLOCK:       return "block is bad";
    case NAND_ERR_WORN_OUT:        return "block reached its erase limit";
    case NAND_ERR_NOMEM:           return "out of memory";
    }
    return "unknown status";
}

/* ---- statistics ------------------------------------------------------- */

void nand_stats_reset(nand_dev *dev)
{
    if (dev == NULL)
        return;
    dev->stat_reads    = 0;
    dev->stat_programs = 0;
    dev->stat_erases   = 0;
    dev->stat_busy_us  = 0;
}

void nand_stats_print(const nand_dev *dev, FILE *out)
{
    if (dev == NULL || out == NULL)
        return;

    uint64_t pages = nand_total_pages(dev);
    uint32_t bad = 0;
    uint64_t erase_total = 0;
    uint32_t erase_max = 0;
    uint32_t erase_min = UINT32_MAX;

    for (uint32_t b = 0; b < dev->num_blocks; b++) {
        uint32_t ec = dev->meta[b].erase_count;
        erase_total += ec;
        if (ec > erase_max) erase_max = ec;
        if (ec < erase_min) erase_min = ec;
        if (dev->meta[b].bad) bad++;
    }
    if (dev->num_blocks == 0) erase_min = 0;

    fprintf(out, "NAND: %u blocks x %u pages x %u B  (%llu pages, %llu MiB)\n",
            dev->num_blocks, dev->pages_per_block, dev->page_size,
            (unsigned long long)pages,
            (unsigned long long)(pages * dev->page_size / (1024 * 1024)));
    fprintf(out, "  reads=%llu programs=%llu erases=%llu\n",
            (unsigned long long)dev->stat_reads,
            (unsigned long long)dev->stat_programs,
            (unsigned long long)dev->stat_erases);
    fprintf(out, "  busy=%llu us (%.3f ms)\n",
            (unsigned long long)dev->stat_busy_us,
            (double)dev->stat_busy_us / 1000.0);
    fprintf(out, "  erase count: min=%u max=%u avg=%.2f  bad blocks=%u\n",
            erase_min, erase_max,
            dev->num_blocks ? (double)erase_total / dev->num_blocks : 0.0,
            bad);
}
