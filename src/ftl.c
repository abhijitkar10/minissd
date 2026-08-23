/*
 * ftl.c — implementation of the page-mapped Flash Translation Layer.
 * See include/ftl.h for what this layer is for and which words mean what.
 */

#include "ftl.h"

#include <math.h>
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

    ftl->l2p          = malloc((size_t)logical_pages * sizeof(uint32_t));
    ftl->page_live    = calloc((size_t)physical_pages, sizeof(uint8_t));
    ftl->block_live   = calloc(nand->num_blocks, sizeof(uint32_t));
    ftl->free_blocks  = malloc((size_t)nand->num_blocks * sizeof(uint32_t));
    ftl->block_free   = calloc(nand->num_blocks, sizeof(uint8_t));
    ftl->block_opened = calloc(nand->num_blocks, sizeof(uint64_t));
    ftl->gc_buf       = malloc(nand->page_size);

    if (ftl->l2p == NULL || ftl->page_live == NULL ||
        ftl->block_live == NULL || ftl->free_blocks == NULL ||
        ftl->block_free == NULL || ftl->block_opened == NULL ||
        ftl->gc_buf == NULL) {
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
        ftl->block_free[blk] = 1;
    }

    ftl->open_block = FTL_NO_BLOCK;
    ftl->open_page  = 0;

    ftl->gc_policy  = GC_GREEDY;
    ftl->gc_trigger = 2;      /* one block to copy into, one in hand */
    ftl->gc_rng     = 0x9E3779B97F4A7C15ull;

    ftl->wl_policy    = WL_NONE;
    ftl->wl_threshold = 16;
    return FTL_OK;
}

ftl_status ftl_set_wl(ftl_dev *ftl, ftl_wl_policy policy, uint32_t threshold)
{
    if (ftl == NULL || threshold < 1)
        return FTL_ERR_BOUNDS;
    if (policy != WL_NONE && policy != WL_DYNAMIC && policy != WL_STATIC)
        return FTL_ERR_BOUNDS;
    ftl->wl_policy    = policy;
    ftl->wl_threshold = threshold;
    return FTL_OK;
}

ftl_status ftl_set_gc(ftl_dev *ftl, ftl_gc_policy policy, uint32_t trigger)
{
    if (ftl == NULL || trigger >= ftl->nand->num_blocks)
        return FTL_ERR_BOUNDS;
    if (policy != GC_GREEDY && policy != GC_FIFO && policy != GC_RANDOM)
        return FTL_ERR_BOUNDS;
    ftl->gc_policy  = policy;
    ftl->gc_trigger = trigger;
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
    free(ftl->block_free);
    free(ftl->block_opened);
    free(ftl->gc_buf);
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
        /* Which free block to take is the whole of dynamic wear levelling.
         * WL_NONE takes the most recently freed one, which is free but keeps
         * handing back the same hot blocks. Anything else takes the block
         * that has been erased fewest times, so wear spreads across the pool
         * instead of pooling in the blocks that turn over quickest. */
        uint32_t pick = ftl->free_count - 1;
        if (ftl->wl_policy != WL_NONE) {
            uint32_t fewest = UINT32_MAX;
            for (uint32_t i = 0; i < ftl->free_count; i++) {
                uint32_t e = nand_erase_count(ftl->nand, ftl->free_blocks[i]);
                if (e < fewest) {
                    fewest = e;
                    pick = i;
                }
            }
        }

        uint32_t blk = ftl->free_blocks[pick];
        /* Swap-remove: the list is a set, so order carries no meaning. */
        ftl->free_blocks[pick] = ftl->free_blocks[ftl->free_count - 1];
        ftl->free_count--;
        ftl->block_free[blk] = 0;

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

        ftl->open_block   = blk;
        ftl->open_page    = 0;
        ftl->block_opened[blk] = ftl->seq;   /* FIFO reads this */
        return FTL_OK;
    }

    /* Out of blocks. If this happens outside garbage collection it means
     * collection could not free enough; inside it, the drive is genuinely
     * full of live data. */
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

