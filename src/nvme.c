/*
 * nvme.c — the NVMe front end. See include/nvme.h for how the protocol works
 * and why it is shaped this way.
 */

#include "nvme.h"

#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(nvme_sqe) == NVME_SQE_SIZE,
               "a submission entry must be exactly 64 bytes");
_Static_assert(sizeof(nvme_cqe) == NVME_CQE_SIZE,
               "a completion entry must be exactly 16 bytes");

/* Every PRP entry after the first must start on a page boundary, and a PRP
 * list is a page of 8-byte addresses. */
#define PRP_ENTRY_SIZE 8u

/* ---- setup ------------------------------------------------------------- */

static int is_power_of_two(uint32_t v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

nvme_result nvme_init(nvme_ctrl *ctrl, ftl_dev *ftl,
                      uint8_t *host_mem, uint64_t host_mem_size,
                      uint32_t queue_depth, uint32_t page_size)
{
    if (ctrl == NULL || ftl == NULL || ftl->nand == NULL ||
        host_mem == NULL || host_mem_size == 0 ||
        queue_depth < 2 || !is_power_of_two(page_size) || page_size < 64)
        return NVME_ERR_BOUNDS;

    memset(ctrl, 0, sizeof(*ctrl));
    ctrl->ftl           = ftl;
    ctrl->host_mem      = host_mem;
    ctrl->host_mem_size = host_mem_size;
    ctrl->page_size     = page_size;
    ctrl->lba_size      = ftl->nand->page_size;
    ctrl->ns_size_lbas  = ftl->num_logical_pages;

    /* Maximum data transfer size. Real controllers advertise this in
     * Identify Controller as a power-of-two multiple of the page size, and
     * the host is required to respect it. 128 KB is a common value. */
    ctrl->mdts_bytes = 128u * 1024u;
    if (ctrl->mdts_bytes < ctrl->lba_size)
        ctrl->mdts_bytes = ctrl->lba_size;

    ctrl->sq.entries = calloc(queue_depth, sizeof(nvme_sqe));
    ctrl->cq.entries = calloc(queue_depth, sizeof(nvme_cqe));
    ctrl->bounce     = malloc(ctrl->mdts_bytes);
    if (ctrl->sq.entries == NULL || ctrl->cq.entries == NULL ||
        ctrl->bounce == NULL) {
        nvme_free(ctrl);
        return NVME_ERR_NOMEM;
    }

    ctrl->sq.depth = queue_depth;
    ctrl->cq.depth = queue_depth;

    /* The controller writes 1 on its first pass around the ring, and the
     * host starts out treating 1 as fresh. They diverge whenever the
     * controller laps the host, which is exactly why they are two fields. */
    ctrl->cq.phase = 1;
    ctrl->cq.host_phase = 1;
    return NVME_OK;
}

void nvme_free(nvme_ctrl *ctrl)
{
    if (ctrl == NULL)
        return;
    free(ctrl->sq.entries);
    free(ctrl->cq.entries);
    free(ctrl->bounce);
    memset(ctrl, 0, sizeof(*ctrl));
}

/* ---- the host side ----------------------------------------------------- */

static uint32_t ring_next(uint32_t i, uint32_t depth)
{
    return (i + 1u) % depth;
}

nvme_sqe *nvme_sq_next(nvme_ctrl *ctrl)
{
    if (ctrl == NULL || ctrl->sq.entries == NULL)
        return NULL;
    /* One slot is always left unused. Head equal to tail has to mean empty,
     * so a completely full ring would be indistinguishable from an empty
     * one. Every ring buffer pays this. */
    if (ring_next(ctrl->sq.tail, ctrl->sq.depth) == ctrl->sq.head)
        return NULL;
    return &ctrl->sq.entries[ctrl->sq.tail];
}

void nvme_sq_doorbell(nvme_ctrl *ctrl, uint32_t tail)
{
    if (ctrl == NULL || tail >= ctrl->sq.depth)
        return;
    ctrl->sq.tail = tail;
    ctrl->sq_doorbells++;
}

nvme_result nvme_submit(nvme_ctrl *ctrl, const nvme_sqe *cmd)
{
    if (ctrl == NULL || cmd == NULL)
        return NVME_ERR_BOUNDS;

    nvme_sqe *slot = nvme_sq_next(ctrl);
    if (slot == NULL)
        return NVME_ERR_QUEUE_FULL;

    *slot = *cmd;
    nvme_sq_doorbell(ctrl, ring_next(ctrl->sq.tail, ctrl->sq.depth));
    return NVME_OK;
}

const nvme_cqe *nvme_cq_peek(const nvme_ctrl *ctrl)
{
    if (ctrl == NULL || ctrl->cq.entries == NULL)
        return NULL;

    const nvme_cqe *e = &ctrl->cq.entries[ctrl->cq.head];
    /* The only test for "is this entry mine": does its phase bit match the
     * pass the host is on? */
    if (NVME_CQE_PHASE(e->status) != ctrl->cq.host_phase)
        return NULL;
    return e;
}

void nvme_cq_advance(nvme_ctrl *ctrl)
{
    if (ctrl == NULL || ctrl->cq.entries == NULL)
        return;
    ctrl->cq_doorbells++;
    ctrl->cq.head = ring_next(ctrl->cq.head, ctrl->cq.depth);
    /* Wrapping means the host is now on the other pass, so the bit it
     * considers "fresh" flips too. The controller's own phase is untouched:
     * it flips on its own schedule, when its tail wraps. */
    if (ctrl->cq.head == 0)
        ctrl->cq.host_phase ^= 1u;
}

/* ---- DMA --------------------------------------------------------------- */

/* Read one 8-byte PRP entry out of host memory. */
static int host_read_u64(const nvme_ctrl *ctrl, uint64_t addr, uint64_t *out)
{
    if (addr > ctrl->host_mem_size ||
        ctrl->host_mem_size - addr < PRP_ENTRY_SIZE)
        return 0;
    memcpy(out, ctrl->host_mem + addr, sizeof *out);
    return 1;
}

/* Copy one contiguous chunk between host memory and the staging buffer,
 * refusing anything that would reach outside the memory the host granted. */
static int dma_chunk(nvme_ctrl *ctrl, uint64_t addr, uint8_t *local,
                     uint32_t len, int to_host)
{
    if (addr > ctrl->host_mem_size || ctrl->host_mem_size - addr < len)
        return 0;

    if (to_host) {
        memcpy(ctrl->host_mem + addr, local, len);
        ctrl->dma_to_host += len;
    } else {
        memcpy(local, ctrl->host_mem + addr, len);
        ctrl->dma_from_host += len;
    }
    return 1;
}

/*
 * Move `len` bytes between host memory, described by a pair of PRP entries,
 * and the controller's staging buffer.
 *
 * The rules, straight from the specification:
 *
 *   - PRP1 may start anywhere; it covers from its offset to the end of that
 *     page.
 *   - If what is left fits in one more page, PRP2 is that page and must be
 *     page-aligned.
 *   - Otherwise PRP2 is the address of a PRP *list*: a page full of 8-byte
 *     addresses, one per page of data.
 *   - A list that does not fit in a page ends with a pointer to the next
 *     list rather than to data. That chaining is why a single command can
 *     describe a transfer far larger than one page of descriptors.
 *
 * Returns an NVMe status code.
 */
static uint16_t prp_transfer(nvme_ctrl *ctrl, uint64_t prp1, uint64_t prp2,
                             uint8_t *local, uint32_t len, int to_host)
{
    if (len == 0)
        return NVME_SC_SUCCESS;

    uint32_t page = ctrl->page_size;
    uint32_t offset = (uint32_t)(prp1 & (page - 1u));
    uint32_t first = page - offset;
    if (first > len)
        first = len;

    if (!dma_chunk(ctrl, prp1, local, first, to_host))
        return NVME_SC_DATA_XFER_ERROR;

    uint32_t done = first;
    if (done == len)
        return NVME_SC_SUCCESS;

    /* One more page: PRP2 points straight at it. */
    if (len - done <= page) {
        if ((prp2 & (page - 1u)) != 0)
            return NVME_SC_INVALID_FIELD;    /* must be page-aligned */
        if (!dma_chunk(ctrl, prp2, local + done, len - done, to_host))
            return NVME_SC_DATA_XFER_ERROR;
        return NVME_SC_SUCCESS;
    }

    /* More than that: PRP2 is a list. */
    if ((prp2 & (page - 1u)) != 0)
        return NVME_SC_INVALID_FIELD;

    ctrl->prp_lists_walked++;
    uint64_t list = prp2;
    uint32_t slot = 0;
    uint32_t slots_per_page = page / PRP_ENTRY_SIZE;

    while (done < len) {
        uint64_t entry;
        if (!host_read_u64(ctrl, list + (uint64_t)slot * PRP_ENTRY_SIZE,
                           &entry))
            return NVME_SC_DATA_XFER_ERROR;

        /* Last slot of a list page, with data still to come: this entry is
         * the address of the next list, not of data. */
        if (slot == slots_per_page - 1u && len - done > page) {
            if ((entry & (page - 1u)) != 0)
                return NVME_SC_INVALID_FIELD;
            list = entry;
            slot = 0;
            ctrl->prp_lists_walked++;
            continue;
        }

        if ((entry & (page - 1u)) != 0)
            return NVME_SC_INVALID_FIELD;

        uint32_t chunk = len - done;
        if (chunk > page)
            chunk = page;
        if (!dma_chunk(ctrl, entry, local + done, chunk, to_host))
            return NVME_SC_DATA_XFER_ERROR;

        done += chunk;
        slot++;
    }
    return NVME_SC_SUCCESS;
}

/* ---- commands ---------------------------------------------------------- */

/* Read and Write share everything except the direction, so they share code.
 * SLBA is a 64-bit value split across two dwords, and NLB is zero-based:
 * a command asking for one block puts 0 in the field. Getting that wrong by
 * one is the classic NVMe bug. */
static uint16_t do_read_write(nvme_ctrl *ctrl, const nvme_sqe *cmd, int write)
{
    uint64_t slba = (uint64_t)cmd->cdw10 | ((uint64_t)cmd->cdw11 << 32);
    uint32_t nlb  = (cmd->cdw12 & 0xFFFFu) + 1u;

    if (cmd->nsid != 1u)
        return NVME_SC_INVALID_NAMESPACE;

    if (slba >= ctrl->ns_size_lbas || ctrl->ns_size_lbas - slba < nlb)
        return NVME_SC_LBA_OUT_OF_RANGE;

    uint64_t bytes = (uint64_t)nlb * ctrl->lba_size;
    if (bytes > ctrl->mdts_bytes)
        return NVME_SC_INVALID_FIELD;      /* host ignored our MDTS */

    uint32_t len = (uint32_t)bytes;

    if (write) {
        /* Pull the data out of host memory first, then commit it. */
        uint16_t sc = prp_transfer(ctrl, cmd->prp1, cmd->prp2,
                                   ctrl->bounce, len, 0);
        if (sc != NVME_SC_SUCCESS)
            return sc;

        for (uint32_t i = 0; i < nlb; i++) {
            ftl_status st = ftl_write(ctrl->ftl, (uint32_t)(slba + i),
                                      ctrl->bounce + i * ctrl->lba_size);
            if (st == FTL_ERR_NO_SPACE)
                return NVME_SC_CAPACITY_EXCEEDED;
            if (st != FTL_OK)
                return NVME_SC_INTERNAL_ERROR;
        }
        ctrl->lbas_written += nlb;
        return NVME_SC_SUCCESS;
    }

    for (uint32_t i = 0; i < nlb; i++) {
        ftl_status st = ftl_read(ctrl->ftl, (uint32_t)(slba + i),
                                 ctrl->bounce + i * ctrl->lba_size);
        /* An LBA the host has never written is not an error. A real drive
         * returns zeros, and ftl_read has already zeroed the buffer. */
        if (st != FTL_OK && st != FTL_ERR_UNMAPPED)
            return NVME_SC_INTERNAL_ERROR;
    }
    ctrl->lbas_read += nlb;

    return prp_transfer(ctrl, cmd->prp1, cmd->prp2, ctrl->bounce, len, 1);
}

/* Dataset Management with the Deallocate bit set is what the operating
 * system sends when a file is deleted: a list of ranges the drive may
 * forget. It is TRIM. */
static uint16_t do_dsm(nvme_ctrl *ctrl, const nvme_sqe *cmd)
{
    if (cmd->nsid != 1u)
        return NVME_SC_INVALID_NAMESPACE;
    if ((cmd->cdw11 & 0x4u) == 0)
        return NVME_SC_INVALID_FIELD;      /* only Deallocate is supported */

    uint32_t nr = (cmd->cdw10 & 0xFFu) + 1u;   /* zero-based, like NLB */

    /* Each range descriptor is 16 bytes: 4 bytes of context attributes,
     * 4 bytes of length in blocks, 8 bytes of starting LBA. */
    for (uint32_t i = 0; i < nr; i++) {
        uint64_t addr = cmd->prp1 + (uint64_t)i * 16u;
        if (addr > ctrl->host_mem_size || ctrl->host_mem_size - addr < 16u)
            return NVME_SC_DATA_XFER_ERROR;

        uint32_t nlb;
        uint64_t slba;
        memcpy(&nlb,  ctrl->host_mem + addr + 4u, sizeof nlb);
        memcpy(&slba, ctrl->host_mem + addr + 8u, sizeof slba);
        ctrl->dma_from_host += 16u;

        if (slba >= ctrl->ns_size_lbas || ctrl->ns_size_lbas - slba < nlb)
            return NVME_SC_LBA_OUT_OF_RANGE;

        for (uint32_t b = 0; b < nlb; b++)
            if (ftl_trim(ctrl->ftl, (uint32_t)(slba + b)) != FTL_OK)
                return NVME_SC_INTERNAL_ERROR;
        ctrl->lbas_deallocated += nlb;
    }
    return NVME_SC_SUCCESS;
}

/* Identify returns a 4096-byte structure describing either the namespace or
 * the controller. Only the fields anything actually reads are filled in. */
static uint16_t do_identify(nvme_ctrl *ctrl, const nvme_sqe *cmd)
{
    uint32_t cns = cmd->cdw10 & 0xFFu;
    uint8_t page[4096];
    memset(page, 0, sizeof page);

    if (cns == NVME_CNS_NAMESPACE) {
        if (cmd->nsid != 1u)
            return NVME_SC_INVALID_NAMESPACE;

        uint64_t nsze = ctrl->ns_size_lbas;    /* size in logical blocks */
        memcpy(page + 0,  &nsze, 8);           /* NSZE */
        memcpy(page + 8,  &nsze, 8);           /* NCAP */
        memcpy(page + 16, &nsze, 8);           /* NUSE */
        page[25] = 0;                          /* NLBAF: one format, minus 1 */
        page[26] = 0;                          /* FLBAS: format 0 in use */

        /* LBA Format 0 at offset 128: metadata size (2 B), then the LBA data
         * size as a power of two, then relative performance. */
        uint16_t ms = 0;
        uint8_t lbads = 0;
        for (uint32_t s = ctrl->lba_size; s > 1u; s >>= 1)
            lbads++;
        memcpy(page + 128, &ms, 2);
        page[130] = lbads;
        page[131] = 0;
    } else if (cns == NVME_CNS_CONTROLLER) {
        memcpy(page + 4,  "MSSD", 4);                    /* vendor-ish */
        memcpy(page + 24, "MiniSSD Model 1         ", 24); /* MN */
        memcpy(page + 64, "0.5             ", 8);          /* FR */
        /* MDTS is expressed as a power of two multiple of the page size. */
        uint8_t mdts = 0;
        for (uint32_t s = ctrl->mdts_bytes / ctrl->page_size; s > 1u; s >>= 1)
            mdts++;
        page[77] = mdts;
    } else {
        return NVME_SC_INVALID_FIELD;
    }

    return prp_transfer(ctrl, cmd->prp1, cmd->prp2, page, sizeof page, 1);
}

static uint16_t execute_one(nvme_ctrl *ctrl, const nvme_sqe *cmd)
{
    switch (cmd->opcode) {
    case NVME_CMD_WRITE:
        ctrl->cmd_write++;
        return do_read_write(ctrl, cmd, 1);
    case NVME_CMD_READ:
        ctrl->cmd_read++;
        return do_read_write(ctrl, cmd, 0);
    case NVME_CMD_FLUSH:
        /* Nothing is cached in volatile memory yet, so every acknowledged
         * write is already on flash and there is nothing to push out. The
         * command still has to succeed: a host that gets an error from Flush
         * will assume its data is lost. */
        ctrl->cmd_flush++;
        return NVME_SC_SUCCESS;
    case NVME_CMD_DSM:
        ctrl->cmd_dsm++;
        return do_dsm(ctrl, cmd);
    case NVME_CMD_IDENTIFY:
        ctrl->cmd_identify++;
        return do_identify(ctrl, cmd);
    default:
        return NVME_SC_INVALID_OPCODE;
    }
}

/* ---- the controller's main loop ---------------------------------------- */

uint32_t nvme_process(nvme_ctrl *ctrl, uint32_t max_cmds)
{
    if (ctrl == NULL || ctrl->sq.entries == NULL)
        return 0;

    uint32_t done = 0;
    while (done < max_cmds && ctrl->sq.head != ctrl->sq.tail) {

        /* Do not overrun the completion queue. If the host has not consumed
         * its completions, the controller must stop fetching. */
        if (ring_next(ctrl->cq.tail, ctrl->cq.depth) == ctrl->cq.head)
            break;

        nvme_sqe cmd = ctrl->sq.entries[ctrl->sq.head];
        ctrl->sq.head = ring_next(ctrl->sq.head, ctrl->sq.depth);

        uint64_t busy_before = ctrl->ftl->nand->stat_busy_us;
        uint16_t sc = execute_one(ctrl, &cmd);
        uint64_t spent = ctrl->ftl->nand->stat_busy_us - busy_before;

        if (sc == NVME_SC_SUCCESS) {
            if (cmd.opcode == NVME_CMD_READ && ctrl->lat_read != NULL)
                lat_add(ctrl->lat_read, (uint32_t)spent);
            else if (cmd.opcode == NVME_CMD_WRITE && ctrl->lat_write != NULL)
                lat_add(ctrl->lat_write, (uint32_t)spent);
        }
        if (sc != NVME_SC_SUCCESS)
            ctrl->cmd_errors++;

        nvme_cqe *out = &ctrl->cq.entries[ctrl->cq.tail];
        out->result  = 0;
        out->rsvd    = 0;
        out->sq_head = (uint16_t)ctrl->sq.head;
        out->sq_id   = 0;
        out->cid     = cmd.cid;
        /* Status code sits above the phase bit; the phase bit is what tells
         * the host this entry is new. */
        out->status  = (uint16_t)((sc << 1) | ctrl->cq.phase);

        ctrl->cq.tail = ring_next(ctrl->cq.tail, ctrl->cq.depth);
        if (ctrl->cq.tail == 0)
            ctrl->cq.phase ^= 1u;

        ctrl->cmds_completed++;
        done++;
    }
    return done;
}

/* ---- convenience ------------------------------------------------------- */

uint16_t nvme_execute(nvme_ctrl *ctrl, const nvme_sqe *cmd)
{
    if (nvme_submit(ctrl, cmd) != NVME_OK)
        return NVME_SC_INTERNAL_ERROR;
    if (nvme_process(ctrl, 1) != 1)
        return NVME_SC_INTERNAL_ERROR;

    const nvme_cqe *cqe = nvme_cq_peek(ctrl);
    if (cqe == NULL)
        return NVME_SC_INTERNAL_ERROR;

    uint16_t sc = NVME_CQE_SC(cqe->status);
    nvme_cq_advance(ctrl);
    return sc;
}

void nvme_build_rw(nvme_sqe *cmd, uint8_t opcode, uint16_t cid, uint32_t nsid,
                   uint64_t slba, uint32_t nlb, uint64_t prp1, uint64_t prp2)
{
    if (cmd == NULL)
        return;
    memset(cmd, 0, sizeof *cmd);
    cmd->opcode = opcode;
    cmd->cid    = cid;
    cmd->nsid   = nsid;
    cmd->prp1   = prp1;
    cmd->prp2   = prp2;
    cmd->cdw10  = (uint32_t)(slba & 0xFFFFFFFFu);
    cmd->cdw11  = (uint32_t)(slba >> 32);
    cmd->cdw12  = (nlb - 1u) & 0xFFFFu;     /* zero-based */
}

const char *nvme_sc_name(uint16_t sc)
{
    switch (sc) {
    case NVME_SC_SUCCESS:           return "success";
    case NVME_SC_INVALID_OPCODE:    return "invalid opcode";
    case NVME_SC_INVALID_FIELD:     return "invalid field in command";
    case NVME_SC_DATA_XFER_ERROR:   return "data transfer error";
    case NVME_SC_INTERNAL_ERROR:    return "internal error";
    case NVME_SC_INVALID_NAMESPACE: return "invalid namespace";
    case NVME_SC_LBA_OUT_OF_RANGE:  return "LBA out of range";
    case NVME_SC_CAPACITY_EXCEEDED: return "capacity exceeded";
    }
    return "unknown status";
}

void nvme_stats_print(const nvme_ctrl *ctrl, FILE *out)
{
    if (ctrl == NULL || out == NULL)
        return;

    fprintf(out, "NVMe: namespace 1, %llu LBAs of %u B (%llu MiB), "
                 "queue depth %u\n",
            (unsigned long long)ctrl->ns_size_lbas, ctrl->lba_size,
            (unsigned long long)(ctrl->ns_size_lbas * ctrl->lba_size
                                 / (1024 * 1024)),
            ctrl->sq.depth);
    fprintf(out, "  commands: %llu completed, %llu failed\n",
            (unsigned long long)ctrl->cmds_completed,
            (unsigned long long)ctrl->cmd_errors);
    fprintf(out, "    read=%llu write=%llu flush=%llu dsm=%llu identify=%llu\n",
            (unsigned long long)ctrl->cmd_read,
            (unsigned long long)ctrl->cmd_write,
            (unsigned long long)ctrl->cmd_flush,
            (unsigned long long)ctrl->cmd_dsm,
            (unsigned long long)ctrl->cmd_identify);
    fprintf(out, "    LBAs: %llu read, %llu written, %llu deallocated\n",
            (unsigned long long)ctrl->lbas_read,
            (unsigned long long)ctrl->lbas_written,
            (unsigned long long)ctrl->lbas_deallocated);
    fprintf(out, "  DMA: %llu B to host, %llu B from host, "
                 "%llu PRP list pages walked\n",
            (unsigned long long)ctrl->dma_to_host,
            (unsigned long long)ctrl->dma_from_host,
            (unsigned long long)ctrl->prp_lists_walked);
    fprintf(out, "  doorbells: %llu submission, %llu completion\n",
            (unsigned long long)ctrl->sq_doorbells,
            (unsigned long long)ctrl->cq_doorbells);
}
