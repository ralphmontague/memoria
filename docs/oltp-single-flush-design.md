# A commit with one flush

**Status:** 2026-12-28. The mode, in the existing OLTP store and not in a store of its own, is agreed with the user. All steps are built: the list, the check at an open, stores of version 13 (F1), the one flush (F2), and since F3 it is the default of all OLTP stores (user, 2026-12-28); who opens a store says what it left, and two flushes are had on request (section 4). The costs are in section 9.

## 1. Why

A consistency point of an OLTP store flushes the disk twice: after the blocks, and after the header that leads to them. The first flush makes sure that a header on the disk never leads to a block that is not there.

The probe `benchmarks/log_bench`, with the first flush left out and nothing put in its place, so it shows the price only. Batches of entries of 100 bytes, every batch a point; a part of one `SharedDevice` for each writer; Samsung 990 PRO, ext4; p50 in ms, medians of three runs of 1 second:

| Writers | Entries a batch | Two flushes | One flush | A plain ring of blocks |
|---|---|---|---|---|
| 1 | 1 | 2.93 | 1.14 | 1.10 |
| 1 | 40 | 2.96 | 1.20 | 1.10 |
| 1 | 655 | 3.05 | 1.46 | 1.08 |
| 24 | 1 | 2.91 | 1.21 | 1.05 |
| 24 | 40 | 3.08 | 1.38 | 0.98 |
| 24 | 655 | 3.73 | 2.34 | 1.52 |

The log of [replication-design.md](replication-design.md) needs this. Shards and msqld get faster durable commits from it without any copies on other servers.

## 2. Writing

1. The blocks and the header are written, in any order.
2. One flush follows when all these writes have ended.

**The option** is `SWMRParams::single_flush()`, on unless it is given as false, at each open; the store does not keep it. The environment variable `MEMORIA_SWMR_SINGLE_FLUSH` (0 or 1) overrides it, so that any test or program runs either way.

The header has a **list** of the blocks that it reaches and the point before it does not: for each its position, its size and 8 bytes of its seal, 16 bytes in all.

- **Only blocks in use are listed.** A block that was made and dropped between two points may never have been written. In the list it would make a good point look bad.
- **Blocks of all commits since the last point** are in the list, the snapshots' superblocks too. The store keeps the set already (`born_since_cp_`); it has to keep the seals with it, since a block may have left the cache.
- **The place** is the end of the header slot's metadata area, where a snapshot's own superblock has its hot roots and the eviction queue. The store's parameters keep the 112 bytes before it; they are an empty document today. There is room for 88 blocks.

**A point with more blocks than fit takes two flushes**, as now, and has no list. A large commit does not notice the second one. A commit with `ConsistencyPoint::FULL` takes two flushes too, and has a list.

**How the list is made.** The walk that seals a commit's blocks comes to each new one once, and has its seal in hand. A commit that is no point adds its blocks to the store's list and takes out the young ones that it freed; those are the only blocks of the list that can go. The snapshot's superblock is added when the point is made, since the next commit replaces it.

**The header says how it was written.** `FLUSHED`: the blocks were durable before it. `UNFLUSHED`: one flush followed them all.

The last write can't be a FUA write alone: on a disk with FUA of its own it would cover the header only. It is a plain write and a FLUSH behind it (`BlockCache::flush_with()`). They are not chained in the ring as the two flushes are: a chain's writes go one after another, and these go together.

## 3. Opening

1. The slot with the higher sequence is taken, as now.
2. If its list is `UNFLUSHED`, every block in it is read and compared: its bytes with its seal, its seal with the list. The second comparison finds an older block at the same place, which is good by itself.
3. If one is wrong, the slot is made invalid, durably, before anything is written. The store opens at the point before. A header that records a larger file than there is counts as wrong: the crash lost the file's growth.
4. The disk is flushed, whatever the list says. What was just read may be in the disk's cache only, if the process died and not the machine. This holds for a point of two flushes as well: its header may have been written and not flushed. Before F2 such an open showed a commit that a power cut could still take away. Stores with block counters (SWMR) still do.

**The point before is whole.** It was flushed before the first write of the next one, and no block it reaches is used again: the eviction queue keeps the last two points (CL2, [msqld-cluster-design.md](msqld-cluster-design.md)).

**A store is known by either slot** (F3). Step 3 leaves zeros in the slot, and a store closed before its next commit still has them. A program that asks whether a file is a store (`is_my_file()`) looked at the first slot only, and refused such a file.

