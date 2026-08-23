# Build log

What was built, when, and what it measured. Newest entry at the top.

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
