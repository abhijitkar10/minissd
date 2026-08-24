# Interview questions this project invites

Answers for what exists so far. Grows with each phase.

Rule for using this document: **never quote a number you have not watched
the code print.** Run `make test`, look at the output, then talk.

---

## The 60-second pitch

> I built an SSD firmware simulator in C. It has three layers: a NAND flash
> model that enforces the real physical constraints, a Flash Translation
> Layer that maps logical addresses to physical pages and handles garbage
> collection and wear levelling, and an NVMe front end with submission and
> completion queues. Everything is written from scratch, no libraries, and
> it's tested in CI under sanitizers. The interesting part is the
> measurement: I can change over-provisioning or the garbage-collection
> policy and watch write amplification move.

*(All seven phases are done. What is not done is written down too — see the
end of this document and the bottom of the README. Volunteering the gaps is
worth more than hoping nobody asks.)*

---

## Phase 1 questions

### "Why does an SSD need a translation layer at all?"

Because flash cannot overwrite in place. A page can be programmed once, and
erasing works only on a whole block of 64 or more pages. So to change 4 KB of
data in place, you would have to erase 256 KB first. Instead the firmware
writes the new data to a fresh page somewhere else and updates a table saying
where the logical address really lives. That table is the FTL.

### "What is out-of-band data and why did you build it in phase 1?"

Every flash page has spare bytes next to it — 16 in my model — that get
written in the same operation as the data. Firmware stores the logical
address there. That matters for power loss: if the drive dies before the
mapping table is saved, the firmware can scan the flash on restart, read the
logical address beside each page, and rebuild the map. I put it in from the
start because adding it later would mean reworking every layer in between.

### "Why does your model force pages to be written in order within a block?"

Real 3D TLC NAND requires it — programming out of order disturbs the charge
in neighbouring cells. I enforce it because it forces the FTL into the right
shape. With that rule, a block can only be filled by an append-only write
pointer. Without it I could have written an FTL that works in simulation and
could never run on real silicon.

### "How do you know the flash model itself is right?"

Every rule in the header has a test that proves it is enforced, and a test
that proves the rejected operation changed nothing. For example, programming
an already-programmed page returns an error *and* the original data is still
readable afterwards. 184 checks, run in CI on gcc and clang under
AddressSanitizer and UndefinedBehaviorSanitizer.

### "Reading an unwritten page returns an error in your model but garbage on
real hardware. Isn't that unrealistic?"

Deliberately. On real hardware it is undefined data; in a simulator it is
always a firmware bug — it means the mapping table pointed somewhere wrong.
Returning an error turns silent data corruption into an immediate test
failure. I still fill the caller's buffer with 0xFF, which is what erased
flash physically reads as, so a caller that ignores the status code sees
plausible flash rather than stale heap memory.

### "Your erase returns an error code on the erase that wears the block out.
Why not on the next one?"

Because the erase itself succeeded — the block is clean, the data is gone.
What has changed is that the block has now had every erase it is rated for.
Returning `NAND_ERR_WORN_OUT` at that moment tells the caller "this worked,
but never use this block again", which is the information the FTL needs to
put it on the retired list rather than back in the free pool.

### "Why simulate timing instead of measuring it?"

The latency that matters is the flash operation — 50 µs to read, 500 µs to
program, 3 ms to erase. How fast my C runs on a laptop is noise by
comparison. A counter gives repeatable numbers and lets a million-operation
test finish in under a second.

### "What breaks first if you scale this to a real 1 TB drive?"

Memory for the mapping table. At 4 KB pages, 1 TB is 256 million entries; at
4 bytes each that is a gigabyte of DRAM, which no controller has. That is
why real firmware uses either coarser block-level mapping, which is slower,
or a demand-paged mapping cache that keeps hot entries in RAM and the rest on
flash. That cache is phase 6 here.

---

## Phase 2 questions

### "Walk me through what happens when the host overwrites a page."

The firmware does not touch the old page, because it cannot — flash has no
overwrite. It programs the new data into the next free physical page, then
marks the old physical page dead and repoints the mapping table at the new
one. The host sees an overwrite; physically the data moved and left a corpse
behind.