/* Program one page into the block currently being filled, opening a fresh
 * block when the current one is full.
 *
 * Both callers land here: a host write, and garbage collection moving a live
 * page out of a block it wants to erase. They are the same operation as far
 * as the flash is concerned, and counting them separately is exactly how
 * write amplification gets measured.
 *
 * The retry loop handles a block that turns bad under us. Nothing has been
 * recorded at that point, so there is no bookkeeping to unwind.
 */
static ftl_status program_into_open(ftl_dev *ftl, uint32_t lpn,
                                    const void *buf, uint32_t *out_ppa)
{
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
                ftl->open_block = FTL_NO_BLOCK;
                ftl->bad_blocks_found++;
                continue;
            }
            /* Anything else is a bug in this layer, not a worn-out chip. */
            return FTL_ERR_FLASH;
        }

        *out_ppa = ppa_of(ftl, blk, page);
        ftl->open_page = page + 1;
        ftl->seq++;
        ftl->flash_writes++;
        return FTL_OK;
    }

    return FTL_ERR_NO_SPACE;
}

/* Point a logical page at a freshly programmed physical page, retiring
 * whatever it pointed at before. */
static void remap(ftl_dev *ftl, uint32_t lpn, uint32_t ppa)
{
    drop_mapping(ftl, lpn);
    ftl->l2p[lpn]       = ppa;
    ftl->page_live[ppa] = 1;
    ftl->block_live[ppa_block(ftl, ppa)]++;
}

ftl_status ftl_write(ftl_dev *ftl, uint32_t lpn, const void *buf)
{
    if (ftl == NULL || ftl->l2p == NULL || lpn >= ftl->num_logical_pages)
        return FTL_ERR_BOUNDS;

    /* Collect before writing, not after failing. Waiting until there is no
     * space left would mean the write that triggers collection also has to
     * wait for it, and there would be no free block to copy live pages into.
     * A real drive does this in the background for the same reason. */
    if (ftl->gc_trigger > 0 && ftl->free_count <= ftl->gc_trigger &&
        !ftl->gc_running)
        (void)ftl_gc(ftl, ftl->gc_trigger + 1);

    uint32_t ppa;
    ftl_status st = program_into_open(ftl, lpn, buf, &ppa);
    if (st != FTL_OK)
        return st;

    /* Order matters. The new copy is on flash and readable before the old one
     * is disowned, so there is no instant where the data exists nowhere. That
     * is the same ordering real firmware needs to survive a power cut. */
    remap(ftl, lpn, ppa);

    ftl->host_writes++;
    return FTL_OK;
}

/* ---- garbage collection ------------------------------------------------
 *
 * A dead page cannot be reused on its own, because flash only erases whole
 * blocks. So reclaiming space means picking a block, moving whatever is
 * still live in it somewhere else, and erasing the lot.
 *
 * Those moves are the entire cost. A block of N pages holding L live ones
 * yields N - L usable pages for L page-programs of work, so the write
 * amplification that implies is N / (N - L). Everything else in this section
 * is in service of keeping L small.
 */

/* Cheap, repeatable pseudo-randomness for GC_RANDOM. Using the C library's
 * rand() would make results depend on whatever else called srand(). */
static uint32_t gc_rand(ftl_dev *ftl)
{
    uint64_t x = ftl->gc_rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    ftl->gc_rng = x;
    return (uint32_t)(x >> 32);
}

static int block_is_candidate(const ftl_dev *ftl, uint32_t blk)
{
    /* Free blocks hold nothing, the open block is still being filled, and a
     * bad block can never be erased again. */
    return !ftl->block_free[blk]
        && blk != ftl->open_block
        && !nand_is_bad(ftl->nand, blk);
}

/* Choose the block to sacrifice. Returns FTL_NO_BLOCK if there is nothing
 * that could be reclaimed. */
