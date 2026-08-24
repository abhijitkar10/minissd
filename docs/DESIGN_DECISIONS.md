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

---

## Phase 3 — garbage collection

### 20. Three victim policies, not one

**Decided:** implement greedy, FIFO and random, and compare them on identical
workloads.

**Alternatives:** implement greedy alone, since it is known to be the best of
the three.

**Why:** "greedy is best" is a measurable claim, and measuring it costs about
thirty lines. Random in particular is the honest baseline — a policy that
cannot beat coin-flipping is not a policy. The numbers also turned out to be
more interesting than expected: greedy beats random by a wide margin (8.0
against 11.5 write amplification at 7% over-provisioning) but beats FIFO only
narrowly, and all three are dwarfed by the effect of over-provisioning.
Knowing which lever matters more is worth more than knowing that greedy wins.

### 21. Collect before writing, not after failing

**Decided:** a host write checks the free-block count first and collects if it
is at or below the trigger.

**Alternatives:** write until it fails with no space, then collect and retry.

**Why:** collection needs somewhere to put the live pages it moves. If you
wait until there are no free blocks, there is nowhere to copy to and the
drive deadlocks. The trigger defaults to 2 — one block to copy into and one
still in hand. Real drives collect in the background for the same reason,
plus one more: doing it on the critical path is what produces the latency
spikes that phase 6 will measure.

### 22. A trigger of 0 disables collection entirely

**Decided:** `ftl_set_gc(ftl, policy, 0)` means never collect.

**Alternatives:** a separate boolean, or delete the phase-2 behaviour once
phase 3 works.

**Why:** every measurement needs a "before" column. With collection off, the
drive behaves exactly as it did in phase 2, which keeps that behaviour as a
live regression test rather than a paragraph in a changelog. `demo_fill`
still produces the no-collection numbers this way.

### 23. Garbage collection and host writes share one code path

**Decided:** both go through `program_into_open()`, which owns the write
pointer, the open block, the spare bytes and the bad-block retry.

**Alternatives:** a separate copy path for collection.

**Why:** they are the same operation as far as the flash is concerned, and
two paths would drift. It also makes the accounting exact: every page program
on the drive passes through one function, so `flash_writes == host_writes +
gc_pages_copied` holds by construction. The test asserts that identity, which
is what makes the write-amplification number trustworthy rather than merely
plausible.

### 24. The logical page number comes from the spare bytes, not a reverse table

**Decided:** when collection moves a page, it reads the LPN out of that page's
out-of-band area.

**Alternatives:** keep a physical-to-logical table in RAM alongside the
logical-to-physical one.

**Why:** a reverse table would double the largest structure in the firmware,
and the information is already on the flash, written at no extra cost when
the page was programmed. It is also the exact mechanism phase 7 needs for
power-loss recovery, so building collection on it means that phase inherits a
path that has already been exercised millions of times by the tests.

The code still cross-checks: if the spare bytes say LPN 42 but the mapping
table does not point LPN 42 at this page, that is a corrupted invariant and
collection refuses to continue rather than moving data to the wrong place.

### 25. A fallback when a policy picks a fully-live block

**Decided:** if the chosen victim has no dead pages at all, collect the
emptiest block instead and count the rescue.

**Alternatives:** let it happen, or let the drive report no space.

**Why:** reclaiming a block that is entirely live gains nothing — every page
is copied and the block comes back exactly as full. FIFO and random can both
walk into that, and without a guard the collector spins. Counting the
fallbacks matters as much as having them: a policy that needs rescuing often
is a policy that is not working, and the counter says so.

### 26. Collection has its own random number generator

**Decided:** a small xorshift generator inside `ftl_dev`, seeded at init.

**Alternatives:** use the C library's `rand()`.

**Why:** `rand()` is global state. A test or workload generator that calls
`srand()` would silently change what the random victim policy does, so two
runs meant to be identical would not be. Owning the generator makes the
policy repeatable no matter what the caller does.

### 27. Only the steady state is measured

**Decided:** `demo_gc` records the counters after the first full fill and
reports write amplification for the rewrite phase alone.

**Alternatives:** report write amplification over the whole run.

**Why:** the first fill writes to an empty drive, so nothing is dead and
nothing can be collected — it is a free ride at exactly 1.0. Including it
would drag every number down and make the drive look better the shorter the
test. Steady state is what a drive actually lives in.