The order matters. I program and confirm the new copy *before* disowning the
old one, so there is no instant where the data exists nowhere. If the program
fails because the block just went bad, the old copy is still live and still
mapped, and the write simply retries in a different block.

### "Your drive runs out of space when only 6.6% of it is dead. Why?"

Because a dead page cannot be reused on its own. The only way to make it
writable again is to erase the whole block around it, and that block still
holds live data belonging to other addresses. So the firmware fills every
free block, and then it is stuck — the space is there, it is just not
reachable. Reclaiming it is garbage collection, and the cost of doing so is
what phase 3 measures.

### "What write amplification did you measure?"

Exactly 1.0, and that is the correct answer for this phase — nothing is ever
copied yet, so every host write costs exactly one flash program. The
interesting number is what happens when garbage collection starts, and I can
predict that from the data I already have.

At 7% over-provisioning, when the drive runs out, the emptiest block still
holds 53 live pages out of 64. To reclaim it a collector has to copy those 53
somewhere else, so it does 64 pages of work to gain 11 usable pages. That is
an amplification of about 5.8. At 28% over-provisioning the emptiest block
holds 31, so the same collector pays about 1.9.

That gap is the whole reason drives ship with spare capacity, and my
measurement tool prints both numbers before garbage collection exists.

### "How big is your mapping table, and what breaks at scale?"

Four bytes per logical page. At 4 KB pages that is 1 GB of table per terabyte
of drive, which no controller has as DRAM. Real firmware either maps at block
granularity — 64 times smaller but much slower for random writes — or keeps a
demand-paged cache of hot entries in RAM with the rest stored on flash. I
chose page mapping deliberately, because it is predictable, and the memory
problem is its own phase rather than something hidden by a cleverer scheme.

### "What is TRIM and why did you bother implementing it?"

TRIM is the host telling the drive "I no longer need this address" — it is
what a filesystem sends when you delete a file. Without it the firmware has
no idea the data is garbage, so garbage collection dutifully copies dead data
around forever. With it, the page is marked dead immediately and never
copied again. It cost about fifteen lines, it does no flash work at all, and
it directly improves the numbers phase 3 will produce.

### "How do you know the mapping is right?"

Two ways, and I need both.

`ftl_check()` walks every structure and checks them against each other. The
mapping table, the live-page marks, the per-block counters and the free list
are four representations of the same truth, so any bug makes two of them
disagree. It prints the disagreement — "block 17's counter says 4 live,
really 5" — instead of leaving me with corrupted data three operations later.

Then there is a shadow model. A plain array remembers what each logical page
*should* contain. Random writes, trims and reads run until the drive fills
up, then every single address is verified against the shadow. That is the
test that would catch an off-by-one in the mapping, which is the bug class
that matters most here.

### "Why track live-page counts incrementally instead of computing them?"

Garbage collection picks its victim by live-page count and runs constantly.
Computing it would mean scanning the drive for every decision, which would
dominate everything else. So the counters are updated on each write and trim.
The risk with incremental counters is drift — they slowly stop matching
reality — and that is precisely what `ftl_check()` is there to catch.

---

## Phase 3 questions

### "What write amplification did you measure?"

On a 64 MiB drive, filled once and then rewritten at random addresses three
times over, with greedy victim selection:

| over-provisioning | write amplification |
|---|---|
| 7%  | 7.99 |
| 14% | 3.80 |
| 28% | 1.92 |

So spare capacity is the dominant lever. A fifth of the advertised size buys
back four times the amplification.

I also compared victim policies at 7%: greedy 8.0, FIFO 9.1, random 11.5.
Greedy wins, but the gap between policies is much smaller than the gap
between over-provisioning settings — which is the more useful thing to know.

### "Why does more spare capacity help so much?"

Because it changes how empty the emptiest block is. Collection reclaims a
block by copying out whatever is still live in it, so a block of 64 pages
holding L live pages yields 64 − L usable pages for L pages of work. The
implied amplification is 64 / (64 − L).

