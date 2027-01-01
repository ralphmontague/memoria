# Commits that are shown before they are on the disk

**Status:** 2026-12-31, built: SC-a and SC-b (sections 10 and 11). SC-c is not built, by the numbers of section 11 (the user, 2026-12-31). It is the last step of RP7 ([replica-reads-design.md](replica-reads-design.md), 12): RR-h. It changes a contract of the OLTP store. The decisions are in section 9.

## 1. Why

In a replicated group the log makes a commit durable. The database's file follows it: after a crash the server goes on from the file's last consistency point and takes the rest from the log.

A commit still waits for the file. Readers of other threads see consistency points only, so a commit is shown by a point, and a point is on the disk before anybody sees it. The leader makes one for each group of COMMITs, a follower one every 10 ms.

What that costs: release, three msqld on one machine, the leader's files on a SATA SSD (Samsung 860 EVO, ext4), those of the two others in memory, one row a transaction, 4 s a line, medians of three runs, the three ways in turn. UPDATE takes a random row of 200,000.

| | Clients | commits/s now | no flush | no flush, no write | COMMIT, median, now | no flush | no flush, no write |
|---|---|---|---|---|---|---|---|
| INSERT | 1 | 164 | 288 | 304 | 5.7 ms | 3.2 ms | 3.0 ms |
| | 8 | 816 | 1079 | 1321 | 9.5 ms | 6.9 ms | 5.8 ms |
| | 32 | 1900 | 2312 | 4019 | 15.8 ms | 11.9 ms | 6.1 ms |
| UPDATE | 1 | 168 | 288 | 308 | 5.9 ms | 3.3 ms | 3.0 ms |
| | 8 | 908 | 1013 | 1361 | 7.5 ms | 7.3 ms | 5.8 ms |
| | 32 | 1572 | 2048 | 3462 | 19.0 ms | 13.4 ms | 8.5 ms |

- *No flush*: a probe that is not kept. The points are written as now, the databases' files are flushed once a second by another process.
- *No flush, no write*: the log is on the disk and the databases are in memory. It is a bound and not a design: a database has to be written some time.

**Section 12 of replica-reads-design.md promised 2.4 times the commits for leaving out the flush. That was wrong.** It had the databases in memory, so it left out their writes too. The files are opened with `O_DIRECT`: each point writes its blocks to the disk at once, and the log's flush waits behind them. Without the flush alone it is 1.1 to 1.8 times. Both together give 1.5 to 2.2 times at most.

## 2. A shown commit

**Any commit of the store can be shown to the readers of other threads. It needs no header and no flush.**

A read context opens what the hub (`OLTPReaderHub`) names: a sequence, the position of a snapshot's superblock, the file's size. It does not look at the file's header after its own start. So the header is needed by one reader only, the next open of the store.

That separates two things which are one today:

| | What it is | Who needs it | How often |
|---|---|---|---|
| the **shown** commit | an entry of the hub; the commit is held as by a reader | sessions on other threads | each group of COMMITs |
| the last **point** | a header on the disk, with all it reaches | an open after a stop or a crash | about once a second |

`IOLTPStore::show()`: the last confirmed commit is what read contexts open from now on, and `show()` returns it. So nothing can be shown that is not confirmed, or older than what was shown. Only in a store with `SWMRParams::shown_apart()`, which needs `confirmed_apart()`. The store does not keep it, and without it nothing changes: a point is shown when it is confirmed.

*Not taken: what section 12 of replica-reads-design.md proposed, points that are written and not flushed.* Such a header would take the place of an older one. The disk may keep it and lose its blocks, so an open would need a third slot, or the list of new blocks for each. A shown commit has no header, and the two on the disk are always of points that were flushed. The format stays.

## 3. What a reader has to find

A read context has a file of its own and a cache of its own. It must not read a block at a position where the disk has something older. Now a point has written all blocks before it is shown. There are two ways to have that without a point.

**Written first (stage 1).** `show()` writes the commit's blocks, waits for the writes, and names the commit in the hub. Nothing is flushed. It is the middle column of section 1.

**Given in memory (stage 2).** The hub gets a table, `Unwritten`: position to bytes. `show()` puts a copy of each block there that the commit reaches and that is not written yet. A context that misses a block in its own cache looks there first, then in its domain's cache, then on the disk.