**A block that can't be read says nothing about the point.** The disk may give it the next time. Until 2026-12-30 such an error counted as a wrong block: the open went to the point before and made the slot invalid, and a commit that was whole was lost to an error that came once. Now the open fails with the disk's error and changes nothing. If the block never comes back, the owner drops the point by `SWMRParams::rollback_last_consistency_point()`.

An open for reading writes nothing. It takes the point before and leaves the slot as it is.

**A read context** (P3.1) reads the slots for the store's parameters only, and begins at the point the writer published. The newer slot may be of a point that is being written, its blocks not there yet.

## 4. Damage

A list that does not match has two possible causes: a point that never ended, or one that ended and was damaged later. They can't be told apart. In the second case a commit is lost that somebody was told of.

Today such damage shows as an error when the block is read. So:

- **The open says that it went back**, and which block was wrong: `dropped_point()` of the store.
- **It says so again until a commit makes the next point.** The open makes the slot invalid (section 3, step 3), and an open that finds a slot it can't read tells of that too. So the news outlives a crash before the first commit, also one that tears that commit's header. A close with nothing committed leaves the slot as it is. The price is a warning where nothing was lost: a point whose header was torn had not ended, and the open can't know it. A drive that writes 4 KiB whole does not tear a header.
- **A replicated log takes it for damage** and asks the other servers.
- **A clean close makes its point with two flushes**, also when the last commit was a point already but had one. Its list is `FLUSHED`, and an open never goes back from such a point. Damage of a store at rest is then found as today, and no commit goes away silently. When there is no room for that point, the store closes at its last one, which is durable.
- **With no point before it** an open fails: CORRUPT_DATA.

**Who says it** (F3). The store's text says which point was left and which block was wrong. Each program that opens a store adds whose it is, and that the last commit is lost if it had ended:

| Store | Who asks | Where it goes |
|---|---|---|
| a database, the cluster's system database | `Database::dropped_point()` | msqld's log (stderr); `msql FILE` on stderr |
| a shard of actors without a log | `Shard::loss()`, `Shards::Stats::loss` | `ActorHost::dropped_points()`, msqld's log |
| a shard of actors with a log | nobody: the log has the turns of the lost point ([shard-log-design.md](shard-log-design.md), 5) | |
| a machine in a file | `StoredMachine::dropped_point()` | `mdatalog` on stderr |
| a program with the C API | `msql_dropped_point()` | the program |

**Two flushes on request** (F3). `msqld --commit-flushes 2` is for those who want an error instead of a commit that is gone. All OLTP stores that it opens take two flushes: the databases, the system database, the shards of actors. The list is in the header still, as `FLUSHED`, so damage of the last point is an error at the open or at the first read of the block. In a program: `Database::set_commit_flushes(2)` before the open, `Shard::Settings::two_flushes`. A log of entries has one flush in any case: its owner compares what it has with what it should have.

**A slot names its superblock by a position.** If the write there was lost, another snapshot's superblock may be found, whole and with a good tree. Any open of a store, SWMR's too, compares the two (2026-12-28). For the last point it is CORRUPT_DATA, unless the point took one flush: then its list shows it, and the open goes back. Before that check the store opened as the other snapshot and said nothing. The point before the last one is left out if its superblock is not its own.

## 5. The format

A version of its own, 14: a build that does not know the list must not open such a store.

**Stores of version 13 open (user).** Their header has zeros where the list would be, and is one without a list. An open changes nothing, so the older build can still take the store back.

**The first point writes both slots.** It goes to one slot, and the other would still say 13. A build of that version refuses the new slot and opens the old one: it would lose the last commits and write over their blocks. So the first point after the open also writes the other slot anew, with version 14. This is done when the commit can no longer be rolled back, and before it returns: a point that is only prepared leaves the other slot alone, since a rollback goes back to it.

Only stores with the eviction queue (OLTP). SWMR's block counters have areas of their own for each header, and nothing here covers them. SWMR stores stay at version 13.

## 6. Laws

- **SF1. All or the one before.** After a crash at any write the store opens at the last point, whole, or at the one before it.
- **SF2. Said is kept.** A point whose commit has returned is opened after any crash.
- **SF3. The list is the difference**: the blocks the point reaches and the point before does not, each once.
- **SF4. What an open has shown stays.** No later crash opens another point: not the one it left, and not the one before the one it took.
- **SF5. Going back is told** to whoever opens the store.
- **SF6. An open never goes back from a store at rest.**

