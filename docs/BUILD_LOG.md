# Build log

What was built, when, and what it measured. Newest entry at the top.

---

## 2026-08-25 — Phase 7: power-loss recovery

**Built:** `nand_read_oob` (spare-area-only read, cheaper than a full one),
`ftl_recover`, map-region reuse across recovery, `tests/test_recover.c`
(14,852 checks), `tools/demo_recover.c`. `map_setup` split out of
`ftl_set_map` so recovery can reuse it while keeping a rebuilt table.

**What it does:** throws away every byte of firmware RAM, then rebuilds the
whole drive state by scanning the spare bytes of every written page. For each
logical page it keeps the copy with the highest sequence number; the rest are
overwrites or relocations a collection never finished. It also resumes the
write pointer where the drive left off, rebuilds the free list, and — if the
drive was running with the mapping table paged — reuses the old map region's
blocks for the new one.

**Measured** (8 MiB drive, 512 blocks × 32 pages × 512 B, 20% OP):

| drive full | live pages | pages scanned | stale found | scan time |
|---|---|---|---|---|
| 10% | 1,312 | 6,627 | 5,000 | 198.8 ms |
| 25% | 3,280 | 8,534 | 5,000 | 256.0 ms |
| 50% | 6,560 | 11,711 | 5,000 | 351.3 ms |
| 75% | 9,840 | 14,889 | 5,000 | 446.7 ms |
| 100% | 13,120 | 16,283 | 3,159 | 488.5 ms |

Projected full-scan recovery on real drives (4 KB pages, 16 dies parallel):

| capacity | pages to read | serial | 16-way |
|---|---|---|---|
| 128 GB | 33.5 M | 1,007 s | 1.0 min |
| 512 GB | 134 M | 4,027 s | 4.2 min |
| **1 TB** | **268 M** | **8,053 s** | **8.4 min** |
| 4 TB | 1.07 B | 32,212 s | 33.6 min |

- **Ten crashes in a row on a full, actively-collecting drive: 31,730
  acknowledged writes, 1,943 blocks reclaimed, nothing lost.**
- A crash mid-collection needs no special handling. The collector writes the
  new copy before disowning the old, so both exist and the sequence numbers
  settle it. That ordering was chosen in phase 2 for a different reason.
- Scan cost tracks bytes written, not drive size: programming order within a
  block means the first page with no metadata ends the block.
- TRIM is advisory and does not survive a crash. Legal under NVMe; there is a
  test pinning it down.

**Two bugs found and fixed while building it:** recovery carved a *new* map
region from the free list, which fails on exactly the nearly-full drives that
most need recovery — fixed by recycling the old region's blocks. And the test
drive's geometry made the map region 11% of the whole drive, which is what
surfaced it.

**Known gaps:** no checkpoint, so recovery is O(drive size). The scan needs a
sequence number per logical page as working memory — as large as the mapping
table it rebuilds, which does not scale.

**Next:** the checkpoint. The 8.4-minute number is the argument for it.

---

## 2026-08-23 — Phase 6: mapping cache and latency

**Built:** `MAP_FULL` / `MAP_CACHED` modes, `ftl_set_map`, `ftl_flush_map`,
`ftl_dram_bytes`, `ftl_lookup`; map region as a two-half log with compaction;
LRU cache of map pages; live-page marks converted from a byte to a bit per
page. New `include/metrics.h` + `src/metrics.c` (latency percentiles), wired
into the NVMe layer so every command is timed. `tests/test_map.c` (138
checks), `tools/demo_map.c`.

**Measured** (32 MiB drive, 512 B pages, filled once then 120,000 random ops
at three writes per read):

| cache | mapping DRAM | hit rate | map rd/op | map wr/op | compactions | WAF |
|---|---|---|---|---|---|---|
| resident | 209,920 B | 100% | — | — | — | 2.444 |
| 4 pages | 3,740 B | 81.67% | 2.24 | 2.00 | 144 | 3.073 |
| 16 pages | 10,040 B | 82.25% | 2.15 | 1.93 | 138 | 3.073 |
| 64 pages | 35,240 B | 84.45% | 1.84 | 1.66 | 119 | 3.073 |
| 256 pages | 136,040 B | 93.07% | 0.74 | 0.74 | 53 | 3.073 |

Latency, µs of simulated flash time:

| cache | read p50 | read p99 | read max | write p50 | write p99 | write max |
|---|---|---|---|---|---|---|
| resident | 50 | 50 | 50 | 500 | 25,500 | 27,700 |
| 4 | 100 | 600 | 303,900 | 1,050 | 47,000 | 355,350 |
| 256 | 50 | 600 | 292,250 | 500 | 34,850 | 326,050 |

Projected to real capacities (4 KB pages, 14% OP, 4096-page cache):

