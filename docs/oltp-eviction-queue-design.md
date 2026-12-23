# The OLTP store's eviction queue

Status: 2026-12-22, in work on the branch oltp-store-performance. The queue is a `Vector`
again, by the user's decision («Да, верни очередь в виде Vector»). The tail in the
superblock (E2), one vector with two sections (E3), the counters run dropped (E7) and the
released blocks going to the pool (E9) are proposals of this document, built and not yet
approved. It replaces "The queue on disk" of docs/oltp-store-design.md, P3.

The queue holds the blocks that commits have replaced and that a reader or a consistency
point may still reach.

## History

The skeleton of the store kept the queue in a system container, `Vector<UBigInt>`. Commit
cf09048d4 (2026-12-09) dropped it for a list in memory that every consistency point wrote
whole into the counters area. The user had not been told («Это было по ошибке. Я даже не
знал, что от этого отказались»). With a reader held for long the cost of a durable commit
grew with the queue: 63 us with no reader, 1,296 us after 30,000 commits, 47 ms for the
slowest commit after the reader had gone (1,000,000 rows, 5 random updates a commit, tmpfs).

On 2026-12-22 a chain of blocks linked backwards replaced the list on disk for a few hours. It
was never committed. Its numbers are under "Costs".

## Decisions

### E1. The queue is a part of the snapshot

- The queue of a snapshot is reached from its superblock: a `Vector<UBigInt>` with the older
  entries and a tail with the newest ones. The store keeps no copy in memory.
- A commit, a rollback, a crash, the abort of a two-phase prepare and `flush_head()` need no
  code for the queue: the queue is what the chosen superblock says.
- The vector is a system container (`EvictionQueueCtrID`). Its root and the root's seal are in
  the superblock beside the allocation map's.

### E2. The newest entries are in the superblock

- A snapshot writes its superblock anyway. The superblock has 1,536 bytes for a metadata
  document. A snapshot's own document is the branch name, under 100 bytes; the store's
  parameters are only in the copy in a header slot. The last 1,024 bytes of the area hold the
  tail: 114 words of 8 bytes and the fronts of the vector's two sections (E4).
- A commit of one row queues some 13 blocks. Without a long reader the entries of two or three
  commits wait, they fit, and no commit touches the vector.
- When the tail has no room, the commit moves its entries to the vector's end in one append.
  With a long reader one commit in several pays for the vector.
- A header slot's copy has no tail. The queue is read from the snapshot's superblock.

### E3. Groups, old and young

- The tail holds groups: a marker with the sequence S of the commit that queued the blocks,
  then the blocks as raw allocation metadata. A marker has 0xF or 0xE in the low 4 bits, where
  a block has its level (at most 8).
- An old group (0xF) is released when no live snapshot is older than S. The two consistency
  points are live.
- A young group (0xE, and a word with C) has blocks born after the consistency point C. Only
  the snapshots between C and S reach them. It is released when the head is S or later and no
  reader has a snapshot between C and S. This stays true after later consistency points, so a
  consistency point does not turn young entries into old ones.
- Groups of the tail are released in any order.
- The vector has two sections, the young batches first and the old ones after them. Each is
  first in, first out by itself. A spill moves the old groups first, and the young ones only
  when they take more than half of the tail.
- A first version moved young groups into the old batches. They waited for a consistency point
  instead of the reader's leave, and `model.store.oltp.young` failed.

### E4. Batches in the vector

- A spill appends batches of at most 1,024 blocks to the end of their section. A batch is a
  marker with the sequence S of the spilling commit, the consistency point C (0 in an old
  batch), the number of blocks n, then n blocks. S is not less than the sequence of any entry in
  the batch, and C is not greater than the C of any.
- For each section the superblock has S, C and n of the first batch and the totals. A commit
  learns from its superblock that nothing can be released and does not open the vector.
- A release takes whole batches from the front of a section.

### E5. A release in portions

- A commit releases batches until it has 4,096 blocks, or four times what it queues itself,
  whichever is more.
- What is held back must not become OUT_OF_SPACE: when the store can't grow by the blocks
  waiting (its bound, its device), the commit releases everything it may.

### E6. The order in prepare()

1. The head's superblock is queued. Groups and batches that may go are released: their blocks
   are collected, the batches are removed from the vector. The pool takes the blocks it has
   slots for (E9); the steps below are about the rest.
2. The allocation map's leaves of the released blocks are copied.
3. If the entries of this commit do not fit the tail, they are spilled, and the pool gets the
   reserve of the allocation map's next update again.
4. Steps 2 and 3 replace nodes of the map and of the vector, which are entries too. They
   repeat until the entries fit. Each committed node is copied once, so this ends.
5. The entries are written to the tail, the bits of the released blocks are cleared, the
   pool is stored, the trees are sealed.

The vector's nodes are ordinary allocations from the pool: a refill of the pool changes the
allocation map only, never the vector, so it may run between two of them.

### E7. No counters run in an OLTP store

The run of block counters was in an OLTP store only to hold the queue. A new store has none
and a growth makes none. It was 1/128 of the file.

### E8. The format

Format 12 (13 since docs/hot-roots.md). Older files are refused, as with every format before. An msqld database is moved
with `pg_dump`. SWMR stores have the same superblock, so their older files are refused too.
The datascope's column `eviction_queue_pos` is now `eviction_queue_root`.