- **A block leaves the table after its write has ended**, whoever wrote it: an eviction, the controller of dirty blocks, a point. So a context that does not find a block in the table finds it on the disk.
- **A block that is given back for reuse leaves it too**, at the place where the domains' caches drop it (`log_freed()`). It was never written then. Most blocks near a tree's root go that way: each commit makes them anew.
- **Which blocks**: each commit knows the blocks it made (`born()`). The store keeps these lists for the commits since the shown one, less what the later ones dropped. Only what the cache still has as dirty is copied.
- **The memory** is no more than what is dirty in the writer's cache, and a point empties the table. The bound of section 5 on new blocks bounds it.

A context finds the upper blocks of the trees in memory then. Today it reads them from the disk after each point.

**The superblock of the shown commit** is written over when a point is made of that commit (`flush_head()`): it gets the point's number. A reader of another thread may get a part of each, since until now nobody could open a commit before its point was written. Both are good for a reader, so a context whose copy fails its check word reads it again, for up to half a second. After that it is damage and is reported as such.

## 4. What is kept

**The shown commit is held** as the confirmed one is: `ref()` from `show()` to the next `show()`. The order at a change: the hub names the new one, then the old one is let go. A context announces what it opens and looks again whether it is still named, as today.

**Young blocks need a new rule.** A block that was made after the last point and dropped by commit F is free as soon as no reader has a snapshot between that point and F. The store asks only the readers of its own thread for that (`LiveSnapshots::in_use`). It does not ask the contexts, and that is right today: they open points, and no young block is reached by a point. With shown commits it is wrong: a context would read a block that has been used again. So `begin_release()` takes the exact list of what the contexts announced too. What the hub names is held by the store itself.

**Old blocks wait longer.** What a point reaches and a later commit replaced is freed after two more points. With a point a second that is all that was replaced in two seconds, a block once. Section 5 has a bound.

## 5. When a point is made

By a fiber of the database's own (`Copy::Impl::points()`), not by a COMMIT:

- a second after the last one, if anything was committed since;
- before that, if more than 64 MiB of new blocks have come;
- at a clean stop, and before a database's file is copied or given to another server.

**Little is left to write.** Each `show()` has written what was dirty, so a point writes what came since the last one, and then flushes. Only this holds up the writer's prepare (CC1). *Not needed, as built:* a round of writes of its own before that.

**The rules of confirmed-points-design.md stay.** The point has the head, so its last commits may not be confirmed yet. The next point waits for them, showing does not. After a crash the last point is in doubt as today, and `go_back()` can drop it. It never drops the shown commit, which was confirmed. When the lead is lost it may drop a point that has the shown commit too, and the file then has the point before that. Another one is due then, though no commit comes (`Storage::point_lags()`; missing until 2026-12-31: the file and the log waited for the next commit).

A point of a second has more new blocks than the 88 that a header lists, so it takes two flushes. At one a second that does not matter.

## 6. After a crash

The store opens at its last point, which may be a second older than what was shown and what a COMMIT returned for.

- **Nothing is lost.** What was confirmed is in the logs of a majority. A database that opens at place P gets all after P from its own log or from the other servers. This path is there: a store loses its commits after the last point today as well, and `close()` makes no point if commits are not confirmed.
- **Nobody sees it go back.** The sessions ended with the server. A server that leads takes no statement before it has applied all that is confirmed. One that follows may be behind, as always, and `follower_reads = fresh` asks the leader.
- **The log is kept from the last point on.** `Channel::on_disk` tells the group from where a database needs entries. It has to come from the point, and what is shown from `show()`. Both are one call today, `Sink::shown()`.
- **A start takes longer**, by up to a second's worth of entries that are applied again. A follower's work for them is half of the leader's to about as much ([msqld-copies-design.md](msqld-copies-design.md), 15).

**A group of one server** has a log too, and gets the same.

**A server without a group** has no log. Its points stay as they are, and so do shards of actors: their readers are on the shard's own thread.

## 7. Laws

RL13 to RL17 and CP1 to CP5 stay as they are. New ones:

