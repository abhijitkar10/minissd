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

*(Right now only the first layer is built. Say what is done, not what is
planned — "I'm on phase 2 of 7" is a perfectly good answer, and it invites
the follow-up you actually want.)*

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

## Questions to be ready for, but not yet answerable

Do not bluff these. "That's the next phase" is a fine answer.

- What garbage-collection victim policy did you use, and what did it cost?
- What write amplification did you measure, and at what over-provisioning?
- How much does wear levelling reduce the spread in erase counts?
- How does the host actually submit a command over PCIe?
- What happens if power is lost midway through a garbage-collection copy?