---

## Phase 4 — wear levelling

### 28. Two mechanisms, kept separate and separately measurable

**Decided:** `WL_DYNAMIC` changes which free block gets opened; `WL_STATIC`
adds forced migration of cold data. `WL_NONE` keeps phase 3's behaviour.

**Alternatives:** one combined "wear levelling on" switch.

**Why:** they solve different halves of the problem and cost wildly different
amounts. Dynamic is nearly free — a scan of the free list — and it buys a 29%
longer drive life on its own. Static costs real copying and buys another 16%.
Being able to say which half did what is the difference between "I added wear
levelling" and understanding it. Keeping `WL_NONE` gives every measurement its
"before" column.

### 29. Dynamic levelling lives in the free-block picker

**Decided:** the only change is which entry `open_next_block` takes from the
free list — most recently freed, or least erased.

**Alternatives:** keep the free list sorted, or use a priority queue.

**Why:** the free list is small (it is the over-provisioned share of the
drive, and collection keeps it that way), so a linear scan is cheaper than
maintaining order on every push and pop. The swap-remove that replaces the
stack pop is safe because the list is a set — nothing about it depends on
order any more. Phase 3 flagged this exact function as the seam where phase 4
would land, and it was.

### 30. Static levelling picks the youngest block in use, not the coldest data

**Decided:** the migration target is the block with the lowest erase count
among blocks holding data.

**Alternatives:** track how long ago each logical page was written and move
the coldest data specifically.

**Why:** erase count is already tracked, costs nothing, and is a good proxy —
a block that has rarely been erased is a block whose data rarely changes.
Tracking per-page age would mean another table the size of the mapping table,
which is exactly the memory pressure phase 6 is about to fight. The proxy is
worth more than the precision here.

### 31. Levelling runs on the collection path, not on a timer

**Decided:** `ftl_gc` gives static levelling one chance per collection round.

**Alternatives:** a background timer, or a check every N host writes.

**Why:** it makes levelling happen exactly as often as the drive is actually
being written to. An idle drive does not need levelling; a hammered one needs
it constantly, and it gets it. It also means there is one place where blocks
are reclaimed, so the accounting stays in one piece.

### 32. Lifetime is the headline number, not spread

**Decided:** `demo_wl` measures host writes accepted before the first block
dies, in addition to erase spread and standard deviation.

**Alternatives:** report evenness alone, which is what the algorithm directly
controls.

**Why:** spread is a proxy. Nobody buys a drive for its erase histogram. The
lifetime measurement is also the one that caught something the spread hid:
static levelling produces a much flatter distribution than dynamic but only
extends life a further 16%, because some of the writes it spends flattening
the curve are writes the drive could have spent on the host.

### 33. Report total copies as well as cold copies

**Decided:** `demo_wl` prints both `total copied` and `cold moved`.

**Alternatives:** report only the cost attributable to levelling.

**Why:** it exposed the most interesting result in this phase. Static
levelling moves 78,964 cold pages, yet total copying rises by under 1%. The
copying substitutes rather than adds: emptying a cold block hands the
collector a block that costs nothing to reclaim later. Reporting only the
levelling cost would have made it look expensive when on this workload it is
very nearly free — and reporting only the total would have hidden the
mechanism entirely.

---

## Phase 5 — the NVMe front end

### 34. Host memory is a real buffer, and DMA is modelled honestly

**Decided:** the controller is handed a block of memory at startup, commands
carry addresses into it, and the controller copies data in and out of it
itself.

**Alternatives:** pass a pointer to the data in the command and have the
front end call the FTL with it.

**Why:** passing a pointer would have skipped the entire interesting part.
NVMe commands do not contain data, they contain addresses, and everything
that follows from that — scatter/gather, PRP lists, transfer limits, and the
requirement that a controller never touch memory outside what it was given —
only exists because of it. Every address is bounds-checked per chunk, not per
command, because a buffer can start inside the granted region and run off the
end of it.

### 35. The PRP page size is a controller field, not a constant

**Decided:** `nvme_init` takes the page size; tests use 256 bytes.

**Alternatives:** hard-code 4096.

**Why:** it is genuinely host-programmable in real NVMe (CC.MPS), so this is
faithful — and it is the only way the PRP list *chaining* path ever gets
tested. A list page holds page_size/8 addresses, so at 4 KB it takes a
multi-megabyte transfer to fill one and chain to the next. At 256 bytes a
list fills after 32 entries and a few kilobytes of data reaches the chain.
Code that is only reachable in production is code that is only debugged in
production.