With little spare capacity the drive runs close to full, so even the emptiest
block is nearly all live and L is large. With more spare capacity the same
amount of dead data is spread over more blocks, so the emptiest one is much
emptier and L is small. The relationship is not linear, which is why the
curve is steep at the low end.

### "You said your phase 2 predicted 5.8 and you measured 8.0. Which is
wrong?"

Neither. Phase 2 measured the emptiest block on a drive that had just filled
up, so it predicted the cost of the *first* collection — the easiest one
available. Steady state is worse, because once the easiest block is taken the
next victim is fuller. The prediction was a lower bound and the measurement
landed above it, which is what should happen. If the measurement had come out
*better* than 5.8 I would have gone looking for a bug in my counting.

### "Walk me through reclaiming one block."

Pick the victim — with greedy, the block with the fewest live pages, skipping
free blocks, the block currently being filled, and bad blocks. Walk its pages
in order. Skip the dead ones; that is the space being won back. For each live
one, read the page and its spare bytes, take the logical page number from
those spare bytes, program the data into the block currently being filled,
and repoint the mapping table. When nothing live is left, erase the block and
put it on the free list.

The spare bytes are what make this possible without a reverse mapping table
in RAM. The logical page number was written next to the data when the page
was programmed, so the collector can always ask a physical page what it is.

### "When does collection run?"

When a host write finds the free-block count at or below a threshold, which
defaults to two. It has to run before there is nothing left, not after —
collection needs a free block to copy live pages into, so waiting until the
drive is out of blocks deadlocks it.

Doing it on the write path like this is the simple version, and it is also
what produces latency spikes: the unlucky write that triggers collection pays
for all of it. Real firmware does this in the background between host
commands. Measuring that tail is phase 6.

### "Is your write amplification number trustworthy?"

It is, and for a structural reason rather than a careful one. Host writes and
collection copies go through the same function — the only place in the
firmware that programs a page. So `flash_writes == host_writes +
gc_pages_copied` holds by construction, and the test suite asserts that
identity after every workload. If a page were ever programmed without being
counted, that assertion would fail.

I also only measure the steady state. The first pass over an empty drive
cannot trigger collection at all, so including it would drag every number
down and make the drive look better the shorter the test.

### "What happens on a sequential write workload?"

Nothing, which is the interesting part. Rewriting addresses in order kills
whole blocks at a time, so greedy always finds a block with nothing live in
it, copies zero pages, and just erases. Write amplification stays exactly
1.0. That is measured, not assumed — there is a test for it.

It is also why real SSDs are fast on sequential workloads and slow on random
ones, and why my measurement uses random addresses. A benchmark that only
wrote sequentially would report a drive with no garbage collection cost at
all.

### "What does TRIM buy you here?"

A lot more than I expected. On the same workload, trimming every fourth
operation instead of writing it took the pages copied from about 30,000 down
to about 5,000. A page the firmware knows is dead is never moved again, so
TRIM does not just free space — it stops the collector from carrying garbage
around forever. That is why a filesystem that does not send TRIM makes an SSD
slowly get slower.

### "What is wrong with your collector right now?"

It wears the drive unevenly. Greedy keeps reclaiming whichever blocks hold
hot data, and never touches blocks holding cold data. After my measurement
run some blocks had been erased 28 times and others had never been erased at
all. Since blocks die after a fixed number of erases, that means part of the
drive would wear out while the rest was nearly new. Fixing it is phase 4, and
the fix costs write amplification — moving cold data is copying that no
policy would otherwise do.

---

## Phase 4 questions

### "What problem does wear levelling actually solve?"

Every flash block dies after a fixed number of erases. A garbage collector
that is good at its job keeps reclaiming whichever blocks hold data that is
being rewritten, because those are the emptiest. Blocks holding cold data are
never freed, so they are never erased, and they sit at zero erases forever.

The result is that part of the drive wears out while the rest is nearly new.
In my measurement before levelling, some blocks had been erased 34 times and
three blocks had never been erased at all. Every unerased block is endurance
the drive paid for and is not using.

