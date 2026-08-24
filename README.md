# MiniSSD

An SSD firmware simulator, written from scratch in C.

It models a NAND flash chip, the firmware that manages it (the Flash
Translation Layer), and the NVMe interface a computer uses to talk to it.
No hardware needed. No external libraries. It runs on a laptop.

**Status:** All seven phases complete — the NAND flash model, the Flash
Translation Layer, garbage collection, wear levelling, the NVMe front end,
the demand-paged mapping cache, and power-loss recovery.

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

### Phase 6 — the mapping table, and what it costs to keep

The mapping table is 4 bytes per logical page. That is nothing at the sizes
this simulator runs at and impossible at real ones: a 1 TB drive with 4 KB
pages has 256 million logical pages, so a fully resident table wants a
gigabyte of controller DRAM. Controllers have tens of megabytes.

So the table moves onto the flash itself, cut into **map pages** of
`page_size / 4` entries each. RAM keeps a small directory saying where each
map page currently lives, plus a bounded LRU cache of the pages themselves.
A lookup that misses costs a flash read; evicting a modified map page costs
a flash write — **which means a read can cause a write**.

Measured on a 32 MiB drive, filled once then hit with 120,000 random
operations at three writes per read:

```
   cache  mapping DRAM  hit rate  map rd/op  map wr/op  compactions    WAF
     all     209920 B    100.00%          -          -            -  2.444
       4       3740 B     81.67%       2.24       2.00          144  3.073
      16      10040 B     82.25%       2.15       1.93          138  3.073
      64      35240 B     84.45%       1.84       1.66          119  3.073
     256     136040 B     93.07%       0.74       0.74           53  3.073
```

```
   cache   read p50  read p99  read max    write p50  write p99  write max
     all         50        50        50          500      25500      27700
       4        100       600    303900         1050      47000     355350
      64        600       600    301600         1050      43250     345650
     256         50       600    292250          500      34850     326050
```

The hit rate is generous, and it is worth knowing why: one host write touches
the same map page three times — read the old mapping, clear it, write the new
one — so two of those are hits no matter how small the cache is. **`map rd/op`
is the honest cost measure**, and it falls steadily with cache size.

Latency is per command through the NVMe path, so it includes whatever that
command happened to trigger. Three things are visible:

- **The write tail is the collector.** 500 µs to program a page, 25–47 ms for
  the unlucky command that had to reclaim a block first. That gap is what a
  user feels and it is invisible in an average.
- **The read median moves in steps.** A read costs 50 µs if the mapping is
  cached, 100 µs if it must be fetched, 600 µs if fetching it first forced a
  modified map page out. The median sits on whichever plateau the workload
  lands on rather than drifting between them.
- **The worst tail is map compaction** — ~300 ms, when one command pays to
  copy the entire live map log into the other half. Real firmware amortises
  that; this does not, and it is the most obvious thing left to fix.

And the point of the whole exercise, projected to real capacities:

```
   capacity  map pages   table in RAM     paged   live bitmap  saving   coverage
     128 GB      32768      128.0 MiB   16.2 MiB      4.6 MiB    7.9x    12.500%
     256 GB      65536      256.0 MiB   16.3 MiB      9.1 MiB   15.7x     6.250%
     512 GB     131072      512.0 MiB   16.6 MiB     18.2 MiB   30.9x     3.125%
    1024 GB     262144     1024.0 MiB   17.1 MiB     36.5 MiB   60.1x     1.562%
    4096 GB    1048576     4096.0 MiB   20.1 MiB    145.9 MiB  204.3x     0.391%
```

At 1 TB a resident table wants **1 GB** of controller DRAM. The paged design
needs **17 MiB** for the same drive — a **60× reduction** — and the directory
that makes it possible is only 1 MiB of that.

The live-page bitmap is the next structure that would have to move. It is one
bit per physical page, already 8× cheaper than the byte-per-page version this
project started with, and still the largest thing left in RAM at 1 TB.

### Phase 7 — power-loss recovery

Everything the firmware knows lives in volatile memory: the mapping table,
which pages are still live, which blocks are free, where it was writing. A
power cut takes all of it. What survives is the flash.

That is enough, because every page carries in its spare bytes the logical
page number it holds and a sequence number saying when it was written.
Recovery scans those and, for each logical page, keeps the physical copy with
the highest sequence number. Everything else is garbage left behind by an
overwrite — or by a garbage collection that did not get to finish.

**That last part is why a crash during collection is not a special case.**
The collector programs the new copy before it disowns the old one, so a crash
in between leaves two copies of the same logical page on the flash. The
sequence numbers say without ambiguity which one the host was promised.