### 36. The controller and the host keep separate phase bits

**Decided:** `cq.phase` is what the controller writes; `cq.host_phase` is
what the host currently treats as fresh. They flip on different events.

**Alternatives:** one shared field, since the two are usually equal.

**Why:** this was a real bug, and it is worth keeping the story. Sharing one
field works perfectly until the completion ring wraps for the first time.
Then the controller flips the bit on its own wrap, the host's next poll
compares a freshly written entry against the *new* value, decides the entry
is stale, and every command from that point on appears to hang. It passed
every test until the eighth command on an eight-entry queue.

The two sides are separate in hardware for exactly this reason: the
controller can be a full lap ahead of the host, and each side has to know
which lap it is on by itself.

### 37. Read and Write share one function, and NLB stays zero-based

**Decided:** one `do_read_write` with a direction flag, and the command field
holds `nlb - 1` exactly as the specification says.

**Alternatives:** two functions; or normalise the count on the way in so the
rest of the code sees a plain length.

**Why:** the two commands differ only in which way the data moves, so two
functions would drift. Keeping the field zero-based keeps the code honest
about what is really on the wire — a command asking for one block carries
zero — and that off-by-one is the classic NVMe driver bug. Hiding it in a
helper would mean the code no longer shows where the trap is. There is a test
asserting the encoding.

### 38. Flush succeeds even though nothing is cached

**Decided:** return success immediately.

**Alternatives:** return an error, since there is no write cache to flush.

**Why:** every acknowledged write is already on flash, so the command's
contract is already satisfied — there is genuinely nothing to do. Returning
an error would be worse than wrong: a host that sees Flush fail concludes its
data is lost and may abandon the filesystem. When a volatile write cache is
added later, this is where it gets drained.

### 39. Deallocate is wired straight to TRIM

**Decided:** Dataset Management with the Deallocate bit walks its range
descriptors and calls `ftl_trim` for each block.

**Alternatives:** accept the command and ignore it, which is legal.

**Why:** phase 3 measured what TRIM is worth — pages copied during collection
fell from about 30,000 to 5,000 on the same workload. Accepting the command
and doing nothing would have thrown that away at the last layer, and it is
the layer an operating system actually talks to.

### 40. The queues leave one slot empty

**Decided:** `nvme_sq_next` refuses when advancing the tail would make it
equal the head.

**Alternatives:** track a count alongside the indices so all slots are
usable.

**Why:** with only a head and a tail, head equal to tail has to mean one
thing, and "empty" is the more useful meaning. A count would work but adds a
third piece of state that both sides would have to agree on — and in real
hardware the two sides are separate devices communicating through registers,
so the fewer shared variables the better. Losing one slot out of a queue that
is typically 64 or 1024 deep costs nothing.

---

## Phase 6 — the mapping cache and latency

### 41. Both mapping modes stay in the code

**Decided:** `MAP_FULL` keeps the whole table in RAM, `MAP_CACHED` pages it
off flash, and both are selectable at runtime.

**Alternatives:** replace the resident table once the cached one works.

**Why:** the same reason phase 3 kept a way to switch collection off. Without
the resident mode there is no baseline, and "the cache saves memory" becomes
an assertion instead of a measurement. It also gives the strongest possible
correctness test: run an identical workload in both modes and check that the
host cannot tell them apart.

### 42. The free table is actually released, not just bypassed

**Decided:** `ftl_set_map` calls `free(ftl->l2p)` and sets it to NULL.

**Alternatives:** leave the array allocated and stop using it.

**Why:** anything else would make the memory claim a lie. If the array is
still there, the DRAM has not been saved; it has been hidden. Setting the
pointer to NULL also means any code path that still reached for it directly
would crash immediately rather than silently reading a stale table — which is
how the remaining direct accesses got found.

### 43. The map region is separate from the data area

**Decided:** map pages live in their own reserved blocks, which the data
collector never sees.

**Alternatives:** write map pages into the same blocks as data and teach
garbage collection to recognise and relocate them.

**Why:** mixing them means collection has to consult the mapping table to
decide whether a page is live, while the mapping table is the thing that may
need faulting in — and faulting it in can require a write, which can require
collection. The recursion is real and it is exactly the kind of bug that only
appears under memory pressure in the field. Separating them removes the cycle
entirely, and it is what real controllers do.

