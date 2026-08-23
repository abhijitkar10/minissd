# MiniSSD

An SSD firmware simulator, written from scratch in C.

It models a NAND flash chip, the firmware that manages it (the Flash
Translation Layer), and the NVMe interface a computer uses to talk to it.
No hardware needed. No external libraries. It runs on a laptop.

**Status:** Phases 1–5 of 7 complete — the NAND flash model, the Flash
Translation Layer, garbage collection, wear levelling, and the NVMe front
end.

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

The `erase min/max` column was phase 4's problem: some blocks had been erased
28 times while others had never been erased at all.

### Phase 4 — wear levelling

Every block dies after a fixed number of erases. A collector that is good at
its job keeps reclaiming whichever blocks hold data being rewritten, and never
touches blocks holding cold data. Part of the drive wears out while the rest
is still new, and the drive is dead either way.

Two mechanisms, on a deliberately skewed workload — 90% of writes landing in
10% of the addresses, which is much closer to real life than uniform random:

```
  policy    erase min/max  spread   stddev      WAF  total copied  cold moved  unworn
  none          0/34          34     8.04    3.963       167609           0       3
  dynamic       0/29          29     7.25    3.972       168121           0       1
  static       10/26          16     5.23    3.990       169153       78964       0
```

*Dynamic* levelling opens the least-erased free block instead of the most
recently freed one. It costs a scan and nothing else — but it can only level
blocks that something has already freed, and a block full of cold data is
never freed.

*Static* levelling is the blunt fix: when the gap between the most- and
least-erased block grows too wide, forcibly reclaim the least-erased block in
use, evicting its cold data into the rotation. It is the only mechanism that
moves data nobody asked to move.

The number that actually matters is not evenness but lifetime — how many host
writes the drive accepts before it loses its first block for good:

```
  policy     host writes  vs baseline  erase min/max
  none             130246      1.00x       0/60
  dynamic          167783      1.29x      25/60
  static           189383      1.45x      43/60
```

**Wear levelling extended the drive's life by 45%.**

The surprise is in the `total copied` column above. Static moves 78,964 cold
pages, yet total copying rises by less than 1%. The work is not extra — it
substitutes. Emptying a cold block hands the collector a block that costs
nothing to reclaim later, so collection does correspondingly less. On this
workload levelling pays for itself. On one with less skew it would not, and
the honest thing is to say which case you measured.

### Phase 5 — the NVMe front end

Everything above is the inside of the device. This is the outside: the
protocol a computer uses to talk to it over PCIe.

The host does not send a command anywhere. Both sides share host memory, and
the protocol is a pair of ring buffers in it. The host writes a 64-byte
command into a submission queue slot, then writes the new tail index to a
doorbell register — that register write is the only thing that crosses the
bus as a signal. The controller fetches the command itself. When it is done
it writes a 16-byte completion and flips a **phase bit**; the host polls the
slot it expects next and reads that one bit to know whether the entry is
fresh.

Data never travels in the command. The command carries **PRP entries** —
addresses in host memory — and the controller DMAs into and out of that
memory directly. That is modelled honestly here: the controller is handed a
block of host memory at startup and every address in every command is
bounds-checked against it, because a controller that DMAs outside what the
host gave it is a security bug in real hardware.

Implemented: Read, Write, Flush, Dataset Management (deallocate — this is
TRIM), and Identify for both namespace and controller. PRP walking handles a
single page, two pages, a descriptor list, and chaining between list pages.
Failures return real NVMe status codes: LBA out of range, invalid opcode,
invalid namespace, data transfer error.

`make demo` traces one command step by step, then moves the same 128 MiB of
writes at four different I/O sizes:

```
   LBAs     bytes    commands   doorbells     db/MiB  device ms tot  PRP lists
       1      4096       32768       33289      260.1        17161.0          0
       4     16384        8192        8323       65.0        17920.0       8192
      16     65536        2048        2081       16.3        17920.0       2048
      32    131072        1024        1041        8.1        17920.0       1024
```

Every row moves identical bytes. A doorbell is a register write across PCIe
that moves no data, and 4 KB I/O costs **32× the doorbells per megabyte** of
128 KB I/O. Meanwhile simulated flash time barely changes — the same pages
get programmed either way. Larger I/O buys fewer commands, not faster flash,
which is exactly why protocol overhead is worth measuring on its own.

## Build and run

```bash
make test     # build and run both test suites
make demo     # run the measurement tools, print the tables above
make asan     # tests again, under AddressSanitizer and UBSan
```

3,760 checks pass, clean under both gcc and clang with
`-Wall -Wextra -Werror -Wconversion`, and clean under sanitizers.

## Layout

```
include/nand.h     the flash chip's contract, and why each rule exists
include/ftl.h      the translation layer's contract
include/nvme.h     the protocol, and why it is shaped this way
src/nand.c         the flash model
src/ftl.c          the page-mapped FTL
src/nvme.c         queues, doorbells, PRP descriptors, commands
tests/test_nand.c  one test per flash rule
tests/test_ftl.c   mapping tests, plus randomised read-back verification
tests/test_nvme.c  queue mechanics, DMA descriptors, command statuses
tests/test.h       a small test framework
tools/demo_fill.c  fills a drive with collection off - the "before" numbers
tools/demo_gc.c    measures what collection costs - the "after" numbers
tools/demo_wl.c    measures wear evenness and drive lifetime
tools/demo_nvme.c  traces the protocol, then measures its overhead
docs/ROADMAP.md    the seven phases
docs/DESIGN_DECISIONS.md   every choice, its alternatives, and why
docs/INTERVIEW.md  questions this project invites, and the answers
docs/BUILD_LOG.md  what was built when
```

## Roadmap

1. ✅ NAND flash model
2. ✅ Page-mapped FTL — the translation table and the write path
3. ✅ Garbage collection — measure write amplification
4. ✅ Wear levelling — measure erase spread and drive lifetime
5. ✅ NVMe front end — command queues, doorbells, PRP descriptors
6. ⬜ Workload generator and metrics — IOPS, p99 latency, WAF
7. ⬜ Power-loss recovery — rebuild the map from OOB after a crash

See [docs/ROADMAP.md](docs/ROADMAP.md) for what each phase involves.
