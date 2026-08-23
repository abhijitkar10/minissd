/*
 * test_nvme.c — does the front end speak the protocol correctly?
 *
 * Three things get tested here, and they are quite different in character:
 *
 *   1. The queue mechanics. Rings, doorbells, and the phase bit. These are
 *      pure protocol and they are either right or catastrophically wrong.
 *   2. The DMA descriptors. A command carries addresses, not data, and the
 *      controller has to walk them correctly and refuse to touch anything
 *      outside the memory the host granted it.
 *   3. The commands themselves, including the ones that must fail.
 */

#include "nvme.h"
#include "test.h"

#include <stdlib.h>
#include <string.h>

/* A small drive, so a test can exercise the whole of it. */
#define T_BLOCKS   64u
#define T_PAGES    16u
#define T_PGSIZE   64u          /* one LBA is one flash page */
#define T_ENDUR 100000u
#define T_OP       14u
#define T_QDEPTH    8u

/* PRP page size. Deliberately tiny: 256 bytes holds 32 addresses, so a
 * PRP list fills up and has to chain after only a few kilobytes of data.
 * At a realistic 4 KB it would take megabytes to reach that path, and the
 * chaining code would never be tested. */
#define T_PRP_PAGE 256u

#define HOST_MEM  (256u * 1024u)

/* Where things live in the pretend host memory. */
#define DATA_BASE   0x1000u
#define ALT_BASE    0x9000u
#define LIST_BASE  0x11000u
#define DSM_BASE   0x19000u

static void pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = (uint8_t)(seed * 2654435761u + i * 97u);
}

/*
 * Lay out a scatter list the way a driver would, and hand back the PRP1 and
 * PRP2 the command should carry.
 *
 * pages[] holds the host address of each page of the transfer, in order.
 * They do not have to be next to each other — that is the entire point of a
 * scatter/gather descriptor, and one of the tests deliberately shuffles them.
 */
static void build_prps(uint8_t *host, uint32_t len, uint32_t page,
                       const uint64_t *pages, uint32_t npages,
                       uint64_t list_base, uint64_t *prp1, uint64_t *prp2)
{
    *prp1 = pages[0];
    *prp2 = 0;
    if (npages == 1)
        return;
    if (npages == 2) {
        *prp2 = pages[1];
        return;
    }

    /* Three or more pages: PRP2 is a list. */
    uint32_t slots = page / 8u;
    uint64_t list = list_base;
    uint32_t list_pages = 1;
    uint32_t slot = 0;
    uint32_t next = 1;
    uint32_t done = page;

    *prp2 = list;
    while (done < len) {
        if (slot == slots - 1u && len - done > page) {
            /* Out of room in this list page, and still data to describe:
             * the last slot points at another list page instead. */
            uint64_t nl = list_base + (uint64_t)list_pages * page;
            list_pages++;
            memcpy(host + list + (uint64_t)slot * 8u, &nl, 8);
            list = nl;
            slot = 0;
            continue;
        }
        memcpy(host + list + (uint64_t)slot * 8u, &pages[next], 8);
        done += (len - done > page) ? page : (len - done);
        next++;
        slot++;
    }
}

/* Contiguous page addresses starting at base. */
static uint32_t contiguous(uint64_t base, uint32_t len, uint32_t page,
                           uint64_t *out, uint32_t cap)
{
    uint32_t n = (len + page - 1u) / page;
    if (n > cap) n = cap;
    for (uint32_t i = 0; i < n; i++)
        out[i] = base + (uint64_t)i * page;
    return n;
}