The cost is honest and visible: the map region's blocks come out of the
over-provisioned pool, so the collector has less room and write amplification
rises from 2.44 to 3.07 in the measurement. Better a cost you can see in a
column than a deadlock you cannot reproduce.

### 44. The map region is a two-half log

**Decided:** the reserved blocks are split into halves. Writes append to the
active half; when it fills, every live map page is copied into the other half
and the halves swap.

**Alternatives:** one log with in-place compaction, or a full garbage
collector for the map area.

**Why:** flash cannot overwrite, so a log needs somewhere to compact *into*,
and a second half is the least bookkeeping that guarantees the destination is
always available and always erasable without risking the source. A general
collector for the map area would work but would be a second copy of code that
already exists for data, with its own bugs.

The weakness shows up in the numbers: a compaction copies the whole live
table at once, and the command that triggers it pays about 300 ms. That is
the worst tail in the system. Real firmware spreads the work across many
commands, and doing so is the obvious next change.

### 45. Sizing the map region at four times the table

**Decided:** each half holds four times as many pages as the table needs.

**Alternatives:** size it exactly, or make it a tunable.

**Why:** each half must hold every live map page or compaction could not
finish, so the minimum is one times. Four leaves room to append between
compactions, which is what keeps them rare — at one times, every write would
trigger one. It is a picked number, not a swept one, and it should be
described that way.

### 46. Reading the table for a consistency check must not disturb it

**Decided:** `l2p_peek` reads a mapping from the cache if resident and
straight off the flash otherwise, without touching the LRU stamps or the hit
counters. `ftl_check` and `ftl_lookup` use it.

**Alternatives:** let the check use the normal lookup path.

**Why:** the check walks every logical page. Through the normal path that
would evict the entire cache and add hundreds of thousands of misses to the
counters, so the hit rate reported after a check would be meaningless — and
the check is called constantly by the tests. A measurement tool that changes
what it measures is worse than no tool.

### 47. Latency is recorded per command, with the trigger charged to it

**Decided:** the NVMe layer times each command by the flash time it consumed,
including any collection or map write-back that command happened to set off.

**Alternatives:** charge collection separately as background work.

**Why:** because that is what the host experiences. The unlucky write that
arrives when the free pool is empty genuinely waits for the whole collection,
and pretending otherwise would erase the tail — which is the only interesting
part. It is the difference between a p50 of 500 µs and a p99 of 47 ms, and no
average shows it.

### 48. Percentiles use nearest-rank, with every sample kept

**Decided:** store all samples, sort on demand, and report the value at the
nearest rank with no interpolation.

**Alternatives:** a bucketed histogram, or reservoir sampling.

**Why:** a histogram trades accuracy for memory, and there is no memory
pressure here — a few hundred thousand 4-byte samples is nothing on a laptop.
Nearest-rank means every number reported is a latency that actually happened,
rather than an average of two that did. The recorder still tracks the mean,
minimum and maximum over *all* samples offered, so an undersized buffer
degrades the percentiles without silently corrupting the rest.

### 49. The live-page marks became a bitmap

**Decided:** one bit per physical page instead of one byte.

**Alternatives:** leave it as bytes; it was not the bottleneck.

**Why:** it scales with the drive, so at 1 TB the byte version would have
cost 256 MB — more than the mapping cache the whole phase is about saving.
Claiming a 60× reduction in mapping DRAM while quietly holding a quarter of a
gigabyte of validity flags would not survive an interview. The bitmap costs
about twenty lines and is now honestly reported in the DRAM accounting as the
largest structure left.

---

## Phase 7 — power-loss recovery

### 50. Recovery rebuilds from the data pages, not from the mapping table

**Decided:** the scan reads the spare bytes of every written page and
reconstructs the mapping from the logical page numbers it finds there. Map
pages that survive on the flash are recognised and ignored.

**Alternatives:** read the last mapping table written to the map region and
carry on from it.

**Why:** the table on the flash is always stale. The newest mappings only
ever existed in the cache, and the cache was in RAM. Trusting the stored
table would silently lose every write since the last eviction of the map page
concerned — which is precisely the data a user would notice missing. The data
pages themselves are the only authority that cannot be out of date, because
the write that created one is the write being recovered.

### 51. The sequence number is the whole recovery algorithm

