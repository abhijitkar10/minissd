# Build log

What was built, when, and what it measured. Newest entry at the top.

---

## 2026-08-23 — Phase 3: garbage collection

**Built:** `ftl_gc()`, three victim policies, `ftl_set_gc()`, `tools/demo_gc.c`.
`ftl_write` and collection now share one `program_into_open()` path.

**What it does:** when free blocks drop to the trigger (default 2), a host
write collects first. The collector picks a victim, walks its pages, skips
the dead ones, moves the live ones — taking each page's logical number from
its spare bytes — then erases the block and returns it to the free list. A
trigger of 0 disables collection, which keeps the phase-2 behaviour as a
regression test and as the "before" column.

**Measured** (64 MiB drive, filled once then rewritten at random three times
over, steady state only):

| policy | 7% OP | 14% OP | 28% OP |
|---|---|---|---|
| greedy | 7.99 | 3.80 | 1.92 |
| fifo   | 9.09 | 4.03 | 1.98 |
| random | 11.54 | 6.11 | 3.09 |

- Over-provisioning is the dominant lever; victim policy is secondary.
- Phase 2 predicted 5.82 for the *first* collection at 7% OP. Steady state
  measured 7.99, which is the right direction — the first victim is the
  easiest one.
- Sequential rewrites cost nothing: greedy finds fully-dead blocks and copies
  zero pages, WAF stays exactly 1.000. Tested.
- TRIM every fourth operation cut pages copied from 29,825 to 5,008.
- Erase spread after the run: 0 to 28. Nothing levels wear yet — phase 4.

**Design decisions:** see `DESIGN_DECISIONS.md` entries 20–27.

**Next:** phase 4, wear levelling. Target: shrink that 0–28 spread, and
report honestly what it costs in write amplification.

---

## 2026-08-23 — Phase 2: page-mapped Flash Translation Layer

**Built:** `include/ftl.h`, `src/ftl.c` (~330 lines), `tests/test_ftl.c`,
`tools/demo_fill.c`, `make demo` target.

**What it does:** maps every logical page the host knows about to a physical
page on the chip. Writes append to an open block and mark the previous copy
dead. Reads follow the table. TRIM forgets an address without touching flash.
Bad blocks are skipped, both at startup and when one dies mid-write. Every
page's spare bytes carry a magic number, the logical page number and a write
sequence number, ready for phase 7.

`ftl_check()` cross-checks the mapping table, the live-page marks, the
per-block counters and the free list against each other. Tests call it after
every interesting operation.

**Measured:**
- 971 checks in the FTL suite, 1,155 across the project. Clean under
  `-Werror -Wconversion` and under ASan/UBSan.
- Write amplification is exactly 1.000, as it must be with no garbage
  collection: 128 host writes, 128 flash programs, 0 erases.
- Filling a 64 MiB drive to exhaustion:

  | OP | sequential writes | overwrites before ENOSPC | dead space | emptiest block | implied GC WAF |
  |---|---|---|---|---|---|
  | 7%  | 15,296 | 1,088 | 6.6%  | 53/64 live | 5.82 |
  | 14% | 14,144 | 2,240 | 13.7% | 46/64 live | 3.56 |
  | 28% | 11,840 | 4,544 | 27.7% | 31/64 live | 1.94 |

- The last column is a prediction, not a measurement: reclaiming a block
  whose emptiest state is 53 live pages costs 64 pages of work for 11 usable
  pages. Phase 3 has to beat it.
- The random-hammering test fills the drive after 128 host writes with only
  54.7% of pages live — 45% of the drive is dead and unreachable.

**Design decisions:** see `DESIGN_DECISIONS.md` entries 10–19.

**Next:** phase 3, garbage collection. Target: beat the implied WAF above,
and produce the WAF-versus-over-provisioning curve.

---

## 2026-08-23 — Phase 1: NAND flash model

**Built:** `include/nand.h`, `src/nand.c` (~290 lines), `tests/test_nand.c`,
`tests/test.h`, `Makefile`, GitHub Actions CI.

**What it does:** models a NAND chip that enforces program-once pages,
block-granular erase, sequential page programming within a block, per-block
erase counters with wear-out, bad blocks, and 16 out-of-band bytes per page.
Counts reads, programs, erases and simulated busy time.

**Measured:**
- 184 checks pass.
- Clean build with `-Wall -Wextra -Werror -Wshadow -Wconversion`.
- Clean under AddressSanitizer and UndefinedBehaviorSanitizer.
- A full 32-page write-then-read pass of the test chip costs 17.6 ms of
  simulated flash busy time (32 × 500 µs program + 32 × 50 µs read).

**Design decisions:** see `DESIGN_DECISIONS.md` entries 1–9.

**Next:** phase 2, the page-mapped FTL.