int main(void)
{
    nand_dev  nand;
    ftl_dev   ftl;
    nvme_ctrl ctrl;
    uint8_t  *host = calloc(HOST_MEM, 1);

    printf("MiniSSD phase 5 - NVMe front end\n");
    if (host == NULL) { printf("FAILED: out of memory\n"); return 1; }

    CHECK_STATUS(nand_init(&nand, T_BLOCKS, T_PAGES, T_PGSIZE, T_ENDUR),
                 NAND_OK);
    CHECK_FTL(ftl_init(&ftl, &nand, T_OP), FTL_OK);
    CHECK(nvme_init(&ctrl, &ftl, host, HOST_MEM, T_QDEPTH, T_PRP_PAGE)
          == NVME_OK);

    /* ------------------------------------------------------------------ */
    TEST_CASE("the controller reports the drive the FTL actually has");
    CHECK(ctrl.lba_size == T_PGSIZE);
    CHECK(ctrl.ns_size_lbas == ftl.num_logical_pages);

    nvme_sqe cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.opcode = NVME_CMD_IDENTIFY;
    cmd.nsid   = 1;
    cmd.cdw10  = NVME_CNS_NAMESPACE;
    {
        uint64_t pages[32];
        uint32_t n = contiguous(DATA_BASE, 4096, T_PRP_PAGE, pages, 32);
        build_prps(host, 4096, T_PRP_PAGE, pages, n, LIST_BASE,
                   &cmd.prp1, &cmd.prp2);
    }
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);

    uint64_t nsze;
    memcpy(&nsze, host + DATA_BASE, 8);
    CHECK(nsze == ctrl.ns_size_lbas);
    /* LBA data size is a power of two, at offset 130 of LBA Format 0. */
    CHECK(host[DATA_BASE + 130] == 6);          /* 2^6 = 64 bytes */

    TEST_CASE("identify controller answers too, with a sane MDTS");
    cmd.cdw10 = NVME_CNS_CONTROLLER;
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
    CHECK(memcmp(host + DATA_BASE + 24, "MiniSSD", 7) == 0);
    CHECK(host[DATA_BASE + 77] > 0);

    TEST_CASE("an identify the controller does not implement is refused");
    cmd.cdw10 = 0x99u;
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_INVALID_FIELD);

    /* ------------------------------------------------------------------ */
    TEST_CASE("one block: write it, read it back through host memory");
    /* The data never appears in the command. It is written into host memory,
     * the command points at it, and the controller fetches it by DMA. */
    pattern(host + DATA_BASE, T_PGSIZE, 5);
    nvme_build_rw(&cmd, NVME_CMD_WRITE, 0x1234, 1, 10, 1, DATA_BASE, 0);
    CHECK(cmd.cdw12 == 0);            /* one block is encoded as zero */
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);

    memset(host + ALT_BASE, 0, T_PGSIZE);
    nvme_build_rw(&cmd, NVME_CMD_READ, 0x1235, 1, 10, 1, ALT_BASE, 0);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
    CHECK(memcmp(host + DATA_BASE, host + ALT_BASE, T_PGSIZE) == 0);

    TEST_CASE("an LBA nobody has written reads back as zeros, not an error");
    memset(host + ALT_BASE, 0xEE, T_PGSIZE);
    nvme_build_rw(&cmd, NVME_CMD_READ, 1, 1, 500, 1, ALT_BASE, 0);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
    for (uint32_t i = 0; i < T_PGSIZE; i++)
        if (host[ALT_BASE + i] != 0) { CHECK(host[ALT_BASE + i] == 0); break; }

    /* ------------------------------------------------------------------ */
    TEST_CASE("a transfer spanning two pages uses PRP1 and PRP2 directly");
    {
        uint32_t nlb = T_PRP_PAGE * 2u / T_PGSIZE;      /* exactly two pages */
        uint32_t len = nlb * T_PGSIZE;
        uint64_t pages[2] = { DATA_BASE, DATA_BASE + T_PRP_PAGE };
        uint64_t p1, p2;
        build_prps(host, len, T_PRP_PAGE, pages, 2, LIST_BASE, &p1, &p2);
        CHECK(p2 == DATA_BASE + T_PRP_PAGE);            /* not a list */

        pattern(host + DATA_BASE, len, 77);
        nvme_build_rw(&cmd, NVME_CMD_WRITE, 2, 1, 20, nlb, p1, p2);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);

        uint64_t rd[2] = { ALT_BASE, ALT_BASE + T_PRP_PAGE };
        build_prps(host, len, T_PRP_PAGE, rd, 2, LIST_BASE, &p1, &p2);
        memset(host + ALT_BASE, 0, len);
        nvme_build_rw(&cmd, NVME_CMD_READ, 3, 1, 20, nlb, p1, p2);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
        CHECK(memcmp(host + DATA_BASE, host + ALT_BASE, len) == 0);
    }

    TEST_CASE("PRP2 must be page aligned when it points at data");
    nvme_build_rw(&cmd, NVME_CMD_WRITE, 4, 1, 20,
                  T_PRP_PAGE * 2u / T_PGSIZE, DATA_BASE, DATA_BASE + 3u);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_INVALID_FIELD);

    /* ------------------------------------------------------------------ */
    TEST_CASE("a longer transfer walks a PRP list, and chains between lists");
    {
        /* 200 blocks of 64 B is 12800 B: 50 pages of 256 B. A list page holds
         * 32 addresses, so the controller has to follow a chain pointer. */
        uint32_t nlb = 200u;
        uint32_t len = nlb * T_PGSIZE;
        uint64_t pages[64], rd[64];
        uint32_t n = contiguous(DATA_BASE, len, T_PRP_PAGE, pages, 64);
        CHECK(n == 50);

        uint64_t p1, p2;
        build_prps(host, len, T_PRP_PAGE, pages, n, LIST_BASE, &p1, &p2);
        CHECK(p2 == LIST_BASE);                 /* it is a list this time */

        pattern(host + DATA_BASE, len, 1234);
        nvme_build_rw(&cmd, NVME_CMD_WRITE, 5, 1, 100, nlb, p1, p2);
        uint64_t lists_before = ctrl.prp_lists_walked;
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
        /* Two list pages touched means the chain pointer was followed. */
        CHECK(ctrl.prp_lists_walked - lists_before == 2);

        contiguous(ALT_BASE, len, T_PRP_PAGE, rd, 64);
        build_prps(host, len, T_PRP_PAGE, rd, n, LIST_BASE + 0x2000u, &p1, &p2);
        memset(host + ALT_BASE, 0, len);
        nvme_build_rw(&cmd, NVME_CMD_READ, 6, 1, 100, nlb, p1, p2);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
        CHECK(memcmp(host + DATA_BASE, host + ALT_BASE, len) == 0);
    }

    TEST_CASE("the pages of a transfer need not be next to each other");
    /* This is what scatter/gather is for: the host's buffer is a set of
     * scattered pages, and the drive still sees one contiguous LBA range. */
    {
        uint32_t nlb = 40u;                     /* 2560 B = 10 pages */
        uint32_t len = nlb * T_PGSIZE;
        uint32_t npages = len / T_PRP_PAGE;
        uint64_t pages[10];
        /* Deliberately backwards in memory. */
        for (uint32_t i = 0; i < npages; i++)
            pages[i] = DATA_BASE + (uint64_t)(npages - 1u - i) * T_PRP_PAGE;

        /* Write a recognisable pattern into the pages in transfer order. */
        uint8_t expect[2560];
        pattern(expect, len, 4242);
        for (uint32_t i = 0; i < npages; i++)
            memcpy(host + pages[i], expect + i * T_PRP_PAGE, T_PRP_PAGE);

        uint64_t p1, p2;
        build_prps(host, len, T_PRP_PAGE, pages, npages, LIST_BASE, &p1, &p2);
        nvme_build_rw(&cmd, NVME_CMD_WRITE, 7, 1, 300, nlb, p1, p2);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);

        uint64_t rd[10];
        contiguous(ALT_BASE, len, T_PRP_PAGE, rd, 10);
        build_prps(host, len, T_PRP_PAGE, rd, npages, LIST_BASE, &p1, &p2);
        memset(host + ALT_BASE, 0, len);
        nvme_build_rw(&cmd, NVME_CMD_READ, 8, 1, 300, nlb, p1, p2);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
        CHECK(memcmp(host + ALT_BASE, expect, len) == 0);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("the controller refuses to touch memory it was not given");
    /* A controller that DMAs outside the host's buffer is a security hole in
     * real hardware, so this is checked on every single address. */
    nvme_build_rw(&cmd, NVME_CMD_WRITE, 10, 1, 10, 1, HOST_MEM + 4096u, 0);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_DATA_XFER_ERROR);

    /* A buffer that starts inside host memory but runs off the end. The
     * first eight bytes are legal, so the check has to be per chunk rather
     * than per command. */
    nvme_build_rw(&cmd, NVME_CMD_READ, 9, 1, 10, 1, HOST_MEM - 8u, HOST_MEM);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_DATA_XFER_ERROR);

    TEST_CASE("commands that should fail, fail with the right status");
    nvme_build_rw(&cmd, NVME_CMD_READ, 11, 1, ctrl.ns_size_lbas, 1,
                  DATA_BASE, 0);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_LBA_OUT_OF_RANGE);

    nvme_build_rw(&cmd, NVME_CMD_READ, 12, 1, ctrl.ns_size_lbas - 2u, 8,
                  DATA_BASE, 0);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_LBA_OUT_OF_RANGE);

    nvme_build_rw(&cmd, NVME_CMD_READ, 13, 7, 0, 1, DATA_BASE, 0);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_INVALID_NAMESPACE);

    nvme_build_rw(&cmd, 0x5Au, 14, 1, 0, 1, DATA_BASE, 0);
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_INVALID_OPCODE);

    /* The whole test drive is smaller than the default 128 KB transfer
     * limit, so lower the limit to reach the check at all. A host is
     * required to read MDTS from Identify Controller and respect it. */
    {
        uint32_t saved = ctrl.mdts_bytes;
        ctrl.mdts_bytes = 8u * T_PGSIZE;
        nvme_build_rw(&cmd, NVME_CMD_READ, 15, 1, 0, 9, DATA_BASE, 0);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_INVALID_FIELD);
        nvme_build_rw(&cmd, NVME_CMD_READ, 15, 1, 0, 8, DATA_BASE,
                      DATA_BASE + T_PRP_PAGE);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
        ctrl.mdts_bytes = saved;
    }

    TEST_CASE("flush succeeds, because a host that sees it fail assumes loss");
    memset(&cmd, 0, sizeof cmd);
    cmd.opcode = NVME_CMD_FLUSH;
    cmd.nsid   = 1;
    cmd.cid    = 16;
    CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);

    /* ------------------------------------------------------------------ */
    TEST_CASE("deallocate is TRIM: the drive forgets the range");
    {
        pattern(host + DATA_BASE, T_PGSIZE, 21);
        nvme_build_rw(&cmd, NVME_CMD_WRITE, 17, 1, 400, 1, DATA_BASE, 0);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
        CHECK(ftl.l2p[400] != FTL_PPA_NONE);

        /* One 16-byte range descriptor: attributes, length, starting LBA. */
        uint32_t nlb = 4;
        uint64_t slba = 400;
        memset(host + DSM_BASE, 0, 16);
        memcpy(host + DSM_BASE + 4, &nlb,  4);
        memcpy(host + DSM_BASE + 8, &slba, 8);

        memset(&cmd, 0, sizeof cmd);
        cmd.opcode = NVME_CMD_DSM;
        cmd.nsid   = 1;
        cmd.cid    = 18;
        cmd.prp1   = DSM_BASE;
        cmd.cdw10  = 0;            /* one range, zero-based */
        cmd.cdw11  = 0x4u;         /* the Deallocate bit */
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);

        CHECK(ftl.l2p[400] == FTL_PPA_NONE);
        CHECK(ctrl.lbas_deallocated == 4);

        /* And the host now reads zeros there. */
        memset(host + ALT_BASE, 0xEE, T_PGSIZE);
        nvme_build_rw(&cmd, NVME_CMD_READ, 19, 1, 400, 1, ALT_BASE, 0);
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
        CHECK(host[ALT_BASE] == 0);

        TEST_CASE("dataset management without the deallocate bit is refused");
        cmd.opcode = NVME_CMD_DSM;
        cmd.cdw11  = 0;
        cmd.prp1   = DSM_BASE;
        cmd.cdw10  = 0;
        CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_INVALID_FIELD);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("queue mechanics: doorbells, completion order, and the phase bit");
    {
        /* Drain anything outstanding first. */
        while (nvme_cq_peek(&ctrl) != NULL)
            nvme_cq_advance(&ctrl);

        uint8_t phase_at_start = ctrl.cq.host_phase;

        /* Fill the submission ring. One slot always stays empty, because a
         * ring with head == tail has to mean empty. */
        uint32_t queued = 0;
        for (uint32_t i = 0; i < T_QDEPTH + 4u; i++) {
            nvme_sqe c;
            nvme_build_rw(&c, NVME_CMD_READ, (uint16_t)(100 + i), 1,
                          i % 50u, 1, DATA_BASE, 0);
            if (nvme_submit(&ctrl, &c) != NVME_OK)
                break;
            queued++;
        }
        CHECK(queued == T_QDEPTH - 1u);

        /* The controller has not run, so nothing has completed. */
        CHECK(nvme_cq_peek(&ctrl) == NULL);

        uint32_t head_before = ctrl.sq.head;
        uint32_t done = nvme_process(&ctrl, 100);
        CHECK(done == queued);

        /* Completions come back in submission order, carrying the command
         * identifier the host chose. That is how a host with many commands
         * in flight matches an answer to a question. */
        for (uint32_t i = 0; i < queued; i++) {
            const nvme_cqe *e = nvme_cq_peek(&ctrl);
            CHECK(e != NULL);
            if (e == NULL) break;
            CHECK(e->cid == (uint16_t)(100 + i));
            CHECK(NVME_CQE_SC(e->status) == NVME_SC_SUCCESS);
            CHECK(NVME_CQE_PHASE(e->status) == ctrl.cq.host_phase);
            /* sq_head is a snapshot taken when that command was fetched,
             * not the controller's current position. It is how the host
             * learns which submission slots it may reuse. */
            CHECK(e->sq_head == (head_before + i + 1u) % T_QDEPTH);
            nvme_cq_advance(&ctrl);
        }
        CHECK(nvme_cq_peek(&ctrl) == NULL);

        /* Keep going until the completion ring wraps. The phase bit must
         * flip, or the host would mistake stale entries for fresh ones. */
        phase_at_start = ctrl.cq.host_phase;
        uint32_t flips = 0;
        for (uint32_t i = 0; i < T_QDEPTH * 3u; i++) {
            nvme_sqe c;
            nvme_build_rw(&c, NVME_CMD_READ, (uint16_t)(200 + i), 1, 1, 1,
                          DATA_BASE, 0);
            uint8_t before = ctrl.cq.host_phase;
            CHECK(nvme_execute(&ctrl, &c) == NVME_SC_SUCCESS);
            if (ctrl.cq.host_phase != before)
                flips++;
        }
        CHECK(flips >= 2);
        /* An even number of laps must land back where it started. */
        CHECK((ctrl.cq.host_phase == phase_at_start) == (flips % 2 == 0));
    }

    TEST_CASE("the controller stops fetching if the host stops collecting");
    {
        while (nvme_cq_peek(&ctrl) != NULL)
            nvme_cq_advance(&ctrl);

        for (uint32_t i = 0; i < T_QDEPTH - 1u; i++) {
            nvme_sqe c;
            nvme_build_rw(&c, NVME_CMD_READ, (uint16_t)(300 + i), 1, 1, 1,
                          DATA_BASE, 0);
            CHECK(nvme_submit(&ctrl, &c) == NVME_OK);
        }
        /* Never touch the completion doorbell, then ask for more work than
         * the completion ring can hold. It must stop, not overwrite. */
        uint32_t processed = nvme_process(&ctrl, 1000);
        CHECK(processed <= T_QDEPTH - 1u);

        uint32_t collected = 0;
        while (nvme_cq_peek(&ctrl) != NULL) { nvme_cq_advance(&ctrl); collected++; }
        CHECK(collected == processed);
    }

    /* ------------------------------------------------------------------ */
    TEST_CASE("hammering the drive through the protocol keeps the data right");
    /* Everything above tests one thing at a time. This drives real traffic
     * through the queues and checks the host always reads back its last
     * write, exactly as the FTL suite does — but from the outside. */
    {
        /* A stretch of the namespace no earlier test has touched, so
         * "never written" really means never written. */
        const uint32_t base = 500;
        uint32_t lbas = 300;
        uint32_t *expect = malloc(lbas * sizeof(uint32_t));
        CHECK(expect != NULL);
        if (expect == NULL) { TEST_REPORT(); return 1; }
        for (uint32_t i = 0; i < lbas; i++)
            expect[i] = UINT32_MAX;

        srand(5);
        uint32_t seed = 0;
        uint32_t mismatches = 0;

        for (uint32_t step = 0; step < 20000; step++) {
            uint32_t idx = (uint32_t)rand() % lbas;
            uint32_t lba = base + idx;
            int roll = rand() % 100;

            if (roll < 65) {
                seed++;
                pattern(host + DATA_BASE, T_PGSIZE, seed);
                nvme_build_rw(&cmd, NVME_CMD_WRITE, (uint16_t)step, 1,
                              lba, 1, DATA_BASE, 0);
                uint16_t wsc = nvme_execute(&ctrl, &cmd);
                if (wsc != NVME_SC_SUCCESS) {
                    printf("   write stopped at step %u: %s\n", step,
                           nvme_sc_name(wsc));
                    break;
                }
                expect[idx] = seed;
            } else {
                memset(host + ALT_BASE, 0xCD, T_PGSIZE);
                nvme_build_rw(&cmd, NVME_CMD_READ, (uint16_t)step, 1,
                              lba, 1, ALT_BASE, 0);
                uint16_t rsc = nvme_execute(&ctrl, &cmd);
                if (rsc != NVME_SC_SUCCESS) {
                    if (mismatches == 0)
                        printf("   first read failure at step %u lba %u: %s\n",
                               step, lba, nvme_sc_name(rsc));
                    mismatches++;
                    continue;
                }
                if (expect[idx] == UINT32_MAX) {
                    for (uint32_t i = 0; i < T_PGSIZE; i++)
                        if (host[ALT_BASE + i] != 0) {
                            if (mismatches == 0)
                                printf("   lba %u should read zero, "
                                       "byte %u is %02x\n",
                                       lba, i, host[ALT_BASE + i]);
                            mismatches++;
                            break;
                        }
                } else {
                    uint8_t want[T_PGSIZE];
                    pattern(want, T_PGSIZE, expect[idx]);
                    if (memcmp(want, host + ALT_BASE, T_PGSIZE) != 0) {
                        if (mismatches == 0)
                            printf("   first data mismatch at step %u lba %u\n",
                                   step, lba);
                        mismatches++;
                    }
                }
            }
        }
        CHECK(mismatches == 0);

        /* Full sweep at the end, not just the sampled reads. */
        for (uint32_t i = 0; i < lbas; i++) {
            memset(host + ALT_BASE, 0xCD, T_PGSIZE);
            nvme_build_rw(&cmd, NVME_CMD_READ, 1, 1, base + i, 1, ALT_BASE, 0);
            CHECK(nvme_execute(&ctrl, &cmd) == NVME_SC_SUCCESS);
            if (expect[i] != UINT32_MAX) {
                uint8_t want[T_PGSIZE];
                pattern(want, T_PGSIZE, expect[i]);
                CHECK(memcmp(want, host + ALT_BASE, T_PGSIZE) == 0);
            }
        }
        free(expect);

        CHECK(ftl_check(&ftl, stdout) == 0);
        /* Only the deliberately malformed commands above should have
         * failed. Anything else means the drive broke under load. */
        CHECK(ctrl.cmd_errors == 10);
        printf("   %llu commands through the queues, %llu failed (all on "
               "purpose)\n",
               (unsigned long long)ctrl.cmds_completed,
               (unsigned long long)ctrl.cmd_errors);
    }

    printf("\n");
    nvme_stats_print(&ctrl, stdout);

    nvme_free(&ctrl);
    ftl_free(&ftl);
    nand_free(&nand);
    free(host);

    TEST_REPORT();
    return tests_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
