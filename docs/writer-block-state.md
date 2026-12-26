# A writer's per-block state by position (CowLite)

Status: done 2026-12-15 (SS6b's open item, docs/session-store-design.md 7.3.1).
`PerBlock` in stores/include/memoria/store/swmr/common/per_block.hpp.

## The problem

A writable SWMR snapshot keeps two hash maps keyed by block ID
(swmr_store_writable_snapshot_base.hpp):

- `queue_refs_` (QUEUE mode, the OLTP store): for a block this snapshot touched, its
  references added and dropped, whether it was born here, whether its content moved;
- `written_`: for a block of this snapshot the cache wrote back, its seal and whether
  every reference in it had its hash (Merkle M1, the reload check MR-3).

A long snapshot that makes and frees many blocks (a session's results store: its writer
is begun once and never committed, SS6d; a large transaction) keeps an entry for each
block alive. Measured (SS6b, 2026-12-14): a sort of 10M `md5` rows spilled at 4MB has
some 210,000 blocks alive at its peak; both maps reach 2^20 buckets (ska's maximal load
is 0.5, an entry 40 and 24 bytes, a rehash holds both tables): 80% of the sort's page
faults, about 5% of the spill alive.

## The design

In CowLite (the OLTP store's profile) a block's ID is its position in 4 KiB units and its
level: `CowBlockID<UID64>`, `value()` the position, `metadata()` the level. Two blocks
alive never share a position. So the state can be an array by position:

- `PerBlock<V>`: pages of entries (2^14 as built, 2^7 since 2026-12-22, see the end), made
  at the first write to one; an entry holds the
  block's ID and `V`. An entry whose ID is not the one asked for is absent: a dead block's
  stale entry is overwritten by the next block at its position.
- Operations as the maps' used: `find(id)` (a pointer or null), `operator[](id)` (made
  with `V{}`), `erase(id)`, `empty()`, `clear()`. No iteration is used.
- Other profiles (Cow: IDs are not positions) keep the ska map behind the same interface.

Memory: an entry is 16 bytes (`queue_refs_`) and 32 (`written_`) a position of a page
touched: for the sort above, the file's 340,000 positions at most, 5.4 and 10.9 MB,
against the maps' 2^20 buckets each (and twice that during a rehash).

## Laws

- L1. For every sequence of the operations, `PerBlock` gives the answers of a map keyed
  by ID, as long as no two blocks alive share a position (an invariant of the
  allocator), and no dead block is asked about.
- L2. Memory grows with the pages touched, not with the operations.

## Tests and costs

- A model test: random operations on `PerBlock` and on a `std::map`, IDs of random
  positions and levels, no two alive at one position; equal answers.
- The store's tests (tests/unit, tests/model: pool stress, OLTP) run with it.
- Costs: the sort's peak RSS before and after; instruction counts of the spilled sort and
  of a temporary table's insert-delete rounds (SS6b's probes), before and after.

## As built (2026-12-15)

- `queue_refs_` and `written_` are `PerBlock`s; the code that used the maps' iterators
  uses `find()`'s pointer.
- Test: tests/unit/per_block_test.cpp, 400,000 random operations over 200,000 positions
  against a map (L1, with the map's stale entries modelled: a dead block's entry kept
  until a block of another ID is born at its position).
- Costs, msql in build/release, three runs each, `perf stat -e instructions:u` (with the
  reactor's spin) and the peak RSS:

  | probe | instructions before | after | peak RSS before | after |
  |---|---|---|---|---|
  | a sort of 10M `md5` rows at 4MB | 142.2–144.7 G | 140.4–143.4 G | 216 MB | 122 MB |
  | a temporary table, 100 rounds of 5,000 rows inserted and deleted | 32.64–32.71 G | 32.59–32.68 G | 108 MB | 109 MB |

  The sort in build/dev: 24.4 s, 213 MB before; 16.3 to 16.5 s, 115 MB after (msql alone
  is about 76 MB).

## Small pages (2026-12-22)

A page of 2^14 entries is 256 KiB (`queue_refs_`) or 512 KiB (`written_`) to zero. A
transaction whose blocks lie together pays for one or two. After a long reader the free
blocks are scattered over the file, and each block of a small commit touched a page of its
own: about 60% of such a commit's time (perf, commits of 5 random updates over a file of
1.6 GiB).

