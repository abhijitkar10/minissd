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
