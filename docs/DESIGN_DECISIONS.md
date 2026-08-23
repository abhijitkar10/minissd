# Design decisions

One entry per real choice: what was decided, what else was possible, and why.
This is the document to reread before an interview.

---

## Phase 1 — the NAND flash model

### 1. Simulate the flash chip instead of using a file or a RAM disk

**Decided:** write a model that enforces flash's physical rules.

**Alternatives:** just use a big `malloc` buffer, or a file on disk, and let
any address be overwritten freely.

**Why:** the entire difficulty of SSD firmware comes from the rules. A buffer
you can overwrite in place has no need for a translation layer, no garbage
collection, and no wear levelling — so the project would model nothing. The
flash layer's job is to be strict enough that the layers above it must be
correct.

### 2. Enforce sequential page programming inside a block

**Decided:** page N can only be programmed when pages 0…N-1 already are.

**Alternatives:** allow programming any erased page in any order.

**Why:** modern 3D TLC NAND genuinely requires this. Programming pages out of
order disturbs the charge in neighbouring cells. Enforcing it means the FTL
in phase 2 is forced into the correct shape — an append-only write pointer
per block — rather than a design that could not run on real silicon.

### 3. Reading a never-written page returns an error, not just 0xFF

**Decided:** return `NAND_ERR_NOT_PROGRAMMED`, and also fill the caller's
buffer with 0xFF.

**Alternatives:** silently return 0xFF, exactly like real hardware.

**Why:** on real hardware, reading unwritten data is undefined garbage. In a
simulator it is always a firmware bug — the FTL's map pointed somewhere
wrong. Making it loud turns a subtle data-corruption bug into an immediate
failed assertion. The buffer is still filled with 0xFF so that a caller who
ignores the status code sees erased flash rather than stale heap memory,
which keeps the model honest either way.

### 4. Out-of-band (OOB) bytes exist from day one

**Decided:** every page carries 16 spare bytes, written atomically with the
data.

**Alternatives:** add them later, in phase 7, when power-loss recovery needs
them.

**Why:** power-loss recovery works by scanning flash and reading the logical
address stored beside each page. If the OOB area were added later, every
layer in between would have to be reworked to thread it through. It costs
almost nothing to carry now.

### 5. Blocks are retired by the chip, not by the firmware

**Decided:** the chip itself marks a block bad once its erase count reaches
the endurance limit, and refuses all further operations on it.

**Alternatives:** let the FTL track erase counts and decide.

**Why:** it mirrors reality — the drive discovers a bad block when an
operation fails, not by asking permission first. It also forces the FTL in
phases 3 and 4 to handle a failure that arrives mid-operation, which is the
realistic case.

### 6. Timing is a counter, not a sleep

**Decided:** each operation adds a fixed number of microseconds to a
`busy_us` counter (read 50 µs, program 500 µs, erase 3000 µs).

**Alternatives:** actually sleep, or measure real wall-clock time.

**Why:** the interesting latency numbers come from the *flash* operations,
not from how fast the simulator's C code runs on a laptop. A counter gives
repeatable results, and a million-operation test finishes in under a second
instead of taking an hour.

### 7. Flat arrays instead of per-block allocations

**Decided:** one contiguous array each for data, spare bytes, and page state,
indexed by absolute page number.

**Alternatives:** a `struct` per block, each owning its own buffers.

**Why:** one allocation instead of thousands, no pointer chasing, and the
index arithmetic is trivial. `nand_init` explicitly checks that the geometry
cannot overflow `size_t` before multiplying, because a silent wrap there
would become a heap overflow.

### 8. No test framework

**Decided:** a 50-line `test.h` with a counter and two macros.

**Alternatives:** CMocka, Unity, Check.

**Why:** the whole point is that everything here is understood line by line.
A test runner that prints failures and exits non-zero is all CI needs, and it
adds zero dependencies to install in the workflow.

### 9. `-Werror` from the first commit

**Decided:** warnings are build failures, including `-Wconversion` and
`-Wshadow`.

**Alternatives:** turn them on later, once the code settles.

**Why:** later never happens — by then there are hundreds of warnings and
they all get ignored. `-Wconversion` in particular catches the implicit
integer narrowing that causes real firmware bugs on 32-bit controllers.

---

## Phase 2 — the Flash Translation Layer

### 10. Page-mapped, not block-mapped or hybrid

**Decided:** one table entry per logical page. Any logical page can live at
any physical page.

**Alternatives:** *block mapping* maps a whole logical block to a physical
block, so the table is 64 times smaller. *Hybrid mapping* uses block mapping
for most of the drive plus a few page-mapped log blocks for recent writes.

**Why:** page mapping is the fastest and by far the easiest to reason about,
and every later phase depends on being able to predict exactly where a write
lands. The cost is memory — 4 bytes per logical page, about 1 GB of table for
a 1 TB drive, which no real controller has. That is a real problem and it
gets its own phase (6, the demand-paged mapping cache) rather than being
hidden by a cleverer scheme now. Solving it visibly is worth more than
avoiding it quietly.