### E9. Released blocks go to the pool

- A released block goes to the allocation pool while the pool has a slot. The allocation map
  has the pool's blocks allocated and the queue's blocks allocated, so its bits do not change.
  Only what the pool has no slot for is freed in the map.
- A commit of one row then takes the blocks that an earlier commit replaced, and leaves the map
  alone. Before, every commit cleared bits in the map, copied a path of the map to do it, and
  queued that path's old blocks.
- The writer may write to such a block before it commits. No live snapshot reaches the block:
  not the head, not the two consistency points, not a reader's. After a rollback or a crash the
  block is still an entry of the queue of the snapshot the store is at, and its bytes are not
  read. The cache forgets the block at its release.
- The history in memory still has snapshots no one holds, until the next commit. Such a snapshot
  may have reached the block. It can't be opened by its ID from the release on, also when the
  writer rolls back, and `check()` does not walk it. (Before E9 a rollback made such snapshots
  readable again.)
- While a writer releases young entries, no snapshot older than the head can be opened by its ID.

## Laws

- L1. After an open, a crash, a rollback or an abort the queue is the one of the snapshot the
  store is at.
- L2. A block is in the queue once, and the head does not reach it.
- L3. A block the last consistency point reaches is reached by the head or is in an old entry.
- L4. The bytes a commit writes for the queue do not depend on the queue's length but for the
  height of the vector.
- L5. A block the pool took from the queue is in one of them, never in both.
- L6. A superblock with an impossible tail is CORRUPT_DATA at the open.

`check()` checks L2 and L3, the vector's batches against the superblock's totals, and the
vector itself as any container.

## Tests

- tests/unit/eviction_tail_test.cpp: the tail alone (groups, release, room, damage).
- `model.store.oltp.long_queue`: a long reader, crash copies, a growth, the portions, a store at
  its bound. `model.store.oltp.*`: crashes, rollbacks, young blocks.
- "OLTP: snapshots by ID around a prepare and its rollback" (tests/unit/swmr_misuse_test.cpp): a
  snapshot opened with a writer prepared, or after its rollback, is refused or whole (E9).
- `check()` has L5: a pool's block in the queue or reached by the head is an error.
- The blocks relation of the datascope lists the vector's nodes.

## Costs

Measured 2026-12-22 on a Ryzen AI 9 HX PRO 370, one core, tmpfs, a file of 4 GiB made in
advance, `build/release`. The two probes, `append_txn_bench` and `long_reader_bench`, are not in
the repository yet.

One row appended a transaction (instructions a commit by
`perf stat` between 20,000 and 60,000 commits, commits a second the best of three runs of
200,000). "Heaps" are the per-CPU heaps msqld runs with.

| | instructions, durable | commits/s, durable | instructions, no sync | commits/s, no sync |
|---|---|---|---|---|
| the chain of blocks | 176,222 | 48,000 | 145,759 | 80,000 |
| the vector, E1-E8 | 166,285 | 50,300 | 149,406 | 75,800 |
| with E9 and a cheaper begin | 107,661 | 75,500 | 88,430 | 137,100 |
| the same, heaps | 94,272 | 82,000 | 77,919 | 157,400 |

Later the same day, the writer's state kept from one transaction to the next and the allocation
map opened only when a commit changes it (docs/writer-block-state.md, docs/allocation-pool.md)
brought the last line to 84,490 instructions and 89,200 commits a second durable, 66,134 and
190,600 without sync.

The commits a second above are too low, the durable ones most. The files were in `/tmp` itself,
and a desktop service (`goa-identity-service`) watches that directory with inotify, so the
kernel makes an event at every write. Instructions are of user mode and are not affected. With
the files in a subdirectory of `/tmp`, nobody watching it, the median of five runs of 200,000
commits, the last version (with the roots cache of docs/writer-block-state.md):

| | commits/s, durable | commits/s, no sync |
|---|---|---|
| OLTP, heaps | 100,700 | 194,000 |
| LMDB, the file made in advance | 361,700 | 393,100 |
| LMDB, the file growing | 370,700 | 411,400 |

In `/tmp` itself the same runs gave 89,400 and 184,500 for OLTP, 235,500 and 243,500 for LMDB
with the file made in advance.

The cheaper begin is two changes outside the queue: a snapshot on its parent's branch copies
the metadata document, and a container is looked up in the directory once instead of twice.

Five random updates a transaction over 1,000,000 rows, the mean
of a commit in us. A reader is held for 30,000 commits, then leaves. These files were in
`/tmp` itself too, so the durable rows are too high.

| | no reader | reader held, three thirds | after it left | later |
|---|---|---|---|---|
| E1-E8, durable | 38.5 | 40.7, 38.8, 37.6 | 61.6 | 42.0 |
| with E9, durable | 36.2 | 42.5, 37.4, 37.8 | 66.5 | 44.3 |
| E1-E8, no sync | 28.3 | 37.3, 39.7, 37.6 | 52.4 | 35.0 |
| with E9, no sync | 20.8 | 35.2, 35.5, 36.3 | 51.3 | 29.7 |

The cost does not grow with the queue (394,000 blocks at the end). The slowest commit after the
reader has gone takes 2 to 3 ms (E5); with the list written whole it took 47 ms.