**Decided:** every page program stamps a strictly increasing sequence number
into the spare bytes, and recovery keeps the highest one per logical page.

**Alternatives:** infer recency from position — later block, later page.

**Why:** position does not order anything across blocks, and after a
collection a page can be anywhere. More importantly, this is what makes a
crash during garbage collection an ordinary case instead of a special one.
The collector programs the new copy before disowning the old one, so an
interrupted collection leaves two copies of the same logical page on the
flash. Only a global order can say which one the host was promised, and a
counter is the cheapest global order there is.

The number is 32 bits — four billion page programs — which is enough for a
simulator and is a limit a real drive would have to think about.

### 52. The scan stops at the first unwritten page in a block

**Decided:** a page whose spare bytes do not carry the magic number ends that
block, and the scan moves on.

**Alternatives:** read every page of every block.

**Why:** the flash already forbids programming pages out of order within a
block, so there cannot be anything after the first erased one. It turns
recovery cost into a function of how much has been written rather than how
big the drive is — an empty drive costs one read per block instead of one per
page. It only works because that constraint was enforced from phase 1, which
is the payoff for having made the model strict early.

### 53. Recovery reads spare bytes only

**Decided:** a separate `nand_read_oob` that fetches the spare area without
the page contents, and is charged less simulated time.

**Alternatives:** reuse the full-page read.

**Why:** the scan wants metadata and nothing else, and dragging 4 KB along
for 16 bytes of it would be pointless traffic on a real bus. It also makes
the cost projection honest: the recovery numbers reflect what the operation
would actually cost rather than what a convenient shortcut would.

Unlike a full read, this one does not treat an unprogrammed page as an error.
Firmware coming up after a crash has no idea which pages were written;
finding out is the entire point, and reading the erased pattern is how.

### 54. The old map region's blocks are reused for the new one

**Decided:** recovery erases the blocks that held map pages and puts them
back at the *end* of the free list, so the map region gets the same blocks.

**Alternatives:** return them to the data pool and carve a new region from
wherever there is room.

**Why:** it failed on exactly the drives that matter. The map region comes
out of the spare capacity, so on a nearly-full drive there is no room to
carve a new one — and a nearly-full drive is the one most likely to be
recovering. Handing the old region's blocks back first makes the operation
succeed whenever it succeeded at format time.

The failure that exposed this now returns `FTL_ERR_NO_SPACE` rather than a
bad-argument error, because the arguments may be perfectly sensible and the
drive simply too full.

### 55. Recovery fails closed

**Decided:** any failure inside `ftl_recover` releases everything and leaves
the caller with a zeroed structure.

**Alternatives:** return an error and leave the partially rebuilt state for
inspection.

**Why:** a half-recovered FTL is more dangerous than no FTL. Its mapping table
would be partly populated and would look usable, and writing through it would
destroy the data the recovery failed to find. Zeroing means the next thing
that touches it is a null dereference rather than silent corruption — a
crash at the moment of the mistake instead of data loss discovered later.

### 56. TRIM is left advisory

**Decided:** `ftl_trim` writes nothing to the flash, so a crash resurrects
the data. There is a test that says so.

**Alternatives:** write a tombstone record for every trimmed range.

**Why:** the specification allows it. NVMe lets a drive return the old
contents of a deallocated block unless it has committed to deallocated-block
behaviour. Making it durable turns an operation that currently costs nothing
into a page program per range, and the benefit is only visible after a crash.

The reason it is worth a test rather than a comment: undefined behaviour that
nobody has pinned down becomes accidental behaviour, and then someone depends
on it. The test accepts either answer and rejects corruption, which is the
actual guarantee.

### 57. A whole-drive scan, and the measurement that condemns it

**Decided:** implement full-scan recovery with no checkpoint, and measure how
long it takes.

**Alternatives:** build the checkpoint at the same time.

**Why:** the scan is the thing that has to be correct, and it is what a
checkpoint is an optimisation *over* — a checkpoint still needs a scan to
replay what changed since. Building it first means the fast path can be
checked against a known-correct slow one.

And the measurement is worth having on its own. A 1 TB drive needs 268
million spare-area reads; even across 16 dies in parallel that is about eight
minutes, after every unclean shutdown, while the operating system waits.
Knowing the number is the difference between "real drives use checkpoints"
as a fact somebody told you and as a conclusion you reached.
