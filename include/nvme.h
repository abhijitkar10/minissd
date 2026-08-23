/*
 * nvme.h — the front end: how a computer actually talks to this drive.
 *
 * Everything so far has been the inside of the device. This layer is the
 * outside: the protocol a host uses to issue commands over PCIe.
 *
 * The thing to understand about NVMe is that the host does not "send" a
 * command anywhere. Both sides share host memory, and the protocol is a pair
 * of ring buffers in it:
 *
 *   Submission queue   the host writes a 64-byte command into the next slot,
 *                      then writes the new tail index to a doorbell register
 *                      on the controller. That write is the only thing that
 *                      crosses the bus as a signal; the command itself is
 *                      fetched by the controller, over PCIe, when it is
 *                      ready.
 *
 *   Completion queue   the controller writes a 16-byte completion into the
 *                      next slot and flips a phase bit. The host does not
 *                      get an interrupt in the fast path — it polls the slot
 *                      it expects next and looks at that one bit.
 *
 * The phase bit is the neat part. The queue is a ring, so the host cannot
 * tell a new entry from a stale one by looking at the contents. Instead the
 * controller writes 1 into the phase bit on its first pass, 0 on the next,
 * 1 on the one after. The host knows which pass it is on, so a single bit
 * tells it whether the slot in front of it is fresh. No extra bookkeeping and
 * no second round trip.
 *
 * The two sides keep their own copy of that bit, and they must. The
 * controller's flips when it wraps its tail; the host's flips when it wraps
 * its head. They are usually equal, but they are not the same variable — the
 * controller can be a whole lap ahead. Sharing one variable makes every test
 * pass until the ring wraps for the first time, and then breaks the moment
 * the host falls even one entry behind.
 *
 * Data never travels in the command. The command carries PRP entries —
 * addresses in host memory — and the controller reads or writes that memory
 * directly. That is DMA, and it is modelled here honestly: the controller is
 * handed a block of "host memory" at startup and may only touch addresses
 * inside it. Every address in every command is bounds-checked, because a
 * controller that DMAs outside what the host gave it is a security bug in
 * real hardware.
 */

#ifndef MINISSD_NVME_H
#define MINISSD_NVME_H

#include "ftl.h"
#include "metrics.h"

/* Fixed by the specification. */
#define NVME_SQE_SIZE 64u
#define NVME_CQE_SIZE 16u

/* Opcodes. Admin and I/O opcodes live in separate spaces in real NVMe; this
 * controller has one queue pair and tells them apart by value. */
#define NVME_CMD_FLUSH     0x00u
#define NVME_CMD_WRITE     0x01u
#define NVME_CMD_READ      0x02u
#define NVME_CMD_DSM       0x09u   /* dataset management: deallocate = TRIM */
#define NVME_CMD_IDENTIFY  0x06u

/* Status codes, generic status type. These are the real values. */
#define NVME_SC_SUCCESS            0x00u
#define NVME_SC_INVALID_OPCODE     0x01u
#define NVME_SC_INVALID_FIELD      0x02u
#define NVME_SC_DATA_XFER_ERROR    0x04u
#define NVME_SC_INTERNAL_ERROR     0x06u
#define NVME_SC_INVALID_NAMESPACE  0x0Bu
#define NVME_SC_LBA_OUT_OF_RANGE   0x80u
#define NVME_SC_CAPACITY_EXCEEDED  0x81u

/* Identify CNS values. */
#define NVME_CNS_NAMESPACE   0x00u
#define NVME_CNS_CONTROLLER  0x01u

/* A submission queue entry: one command, 64 bytes, laid out as the
 * specification defines it. */
typedef struct {
    uint8_t  opcode;
    uint8_t  flags;
    uint16_t cid;          /* command identifier, echoed in the completion */
    uint32_t nsid;
    uint32_t rsvd2[2];
    uint64_t mptr;         /* metadata pointer; unused here */
    uint64_t prp1;         /* where the data lives in host memory */
    uint64_t prp2;         /* second page, or a list of further pages */
    uint32_t cdw10;
    uint32_t cdw11;
    uint32_t cdw12;
    uint32_t cdw13;
    uint32_t cdw14;
    uint32_t cdw15;
} nvme_sqe;

/* A completion queue entry: 16 bytes. */
typedef struct {
    uint32_t result;
    uint32_t rsvd;
    uint16_t sq_head;      /* how far the controller has consumed the SQ */
    uint16_t sq_id;
    uint16_t cid;
    uint16_t status;       /* bit 0 = phase, bits 1..8 = status code */
} nvme_cqe;

/* Pull the pieces out of a completion's status field. */
#define NVME_CQE_PHASE(st)   ((uint16_t)((st) & 0x1u))
#define NVME_CQE_SC(st)      ((uint16_t)(((st) >> 1) & 0xFFu))
#define NVME_CQE_SCT(st)     ((uint16_t)(((st) >> 9) & 0x7u))

typedef struct {
    nvme_sqe *entries;
    uint32_t  depth;
    uint32_t  head;        /* controller has consumed up to here */
    uint32_t  tail;        /* host has produced up to here (the doorbell) */
} nvme_sq;