static uint32_t pick_victim(ftl_dev *ftl)
{
    uint32_t ppb   = ftl->nand->pages_per_block;
    uint32_t best  = FTL_NO_BLOCK;
    uint32_t emptiest = FTL_NO_BLOCK;
    uint32_t fewest_live = UINT32_MAX;
    uint64_t oldest = UINT64_MAX;
    uint32_t seen = 0;

    for (uint32_t b = 0; b < ftl->nand->num_blocks; b++) {
        if (!block_is_candidate(ftl, b))
            continue;
        seen++;

        /* Tracked for every policy, because it is also the escape hatch
         * below when a policy picks a block that is entirely live. */
        if (ftl->block_live[b] < fewest_live) {
            fewest_live = ftl->block_live[b];
            emptiest = b;
        }

        switch (ftl->gc_policy) {
        case GC_GREEDY:
            best = emptiest;
            break;
        case GC_FIFO:
            if (ftl->block_opened[b] < oldest) {
                oldest = ftl->block_opened[b];
                best = b;
            }
            break;
        case GC_RANDOM:
            /* Reservoir sampling: keep each candidate with probability
             * 1/seen, which leaves every candidate equally likely without
             * needing to know how many there are up front. */
            if (gc_rand(ftl) % seen == 0)
                best = b;
            break;
        }
    }

    if (best == FTL_NO_BLOCK)
        return FTL_NO_BLOCK;

    /* Reclaiming a block that is entirely live gains nothing: every page
     * gets copied and the block comes back exactly as full as it was. FIFO
     * and RANDOM can both walk into this. Fall back to the emptiest block,
     * and count it, because a policy that needs rescuing often is a policy
     * that is not working. */
    if (ftl->block_live[best] == ppb && emptiest != best &&
        ftl->block_live[emptiest] < ppb) {
        ftl->gc_fallbacks++;
        best = emptiest;
    }
    if (ftl->block_live[best] == ppb)
        return FTL_NO_BLOCK;   /* the drive really is full of live data */

    return best;
}

/* Move everything still live out of one named block, then erase it.
 *
 * Garbage collection and static wear levelling both end up here. They differ
 * only in how the block was chosen: collection wants the block that costs
 * least to empty, levelling wants the block that has been erased least, and
 * those are usually opposites. */
static ftl_status reclaim_block(ftl_dev *ftl, uint32_t victim,
                                uint64_t *copied_out)
{
    uint32_t written = nand_next_page(ftl->nand, victim);
    uint64_t copied = 0;

    for (uint32_t p = 0; p < written; p++) {
        uint32_t ppa = ppa_of(ftl, victim, p);

        if (!ftl->page_live[ppa]) {
            ftl->gc_pages_free++;      /* dead: reclaimed for free */
            continue;
        }

        ftl_oob oob;
        nand_status ns = nand_read(ftl->nand, victim, p, ftl->gc_buf, &oob);
        if (ns != NAND_OK) {
            ftl->last_nand = ns;
            return FTL_ERR_FLASH;
        }
        ftl->flash_reads++;

        /* The spare bytes say which logical page this is. That is the only
         * reason a physical page can be moved without a reverse table in
         * RAM — and it is the same mechanism phase 7 will use to rebuild the
         * mapping after a power cut. */
        if (oob.magic != FTL_OOB_MAGIC || oob.lpn >= ftl->num_logical_pages ||
            ftl->l2p[oob.lpn] != ppa)
            return FTL_ERR_FLASH;      /* live mark and mapping disagree */

        uint32_t new_ppa;
        ftl_status st = program_into_open(ftl, oob.lpn, ftl->gc_buf, &new_ppa);
        if (st != FTL_OK)
            return st;

        remap(ftl, oob.lpn, new_ppa);
        ftl->gc_pages_copied++;
        copied++;
        /* host_writes is deliberately not touched: the host did not ask for
         * this. That asymmetry is what makes write amplification a number
         * worth reporting. */
    }

    /* Everything live has been moved, so the block can go. */
    nand_status ns = nand_erase(ftl->nand, victim);
    if (ns == NAND_OK) {
        ftl->free_blocks[ftl->free_count++] = victim;
        ftl->block_free[victim] = 1;
    } else {
        /* NAND_ERR_WORN_OUT means the erase worked but the block has used up
         * its rated life. Either way it is retired, and the drive quietly
         * loses that much capacity. */
        ftl->last_nand = ns;
        ftl->bad_blocks_found++;
    }

    ftl->block_live[victim] = 0;
    ftl->gc_blocks_reclaimed++;
    if (copied_out != NULL)
        *copied_out = copied;
    return FTL_OK;
}