The contract being tested is the one a filesystem depends on: every
*acknowledged* write survives. A write still in flight when the power went
may or may not have landed, and either answer is correct.

```
   the drive held 13120 live logical pages when the power went
   the scan read spare bytes from 16282 pages across 512 blocks
   it found 16278 data pages, of which 3158 were stale copies
   it cost 488.5 ms of flash time, and 0 of 13120 pages came back wrong
```

The torture test crashes a drive ten times in a row while it is full and
actively collecting — 31,730 acknowledged writes, 1,943 blocks reclaimed
across the run, nothing lost.

One deliberate non-guarantee: **TRIM is advisory here.** `ftl_trim` writes
nothing to the flash, so a crash resurrects the data. That is legal — NVMe
lets a drive return the old contents of a deallocated block unless it has
committed otherwise — and making it stick would turn a free operation into a
page program. There is a test pinning the behaviour down rather than leaving
it to chance.

#### Why no shipping drive recovers this way

The scan cost tracks how much has been written, not how big the drive is:
pages are programmed in order within a block, so the first page with no
metadata in its spare bytes ends that block.

```
   full  live pages  pages scanned  stale found  scan (ms)
     10%        1312         6627         5000      198.8
     50%        6560        11711         5000      351.3
    100%       13120        16283         3159      488.5
```

Scaled up, that is fatal:

```
  capacity     pages to read    serial time   16 dies in parallel
     128 GB       33554432          1007 s        62.9 s     1.0 min
     512 GB      134217728          4027 s       251.7 s     4.2 min
    1024 GB      268435456          8053 s       503.3 s     8.4 min
    4096 GB     1073741824         32212 s      2013.3 s    33.6 min
```

Even reading 16 NAND dies at once, a full scan of a 1 TB drive takes about
**eight minutes** — after every unclean shutdown, while the operating system
waits. Real firmware writes a checkpoint of its state periodically and
replays only what changed since. That is the obvious next thing to build, and
the table above is the argument for it.

## Build and run

```bash
make test     # build and run both test suites
make demo     # run the measurement tools, print the tables above
make asan     # tests again, under AddressSanitizer and UBSan
```

18,763 checks pass, clean under both gcc and clang with
`-Wall -Wextra -Werror -Wconversion`, and clean under sanitizers.

## Layout

```
include/nand.h     the flash chip's contract, and why each rule exists
include/ftl.h      the translation layer's contract
include/nvme.h     the protocol, and why it is shaped this way
include/metrics.h  latency recording, because averages hide tails
src/nand.c         the flash model
src/ftl.c          the page-mapped FTL
src/nvme.c         queues, doorbells, PRP descriptors, commands
src/metrics.c      percentiles from recorded samples
tests/test_nand.c  one test per flash rule
tests/test_ftl.c   mapping tests, plus randomised read-back verification
tests/test_nvme.c  queue mechanics, DMA descriptors, command statuses
tests/test_map.c   the mapping cache, and that it changes nothing visible
tests/test_recover.c  crash it, bring it back, check nothing was lost
tests/test.h       a small test framework
tools/demo_fill.c  fills a drive with collection off - the "before" numbers
tools/demo_gc.c    measures what collection costs - the "after" numbers
tools/demo_wl.c    measures wear evenness and drive lifetime
tools/demo_nvme.c  traces the protocol, then measures its overhead
tools/demo_map.c   mapping DRAM, cache hit rates, latency percentiles
tools/demo_recover.c  what a power cut costs to come back from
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
6. ✅ Mapping cache and metrics — DRAM, p99 latency, hit rates
7. ✅ Power-loss recovery — rebuild the map from OOB after a crash

See [docs/ROADMAP.md](docs/ROADMAP.md) for what each phase involves.

## What is deliberately not done

Stated plainly, because a project that claims to be finished usually is not:

- **No recovery checkpoint.** Coming back from a power cut reads the whole
  drive. Fine at 8 MiB, about eight minutes at 1 TB. Measured above.
- **Map compaction is not amortised.** When the map log fills, one unlucky
  command copies the entire live table and pays about 300 ms for it.
- **TRIM does not survive a crash.** Legal, but a real drive that advertises
  deallocated-block behaviour would have to write a record.
- **Two tuning knobs were picked, not swept**: the static wear-levelling
  threshold (16) and the map region sizing (4× the table).
- **One die, no parallelism.** Real controllers interleave across channels
  and dies; every latency here is a single-die number.
