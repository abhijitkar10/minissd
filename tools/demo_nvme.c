/*
 * demo_nvme.c — the protocol, once slowly and then at speed.
 *
 * Part 1 walks a single write and read through the queues, printing what
 * each side does and when. It is the clearest way to see that the data never
 * travels in the command and that a doorbell is the only thing that crosses
 * the bus as a signal.
 *
 * Part 2 moves the same amount of data using different I/O sizes, to show
 * what per-command overhead actually costs.
 */

#include "nvme.h"

#include <stdlib.h>
#include <string.h>

#define BLOCKS     256u
#define PAGES       64u
#define PGSIZE    4096u          /* one LBA */
#define ENDURANCE 1000000u
#define QDEPTH      64u
#define PRP_PAGE  4096u

#define HOST_MEM  (4u * 1024u * 1024u)
#define BUF_BASE   0x10000u      /* data buffers */
#define LIST_BASE  0x210000u     /* PRP list pages */

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/* Lay out a contiguous host buffer as PRP entries, exactly as a driver
 * would: first page direct, second page direct, three or more via a list. */
static void build_prps(uint8_t *host, uint64_t base, uint32_t len,
                       uint32_t page, uint64_t list_base,
                       uint64_t *prp1, uint64_t *prp2)
{
    uint32_t npages = (len + page - 1u) / page;
    *prp1 = base;
    *prp2 = 0;
    if (npages <= 1)
        return;
    if (npages == 2) {
        *prp2 = base + page;
        return;
    }

    uint32_t slots = page / 8u;
    uint64_t list = list_base;
    uint32_t list_pages = 1, slot = 0, next = 1, done = page;
    *prp2 = list;

    while (done < len) {
        if (slot == slots - 1u && len - done > page) {
            uint64_t nl = list_base + (uint64_t)list_pages * page;
            list_pages++;
            memcpy(host + list + (uint64_t)slot * 8u, &nl, 8);
            list = nl;
            slot = 0;
            continue;
        }
        uint64_t addr = base + (uint64_t)next * page;
        memcpy(host + list + (uint64_t)slot * 8u, &addr, 8);
        done += (len - done > page) ? page : (len - done);
        next++;
        slot++;
    }
}

static void trace_one_command(nvme_ctrl *ctrl, uint8_t *host)
{
    printf("  Part 1 - one write and one read, step by step\n\n");

    fill_pattern(host + BUF_BASE, PGSIZE, 7);
    printf("   host   fills %u bytes of its own memory at 0x%x\n",
           PGSIZE, BUF_BASE);
    printf("          first bytes: %02x %02x %02x %02x\n",
           host[BUF_BASE], host[BUF_BASE + 1],
           host[BUF_BASE + 2], host[BUF_BASE + 3]);

    nvme_sqe *slot = nvme_sq_next(ctrl);
    if (slot == NULL) { printf("   submission queue full\n"); return; }

    nvme_build_rw(slot, NVME_CMD_WRITE, 0xABCD, 1, 42, 1, BUF_BASE, 0);
    printf("   host   writes a 64-byte command into submission slot %u\n",
           ctrl->sq.tail);
    printf("          opcode=0x%02x cid=0x%04x slba=42 nlb field=%u "
           "(means %u block)\n",
           slot->opcode, slot->cid, slot->cdw12, slot->cdw12 + 1u);
    printf("          prp1=0x%llx  <- the data stays in host memory\n",
           (unsigned long long)slot->prp1);

    uint32_t new_tail = (ctrl->sq.tail + 1u) % ctrl->sq.depth;
    nvme_sq_doorbell(ctrl, new_tail);
    printf("   host   rings the submission doorbell: tail = %u\n", new_tail);
    printf("          (in hardware: one register write across PCIe)\n\n");

    uint64_t dma_before = ctrl->dma_from_host;
    nvme_process(ctrl, 1);
    printf("   drive  fetches the command, DMAs %llu bytes out of host "
           "memory,\n",
           (unsigned long long)(ctrl->dma_from_host - dma_before));
    printf("          hands them to the FTL, and posts a completion in "
           "slot %u\n", (ctrl->cq.tail + ctrl->cq.depth - 1u) % ctrl->cq.depth);

    const nvme_cqe *cqe = nvme_cq_peek(ctrl);
    if (cqe == NULL) { printf("   nothing completed\n"); return; }
    printf("   host   polls its next completion slot and sees phase=%u, "
           "which is\n", NVME_CQE_PHASE(cqe->status));
    printf("          the value it is expecting, so the entry is fresh\n");
    printf("          cid=0x%04x status=%s sq_head=%u\n",
           cqe->cid, nvme_sc_name(NVME_CQE_SC(cqe->status)), cqe->sq_head);
    nvme_cq_advance(ctrl);
    printf("   host   rings the completion doorbell\n\n");

    memset(host + BUF_BASE + PGSIZE, 0, PGSIZE);
    nvme_sqe rd;
    nvme_build_rw(&rd, NVME_CMD_READ, 0xBEEF, 1, 42, 1,
                  BUF_BASE + PGSIZE, 0);
    uint16_t sc = nvme_execute(ctrl, &rd);
    printf("   host   reads LBA 42 back into 0x%x: %s\n",
           BUF_BASE + PGSIZE, nvme_sc_name(sc));
    printf("          bytes match what was written: %s\n\n",
           memcmp(host + BUF_BASE, host + BUF_BASE + PGSIZE, PGSIZE) == 0
               ? "yes" : "NO");
}