`tests/unit/swmr_single_flush_test.cpp` checks SF1, SF2 and SF4 on a disk that loses any subset of the writes since its last flush. A run of points of all kinds is cut at its operations; the store is opened from what is left, and goes on. The process also dies alone, the open is cut, and then the power goes. SF6 is there too, and the number of flushes of each kind of point. SF3 is a part of the store's `check()`: a walk of the last two points, in every test that checks an OLTP store.

`tests/unit/swmr_new_blocks_test.cpp` has F1's tests. They turn a header into an `UNFLUSHED` one and lose each listed block in four ways: what was there before, zeros, a torn write, another good block. SF1, SF3, SF4, SF5 hold there, and a crash at each operation of the first commit over a store of version 13.

## 7. Questions

- **Q1. Is this the default for all OLTP stores**, or an option? The default (user, 2026-12-28), after the programs say what a store left, and with a setting that brings the two flushes back.
- **Q2. Do stores of version 13 open?** Yes (user, 2026-12-28).
- **Q3. Is a list in the header slot long enough?** Yes, for small commits. New blocks of a point, counted over msqld's tests and the SQL tests on an OLTP store:

| Tests | Points | Median | 99 % | Fit |
|---|---|---|---|---|
| SQL | 52,353 | 4 | 18 | 99.77 % |
| msqld, protocol | 9,550 | 3 | 29 | 99.91 % |
| msqld, actors | 8,458 | 4 | 10 | all |
| msqld, stress | 582 | 669 | 732 | 49 % |

The stress test's commits are large, and two flushes are right for them.

## 8. Steps

1. **F1 (built).** The list and the check at the open, still with two flushes. SF3, and SF1, SF4, SF5 on images.
2. **F2 (built).** One flush, an option of the store. SF1, SF2, SF4, SF5, SF6.
3. **F3 (built).** The default, who says what a store left, two flushes on request. Measured, section 9.

## 9. Costs

F1, `build/release`, `log_bench store 1 N 100` on tmpfs, instructions a commit with a point, before and after:

| Entries a commit | Before | F1 |
|---|---|---|
| 1 | 104,714 | 106,375 (+1.6 %) |
| 40 | 255,664 | 257,501 (+0.7 %) |

It is the hash of the snapshot's superblock and the list itself. Nothing more is written: the list is in a block that every point writes. An open reads no more than before.

F2, `log_bench` with batches of entries of 100 bytes, every batch a point; Samsung 990 PRO, ext4; p50 in ms, medians of three runs of 1 second:

| Writers | Entries a batch | Two flushes | One flush | A plain ring of blocks |
|---|---|---|---|---|
| 1 | 1 | 2.96 | 1.13 | 1.07 |
| 1 | 40 | 3.03 | 1.21 | 1.08 |
| 1 | 655 | 3.05 | 1.35 | 1.03 |
| 24 | 1 | 2.86 | 1.20 | 1.04 |
| 24 | 40 | 3.02 | 1.37 | 0.97 |
| 24 | 655 | 3.44 | 1.87 | 1.44 |

With 24 writers and batches of one entry, that is 16,600 batches a second where two flushes give 8,900. Instructions a commit are the same: 106,845 with two flushes and 106,690 with one, for 1 entry; 258,141 and 257,875 for 40.

A writable open makes one flush. After a crash it also reads the listed blocks, at most 88, one after another. A clean close makes one more point when the last one had one flush.

F3, answers a second and p99 in ms, `actors_bench many 10000 8 SHARDS CLIENTS DIR 3` on the same disk, the middle one of three runs, the modes in turn, 2026-12-28:

| Shards | Clients | Two flushes | p99 | One flush | p99 |
|---|---|---|---|---|---|
| 1 | 64 | 8,040 | 17.1 | 8,120 | 16.5 |
| 1 | 512 | 17,020 | 37.7 | 17,070 | 40.1 |
| 24 | 64 | 7,900 | 17.5 | 11,320 | 12.6 |
| 24 | 512 | 23,180 | 46.5 | 32,810 | 31.2 |

With one shard nothing changes. A turn there makes more new blocks than the list holds (88), so its point takes two flushes in any case.

msqld, `INSERT` of one row in a transaction of its own, medians of three runs of 2 s:

| Clients | Two flushes: commits a second | p50 | p99 | One flush: commits a second | p50 | p99 |
|---|---|---|---|---|---|---|
| 1 | 146 | 6.7 | 14.1 | 280 | 3.2 | 9.9 |
| 16 | 1,390 | 11.9 | 25.6 | 2,380 | 5.0 | 15.9 |

A start of msqld after SIGKILL takes 20 ms with either.
