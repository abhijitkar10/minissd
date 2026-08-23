# MiniSSD

An SSD firmware simulator, written from scratch in C.

It models a NAND flash chip, the firmware that manages it (the Flash
Translation Layer), and the NVMe interface a computer uses to talk to it.
No hardware needed. No external libraries. It runs on a laptop.

**Status:** Phases 1 and 2 of 7 complete — the NAND flash model and the
Flash Translation Layer.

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

## What exists right now

### Phase 1 — the flash chip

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

### Phase 2 — the Flash Translation Layer

`src/ftl.c` is the firmware that makes that awkward chip look like a normal
disk. It keeps a table mapping every logical page the host knows about to the
physical page it really lives on. A write goes to the next free physical page
and the table is updated; the old page is marked dead, not erased.

It also implements TRIM (the host saying "I don't need this address any
more"), tracks how many pages in each block are still live, skips bad blocks,
and reports **write amplification** — flash writes divided by host writes.

There is no garbage collection yet, so once the free blocks run out the drive
returns `FTL_ERR_NO_SPACE` even though much of it is dead pages. That is
phase 3's problem, and phase 2 measures exactly how big it is:

```
   OP    seq writes  overwrites       WAF   dead space  best vic  pred WAF
    7%       15296        1088     1.000        6.6%        53      5.82
   14%       14144        2240     1.000       13.7%       46      3.56
   28%       11840        4544     1.000       27.7%       31      1.94
```

Read that last column carefully. At 7% over-provisioning the emptiest block
on the drive still holds 53 live pages out of 64. To reclaim it, a collector
would have to copy those 53 elsewhere — so it gains 11 usable pages for 64
pages of work. That is a write amplification of 5.8. At 28% over-provisioning
the same collector pays 1.9.

That curve is the central trade-off in SSD firmware, and this phase predicts
it before a single line of garbage collection is written. Phase 3's job is to
beat those numbers.

## Build and run

```bash
make test     # build and run both test suites
make demo     # fill a 64 MiB drive until it runs out, print the table above
make asan     # tests again, under AddressSanitizer and UBSan
```

1,155 checks pass, clean under both gcc and clang with
`-Wall -Wextra -Werror -Wconversion`, and clean under sanitizers.

## Layout

```
include/nand.h     the flash chip's contract, and why each rule exists
include/ftl.h      the translation layer's contract
src/nand.c         the flash model
src/ftl.c          the page-mapped FTL
tests/test_nand.c  one test per flash rule
tests/test_ftl.c   mapping tests, plus randomised read-back verification
tests/test.h       a small test framework
tools/demo_fill.c  fills a drive to exhaustion and prints the numbers
docs/ROADMAP.md    the seven phases
docs/DESIGN_DECISIONS.md   every choice, its alternatives, and why
docs/INTERVIEW.md  questions this project invites, and the answers
docs/BUILD_LOG.md  what was built when
```

## Roadmap

1. ✅ NAND flash model
2. ✅ Page-mapped FTL — the translation table and the write path
3. ⬜ Garbage collection — measure write amplification
4. ⬜ Wear levelling — measure erase spread
5. ⬜ NVMe front end — command queues, doorbells, PRP descriptors
6. ⬜ Workload generator and metrics — IOPS, p99 latency, WAF
7. ⬜ Power-loss recovery — rebuild the map from OOB after a crash

See [docs/ROADMAP.md](docs/ROADMAP.md) for what each phase involves.