/* Move `total_bytes` of writes using I/O of `lbas_per_io` blocks each. */
static int run_size(nvme_ctrl *ctrl, uint8_t *host, uint32_t lbas_per_io,
                    uint64_t total_bytes)
{
    uint32_t len = lbas_per_io * PGSIZE;
    if (len > ctrl->mdts_bytes)
        return 0;

    uint64_t prp1, prp2;
    build_prps(host, BUF_BASE, len, PRP_PAGE, LIST_BASE, &prp1, &prp2);
    fill_pattern(host + BUF_BASE, len, 99);

    uint64_t cmds_before  = ctrl->cmds_completed;
    uint64_t db_before    = ctrl->sq_doorbells + ctrl->cq_doorbells;
    uint64_t busy_before  = ctrl->ftl->nand->stat_busy_us;
    uint64_t lists_before = ctrl->prp_lists_walked;

    uint64_t ios = total_bytes / len;
    uint64_t max_lba = ctrl->ns_size_lbas - lbas_per_io;

    /* Batch: fill the submission ring, ring the doorbell once, let the
     * controller drain it, then collect every completion. One doorbell per
     * batch instead of one per command is the whole point of a deep queue. */
    uint64_t issued = 0;
    while (issued < ios) {
        uint32_t batch = 0;
        while (batch < QDEPTH - 1u && issued < ios) {
            nvme_sqe *slot = nvme_sq_next(ctrl);
            if (slot == NULL) break;
            uint64_t slba = (issued * lbas_per_io) % max_lba;
            nvme_build_rw(slot, NVME_CMD_WRITE, (uint16_t)issued, 1,
                          slba, lbas_per_io, prp1, prp2);
            ctrl->sq.tail = (ctrl->sq.tail + 1u) % ctrl->sq.depth;
            batch++;
            issued++;
        }
        if (batch == 0) break;
        ctrl->sq_doorbells++;               /* one ring for the whole batch */

        while (nvme_process(ctrl, batch) > 0)
            ;
        while (nvme_cq_peek(ctrl) != NULL)
            nvme_cq_advance(ctrl);
    }

    uint64_t cmds   = ctrl->cmds_completed - cmds_before;
    uint64_t db     = ctrl->sq_doorbells + ctrl->cq_doorbells - db_before;
    uint64_t busy   = ctrl->ftl->nand->stat_busy_us - busy_before;
    uint64_t lists  = ctrl->prp_lists_walked - lists_before;

    double mib = (double)total_bytes / (1024.0 * 1024.0);
    printf("  %6u  %8u  %10llu  %10llu  %9.1f  %13.1f  %9llu\n",
           lbas_per_io, len,
           (unsigned long long)cmds,
           (unsigned long long)db,
           (double)db / mib,
           (double)busy / 1000.0,
           (unsigned long long)lists);
    return 1;
}

int main(void)
{
    nand_dev  nand;
    ftl_dev   ftl;
    nvme_ctrl ctrl;
    uint8_t  *host = calloc(HOST_MEM, 1);
    if (host == NULL)
        return 1;

    if (nand_init(&nand, BLOCKS, PAGES, PGSIZE, ENDURANCE) != NAND_OK)
        return 1;
    if (ftl_init(&ftl, &nand, 14) != FTL_OK)
        return 1;
    ftl_set_gc(&ftl, GC_GREEDY, 2);
    ftl_set_wl(&ftl, WL_STATIC, 16);
    if (nvme_init(&ctrl, &ftl, host, HOST_MEM, QDEPTH, PRP_PAGE) != NVME_OK)
        return 1;

    printf("MiniSSD phase 5 - the NVMe front end\n\n");
    printf("  %llu LBAs of %u B, submission and completion queues of %u "
           "entries\n\n",
           (unsigned long long)ctrl.ns_size_lbas, ctrl.lba_size, QDEPTH);

    trace_one_command(&ctrl, host);

    printf("  Part 2 - the same 128 MiB of writes, at different I/O sizes\n\n");
    printf("   LBAs     bytes    commands   doorbells     db/MiB  "
           "device ms tot  PRP lists\n");
    printf("  ------  --------  ----------  ----------  ---------  "
           "-------------  ---------\n");

    const uint32_t sizes[] = { 1u, 4u, 16u, 32u };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++)
        run_size(&ctrl, host, sizes[i], 128ull * 1024 * 1024);

    printf("\n  Reading this table:\n\n");
    printf("  Every row moves the same 128 MiB. What changes is how many\n");
    printf("  commands it takes and how much protocol work rides along.\n\n");
    printf("  A doorbell is a register write across PCIe, so it is real\n");
    printf("  overhead that buys no data movement. Moving 128 MiB in 4 KB\n");
    printf("  pieces costs 32 times the commands and 32 times the doorbells\n");
    printf("  of moving it in 128 KB pieces, for exactly the same bytes.\n\n");
    printf("  Two separate savings are stacked here. Larger I/O means fewer\n");
    printf("  commands. Deep queues mean many commands ride behind a single\n");
    printf("  submission doorbell - the batches above are 63 commands each,\n");
    printf("  so submission doorbells are almost free and what is left is\n");
    printf("  mostly the completion side.\n\n");
    printf("  'device ms tot' is simulated flash time for the whole 128 MiB,\n");
    printf("  and it barely moves between rows. The same pages get programmed\n");
    printf("  either way. Larger I/O buys fewer commands, not faster flash -\n");
    printf("  which is exactly why protocol overhead is worth measuring\n");
    printf("  separately from device time.\n\n");
    printf("  'PRP lists' counts descriptor pages the controller had to walk.\n");
    printf("  A 4 KB command needs none; a 128 KB command needs one per\n");
    printf("  transfer. That is the cost of scatter/gather, and it is small.\n");

    printf("\n");
    nvme_stats_print(&ctrl, stdout);
    printf("\n");
    ftl_stats_print(&ftl, stdout);

    nvme_free(&ctrl);
    ftl_free(&ftl);
    nand_free(&nand);
    free(host);
    return 0;
}