### "What did it buy you?"

Drive lifetime — host writes accepted before the first block died for good:

| policy | host writes | relative |
|---|---|---|
| none | 130,246 | 1.00x |
| dynamic | 167,783 | 1.29x |
| static | 189,383 | **1.45x** |

So 45% more life. I report lifetime rather than erase spread because spread
is a proxy — nobody buys a drive for its erase histogram.

### "What are the two mechanisms and why do you need both?"

*Dynamic* levelling changes which free block gets opened: the least-erased one
instead of the most recently freed one. It costs a scan of the free list and
nothing else. But it can only level blocks that something has already freed,
and a block full of cold data is never freed — so it cannot fix the worst
case. It got the spread from 34 down to 29 and lifetime up 29%.

*Static* levelling is the blunt fix. When the gap between the most- and
least-erased block grows past a threshold, it forcibly reclaims the
least-erased block that is in use, evicting its cold data into the rotation
and putting the young block back to work. It is the only mechanism that moves
data nobody asked to move. It got the spread down to 16, eliminated unerased
blocks entirely, and added another 16% of life.

### "Static levelling copies cold data for no reason. What does that cost?"

Less than I expected, and the reason is worth explaining. It moved 78,964
cold pages, but total pages copied only rose from 167,609 to 169,153 — under
1%. Write amplification went from 3.963 to 3.990.

The copying substitutes rather than adds. Emptying a cold block hands the
collector a block that costs nothing to reclaim later, so collection does
correspondingly less work. On this workload levelling very nearly pays for
itself.

I would not claim that generally. My workload puts 90% of writes into 10% of
the addresses, so there is a lot of genuinely cold data to find. On a uniform
workload every block is hot, there is nothing to level, and the copying would
be pure cost.

### "Why did you use a skewed workload?"

Because a uniform random workload has no cold data in it, so there is nothing
for wear levelling to do and the measurement would show it doing nothing. Real
workloads are skewed — a small part of a filesystem changes constantly and
most of it never changes at all. 90/10 is the shape I picked, and I would say
so rather than presenting it as the general case.

### "Why pick the least-erased block instead of tracking which data is
coldest?"

Erase count is already tracked and it is a decent proxy: a block that has
rarely been erased is a block whose data rarely changes. Tracking how long ago
each logical page was written would mean another table the size of the
mapping table — and the mapping table's memory footprint is already the
biggest problem in this design. Spending memory to save memory would be the
wrong trade.

### "Static levelling has a threshold. How did you pick it?"

It is the erase-count gap the drive tolerates before it starts forcing
migrations, defaulted to 16. Too small and the drive copies cold data
constantly for no benefit; too large and blocks are dying before anything
happens. I have not swept it — I picked a value in the plausible middle and
measured at that value. If someone asked me to defend the exact number I would
say it is untuned, and that sweeping it is the obvious next experiment.

---

## Phase 5 questions

### "Walk me through what happens when the operating system writes a block."

The host puts the data in its own memory and leaves it there. Then it writes
a 64-byte command into the next free slot of the submission queue — a ring
buffer that also lives in host memory — and that command carries the opcode,
the starting LBA, a block count, and PRP entries, which are addresses of the
data. Then it writes the new tail index to a doorbell register on the
controller. That register write is the only thing that actually crosses the
bus as a signal.

The controller fetches the command over PCIe when it is ready, DMAs the data
out of host memory itself, hands it to the FTL, and writes a 16-byte
completion into the completion queue with a phase bit set. The host has been
polling the slot it expects next; it sees the phase bit it is looking for,
knows the entry is fresh, matches the command identifier to the request it
issued, and rings the completion doorbell.

The key point is that the data never travels in the command, and the host
never waits on the bus. It hands over addresses and gets on with something
else.

### "What is the phase bit for?"