### 11. A physical address is one 32-bit page index

**Decided:** `ppa = block * pages_per_block + page`, stored as `uint32_t`.

**Alternatives:** a struct holding block and page separately.

**Why:** the mapping table is the biggest structure in the firmware, so its
entry size matters more than anything else here. Four bytes per entry indexes
4 billion pages — 16 TB at 4 KB pages — which is past anything this project
simulates. A struct would double the table for no benefit, and block/page are
recovered with one division and one modulo.

### 12. Track live pages with a byte per page and a counter per block

**Decided:** `page_live[ppa]` says whether a physical page is still somebody's
current copy, and `block_live[blk]` counts them per block.

**Alternatives:** work it out on demand by scanning every page's spare bytes
and checking the mapping table.

**Why:** garbage collection has to pick its victim by live-page count, and it
runs constantly. Scanning the whole drive for every decision would dominate
everything. The counter is maintained incrementally on each write and trim,
which costs two operations. The risk with incremental counters is that they
drift out of step with reality, which is exactly what `ftl_check()` exists to
catch.

### 13. Write the new copy before disowning the old one

**Decided:** in `ftl_write`, program the new page and confirm it succeeded,
and only then mark the old page dead and repoint the table.

**Alternatives:** invalidate first, then write.

**Why:** there is no instant where the data exists nowhere. If the program
fails — a block that just went bad — the old copy is still live, still
mapped, and still readable, so a failed write loses nothing. This is the same
ordering real firmware needs to survive power loss mid-write, and getting it
right now means phase 7 does not have to unpick it.

### 14. A read of a never-written page returns zeros, not an error only

**Decided:** return `FTL_ERR_UNMAPPED` *and* fill the buffer with zeros.

**Alternatives:** refuse, the way the NAND layer does for an unwritten page.

**Why:** this is the boundary where the model stops being a flash chip and
starts being a disk. A real NVMe drive hands back zeros for a block that was
never written — operating systems depend on it. The status code is still
returned so tests can distinguish "unwritten" from "written zeros", but the
data behaviour matches a real drive.

Note that the layer below does the opposite (decision 3). That is deliberate:
inside the firmware an unwritten read is a bug, at the host boundary it is
normal.

### 15. TRIM is in phase 2, not left for later

**Decided:** implement `ftl_trim` now.

**Alternatives:** add it with the NVMe Deallocate command in phase 5.

**Why:** it is about fifteen lines, it shares all its logic with overwrite,
and it changes the numbers the later phases produce. A page the firmware
knows is dead is never copied during garbage collection, so TRIM is free
performance. Measuring phase 3 without it would understate what the design
can do.

### 16. `ftl_check()` is a shipped function, not test-only scaffolding

**Decided:** a function that walks every structure, checks them against each
other, prints each disagreement, and returns a violation count.

**Alternatives:** assertions scattered through the code, or checks written
inside the tests.

**Why:** the mapping table, the live-page marks, the per-block counters and
the free list are four representations of the same truth. Any bug makes two
of them disagree. Checking them against each other after every interesting
operation turns "the data came back wrong three operations later" into "block
17's counter says 4 live, really 5". The tests call it constantly; the
measurement tool calls it before trusting any number it prints.

### 17. Erase a block when it is opened, not when it is freed

**Decided:** `open_next_block()` erases the block it takes if it is not
already clean.

**Alternatives:** erase blocks as they are returned to the free list.

**Why:** in phase 2 nothing is ever erased, so this never runs. It exists
because phase 3 puts used blocks back on the free list, and doing the erase at
open time means phase 3 needs no change here. It also puts the erase — and
therefore the chance of discovering a worn-out block — at a single point,
where the retry loop already handles a block dying.

### 18. The free list is a plain stack, deliberately

**Decided:** pop the most recently freed block.

**Alternatives:** pick by lowest erase count straight away.

**Why:** phase 4 is wear levelling, and its whole content is replacing this
policy. Doing it now would mean phase 4 has nothing to measure. The
"before" number matters as much as the "after" — a wear-levelling phase that
cannot show what it improved is not worth putting on a resume.

### 19. Spare-byte layout is fixed at compile time

**Decided:** an `ftl_oob` struct of magic, LPN and sequence number, with
`_Static_assert(sizeof(ftl_oob) == NAND_OOB_SIZE)`.

**Alternatives:** pack the fields by hand, or add the sequence number in
phase 7 when recovery needs it.

**Why:** the static assert means changing either the struct or the chip's
spare area breaks the build instead of silently corrupting metadata. The
sequence number costs 8 bytes that are already there and unused, and it is
what tells phase 7 which of two copies of the same logical page is newer.
Writing it from phase 2 means the recovery phase has real data to recover
from, rather than needing the whole project rewritten first.
