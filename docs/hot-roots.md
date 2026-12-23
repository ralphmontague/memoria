# The roots of hot containers in the superblock

Status: 2026-12-22, in work on the branch oltp-store-performance. The user allowed a change of
the format («Формат можно менять»). OLTP stores (QUEUE reclamation) only.

## The problem

A commit that changes a container changes its root, and the directory
(`Map<CtrID, ChildRef<BlockID>>`) had the new root at every commit: a copied path of the
directory, its seals, its old nodes in the eviction queue, one more block written at a
consistency point. For a commit of one row this was 9-10% of its instructions. A cache of the
roots in memory saves the look into the directory, not the write
(docs/writer-block-state.md).

## Decisions

### H1. Up to seven roots are in the superblock

- A snapshot of an OLTP store writes its superblock anyway. The superblock has seven entries: a
  container's ID, its root, the root's seal. A container in them is hot.
- A hot container is not in the directory. The containers of a snapshot are those of its
  directory and the hot ones.
- The entries take 400 bytes of the metadata area, between the snapshot's document (the
  branch's name; an OLTP store has only `main`) and the eviction queue's tail. A header slot's
  copy has the store's parameters there: the entries are read from the snapshot's superblock.
- SWMR stores have no hot roots. Their superblock is as before but for the version.

### H2. Who is hot

- While there is a free entry, a container whose root changes takes it and leaves the
  directory. A new container goes there at once.
- When all are taken, a container of the directory gets an entry if a commit among the last 64
  changed it too, and some hot container has not changed in the last 16 commits. The one
  changed longest ago goes back to the directory. The exchange is two updates of the directory.
- When a container was changed last is in the writer's state in memory. After an open, or a
  rollback, nothing is known: the hot ones count as idle.
- A store with many containers changed at random keeps to the directory: an exchange needs a
  container changed twice within 64 commits.

### H3. The writer opens the directory when it needs it

A commit that changes hot containers only does not open the directory. The room a commit needs
for its directory update (the commit's reserve) is kept from writer to writer with the roots,
and counted again after the directory has changed. It has two paths of the directory, for an
exchange.

### H4. The format

Format 13. Older files are refused.

## Laws

- H-L1. A container is in the directory or hot, never both.
- H-L2. A hot root is a reference as the directory's are: M1 seals it (R1-R3 of
  docs/merkle-design.md), the eviction queue gets the root it replaces.
- H-L3. A commit that changes hot containers only has the directory of its parent.
- H-L4. A superblock with impossible entries (more than seven, one with no root, a container
  twice) is CORRUPT_DATA at the open.

`check()` checks H-L1. The debug re-walk of M1 checks H-L2.

## Tests

- tests/unit/hot_roots_test.cpp: the entries and their damage; a store of up to 20 containers
  against a model, with creates, drops, rollbacks, crashes, copies and opens (some 220
  exchanges in its four seeds).
- `model.store.oltp*`: the store's model tests.

## Costs

Measured 2026-12-22 on a Ryzen AI 9 HX PRO 370, one core, tmpfs, `build/release`, one row
appended a transaction to a store of one container, per-CPU heaps. Instructions are of user
mode; commits a second are the median of five runs of 200,000, a file of 4 GiB made in advance.

| | instructions, durable | commits/s, durable | instructions, no sync | commits/s, no sync |
|---|---|---|---|---|
| the root in the directory | 84,755 | 103,100 | 64,876 | 192,300 |
| the root in the superblock | 68,090 | 124,300 | 50,489 | 247,900 |
| LMDB | | 369,100 | | 399,600 |

A store with many containers changed at random was not measured.

Three changes after it (the same day, the same measure):

- A consistency point opened the allocation map and updated it with an empty list. It does not
  when it has nothing to free.
- The store's parameters for the header slot are laid out once, not at every consistency point. A
  snapshot with no consistency point has no text at the start of its superblock (the
  introspection makes it).
- An idle I/O queue gives a plug of writes to the device at once when the thread has no ring
  (`IoQueue::run_direct()`). On a reactor's thread, as in msqld, the queue works as before.

| | instructions, durable | commits/s, durable | instructions, no sync | commits/s, no sync |
|---|---|---|---|---|
| the root in the superblock | 68,091 | 120,600 | 50,495 | |
| with the first two | 62,859 | 128,800 | 49,182 | 253,800 |
| with all three | 58,233 | 134,600 | 49,180 | |
| LMDB | | 363,600 | | 388,400 |

The commits a second of this table and of the one before are of different sessions.