The completion queue is a ring, so the host cannot tell a fresh entry from a
stale one by looking at the contents — the previous lap's data is still
sitting there. The controller writes 1 into the phase bit on its first lap,
0 on the next, 1 on the one after. The host knows which lap it is on, so one
bit tells it whether the slot in front of it is new. No sequence numbers, no
clearing entries, no second round trip.

### "You had a bug there. What was it?"

I used one variable for the phase bit instead of two. The controller flips
its phase when its tail wraps; the host flips its expectation when its head
wraps. Those are different events — the controller can be a full lap ahead.
With one shared field, everything worked perfectly until the ring wrapped for
the first time, and then the host compared a freshly written entry against
the new value, concluded it was stale, and every command after that appeared
to hang.

It passed every test until the eighth command on an eight-entry queue. That
is why the queue-mechanics test deliberately runs three times around the ring
and counts the flips.

### "What is a PRP entry?"

The address of a page of host memory. The command carries two of them. PRP1
is the first buffer and may start at any offset. If what is left fits in one
more page, PRP2 is that page directly. If more is left, PRP2 is the address
of a PRP *list* — a page full of 8-byte addresses, one per page of data — and
if the transfer is long enough that the list itself does not fit in a page,
the last entry of the list points to the next list instead of to data.

That last part is why a single command can describe a transfer far bigger
than one page of descriptors, and it is the path most people never test. I
made the PRP page size a controller field so my tests can use 256-byte pages
and reach the chaining code with a few kilobytes instead of megabytes.

### "Why does scatter/gather exist at all?"

Because the host's buffer is virtually contiguous but physically is not — the
operating system hands out pages from wherever it has them. The drive sees
one contiguous LBA range; the memory behind it is scattered. PRP entries are
how those two views get reconciled without the host copying anything into a
contiguous buffer first. There is a test that deliberately lists the pages of
a transfer in reverse order in memory and checks the drive still reassembles
them correctly.

### "What did you measure at this layer?"

Protocol overhead, separately from device time. Moving the same 128 MiB of
writes:

| I/O size | commands | doorbells | doorbells per MiB | flash time |
|---|---|---|---|---|
| 4 KB | 32,768 | 33,289 | 260.1 | 17,161 ms |
| 16 KB | 8,192 | 8,323 | 65.0 | 17,920 ms |
| 64 KB | 2,048 | 2,081 | 16.3 | 17,920 ms |
| 128 KB | 1,024 | 1,041 | 8.1 | 17,920 ms |

Identical bytes every row. A doorbell is a register write across PCIe that
moves no data, and small I/O costs 32 times as many of them per megabyte.
Meanwhile flash time is flat, because the same pages get programmed either
way.

That is the useful conclusion: larger I/O buys you fewer commands, not faster
flash. If a workload is slow and the device time is flat, the problem is
above the device.

### "Why does your controller bounds-check every DMA address?"

Because a controller that writes outside the memory the host granted it is a
security hole in real hardware — that is the class of bug IOMMUs exist to
contain. The check is per chunk rather than per command, because a buffer can
start inside the granted region and run off the end of it; there is a test
for exactly that case.

### "Why does Flush return success when you have no write cache?"

Because the command's contract is already satisfied. Every write this drive
acknowledges is already on flash, so there is genuinely nothing to push out.
Returning an error would be actively harmful — a host that sees Flush fail
concludes its data is lost and may take the filesystem offline. When I add a
volatile write cache, that is where the drain goes.

---

## Phase 6 questions

### "How much DRAM does your mapping table need?"

Four bytes per logical page, which does not scale. A 1 TB drive with 4 KB
pages has 256 million logical pages, so a fully resident table is a gigabyte
of controller DRAM. Controllers have tens of megabytes.

So I moved the table onto the flash. It is cut into map pages of 1024 entries
each; RAM holds a directory saying where each map page currently lives, plus
a bounded LRU cache of the pages themselves. For 1 TB that is 1 MiB of
directory plus 16 MiB of cache — **17 MiB against 1 GB, a 60× reduction.**

### "What does that cost?"

Three things, and I measured all three.

A lookup that misses the cache costs a flash read. Evicting a *modified* map
page costs a flash write — so a read can cause a write, which is the part
people do not expect.