- **SC1. What is shown is confirmed**, and never older than what was shown before.
- **SC2. A reader finds each block of its snapshot**, as it was committed, whatever the writer frees, writes, evicts or makes a point of meanwhile.
- **SC3. An open finds a point that was flushed.** After a crash at any write the store opens at one of the last two points, whole. What was shown changes nothing about it.
- **SC4. Said is kept by the log.** The group is never told that a place is on the disk before a point that has it was flushed.
- **SC5. The table holds only what is not written**: each entry is of a block that the shown commit or a snapshot in use reaches, and it is empty after a point with no commits since.

How they are checked:

| | |
|---|---|
| SC1, SC3 | the store's model (`model.store.oltp.shown`) with `show()` and a read context at random moments; `oltp_confirmed_test.cpp` on a disk that loses any writes since its last flush |
| SC2 | contexts on other threads that walk whole snapshots and compare them with the model, a small cache for the writer, under TSan too. Mistakes made on purpose, each has to be found: `begin_release()` without the contexts, a commit named before its writes ended, a block taken from the table before its write ended, a superblock that is not read again |
| SC4 | the random test of `[copies]`, with servers that are killed; `msqld.copies` |
| SC5 | a part of `check()` |

## 8. Steps

1. **SC-a. `show()` in the store** (built), blocks written first. SC1, SC2, SC3. Instructions of a commit before and after (`confirmed_bench`).
2. **SC-b. msqld** (built): a COMMIT is shown by `show()`, points once a second, `on_disk` apart from what is shown, on the leader and on followers. SC4. The table of section 1 again, with the slowest COMMITs, and the time of a start after a kill.
3. **SC-c. The table of blocks that are not written.** SC5. The same measurements.

SC-b alone should give what the middle columns of section 1 have. SC-c is worth its code only if it comes near to the right ones. The probe can't tell: there the writes that remain, once a second, cost nothing. So it is decided after SC-b, with a trial.

## 9. Questions

All four were decided as recommended (the user, 2026-12-31).

- **Q1. Is it the default in a group?** *Recommended: yes*, without a switch, once SC-b is measured. In a group the log is what is promised.
- **Q2. A second between points?** *Recommended: yes*, fixed. In the probe a point each second cost no more than none at all, within what runs differ by. Longer only makes a start slower.
- **Q3. SC-c now, or after SC-b?** *Recommended: after*, by the numbers. They came, and it is not built: section 11.
- **Q4. A server alone.** It could get the same by a log of its own, as a group of one server, which works today by `--make-group`. *Recommended: nothing new for it here.*

## 10. SC-a as built

`SWMRParams::shown_apart()`, `IOLTPStore::show()`; laws CF6, CF7 and BC21 of [store-spec.md](store-spec.md). msqld uses it since SC-b.

**Two flushes at once.** `show()` writes the dirty blocks beside a `flush_head()` that does the same. The first version kept them apart, so a COMMIT would have waited for the flush of each point, which is what this step is to end. Without that they hung. The block cache marked blocks as being written, met one that the other call was writing, and waited before it had submitted its own (E-R16). Now it waits only after its own writes have ended. A commit is shown while a point is flushed, and that has a test.

**Mistakes made on purpose**, each found by a test:

| Mistake | Found by |
|---|---|
| young blocks are given back without a look at the contexts | the model, contexts on threads |
| a commit is named before its blocks are written | the model, contexts on threads |
| the shown commit is not held | the model, the random schedules |
| points are shown as before | the model, contexts on threads |
| a superblock that fails its check word is not read again | its own test |
| the cache as it was | its own test, `flush_head()` beside a writer |

**Costs**, `confirmed_bench`, 5000 commits of 5 upserts, a file in memory:

| | instructions a commit |
|---|---|
| no commits confirmed apart (96,208 before) | 96,090 |
| each commit confirmed | 96,688 |
| each commit confirmed and shown | 110,888 |

What showing adds is the writes of the blocks. On the SATA SSD of section 1 such a commit takes 0.69 ms, and 0.34 ms if it is not shown. Several COMMITs that are shown at once share the writes.

## 11. SC-b as built

**The database** (`lib/storage`). `wait_agreed()` waits for the group and nothing else. The first session that waits shows the last commit that is confirmed, with all before it. A follower shows what it applied each 10 ms, and a change of the catalog at once. `make_point()` makes a point of the head and holds up no COMMIT but for its flush. It makes none while the last point has a commit that is not confirmed. `on_disk_place()` is the last confirmed commit that a point has. A point with commits that are not confirmed counts from the moment when they are.