/* Reclaim the block collection would choose. */
static ftl_status gc_reclaim_one(ftl_dev *ftl)
{
    uint32_t victim = pick_victim(ftl);
    if (victim == FTL_NO_BLOCK)
        return FTL_ERR_NO_SPACE;
    return reclaim_block(ftl, victim, NULL);
}

/* ---- static wear levelling ---------------------------------------------
 *
 * Dynamic levelling only ever touches blocks that something has already
 * freed. A block full of data nobody rewrites is never freed, so it is never
 * erased, and it sits at a low erase count forever while the rest of the
 * drive ages around it. From the drive's point of view that block is wasted
 * endurance.
 *
 * The fix is blunt: once the gap grows too wide, take the least-erased block
 * that is in use, move its contents into the general rotation, and put the
 * young block back in the free pool. The data was cold, so this is copying
 * that no workload asked for and no collection policy would ever do. It is
 * the price of not letting a quarter of the drive die early.
 */
static ftl_status wear_level_once(ftl_dev *ftl)
{
    uint32_t youngest = FTL_NO_BLOCK;
    uint32_t fewest = UINT32_MAX;
    uint32_t most = 0;

    for (uint32_t b = 0; b < ftl->nand->num_blocks; b++) {
        if (nand_is_bad(ftl->nand, b))
            continue;
        uint32_t e = nand_erase_count(ftl->nand, b);
        if (e > most)
            most = e;
        /* Only blocks holding data can be migrated. A free block is already
         * available and the open block is still being filled. */
        if (block_is_candidate(ftl, b) && e < fewest) {
            fewest = e;
            youngest = b;
        }
    }

    if (youngest == FTL_NO_BLOCK || most - fewest <= ftl->wl_threshold)
        return FTL_OK;                    /* wear is even enough; do nothing */

    uint64_t copied = 0;
    ftl_status st = reclaim_block(ftl, youngest, &copied);
    if (st != FTL_OK)
        return st;

    ftl->wl_migrations++;
    ftl->wl_pages_copied += copied;
    return FTL_OK;
}