The map region takes its blocks out of the over-provisioned pool, so the
collector has less room to work with. Write amplification went from 2.44 to
3.07 in my measurement. That is not a rounding error and I would not hide it.

And the latency shape changes. A read is 50 µs if the mapping is cached,
100 µs if it has to be fetched, and 600 µs if fetching it first forced a
modified map page out to flash.

### "Your hit rate is 82% with a cache holding 1% of the table. That seems
too good."

It is, and it is worth knowing why before quoting it. A single host write
touches the same map page three times — read the old mapping, clear it, write
the new one — so two of those three are hits no matter how small the cache
is. The hit rate has a floor of about 67% built into it.

The number I would actually quote is map flash reads per host operation,
which has no such artefact: 2.24 at a 4-page cache, falling to 0.74 at 256
pages. That falls steadily and means exactly what it says.

### "How do you know the cache did not change what the drive stores?"

I run the identical workload — same drive, same seed, same address stream —
once with the table resident and once with it paged, then fingerprint
everything the host can see: for every logical page, whether it is mapped
and, if so, its contents. The two fingerprints must match exactly.

Deliberately *not* the physical addresses. Those legitimately differ, because
the map region takes blocks from the spare pool and the collector therefore
makes different choices. What must not differ is the data.

### "Why is the mapping table stored separately from the data?"

To break a cycle. If map pages lived in the data blocks, garbage collection
would have to consult the mapping table to decide whether a page is live —
but the mapping table is the thing that might need faulting in, and faulting
it in can require an eviction, which is a write, which can require
collection. That recursion only shows up under memory pressure, which is
exactly when you cannot reproduce it.

Separating them removes the cycle completely, and it is what real controllers
do. The price is the spare capacity the map region eats, which shows up in
the write amplification column.

### "What is the worst latency in your system, and why?"

About 300 milliseconds, and it is map compaction. The map region is a log in
two halves; when the active half fills, every live map page is copied into
the other half. One unlucky command pays for the whole thing.

That is the most obvious remaining weakness. Real firmware spreads compaction
across many commands so no single one absorbs it, and doing that is the next
change I would make.

### "Talk me through your write latency distribution."

p50 is 500 µs, which is one page program — the command did exactly what it
was asked and nothing else. p99 is between 25 and 47 ms depending on
configuration. That is the garbage collector: the command that arrives when
the free pool is empty waits for a whole block to be reclaimed, which means
copying dozens of live pages first.

I charge that time to the command that triggered it rather than accounting
for it as background work, because that is what the host actually
experiences. It is also why I report percentiles instead of a mean — the mean
of that distribution is around 700 µs and tells you nothing about the 47 ms.

### "Why nearest-rank percentiles instead of a histogram?"

There is no memory pressure in a simulator, so I keep every sample and sort
on demand. Nearest-rank means every number I report is a latency that
actually happened, rather than an interpolation between two that did. A
histogram would be the right call on a real controller, where you cannot
store a million samples.

### "What is the biggest thing left in your RAM?"

The live-page bitmap — one bit per physical page saying whether anything
still points at it. At 1 TB that is 36 MiB, which is now larger than the
mapping cache. I converted it from a byte per page to a bit specifically
because claiming a 60× reduction in mapping DRAM while quietly holding 256 MB
of validity flags would not have survived this question.

Paging it is the same exercise as the mapping table, and it is the next thing
I would do.

---

## Phase 7 questions

### "What happens if the power goes out?"

Everything the firmware knows is in volatile memory — the mapping table,
which pages are live, which blocks are free, where it was writing. All of it
is gone. What survives is the flash.

That turns out to be enough, because every page carries in its spare bytes
the logical page number it holds and a sequence number saying when it was
written. Recovery scans those, and for each logical page keeps the copy with
the highest sequence number. Everything else is garbage left by an overwrite,
or by a collection that did not finish.

The guarantee is the one a filesystem needs: every *acknowledged* write
survives. A write still in flight when the power went may or may not have
landed, and either answer is correct.

