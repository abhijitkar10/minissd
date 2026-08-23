# MiniSSD

An SSD firmware simulator, written from scratch in C.

It models a NAND flash chip, the firmware that manages it (the Flash
Translation Layer), and the NVMe interface a computer uses to talk to it.
No hardware needed. No external libraries. It runs on a laptop.

**Status:** Phase 1 of 7 complete — the NAND flash model.

---

## Why an SSD needs firmware at all

A hard disk is simple. You tell it "write to address 500", and it writes to
address 500. Flash memory cannot do that, because of two physical rules:

1. **A page can be written only once.** To write it again, you first have to
   erase it. (A *page* is the smallest chunk you can read or write, usually
   4 KB.)
2. **Erase works on a whole block, never a single page.** (A *block* is a
   group of pages, usually 64 or more.)

So if the computer wants to overwrite one 4 KB page, the drive would have to
erase 256 KB to do it. That would be unbearably slow.

Firmware solves this by lying. When the computer says "write address 500",
the firmware writes to some *fresh, already-erased* page elsewhere, and notes
in a private table that address 500 now lives there. That table is the
**Flash Translation Layer**, or **FTL**. It is the heart of SSD firmware, and
building it is the point of this project.

Two problems follow from the lie, and each one is a later phase here:

- The drive fills up with dead pages, so a background job has to reclaim
  them. That is **garbage collection**, and the copying it does is wasted
  writing. The ratio of real flash writes to writes the user asked for is
  called **write amplification** — the number SSD firmware engineers care
  about most.
- Blocks die after a few thousand erases, so the firmware has to spread the
  damage evenly. That is **wear levelling**.

---

## What exists right now (phase 1)

`src/nand.c` is a flash chip that refuses to be used incorrectly. It enforces
all four physical rules:

| Rule | What happens if you break it |
|---|---|
| A page can be programmed once | `NAND_ERR_NOT_ERASED` |
| Pages in a block go in order 0,1,2,… | `NAND_ERR_OUT_OF_ORDER` |
| Erase takes a whole block | there is no per-page erase in the API |
| Blocks wear out | `NAND_ERR_WORN_OUT`, then the block is bad forever |

It also gives every page 16 spare **out-of-band (OOB)** bytes. Real firmware
stores the logical address there, so that after a power cut it can scan the
flash and rebuild its mapping table from scratch. Phase 7 will need this, so
it exists from the start.

The chip counts reads, programs, erases and simulated busy time, which is
where the latency and throughput numbers will come from later.

## Build and run

```bash
make test     # build and run the test suite
make asan     # same, under AddressSanitizer and UBSan
```

184 checks pass, clean under both gcc and clang with
`-Wall -Wextra -Werror -Wconversion`.

## Layout

```
include/nand.h     the flash chip's contract, and why each rule exists
src/nand.c         the flash model
tests/test_nand.c  one test per rule
tests/test.h       a nine-line test framework
docs/ROADMAP.md    the seven phases
docs/DESIGN_DECISIONS.md   every choice, its alternatives, and why
docs/INTERVIEW.md  questions this project invites, and the answers
docs/BUILD_LOG.md  what was built when
```

## Roadmap

1. ✅ NAND flash model
2. ⬜ Page-mapped FTL — the translation table and the write path
3. ⬜ Garbage collection — measure write amplification
4. ⬜ Wear levelling — measure erase spread
5. ⬜ NVMe front end — command queues, doorbells, PRP descriptors
6. ⬜ Workload generator and metrics — IOPS, p99 latency, WAF
7. ⬜ Power-loss recovery — rebuild the map from OOB after a crash

See [docs/ROADMAP.md](docs/ROADMAP.md) for what each phase involves.
