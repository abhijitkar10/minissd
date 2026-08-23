# Build log

What was built, when, and what it measured. Newest entry at the top.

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