| capacity | table resident | paged | live bitmap | saving |
|---|---|---|---|---|
| 128 GB | 128 MiB | 16.2 MiB | 4.6 MiB | 7.9× |
| 512 GB | 512 MiB | 16.6 MiB | 18.2 MiB | 30.9× |
| **1 TB** | **1024 MiB** | **17.1 MiB** | 36.5 MiB | **60.1×** |
| 4 TB | 4096 MiB | 20.1 MiB | 145.9 MiB | 204.3× |

- **60× less mapping DRAM at 1 TB**, at a cost of 0.74–2.24 flash reads per
  operation and write amplification rising 2.44 → 3.07.
- The hit rate has a ~67% floor built in: one host write touches the same map
  page three times. Quote `map rd/op` instead.
- Write p99 is the garbage collector (25–47 ms against a 500 µs p50).
- **Worst tail is map compaction at ~300 ms** — one command copies the whole
  live map log. Real firmware amortises this; the obvious next fix.
- Live-page marks went from a byte to a bit per page: 256 MB → 32 MB at 1 TB.
  It is now the largest structure left in RAM.

**Untuned:** map region sized at 4× the table, picked not swept.

**Design decisions:** see `DESIGN_DECISIONS.md` entries 41–49.

**Next:** phase 7, power-loss recovery — rebuild the mapping from the spare
bytes after an unclean shutdown.

---

## 2026-08-23 — Phase 5: NVMe front end

**Built:** `include/nvme.h`, `src/nvme.c` (~470 lines), `tests/test_nvme.c`
(726 checks), `tools/demo_nvme.c`.

**What it does:** submission and completion queue rings in host memory,
doorbell registers, separate controller and host phase bits, PRP descriptor
walking (single page, two pages, list, and chaining between list pages), and
bounds-checked DMA against the memory block the host granted. Commands: Read,
Write, Flush, Dataset Management (deallocate → TRIM), Identify for namespace
and controller. Real NVMe status codes on failure.

**Measured** — the same 128 MiB of writes at four I/O sizes:

| I/O size | commands | doorbells | doorbells/MiB | flash time |
|---|---|---|---|---|
| 4 KB | 32,768 | 33,289 | 260.1 | 17,161 ms |
| 16 KB | 8,192 | 8,323 | 65.0 | 17,920 ms |
| 64 KB | 2,048 | 2,081 | 16.3 | 17,920 ms |
| 128 KB | 1,024 | 1,041 | 8.1 | 17,920 ms |

- 32× fewer doorbells per MiB at 128 KB I/O than at 4 KB, for identical bytes.
- Flash time is flat across all four. Larger I/O buys fewer commands, not
  faster flash.

**Bug worth remembering:** the controller's phase bit and the host's expected
phase were one variable. Everything passed until the completion ring wrapped
for the first time — the eighth command on an eight-entry queue — and then
every command appeared to hang. They are separate in hardware because the
controller can be a lap ahead of the host. See `DESIGN_DECISIONS.md` #36.

**Design decisions:** see `DESIGN_DECISIONS.md` entries 34–40.

**Next:** phase 6 — workload generator, latency percentiles, and the
demand-paged mapping cache (the memory win).

---

## 2026-08-23 — Phase 4: wear levelling

**Built:** `WL_NONE` / `WL_DYNAMIC` / `WL_STATIC` policies, `ftl_set_wl()`,
`ftl_erase_spread()`, `ftl_erase_stddev()`, `tools/demo_wl.c`. Split
`gc_reclaim_one` into `pick_victim` + `reclaim_block` so collection and
levelling share the copy path.

**What it does:** dynamic levelling opens the least-erased free block instead
of the most recently freed one. Static levelling additionally forces a
migration when the erase-count gap exceeds a threshold (default 16): it
reclaims the least-erased block still holding data, evicting cold data into
the rotation.

**Measured** (16 MiB drive, 14% OP, skewed workload — 90% of writes into 10%
of addresses):

| policy | erase min/max | spread | stddev | WAF | total copied | cold moved | unworn blocks |
|---|---|---|---|---|---|---|---|
| none | 0/34 | 34 | 8.04 | 3.963 | 167,609 | 0 | 3 |
| dynamic | 0/29 | 29 | 7.25 | 3.972 | 168,121 | 0 | 1 |
| static | 10/26 | 16 | 5.23 | 3.990 | 169,153 | 78,964 | 0 |

Lifetime — host writes before the first block died (endurance 60):

| policy | host writes | relative |
|---|---|---|
| none | 130,246 | 1.00x |
| dynamic | 167,783 | 1.29x |
| static | 189,383 | **1.45x** |

- **45% more drive life.** That is the headline, not the spread.
- Static moved 78,964 cold pages but total copying rose under 1%: the work
  substitutes for collection work rather than adding to it. Only true because
  the workload is skewed enough to have real cold data.
- Dynamic is nearly free and does most of the work (29% of the 45%).

**Design decisions:** see `DESIGN_DECISIONS.md` entries 28–33.

**Untuned:** the static threshold of 16 was picked, not swept. Say so.

**Next:** phase 5, the NVMe front end — submission and completion queues,
doorbells, PRP descriptors.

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
