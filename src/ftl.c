/*
 * ftl.c — implementation of the page-mapped Flash Translation Layer.
 * See include/ftl.h for what this layer is for and which words mean what.
 */

#include "ftl.h"

#include <stdlib.h>
#include <string.h>

/* The spare bytes have to fit the chip's spare area exactly. If someone
 * changes either one, the build breaks here instead of silently corrupting
 * metadata. */
_Static_assert(sizeof(ftl_oob) == NAND_OOB_SIZE,
               "ftl_oob must exactly fill the page's spare area");

/* ---- address arithmetic ------------------------------------------------ */

static uint32_t ppa_of(const ftl_dev *f, uint32_t blk, uint32_t page)
{
    return blk * f->nand->pages_per_block + page;
}

static uint32_t ppa_block(const ftl_dev *f, uint32_t ppa)
{
    return ppa / f->nand->pages_per_block;
}

static uint32_t ppa_page(const ftl_dev *f, uint32_t ppa)
{
    return ppa % f->nand->pages_per_block;
}

/* ---- setup and teardown ------------------------------------------------ */

ftl_status ftl_init(ftl_dev *ftl, nand_dev *nand, uint32_t op_percent)
{
    if (ftl == NULL || nand == NULL || nand->meta == NULL || op_percent >= 100)
        return FTL_ERR_BOUNDS;

    memset(ftl, 0, sizeof(*ftl));
    ftl->nand = nand;

    /* Hold back spare blocks. Always at least one, or there would be nowhere
     * to put the very first write. */
    uint64_t spare = (uint64_t)nand->num_blocks * op_percent / 100u;
    if (spare < 1) spare = 1;
    if (spare >= nand->num_blocks)
        return FTL_ERR_BOUNDS;
    ftl->op_blocks = (uint32_t)spare;

    uint64_t logical_blocks = nand->num_blocks - spare;
    uint64_t logical_pages  = logical_blocks * nand->pages_per_block;
    uint64_t physical_pages = nand_total_pages(nand);

    /* PPAs are 32-bit, so the chip has to fit in that space. */
    if (physical_pages > 0xFFFFFFFEu)
        return FTL_ERR_BOUNDS;

    ftl->num_logical_pages  = (uint32_t)logical_pages;
    ftl->num_physical_pages = (uint32_t)physical_pages;

    ftl->l2p         = malloc((size_t)logical_pages * sizeof(uint32_t));
    ftl->page_live   = calloc((size_t)physical_pages, sizeof(uint8_t));
    ftl->block_live  = calloc(nand->num_blocks, sizeof(uint32_t));
    ftl->free_blocks = malloc((size_t)nand->num_blocks * sizeof(uint32_t));

    if (ftl->l2p == NULL || ftl->page_live == NULL ||
        ftl->block_live == NULL || ftl->free_blocks == NULL) {
        ftl_free(ftl);
        return FTL_ERR_NOMEM;
    }

    /* Nothing is mapped yet: every logical page reads as unwritten. */
    for (uint64_t i = 0; i < logical_pages; i++)
        ftl->l2p[i] = FTL_PPA_NONE;

    /* Every healthy block starts free. Pushed high-to-low so that popping
     * hands out block 0 first, which makes test output easy to read. */
    ftl->free_count = 0;
    for (uint32_t b = nand->num_blocks; b > 0; b--) {
        uint32_t blk = b - 1;
        if (nand_is_bad(nand, blk)) {
            ftl->bad_blocks_found++;
            continue;
        }
        ftl->free_blocks[ftl->free_count++] = blk;
    }

    ftl->open_block = FTL_NO_BLOCK;
    ftl->open_page  = 0;
    return FTL_OK;
}

void ftl_free(ftl_dev *ftl)
{
    if (ftl == NULL)
        return;
    free(ftl->l2p);
    free(ftl->page_live);
    free(ftl->block_live);
    free(ftl->free_blocks);
    memset(ftl, 0, sizeof(*ftl));
}

/* ---- free block handling ----------------------------------------------- */