ftl_status ftl_gc(ftl_dev *ftl, uint32_t want_free)
{
    if (ftl == NULL || ftl->l2p == NULL)
        return FTL_ERR_BOUNDS;
    if (ftl->gc_running)
        return FTL_OK;            /* already collecting; do not recurse */

    ftl->gc_running = 1;
    ftl_status st = FTL_OK;

    /* Levelling gets one chance per collection round. Tying it to collection
     * rather than to a timer means it happens exactly as often as the drive
     * is actually being written to. */
    if (ftl->wl_policy == WL_STATIC)
        (void)wear_level_once(ftl);

    /* Bounded by the number of blocks: even in the worst case every block
     * gets considered once, so this cannot spin. */
    for (uint32_t round = 0;
         ftl->free_count < want_free && round < ftl->nand->num_blocks;
         round++) {
        st = gc_reclaim_one(ftl);
        if (st != FTL_OK)
            break;
    }

    ftl->gc_running = 0;
    if (st == FTL_OK && ftl->free_count < want_free)
        return FTL_ERR_NO_SPACE;
    return st;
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

    /* A block must appear at most once on the free list, must not be the
     * block currently being filled, and must be genuinely empty and erased.
     * A free block holding live data would silently destroy it. */
    uint32_t flagged = 0;
    for (uint32_t b = 0; b < ftl->nand->num_blocks; b++)
        if (ftl->block_free[b]) flagged++;
    if (flagged != ftl->free_count) {
        fprintf(out, "  %u blocks flagged free but the list holds %u\n",
                flagged, ftl->free_count);
        bad++;
    }

    for (uint32_t i = 0; i < ftl->free_count; i++) {
        uint32_t blk = ftl->free_blocks[i];
        if (blk >= ftl->nand->num_blocks) {
            fprintf(out, "  free list holds bogus block %u\n", blk);
            bad++;
            continue;
        }
        if (!ftl->block_free[blk]) {
            fprintf(out, "  block %u is on the free list but not flagged\n", blk);
            bad++;
        }
        if (blk == ftl->open_block) {
            fprintf(out, "  block %u is both open and free\n", blk);
            bad++;
        }
        if (ftl->block_live[blk] != 0) {
            fprintf(out, "  free block %u still holds %u live pages\n",
                    blk, ftl->block_live[blk]);
            bad++;
        }
        if (nand_next_page(ftl->nand, blk) != 0) {
            fprintf(out, "  free block %u is not erased\n", blk);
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

uint32_t ftl_erase_spread(const ftl_dev *ftl, uint32_t *out_min,
                          uint32_t *out_max)
{
    if (ftl == NULL || ftl->nand == NULL || ftl->nand->num_blocks == 0) {
        if (out_min) *out_min = 0;
        if (out_max) *out_max = 0;
        return 0;
    }

    uint32_t lo = UINT32_MAX, hi = 0;
    for (uint32_t b = 0; b < ftl->nand->num_blocks; b++) {
        uint32_t e = nand_erase_count(ftl->nand, b);
        if (e < lo) lo = e;
        if (e > hi) hi = e;
    }
    if (out_min) *out_min = lo;
    if (out_max) *out_max = hi;
    return hi - lo;
}

double ftl_erase_stddev(const ftl_dev *ftl)
{
    if (ftl == NULL || ftl->nand == NULL || ftl->nand->num_blocks == 0)
        return 0.0;

    uint32_t n = ftl->nand->num_blocks;
    double sum = 0.0;
    for (uint32_t b = 0; b < n; b++)
        sum += (double)nand_erase_count(ftl->nand, b);
    double mean = sum / (double)n;

    double var = 0.0;
    for (uint32_t b = 0; b < n; b++) {
        double d = (double)nand_erase_count(ftl->nand, b) - mean;
        var += d * d;
    }
    return sqrt(var / (double)n);
}

const char *ftl_wl_policy_name(ftl_wl_policy p)
{
    switch (p) {
    case WL_NONE:    return "none";
    case WL_DYNAMIC: return "dynamic";
    case WL_STATIC:  return "static";
    }
    return "unknown";
}

const char *ftl_gc_policy_name(ftl_gc_policy p)
{
    switch (p) {
    case GC_GREEDY: return "greedy";
    case GC_FIFO:   return "fifo";
    case GC_RANDOM: return "random";
    }
    return "unknown";
}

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
    fprintf(out, "  gc     : policy=%s trigger=%u blocks=%llu "
                 "copied=%llu free=%llu fallbacks=%llu\n",
            ftl_gc_policy_name(ftl->gc_policy), ftl->gc_trigger,
            (unsigned long long)ftl->gc_blocks_reclaimed,
            (unsigned long long)ftl->gc_pages_copied,
            (unsigned long long)ftl->gc_pages_free,
            (unsigned long long)ftl->gc_fallbacks);
    if (ftl->gc_blocks_reclaimed > 0)
        fprintf(out, "           %.1f live pages copied per block reclaimed "
                     "(of %u)\n",
                (double)ftl->gc_pages_copied /
                    (double)ftl->gc_blocks_reclaimed,
                ppb);

    uint32_t emin, emax;
    uint32_t spread = ftl_erase_spread(ftl, &emin, &emax);
    fprintf(out, "  wear   : policy=%s threshold=%u migrations=%llu "
                 "cold pages moved=%llu\n",
            ftl_wl_policy_name(ftl->wl_policy), ftl->wl_threshold,
            (unsigned long long)ftl->wl_migrations,
            (unsigned long long)ftl->wl_pages_copied);
    fprintf(out, "           erase count %u..%u, spread %u, stddev %.2f\n",
            emin, emax, spread, ftl_erase_stddev(ftl));
}