**The copy** (`lib/copies/copy.cpp`) has a third fiber for points: each `Copies::Settings::disk_every`, a second, or when more than 64 MiB of blocks are new. The last thing that a copy does is a point, so a clean stop leaves nothing to the log. CHECKPOINT makes one and waits until it counts.

**The group** is told two places, what is shown and what is on the disk (`Channel::told()`):

- *What is shown* says how far a follower's answers go, and from it comes how far others may show (RL13 to RL17).
- *What is on the disk* says which entries the log has to keep (SC4).

A follower's point may have what it applied and does not show yet. The group hears of such a point with the next show. The other way it would take a row for seen that nobody can read yet, and `follower_reads = fresh` or `WAIT FOR LSN` would return too early.

**A failure to write** still stops the copy. The session whose COMMIT shows gets 40003 with "the transaction is committed, but this server can't write to its database". It was 58030 at first, which elsewhere is told of a transaction that is not there, and whoever tries those again would have written twice. If that session shows an earlier commit and its own is not confirmed yet, it is told that nobody knows ([replica-reads-review.md](replica-reads-review.md)).

**Mistakes made on purpose**, each found by a test:

| Mistake | Found by |
|---|---|
| what is shown is said to be on the disk | 4 tests |
| what is on the disk is told before it is shown | its own test |
| the log is let go up to what is shown | 3 tests |
| what is on the disk is taken for shown | 2 tests |
| a point counts before its commits are confirmed | 3 tests |
| a commit is shown before it is confirmed | 31 tests |
| no point at the end | 2 tests |
| a point that is confirmed as the lead is lost does not count | its own test, added for it |
| 64 MiB of new blocks bring no point | its own test, added for it |

**Measured** as in section 1, on the same SSD: the msqld before SC-b and this one in turn, medians of three or four runs of 4 s. Runs in which other programs wrote more than 10 MB/s to the disk are left out.

| | Clients | commits/s before | now | | COMMIT, median, before | now | 99% before | now |
|---|---|---|---|---|---|---|---|---|
| INSERT | 1 | 162 | 311 | x1.9 | 6.0 ms | 3.2 ms | 9.7 ms | 6.4 ms |
| | 8 | 835 | 1000 | x1.2 | 9.6 ms | 7.8 ms | 17.6 ms | 14.9 ms |
| | 32 | 1970 | 3075 | x1.6 | 14.6 ms | 9.5 ms | 35.0 ms | 19.4 ms |
| UPDATE | 1 | 168 | 279 | x1.7 | 5.9 ms | 3.5 ms | 9.0 ms | 5.4 ms |
| | 8 | 957 | 1031 | x1.1 | 7.4 ms | 7.8 ms | 13.2 ms | 15.7 ms |
| | 32 | 1689 | 2970 | x1.8 | 18.7 ms | 10.3 ms | 38.6 ms | 20.4 ms |

- **The slowest COMMIT** of a run is as slow as before: 15 to 114 ms now, 16 to 164 ms before. A point a second is not to be seen there.
- **A start after `kill -9`** in the middle of UPDATEs from 8 clients: 1.2 s until all that is confirmed is read there, 1.3 s before, medians of nine. The second of entries that is applied again is not to be seen in it.
- **With 32 clients it is more than the probe of section 1 had**, 2312 and 2048. There each COMMIT still wrote a point's header, and one point waited for the last.

**What is left for SC-c**: with the databases in memory, which is the bound, section 1 has 304, 1321 and 4019 INSERTs and 308, 1361 and 3462 UPDATEs. So the writes that remain cost nothing for one client and at most a quarter to a third of the commits with 8 and 32. **Decided (the user, 2026-12-31): it is not built.** It would be a table that all threads read, for x1.2 to x1.3 at best, on a disk of this kind and with many clients.

**What the tests found that is older than this step**

- *A group could stand still for good after DROP DATABASE*, if all its servers were killed one after another while they wrote their states' files: [msqld-copies-design.md](msqld-copies-design.md), 16. Fixed.
- *A server that refused to start in a group ended with an assertion* and not with its exit code: the databases were let go on the wrong thread. Fixed.