/* Take the next free block and make it the one we are filling.
 *
 * The block is erased first if it is not already clean. In this phase that
 * never happens — nothing has been erased yet, so every free block is
 * pristine — but garbage collection in phase 3 puts used blocks back on this
 * list, and doing the erase here means that phase needs no change.
 *
 * A block that dies during its erase is dropped and the next one is tried. */
static ftl_status open_next_block(ftl_dev *ftl)
{
    while (ftl->free_count > 0) {
        uint32_t blk = ftl->free_blocks[--ftl->free_count];

        if (nand_is_bad(ftl->nand, blk)) {
            ftl->bad_blocks_found++;
            continue;
        }

        if (nand_next_page(ftl->nand, blk) != 0) {
            nand_status st = nand_erase(ftl->nand, blk);
            if (st != NAND_OK) {
                /* NAND_ERR_WORN_OUT means the erase worked but the block has
                 * now used up its rated life. Either way it is retired. */
                ftl->last_nand = st;
                ftl->bad_blocks_found++;
                continue;
            }
        }

        ftl->open_block = blk;
        ftl->open_page  = 0;
        return FTL_OK;
    }

    /* Out of blocks. Most of the drive may be dead pages that could be
     * reclaimed — but reclaiming is garbage collection, which is phase 3. */
    ftl->open_block = FTL_NO_BLOCK;
    return FTL_ERR_NO_SPACE;
}

/* ---- invalidating an old copy ------------------------------------------ */

/* Called when an LPN stops pointing at a physical page, because it was
 * overwritten or trimmed. The page is not erased — it cannot be, on its own.
 * It is simply marked dead so that phase 3 knows it need not be copied. */
static void drop_mapping(ftl_dev *ftl, uint32_t lpn)
{
    uint32_t old = ftl->l2p[lpn];
    if (old == FTL_PPA_NONE)
        return;

    uint32_t blk = ppa_block(ftl, old);
    ftl->page_live[old] = 0;
    if (ftl->block_live[blk] > 0)
        ftl->block_live[blk]--;
    ftl->l2p[lpn] = FTL_PPA_NONE;
    ftl->discarded_pages++;
}

/* ---- the host-facing operations ---------------------------------------- */

ftl_status ftl_write(ftl_dev *ftl, uint32_t lpn, const void *buf)
{
    if (ftl == NULL || ftl->l2p == NULL || lpn >= ftl->num_logical_pages)
        return FTL_ERR_BOUNDS;

    /* Retry loop: if the chip rejects the program because the block turned
     * bad under us, retire that block and start a fresh one. Bounded by the
     * number of blocks, so it cannot spin. */
    for (uint32_t attempt = 0; attempt <= ftl->nand->num_blocks; attempt++) {

        if (ftl->open_block == FTL_NO_BLOCK ||
            ftl->open_page >= ftl->nand->pages_per_block) {
            ftl_status st = open_next_block(ftl);
            if (st != FTL_OK)
                return st;
        }

        uint32_t blk  = ftl->open_block;
        uint32_t page = ftl->open_page;

        ftl_oob oob = {
            .magic = FTL_OOB_MAGIC,
            .lpn   = lpn,
            .seq   = ftl->seq + 1
        };

        nand_status ns = nand_program(ftl->nand, blk, page, buf, &oob);
        if (ns != NAND_OK) {
            ftl->last_nand = ns;
            if (ns == NAND_ERR_BAD_BLOCK) {
                /* Abandon this block and try another. Nothing was written,
                 * so no bookkeeping to undo. */
                ftl->open_block = FTL_NO_BLOCK;
                ftl->bad_blocks_found++;
                continue;
            }
            /* Anything else is a bug in this layer, not a worn-out chip:
             * a bounds error, or programming out of order. */
            return FTL_ERR_FLASH;
        }

        uint32_t ppa = ppa_of(ftl, blk, page);

        /* Order matters. The new copy is on flash and readable before the
         * old one is disowned, so there is no instant where the data exists
         * nowhere. That is the same ordering real firmware needs to survive
         * a power cut mid-write. */
        drop_mapping(ftl, lpn);

        ftl->l2p[lpn]        = ppa;
        ftl->page_live[ppa]  = 1;
        ftl->block_live[blk]++;
        ftl->open_page       = page + 1;
        ftl->seq++;

        ftl->host_writes++;
        ftl->flash_writes++;
        return FTL_OK;
    }

    return FTL_ERR_NO_SPACE;
}