### "What if the power goes out in the middle of a garbage collection?"

Nothing special happens, and that is the point of the design.

The collector programs the new copy of a page before it disowns the old one.
So a crash in between leaves two copies of the same logical page on the
flash, both with valid metadata, both claiming the same logical address. The
sequence numbers resolve it: the higher one is the copy the host was
promised, and the lower one is garbage.

I did not have to add anything for this case. It falls out of the write
ordering, which was chosen in phase 2 for a different reason — so that a
failed write could never lose the old data.

### "How do you know that actually works?"

The torture test fills a drive, then crashes it ten times in a row while it
is full and actively collecting. Each round writes a random burst, throws
away every byte of RAM the firmware had, recovers, and verifies every logical
page against a shadow model. Across the run: 31,730 acknowledged writes,
1,943 blocks reclaimed, nothing lost.

There is also a targeted test that builds the two-copies case deliberately
and checks both copies really are on the flash claiming the same logical page
before crashing — otherwise it would pass without proving anything.

### "How long does recovery take?"

On an 8 MiB drive, about 490 ms of flash time to read the spare bytes of
16,000 pages.

It scales with how much has been written, not how big the drive is, because
pages go into a block in order — so the first page with no metadata ends that
block and there is no reason to read past it. An empty drive costs one read
per block instead of one per page.

Scaled up it is untenable. A 1 TB drive is 268 million spare-area reads;
even across 16 dies in parallel that is about eight minutes, after every
unclean shutdown, with the operating system waiting.

### "So how would a real drive do it?"

It writes a checkpoint of its state periodically and replays only what
changed since, which turns a whole-drive scan into a short one. I did not
build that, deliberately: the scan is the part that has to be *correct*, and
a checkpoint is an optimisation over it that still needs a replay scan. Having
the slow correct version first means the fast one can be checked against it.

The eight-minute number is why I would build it next.

### "Why not just read back the mapping table you stored on flash?"

Because it is always stale. The newest mappings only ever existed in the
cache, and the cache was in RAM. Trusting the stored table would silently
lose every write since the map page concerned was last evicted — which is
exactly the data someone would notice missing.

Recovery recognises the stored map pages and skips them, then writes a fresh
table out from what it rebuilt.

### "Does TRIM survive a crash?"

No, and that is deliberate. `ftl_trim` only forgets a mapping in RAM — it
writes nothing — so after a crash the page comes back, because the data and
its metadata are still sitting on the flash.

That is legal: NVMe lets a drive return the old contents of a deallocated
block unless it has committed to deallocated-block behaviour. Making it
durable would turn a free operation into a page program per trimmed range.

There is a test for it, which accepts either answer and rejects corruption.
Undefined behaviour nobody has pinned down becomes accidental behaviour, and
then something starts depending on it.

### "What is the weakest part of your recovery?"

Two things.

There is no checkpoint, so recovery is O(drive). That is the eight minutes.

And the scan needs a sequence number per logical page as working memory —
four bytes each, the same size as the mapping table it is rebuilding. On a
drive too small to hold its own mapping table in RAM, that is a real problem,
and it would need either a multi-pass scan or a different algorithm. I know
about it; I have not solved it.

---

## What this project does not do

Volunteer these. A project presented as finished is usually hiding something,
and saying the gaps out loud is worth more than hoping nobody looks.

- **No recovery checkpoint.** Coming back reads the whole drive: about eight
  minutes at 1 TB, measured.
- **Map compaction is not amortised.** One unlucky command copies the whole
  live mapping table and pays ~300 ms — the largest tail in the system.
- **TRIM does not survive a crash.** Legal, but a drive advertising
  deallocated-block behaviour would need a durable record.
- **Two knobs were picked, not swept**: the static wear-levelling threshold
  (16) and the map region sizing (4× the table).
- **One die, no parallelism.** Real controllers interleave across channels and
  dies. Every latency here is a single-die number.
- **No ECC, no read disturb, no retention modelling.** The flash model is
  strict about program/erase rules and silent about everything analogue.