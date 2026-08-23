# MiniSSD

An SSD firmware simulator, written from scratch in C.

It models a NAND flash chip, the firmware that manages it (the Flash
Translation Layer), and the NVMe interface a computer uses to talk to it.
No hardware needed. No external libraries. It runs on a laptop.

**Status:** Phases 1–3 of 7 complete — the NAND flash model, the Flash
Translation Layer, and garbage collection.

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

With collection switched off — `make demo` still runs that case — the drive
dies the moment free blocks run out, at 7% over-provisioning with only 6.6%
of its pages dead but unreachable.

### Phase 3 — garbage collection

A dead page cannot be erased on its own, so reclaiming means picking a block,
moving whatever is still live in it somewhere else, and erasing the whole
thing. Those moves are writes the host never asked for. That is where write
amplification above 1.0 comes from, and it is the number this phase exists to
measure.

Three victim policies are implemented, because "greedy is best" is a
measurable claim and not a comment:

```
  policy     OP  host writes  pages copied    erases      WAF   erase min/max
  greedy     7%       45888       320893      5717    7.993       0/28
  greedy    14%       42432       118586      2484    3.795       0/13
  greedy    28%       35520        32678       998    1.920       0/5

  fifo       7%       45888       371454      6507    9.095       0/27
  fifo      14%       42432       128750      2643    4.034       0/11
  fifo      28%       35520        34802      1031    1.980       0/5

  random     7%       45888       483773      8262   11.542       0/45
  random    14%       42432       216897      4020    6.112       0/25
  random    28%       35520        74227      1647    3.090       0/14
```

Two things fall out of that table.

**Spare capacity is the biggest lever by far.** Going from 7% to 28%
over-provisioning costs a fifth of the advertised size and takes write
amplification from 8.0 down to 1.9. That is the trade a vendor is making when
they build a 960 GB drive out of 1024 GB of flash.

**Victim choice is the second lever, and a smaller one.** Greedy beats FIFO
beats random at every setting, but the spread between policies is narrower
than the spread between over-provisioning settings.

One more result worth knowing: rewriting addresses *in order* costs nothing
to collect at all. Sequential rewrites kill whole blocks at a time, so greedy
always finds a block with nothing live in it and copies zero pages. WAF stays
exactly 1.0. That is why the measurement above uses random addresses, and why
real SSDs are fast on sequential workloads and slow on random ones.

The `erase min/max` column is phase 4's problem. Nothing yet tries to wear
blocks evenly, and some blocks have been erased 28 times while others have
never been erased at all.

## Build and run

```bash
make test     # build and run both test suites
make demo     # run the measurement tools, print the tables above
make asan     # tests again, under AddressSanitizer and UBSan
```

2,855 checks pass, clean under both gcc and clang with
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
tools/demo_fill.c  fills a drive with collection off - the "before" numbers
tools/demo_gc.c    measures what collection costs - the "after" numbers
docs/ROADMAP.md    the seven phases
docs/DESIGN_DECISIONS.md   every choice, its alternatives, and why
docs/INTERVIEW.md  questions this project invites, and the answers
docs/BUILD_LOG.md  what was built when
```

## Roadmap

1. ✅ NAND flash model
2. ✅ Page-mapped FTL — the translation table and the write path
3. ✅ Garbage collection — measure write amplification
4. ⬜ Wear levelling — measure erase spread
5. ⬜ NVMe front end — command queues, doorbells, PRP descriptors
6. ⬜ Workload generator and metrics — IOPS, p99 latency, WAF
7. ⬜ Power-loss recovery — rebuild the map from OOB after a crash

See [docs/ROADMAP.md](docs/ROADMAP.md) for what each phase involves.