ftl_status ftl_read(ftl_dev *ftl, uint32_t lpn, void *buf)
{
    if (ftl == NULL || ftl->l2p == NULL || lpn >= ftl->num_logical_pages) {
        if (buf != NULL && ftl != NULL && ftl->nand != NULL)
            memset(buf, 0, ftl->nand->page_size);
        return FTL_ERR_BOUNDS;
    }

    uint32_t ppa = ftl->l2p[lpn];
    if (ppa == FTL_PPA_NONE) {
        /* Never written. A real NVMe drive hands back zeros rather than
         * refusing, so we do the same and report it in the status code. */
        if (buf != NULL)
            memset(buf, 0, ftl->nand->page_size);
        ftl->host_reads++;
        return FTL_ERR_UNMAPPED;
    }

    nand_status ns = nand_read(ftl->nand, ppa_block(ftl, ppa),
                               ppa_page(ftl, ppa), buf, NULL);
    if (ns != NAND_OK) {
        ftl->last_nand = ns;
        return FTL_ERR_FLASH;
    }

    ftl->host_reads++;
    ftl->flash_reads++;
    return FTL_OK;
}

ftl_status ftl_trim(ftl_dev *ftl, uint32_t lpn)
{
    if (ftl == NULL || ftl->l2p == NULL || lpn >= ftl->num_logical_pages)
        return FTL_ERR_BOUNDS;
    drop_mapping(ftl, lpn);
    return FTL_OK;
}

/* ---- numbers ------------------------------------------------------------ */

double ftl_waf(const ftl_dev *ftl)
{
    if (ftl == NULL || ftl->host_writes == 0)
        return 0.0;
    return (double)ftl->flash_writes / (double)ftl->host_writes;
}

double ftl_utilisation(const ftl_dev *ftl)
{
    if (ftl == NULL || ftl->num_physical_pages == 0)
        return 0.0;

    uint64_t live = 0;
    for (uint32_t b = 0; b < ftl->nand->num_blocks; b++)
        live += ftl->block_live[b];
    return (double)live / (double)ftl->num_physical_pages;
}

/* ---- the consistency check --------------------------------------------- */