typedef struct {
    nvme_cqe *entries;
    uint32_t  depth;
    uint32_t  head;        /* host has consumed up to here (the doorbell) */
    uint32_t  tail;        /* controller has produced up to here */
    uint8_t   phase;       /* the value the controller is currently writing */
    uint8_t   host_phase;  /* the value the host currently treats as fresh */
} nvme_cq;

typedef struct {
    ftl_dev *ftl;                 /* the drive underneath; not owned */

    /* The block of host memory this controller is allowed to touch. Every
     * address in every command is checked against it. */
    uint8_t *host_mem;
    uint64_t host_mem_size;

    /* PRP granularity. Real controllers take this from CC.MPS, which the
     * host programs at reset; it is a field here for the same reason, and
     * because it lets tests exercise long PRP lists without moving
     * megabytes. */
    uint32_t page_size;

    nvme_sq  sq;
    nvme_cq  cq;

    uint32_t lba_size;            /* one LBA maps to one flash page */
    uint64_t ns_size_lbas;
    uint32_t mdts_bytes;          /* largest transfer accepted in one command */
    uint8_t *bounce;              /* staging buffer, mdts_bytes long */

    /* Counters. */
    uint64_t cmds_completed;
    uint64_t cmd_read, cmd_write, cmd_flush, cmd_dsm, cmd_identify;
    uint64_t cmd_errors;
    uint64_t lbas_read, lbas_written, lbas_deallocated;
    uint64_t dma_to_host, dma_from_host;    /* bytes moved by DMA */
    uint64_t prp_lists_walked;

    /* Optional per-command latency recording. Each command's latency is the
     * simulated flash time it consumed, which includes any garbage
     * collection it happened to trigger — that is exactly where the tail
     * comes from, so it must be charged to the command that paid it. */
    latency_rec *lat_read;
    latency_rec *lat_write;

    /* Doorbell writes. In hardware each of these is a write across PCIe to a
     * register in the controller's address space, and it is not free — which
     * is why a host batches several commands behind one doorbell. */
    uint64_t sq_doorbells, cq_doorbells;
} nvme_ctrl;

typedef enum {
    NVME_OK = 0,
    NVME_ERR_BOUNDS,
    NVME_ERR_NOMEM,
    NVME_ERR_QUEUE_FULL,
    NVME_ERR_EMPTY
} nvme_result;

/* Bring up a controller over an initialised FTL.
 *
 * host_mem is the memory the controller may DMA into and out of; the caller
 * owns it. queue_depth is the number of slots in each ring. page_size is the
 * PRP page granularity and must be a power of two of at least 64 bytes. */
nvme_result nvme_init(nvme_ctrl *ctrl, ftl_dev *ftl,
                      uint8_t *host_mem, uint64_t host_mem_size,
                      uint32_t queue_depth, uint32_t page_size);

void nvme_free(nvme_ctrl *ctrl);

/* ---- the host side ----------------------------------------------------- */

/* Claim the next submission slot. Returns NULL when the ring is full — one
 * slot is always left empty, because a ring whose head and tail are equal
 * cannot say whether it is empty or full. Fill the entry in, then ring the
 * doorbell. */
nvme_sqe *nvme_sq_next(nvme_ctrl *ctrl);

/* Tell the controller how far the host has produced. In hardware this is a
 * single write to a register in the controller's PCIe BAR. */
void nvme_sq_doorbell(nvme_ctrl *ctrl, uint32_t tail);

/* Convenience: claim a slot, copy the command in, ring the doorbell. */
nvme_result nvme_submit(nvme_ctrl *ctrl, const nvme_sqe *cmd);

/* Look at the slot the host expects next. Returns it only if its phase bit
 * says the controller has written it since the host last passed this point,
 * otherwise NULL. This is the whole of completion detection. */
const nvme_cqe *nvme_cq_peek(const nvme_ctrl *ctrl);

/* Consume the entry nvme_cq_peek returned and ring the completion doorbell. */
void nvme_cq_advance(nvme_ctrl *ctrl);

/* ---- the controller side ----------------------------------------------- */

/* Fetch, execute and complete up to max_cmds commands. Returns how many were
 * processed. This is the controller's main loop; calling it is the simulator's
 * stand-in for the device being given time on the bus. */
uint32_t nvme_process(nvme_ctrl *ctrl, uint32_t max_cmds);

/* ---- helpers for callers that just want the drive ---------------------- */

/* Submit one command, run the controller, and collect the completion.
 * Returns the status code (NVME_SC_*). */
uint16_t nvme_execute(nvme_ctrl *ctrl, const nvme_sqe *cmd);

/* Build the common commands. buf_addr is an address in host memory. */
void nvme_build_rw(nvme_sqe *cmd, uint8_t opcode, uint16_t cid, uint32_t nsid,
                   uint64_t slba, uint32_t nlb, uint64_t prp1, uint64_t prp2);

const char *nvme_sc_name(uint16_t sc);
void nvme_stats_print(const nvme_ctrl *ctrl, FILE *out);

#endif /* MINISSD_NVME_H */
