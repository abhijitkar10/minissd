# Roadmap

Seven phases. Each one is roughly a sitting, and each ends with something
that runs and prints a number. Do not start the next phase until the current
one's tests pass.

**All seven are done.** What remains is listed at the bottom.

---

### Phase 1 — NAND flash model ✅

The chip. Pages, blocks, program-once, block erase, sequential page order,
wear-out, spare bytes, timing counters. `src/nand.c`, ~290 lines.

**Ends with:** `make test` green, and the chip refusing every illegal
operation.

---

### Phase 2 — page-mapped FTL ✅

The translation table. An array mapping each logical page number to a
physical page. A write picks the next free page, programs it, updates the
map, and marks the old physical page invalid. A read looks up the map.

Also needed: a free-block list, one open block being filled, and a per-block
count of how many of its pages are still live.

**Ended with:** write amplification exactly 1.0, and the drive failing
cleanly with `FTL_ERR_NO_SPACE` once free blocks run out. `make demo` shows
that at 7% over-provisioning the drive dies with 6.6% of its pages dead and
unreachable, and that the emptiest block still holds 53 live pages out of 64
— implying a first-collection write amplification of 5.8. That number is the
target phase 3 has to beat.

---

### Phase 3 — garbage collection ✅

When free blocks run low, pick a victim block, copy its still-live pages into
the open block, then erase the victim and return it to the free list.

Victim policy to start with: **greedy** — the block with the fewest live
pages, because that is the least copying per block reclaimed.

Add an **over-provisioning** knob: the drive has more physical blocks than it
advertises. More spare capacity means emptier victims and less copying.

**Ended with:** greedy write amplification of 7.99 at 7% over-provisioning,
3.80 at 14%, 1.92 at 28%. Greedy beat FIFO beat random at every setting, but
by much less than over-provisioning moved the number.

Phase 2 predicted 5.82 for the first collection at 7%. Steady state measured
7.99, above the prediction, which is correct — the first victim is the
easiest one available and every later one is fuller.

---

### Phase 4 — wear levelling ✅

Blocks die after a fixed number of erases. Left alone, blocks holding
frequently-changed data get erased constantly while blocks holding cold data
are never touched, so part of the drive dies while the rest is nearly new.

Two mechanisms: bias free-block selection toward the least-erased block
(dynamic), and periodically move cold data out of a young block so that block
can join the rotation (static).

**Ended with:** erase spread 34 → 16 and, more usefully, drive lifetime up
45% (130,246 → 189,383 host writes before the first block died). Dynamic
levelling alone gave 29% of that for almost no cost. Static levelling's cold
copies turned out to substitute for collection work rather than add to it, so
write amplification rose only from 3.963 to 3.990 — true on this skewed
workload, and it would not be on a uniform one.

The "before" number already existed. After phase 3's measurement run the erase
counts ranged from 0 to 28 under greedy: some blocks had been erased
twenty-eight times and others never once. Greedy is the worst offender
precisely because it is good at its job — it keeps returning to whichever
blocks hold hot data.

---

### Phase 5 — NVMe front end ✅

How the computer actually talks to the drive. A submission queue and a
completion queue, both ring buffers in memory. The host writes a 64-byte
command into the submission queue and rings a doorbell. The controller
fetches it, executes it, and writes a completion entry with a phase bit
flipped so the host knows the entry is new.

Commands: Identify, Read (0x02), Write (0x01), Flush (0x00). Plus PRP
entries, which are the descriptors saying where in host memory the data
should be copied to or from.

This is the "storage interface protocols via PCIe" part. PCIe is the wire
underneath; the queue protocol is what you are implementing.

**Ended with:** 726 checks driving the drive entirely through the queues,
including a randomised read-back test that never touches the FTL directly.
Protocol overhead measured on its own: 260 doorbells per MiB at 4 KB I/O
against 8.1 at 128 KB, with flash time flat across both.

---

### Phase 6 — workloads, metrics, and the memory optimisation ✅

A workload generator: sequential, uniform random, and Zipfian (a few hot
addresses, many cold ones — closest to real life). A queue depth knob.

Report IOPS, p50 and p99 latency, write amplification, and erase spread to
a CSV file.

Then the memory optimisation: a full page-mapped table needs about 1 GB of
DRAM per terabyte, which no controller has. Replace it with a **demand-paged
mapping cache** — hot entries in RAM, the rest stored on flash and faulted in
on demand. Measure the hit rate and the DRAM saved, and be honest about the
latency cost of a miss.

**Ended with:** mapping DRAM cut 60× at a projected 1 TB (1024 MiB resident
against 17.1 MiB paged), at a cost of 0.74–2.24 flash reads per operation and
write amplification rising from 2.44 to 3.07. Latency percentiles show the
collector tail plainly: write p50 500 µs against p99 25–47 ms.

The live-page marks also went from a byte to a bit per page — 256 MB to
32 MB at 1 TB — which makes the DRAM claim survive scrutiny.

Known weakness: map compaction is not amortised, so one unlucky command pays
about 300 ms. That is the largest tail in the system and the first thing to
fix after phase 7.

---

### Phase 7 — power-loss recovery ✅

Kill the process at a random moment and restart. The mapping table in RAM is
gone. Rebuild it by scanning flash and reading the logical address from each
page's spare bytes, using a periodic checkpoint plus a journal so the scan
does not have to cover the whole drive.

The hard case is a crash halfway through a garbage-collection copy, when the
same logical address exists on two physical pages. Program order tells you
which one is newer.

**Ended with:** ten crashes in a row on a full, actively-collecting drive —
31,730 acknowledged writes, 1,943 blocks reclaimed, nothing lost. The crash
that lands mid-collection needed no special handling: the collector writes
the new copy before disowning the old, so both survive and the sequence
numbers settle which one the host was promised.

Recovery cost 488 ms on an 8 MiB drive, and scales with bytes written rather
than drive size. Projected to 1 TB it is about eight minutes even across 16
dies in parallel — which is the measured argument for the checkpoint that was
described here and deliberately not built. The scan has to be correct first;
a checkpoint is an optimisation over it that still needs a replay scan.

**Not built, and written down as such:** the checkpoint and journal. Also
open: the scan needs a sequence number per logical page as working memory,
which is as large as the mapping table it is rebuilding.


---

## What is left

Not phases, just the honest list of what this does not do. The README and
`INTERVIEW.md` carry the same list, because it is worth volunteering.

1. **A recovery checkpoint.** The measured argument for it is in phase 7:
   about eight minutes to come back from a power cut at 1 TB. Write the
   firmware's state out periodically, replay only what changed since.
2. **Amortise map compaction.** One command currently pays ~300 ms to copy
   the whole live mapping table. Spread it across many commands.
3. **Shrink the recovery scan's working memory.** It needs four bytes per
   logical page, as large as the table it rebuilds.
4. **Sweep the two picked constants**: the static wear-levelling threshold
   and the map region sizing.
5. **Model parallelism.** Real controllers interleave across channels and
   dies; every latency here is a single-die number.
