# Commits that are confirmed later

**Status:** 2026-12-29, built; RP5 of [replication-design.md](replication-design.md), sections 6 and 10 there. For OLTP stores only.

msqld's leader commits a transaction in its store first, and other servers confirm it later. Two things are missing in the store for this:

- a consistency point is shown to the readers of other threads when it is written, and it has to be shown when it is confirmed;
- a leader that is deposed has commits that nobody will confirm, and has to take them back while it runs.

## 1. What it looks like

`SWMRParams::confirmed_apart()`, at a create or an open. The store does not keep it. Without it nothing changes: a commit is confirmed when it is made.

| `IOLTPStore` | |
|---|---|
| `confirm(id)` | the commit `id` and all before it are confirmed |
| `go_back()` | all commits after the last confirmed one are taken back; false if there are none |
| `open_confirmed()` | a snapshot of the last confirmed commit |
| `unconfirmed()` | how many commits wait |

`id` is the snapshot's ID, which a transaction has while it runs. A commit that was taken back has an ID that no later one gets, so a late confirmation of it is an error and does nothing.

`open()` and `write()` are as before: they see the head, confirmed or not. Who may see what is not confirmed is the caller's matter. Read contexts on other threads see confirmed points only.

## 2. Points

**A new point is made only when everything in the last one is confirmed.** A store keeps its last two points, so the one before the last is always confirmed, and there is something to return to after a crash at any write.

| | If the last point is not confirmed |
|---|---|
| a commit with `AUTO` | is made without a point, whatever the thresholds say |
| a commit with `YES` or `FULL`, a two-phase prepare | is refused (CONFLICT) before it has changed anything; the writer can still commit without a point |
| `flush_head()`, `flush()` | are refused (CONFLICT) |
| `close()` | makes no point. The commits after the last one are lost here; the log has them |

**A point is published when it is confirmed**: by `confirm()`, or at once if all its commits are confirmed already.

## 3. What is kept

The commit that is confirmed next can be any of those that wait. So the store holds each of them as a reader does, from its commit until a later one is confirmed. Without this the blocks that only such a commit reaches would be used again. The block is freed by a later commit and is younger than the last point, and nothing else waits for it (O7, [oltp-store-design.md](oltp-store-design.md)).

The price is space for the blocks that these commits replace, and one more entry in the list that a commit looks through. Section 8 has the numbers.

## 4. Going back

To R, the last confirmed commit. No writer may be open, and nobody may read a commit after R; else `go_back()` is refused, and nothing has changed. Readers of R and of older snapshots go on.

1. R's superblock is read, and its allocation pool and eviction queue are checked. Nothing has changed yet, so an error here is only an error.
2. R becomes the head. The commits after it leave the history.
3. If the last point is later than R, its header slot is made invalid, durably. The point before it is the last one again.
4. Writers may begin. The allocation pool is R's.

The blocks of the dropped commits may stay in the cache, and some are still written. Nothing reaches them, and a new block takes the place of what the cache has at its position.

If the write in step 3 fails, it is not known which point the disk has. The store takes no writers then and has to be opened again. Both points are good for that: section 5.

**Nothing R reaches was used again**, since R was held. What was freed after R is in R's own eviction queue still, or is in use there.

**New commits get higher numbers** than those that were dropped. The caches of the read contexts and what one writer leaves to the next go by these numbers. The numbers have gaps then; nothing needs them to be without.

**The file does not shrink.** If a dropped commit made it larger, R's superblock has the smaller size, and the next growth finds the room there already.

**The next point after it takes two flushes** if R is not a point. The list of new blocks for a point with one flush ([oltp-single-flush-design.md](oltp-single-flush-design.md)) is of the head, and what it was at R is not known. Where R is the last point, one flush is enough.

## 5. An open

It takes the last point, as always. Which commits were confirmed is not in the store: the owner knows it from its log, or hears it. So after an open

- the point before the last is the confirmed commit, and the last point waits. The owner confirms it, or goes back;
- if there is one point only, it is confirmed. By the rule of section 2 a point that is lost to a crash had a confirmed one before it;
- if the superblock of the point before the last is damaged, the open is refused (CORRUPT_DATA). Without this the last point would pass for confirmed. The store can be opened without the mode still, or for inspection.

A new store begins with its first, empty commit confirmed.

**A store that was not used in this way before** has two points that are both confirmed. Its owner says so by a `confirm()` after the open.

**Format 13.** The first point over such a store writes the other slot anew as well ([oltp-single-flush-design.md](oltp-single-flush-design.md), 5). A crash that tears that write would leave the new point alone, and it is not confirmed. In this mode the slot is left as it is until the second point takes it. Between the two an older build would open the older point, so a group is not to go back to an older build then.

**A header slot that can't be read** is one whose write a crash cut short, or that `go_back()` made invalid, and the other slot has a confirmed point then. A slot that was damaged later looks the same, and the last point may be left alone without being confirmed. The store can't tell; `dropped_point()` says in all three cases that the slot can't be read. So an owner that has a log compares the store's place in it with what is confirmed there.

## 6. A copy

`copy_to()` copies the last confirmed commit, not the head. Both points of a copy have that commit, so it is the same whether its owner confirms the last one or goes back.

## 7. Laws

RL7 and RL8 of [replication-design.md](replication-design.md), and what they need:

- **CP1. One of the last two points is confirmed**, at any moment, with a crash at any write (RL8). After an open the head is the last point, or the one that was being made or taken back, and `go_back()` gives a point that was confirmed.
- **CP2. Going back does not show** to a reader of R or of an older snapshot, in the store's thread or in another (RL7).
- **CP3. Readers of other threads see confirmed points only**, each not older than the one before.
- **CP4. After going back the store is as if the dropped commits had not been**: its contents are R's, its `check()` finds nothing, and new commits and points work.
- **CP5. A refused call changes nothing.**

Tests: `tests/unit/oltp_confirmed_test.cpp`; `model.store.oltp.confirmed` runs the store's model with confirmations and returns at random.

## 8. Costs

`benchmarks/confirmed_bench`, release: a map of 100,000 entries, 20,000 commits of 5 random upserts each, a point every 64 commits where one can be made. Instructions of the thread in user mode, the same within 0.1 % in three runs. "Waiting" is how many commits wait at any moment.

| | Instructions a commit | Blocks in the eviction queue |
|---|---|---|
| before this change | 86,200 | 608 |
| without the mode | 86,200 | 608 |
| with it, none waiting | 86,800 | 608 |
| 1 waiting | 87,700 | 606 |
| 64 waiting | 114,000 | 968 |
| 1,000 waiting | 151,000 | 13,340 |

With many waiting there is no single place that costs: the queue is longer, and each commit looks through it and through the snapshots in use. `release_evictions` grows from 1 % of a commit to 4 % at 64. A reader that is held for as long costs the same way.

A return over 64 commits is 72,000 instructions, over 1,000 it is 499,000. In the bench's memory-backed file they took 0.1 ms and less, and 0.4 to 0.7 ms. If a point is dropped, a disk adds a write and a flush.