The pages are now 2^7 entries, under nodes of 2^9 page pointers and a top array of one
pointer for 2^16 positions (256 MiB of the file). A block on its own costs some 6 KiB to
zero. With small pages under a flat array, a file of 1 TiB would cost 16 MiB of pointers
a commit.

Durable commits after the reader has gone (tmpfs, a file that grew to 1.6 GiB, us, measured
with small pages under the flat array): 172 before, 62 after.

## From writer to writer (2026-12-22)

A small transaction made this state anew: a directory node and a page or two for each
`PerBlock`, zeroed at the first write and walked by the destructor. The copy of the allocation
pool for a rollback was a `std::list` with an allocation an extent.

- `WriterState` (stores/include/memoria/store/swmr/common/writer_state.hpp) holds the two
  `PerBlock`s and the pool's copy. The store keeps one (`SpareWriterState`): a writer takes it at
  its begin and gives it back in its destructor, after a commit and after a rollback. A writer
  that begins while an earlier one lives on as a reader makes a new one.
- `clear()` wipes the entries made since the last one and keeps the pages. With more than 256
  pages, or 1,024 entries made, it frees everything. L1 holds over a `clear()` as over a new
  object; L2 as before, plus at most 256 pages (1.5 MB) kept by a store.
- The pool's extents of a level are in a `std::vector`.
- Test: "PerBlock: nothing of an earlier transaction after clear()".

One row appended a transaction, no consistency points, heaps: 77,819 instructions a commit
before, 73,142 after.


## The buffers and the pools (2026-12-23)

Status: built; the test suite was run on it on 2026-12-24 (raw partitions and ASan were not).

`WriterState` also has the memory a writer used to allocate and free for itself:

- the lists of the blocks it frees (`evc_queued` and the two of young blocks) and the lists of its
  `prepare()`;
- the block handles (`HandlePool`, handle_pool.hpp), in place of a `boost::object_pool` a writer;
- the pool of open containers (`CtrInstancePool`), emptied: the index stays, the containers go.

The writer is still a new object. A reused one would have to reset some fifty members of four
classes, and one forgotten would carry a transaction's state into the next. Here `clear()` empties
what is passed on. A container still in use at the writer's end keeps the pool, and the next writer
gets a new one. The memory kept is bounded: 4,096 extents a list, 1,024 handles, 1,024 buckets.

The writer's constructor also moves the store's pointer in place of copying it at each base (the
copies are atomic), and `find()` compares the interface's type before it makes the signatures.

## The roots of the last containers (2026-12-22)

By the user's proposal, `WriterState` also has the roots of the containers used last, by their
IDs: `Roots`, a `std::unordered_map` of at most 64 entries. A writer finds a container in it
without a look into the directory.

- An entry is the reference the directory has, the block's ID and its seal: the root's load is
  verified against the seal as before.
- `sequence` says which commit's directory the entries repeat. It is set at a commit and is 0
  while a writer is open. A writer whose parent is another commit (another branch, or after a
  rollback) begins with no entries.
- A new root is entered with no seal (R1 of docs/merkle-design.md) and gets it after M1.
- Law: after M1 every entry equals the directory's. A build with assertions checks it at every
  commit.
- The directory is still written at every commit that changes a container's root.

One row appended a transaction to the only container of a store, heaps: 66,134 instructions a
commit before, 64,900 after (-1.9%); with a consistency point 84,490 and 84,775. A directory of
many containers was not measured.

Since docs/hot-roots.md (the same day) a hot container's root is in the superblock and not in
these entries. They keep the roots of the directory's containers, the commit that changed each
container last, and the room a commit needs for the directory.
