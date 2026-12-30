# Adversarial testing of commits that are confirmed later

Status: done 2026-12-30. Of [confirmed-points-design.md](confirmed-points-design.md) (RP5), and of what it stands on in the OLTP store. As [replication-review.md](replication-review.md): what breaks is fixed with a test, what held is logged.

Nothing that runs uses the mode yet: msqld's copies (RP6) will be the first. The three defects below are older than it and are of ordinary OLTP stores.

## Broken and fixed

- **A commit could be damaged when another one was made durable beside it.** Since 2026-12-17, in msqld too. `flush_head()` makes the last commit durable while a transaction is open, and the same flush writes the blocks that the open transaction holds. The cache took them for clean. The transaction changed them further, they were evicted as clean, and the changes were gone. It takes a cache smaller than what the transaction works on: about one random schedule in 25 with 64 or 256 KB, none with 64 MB. msqld calls `flush_head()` in its group commit, so a large transaction beside the commits of others could be hit. What a writer holds stays dirty now, for less than 0.1 % of a commit's instructions. The law is BC20 of [store-spec.md](store-spec.md), the history E-R15 there.
- **An open could throw away a whole commit because of one failed read.** The open reads the blocks that the last point lists, and took a read error for a wrong block. It went back to the point before and wrote that down, so the commit was lost even if the disk could read the block a moment later. The open fails now with the disk's error and changes nothing. An owner whose block never comes back says `rollback_last_consistency_point()`. Test: `new blocks: a block of the last point can't be read at the open`.
- **A copy of a store could not be opened** if the copied commit had been made in two phases and no point followed it. The mark of the prepare went with the copy, whose open then asked for a decision that had been made. Test: `new blocks: a copy of a point that was prepared in two phases`.

## Held

No law of RP5 itself, CP1 to CP5, was broken.

- **Random schedules of everything the store has**, over a model of its contents: commits of all kinds, prepares, two-phase commits, confirmations of any waiting commit, returns, refused returns under readers, `flush_head()` under open writers, copies, trims, closes and opens, growth, full stores; caches of 64 KB, 256 KB and 64 MB.
- **The power goes** at a random operation, any of the writes since the last flush are lost, and the store is opened and goes on, eight times in a row and more.
- **The disk fails** now and then, at any read, write or flush, and the store goes on or is opened again.
- **All at once**: a writer, confirmations, returns, `flush_head()` and three readers as fibers over a disk that lets the others run at each operation.
- **Read contexts in four threads**, opened and let go again and again beside returns, with and without a cache of the domain. The store is closed and opened many times in between, a third of the time without the mode first; up to 1,500 commits wait. Each reader saw confirmed commits only, whole, never an older one after a newer one.
- **Under ASan and UBSan** nothing was reported. After the corrections: the same trials and the store's own tests. Before them: the store's models, replication, actors, and msqld's tests of `changes_of`, the clock of `now()`, actors, concurrency, crashes, the cluster, stress and incremental views. The longest random runs, three parts of the models among them, were cut at two to four minutes.

## Known, and left

- A power cut was not made on a real disk.
- The mode over a `SharedDevice` was not tried together; each has its own tests.
- TSan was not run on the read contexts.