int ftl_check(const ftl_dev *ftl, FILE *out)
{
    if (ftl == NULL || ftl->l2p == NULL)
        return 1;
    if (out == NULL)
        out = stderr;

    int bad = 0;
    uint64_t mapped = 0;

    /* Forward direction: everything the table points at must be live, and it
     * must not be past the write pointer of the block it lives in. */
    for (uint32_t lpn = 0; lpn < ftl->num_logical_pages; lpn++) {
        uint32_t ppa = ftl->l2p[lpn];
        if (ppa == FTL_PPA_NONE)
            continue;
        mapped++;

        if (ppa >= ftl->num_physical_pages) {
            fprintf(out, "  lpn %u maps to ppa %u, past end of chip\n",
                    lpn, ppa);
            bad++;
            continue;
        }
        if (!ftl->page_live[ppa]) {
            fprintf(out, "  lpn %u maps to ppa %u, which is marked dead\n",
                    lpn, ppa);
            bad++;
        }
        uint32_t blk = ppa_block(ftl, ppa);
        if (ppa_page(ftl, ppa) >= nand_next_page(ftl->nand, blk)) {
            fprintf(out, "  lpn %u maps to ppa %u, never programmed\n",
                    lpn, ppa);
            bad++;
        }
        if (nand_is_bad(ftl->nand, blk)) {
            fprintf(out, "  lpn %u maps into bad block %u\n", lpn, blk);
            bad++;
        }
    }

    /* Reverse direction: every page marked live must be somebody's current
     * copy. A live page nobody points at is a page that can never be
     * reclaimed — a leak that would quietly shrink the drive. */
    uint64_t live_pages = 0;
    for (uint32_t ppa = 0; ppa < ftl->num_physical_pages; ppa++)
        if (ftl->page_live[ppa])
            live_pages++;

    if (live_pages != mapped) {
        fprintf(out, "  %llu pages marked live but %llu logical pages mapped\n",
                (unsigned long long)live_pages, (unsigned long long)mapped);
        bad++;
    }

    /* Per-block counts must add up to the same total, block by block. */
    uint64_t sum = 0;
    for (uint32_t b = 0; b < ftl->nand->num_blocks; b++) {
        uint32_t counted = 0;
        for (uint32_t p = 0; p < ftl->nand->pages_per_block; p++)
            if (ftl->page_live[ppa_of(ftl, b, p)])
                counted++;
        if (counted != ftl->block_live[b]) {
            fprintf(out, "  block %u: counter says %u live, really %u\n",
                    b, ftl->block_live[b], counted);
            bad++;
        }
        sum += counted;
    }
    if (sum != mapped) {
        fprintf(out, "  block counters total %llu, mapped pages %llu\n",
                (unsigned long long)sum, (unsigned long long)mapped);
        bad++;
    }

    /* A block must appear at most once on the free list, and must not be the
     * block currently being filled. */
    for (uint32_t i = 0; i < ftl->free_count; i++) {
        uint32_t blk = ftl->free_blocks[i];
        if (blk >= ftl->nand->num_blocks) {
            fprintf(out, "  free list holds bogus block %u\n", blk);
            bad++;
            continue;
        }
        if (blk == ftl->open_block) {
            fprintf(out, "  block %u is both open and free\n", blk);
            bad++;
        }
        for (uint32_t j = i + 1; j < ftl->free_count; j++)
            if (ftl->free_blocks[j] == blk) {
                fprintf(out, "  block %u appears twice on the free list\n", blk);
                bad++;
            }
    }

    return bad;
}

/* ---- reporting ---------------------------------------------------------- */

const char *ftl_strerror(ftl_status st)
{
    switch (st) {
    case FTL_OK:            return "ok";
    case FTL_ERR_BOUNDS:    return "logical address out of range";
    case FTL_ERR_UNMAPPED:  return "logical page was never written";
    case FTL_ERR_NO_SPACE:  return "no free block left";
    case FTL_ERR_NOMEM:     return "out of memory";
    case FTL_ERR_FLASH:     return "the flash chip refused the operation";
    }
    return "unknown status";
}

void ftl_stats_print(const ftl_dev *ftl, FILE *out)
{
    if (ftl == NULL || out == NULL)
        return;

    uint32_t ppb = ftl->nand->pages_per_block;
    fprintf(out,
            "FTL: %u logical pages, %u physical, %u spare blocks (%.1f%% OP)\n",
            ftl->num_logical_pages, ftl->num_physical_pages, ftl->op_blocks,
            100.0 * (double)ftl->op_blocks / (double)ftl->nand->num_blocks);
    fprintf(out, "  host   : writes=%llu reads=%llu\n",
            (unsigned long long)ftl->host_writes,
            (unsigned long long)ftl->host_reads);
    fprintf(out, "  flash  : writes=%llu reads=%llu  ->  WAF = %.3f\n",
            (unsigned long long)ftl->flash_writes,
            (unsigned long long)ftl->flash_reads,
            ftl_waf(ftl));
    fprintf(out, "  space  : %.1f%% of pages live, %u free blocks, "
                 "open block %s (page %u/%u)\n",
            100.0 * ftl_utilisation(ftl), ftl->free_count,
            ftl->open_block == FTL_NO_BLOCK ? "none" : "yes",
            ftl->open_page, ppb);
    fprintf(out, "  dead   : %llu pages discarded, %u bad blocks\n",
            (unsigned long long)ftl->discarded_pages, ftl->bad_blocks_found);
}
