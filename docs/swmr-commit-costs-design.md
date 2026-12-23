# An SWMR commit's costs

Status: draft 2026-12-23. W1 built; W2–W5 proposed, deferred by the user the same day
(«пока исправлять не будем»). The OLTP store's round
(docs/oltp-eviction-queue-design.md, docs/hot-roots.md, docs/writer-block-state.md) asked
again of SWMRStore: its COW profile (`create_swmr_store`) and its CowLite profile
(`create_lite_swmr_store`), COUNTERS reclamation.

## The measure

`benchmarks/counters_bench.cpp`: a random one of N counters in `Map<BigInt, BigInt>`
incremented a transaction (`with_value`), a CPU heap, tmpfs, one core, `build/release`.
Instructions of user mode a commit: `perf stat` over T+1 transactions less over 1, N = 1M,
T = 20,000.

| | durable | no consistency point |
|---|---|---|
| OLTP | 55,565 | 49,464 |
| CowLite | 309,591 | 205,942 |
| COW | 593,256 | 426,755 |

These are after W1. Before it, a store without consistency points slowed down with every
commit (below).

## What the OLTP round did, and SWMR

| OLTP's change | SWMR |
|---|---|
| the eviction queue a Vector, its tail in the superblock | QUEUE only: SWMR has counters |
| hot roots in the superblock (H1–H4) | not taken (H1: "SWMR stores have no hot roots"); possible, W4 |
| `WriterState` from writer to writer, the roots of the last containers | taken: both modes |
| no read snapshots at begin | QUEUE only: COUNTERS asks the head's and the consistency point's maps in `remove_block()`; W3 |
| no allocation map when nothing is freed | QUEUE only: an SWMR commit frees the head it replaces |
| no superblock description without a consistency point | taken: both modes |
| a few blocks' bits rebuilt, not a leaf | taken: the allocation map's |
| a synchronous driver on the caller's path; the block cache by size | taken: the device layer |
| an update leaves the branch entries (the second commit) | taken: the containers |

So what remains of an SWMR commit is what QUEUE mode does not do: block counters.

## Where an SWMR commit goes

Callgrind, CowLite, no consistency points (200K counters, 5,000 commits), shares of a
commit:

- **~42%: the head's eviction.** The commit evicts the snapshot it replaces
  (`for_all_evicting_snapshots`): it opens it writable, and `unref_block_legacy` takes the
  old path's nodes to zero, each of which walks its children (`for_each_child`) and
  decrements every one: two hash lookups a child (the writer's deltas and the store's
  counters).
- **~15%: the clone's references.** `ctr_cow_clone_path` copies the path, and a copy
  increments every child of the node copied (`ctr_cow_ref_children_after_merge`,
  `cloneBlock`). These increments and the eviction's decrements cancel: the children pass
  from the old node to its copy.
- **~17%: the begin.** `init_snapshot()` opens two read-only snapshots for their allocation
  maps (the head's, the consistency point's); the eviction opens a writable one.
- The rest: the seals (M1), the block cache, allocations. COW adds its BlockMap (IDs to
  positions, ~14%) and the allocation map's updates for the blocks freed (~16%).

## W1. The deferred deallocations moved, not copied (built 2026-12-23)

A commit without a consistency point gave the head's list of deferred deallocations (blocks
the last consistency point allocated, freed only at the next one) to the new head by a
copy, `transfer_postponed_deallocations_to()`. The list grows with every commit until a
consistency point, and the first push to the exact-sized copy reallocated it again: each
commit cost the length of the list. In a store whose writers ask for no consistency point
(`ConsistencyPoint::NO`), 63% of the instructions of 10,000 commits. The list is moved now
(appended only if the new head has entries already).

| | before | after |
|---|---|---|
| CowLite, no consistency point, 50,000 commits over 1M, commits a second | 10,374 | 24,061 |
| COW, the same | 4,967 | 11,244 |

The durable modes are unchanged (the list is cleared at every consistency point).

## W2. A clone's references pass with the head it replaces (proposed)

The increments of a copy's children and the decrements of the old node's cancel when the
old node dies in the commit that copied it: the snapshot replaced is evicted at the commit
(no reader, no history entry). The writer cannot know it at the copy: a reader may open the
head until the commit. Two forms:

- **W2a, lazy references in the writer.** A copy does not increment its children; it is
  pending. At prepare, an old node whose count reaches zero and whose copy is pending passes
  its children to it (no decrement), and the copies left pending get their increments.
  Every decrement of a child of a pending node in the transaction (a merge, a removal) must
  first make the node's references real: the containers' CoW operations
  (`CoWOpsWPart`) change, in every path that removes a child.
- **W2b, a transient head without counters.** The counters count what is kept: the
  consistency points, the history's snapshots, branches, clones. The blocks of a head no one
  keeps are not counted; the writer replaces it as QUEUE mode does, and its old nodes wait
  in an eviction queue for its readers. A store reclaims both ways. A change of the
  format and of the crash recovery, as large as the OLTP store's QUEUE mode was.

Either saves most of the 57% above. W2a keeps the format; W2b is the larger change and the
larger saving (the eviction does not open the head, and the allocation map is not updated
for the head's blocks).

## W3. No read snapshots at begin (proposed)

The head's map is the map of the writer that committed it, and the consistency point's
changes only at a consistency point: the store keeps both containers from the last commit,
as QUEUE mode keeps the map's leaf cost. The eviction's writable snapshot is made once and
reset.

## W4. Hot roots in SWMR (proposed)

H1–H4 for an SWMR snapshot's superblock: each snapshot has its own, so the history and the
branches keep theirs. A clone or an import of a hot container moves it to the directory
first.

## W5. The writer's counter deltas by position (proposed, CowLite)

`counters_ptr_` is a hash map by block ID; a CowLite ID is a position, so the deltas can be a
`PerBlock` as QUEUE's references are.

## Tests

W1: the SWMR store tests and models (`ctest -L store`, `model.store.*`), the full suite.
