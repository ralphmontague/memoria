# The log's list

Status: 2026-12-28, built (RP1 of [replication-design.md](replication-design.md), section 4, which says why the log is a list and why it is in a store of its own). The form of the list is the user's; this document says how it is built.

`EntryLog` is a container of an OLTP store: a sequence of entries with consecutive indexes. It grows at the end, loses entries at both ends, and is read forward from any index. It is not a tree. Its blocks are a list, and each names the one before it.

## 1. Blocks

A block is a block of the store: the common header, its seal, 4 KiB to 1 MiB, a power of two. After the header:

| Field | |
|---|---|
| `ctr_id` | the container |
| `number` | the block's number in the list, one more than the block before |
| `previous` | the position and the seal of the block before |
| `first`, `entries` | the index of the first entry that begins here, and how many begin here |
| `first_head`, `used` | where that entry begins, and where the data end |
| `open_from` | the first piece of the oldest transaction that is open after this block; none: the index after the block's last entry |
| `begin`, `begin_number`, `begin_term` | the first entry of the log, its block, and the term of the entry before it |
| `rows` | every 32nd block: `previous` and `first` of the 32 blocks before it |

**The last three before `rows` count in the newest block only.** An older block has them as they were when it was written.

**An entry** is a head of 32 bytes and its data, padded to 8. The head has the index, the term, the transaction's number, the kind, the flags and the length. It is never split. The data may go on in the blocks after it.

The container's root is the newest block. It is one of the hot roots of the superblock ([hot-roots.md](hot-roots.md)) as soon as it changes often, so a batch writes no directory.

## 2. Changes

A committed block never changes. `N` is the newest block.

- **`append`**. If the whole batch fits into `N`, and `N` is this snapshot's own or of 4 KiB, it goes there; a committed `N` is replaced by a copy. Otherwise new blocks follow, each as large as what is left needs, at most 1 MiB.
- **`drop_before(i)`** sets `begin`. The blocks before the entry's block are freed by the table, unread. If `N` is committed and larger than 4 KiB, an empty block of 4 KiB takes the new `begin` instead of a copy of `N`.
- **`drop_from(i)`** writes a copy of the block of entry `i` without `i` and what follows, and it becomes the newest. The draft said that an older block could be named as it is. It can't: its `begin` is old, and would bring freed blocks back. If entry `i` is the first of its block and that block is damaged, the block before is copied instead, so a log can be cut right before the damage.
- **`restart(i, term)`** frees everything. The log is empty and goes on with entry `i`. A follower that got a state does this.

**A block is sealed when the next one begins.** Its reference has the seal at once, and sealing the snapshot needs no walk along the list. A tree is sealed at the commit, from its leaves to its root; a list of 50,000 new blocks would be as many calls deep, and would read again what the cache has written.

## 3. The table

In memory: for each block that counts its position, seal and first entry, 32 bytes. `EntryLog` gives it (`table()`) and takes it from a snapshot before (`use_table()`). Without one the container makes it at its first use, by the `rows`: 31 blocks and one of each 32 are read.

- It is a value. A copy shares the rows, in chunks of 1024, and copies the pointers to them.
- A row that is in a chunk never changes. The newest block's row is not in a chunk, since the block may still be replaced.
- So a reader in another thread may use a copy while the writer goes on. Its owner publishes the snapshot and the table together.

A table belongs to the root it was made for. Another one is refused.

## 4. Transactions in pieces

An entry has a transaction's number, or 0. Flags: `MORE` (a piece, others follow) and `CANCEL` (the pieces so far don't count). The first entry with a number and `MORE` opens the transaction, one without `MORE` closes it. The log knows no more of transactions than that:

- `open_transactions()` gives their numbers and first pieces. A new leader cancels them.
- `drop_before(i)` past the first piece of an open transaction is refused.
- After an open the list is found by reading from `open_from`.

## 5. In the store

The store's walks go to a node's children. A list block has none for them. A block says what comes before it (`IBlockOperations::list_previous(newest, block)`), and the walks that must see every block follow it in a loop: the check's counts, the copy of a store, the datascope's blocks. The loop ends at `begin_number`.

- **Freeing** is the container's work, by the table. `drop()` frees all.
- **Sealing**: `ICowStore::seal_finished(id)` seals a block of the snapshot that changes no more. The consistency point lists it with the others ([oltp-single-flush-design.md](oltp-single-flush-design.md)).
- **`copy_to()` with compaction** appends the entries to a new list in the target.
- Only OLTP stores have the container. In a store that counts references an old snapshot would need the blocks that a new one frees; there `create` is refused.

## 6. Damage

A block is read through a reference with its seal, from the table or the block after it. A block that is damaged, lost or another one is `CORRUPT_DATA`, and so is one whose number or first index does not follow from its neighbour. With a table in memory the entries before the damage and after it stay readable. An open has no table and reads the 31 newest blocks and one of each 32 to make it: if the damaged block is one of these, the log can't be read at all, and its replica takes the log from another one. The end of the log is what the superblock says, never the first bad entry (RL5).

## 7. Laws

- **LL1. As a sequence.** After any changes the log has the entries that the same changes leave in a plain sequence, also after an open.
- **LL2. Snapshots stay.** A snapshot reads the same entries whatever later ones do.
- **LL3. No leak, no loss.** The blocks of the list are those from `begin_number` to the newest, and the store has no others allocated for it.
- **LL4. All or nothing.** After a crash at any write the log is that of the last commit that was confirmed, or of the one that was being written.
- **LL5. Damage shows.** With one bit of a block changed, a read of its entries is an error.
- **LL6. The table is the list.** A table that went through the changes equals the one made by an open.
- **LL7. Costs.** A batch that fits into a block writes one block of the list. `drop_before` reads no block that it frees.

LL1, LL2, LL3 and LL6 are checked by random changes against a model; LL4 with a crash at each write, in both modes of a point; LL5 with each block damaged.

## 8. Measured

`benchmarks/log_bench`, 2026-12-28, one flush a point, Samsung 990 PRO, ext4. Batches of entries of 100 bytes, every batch a point, the last 256 batches kept; one run of 3 seconds each. `ring` is a plain ring of blocks, `tree` is a heap table's container in the same kind of store.

| Writers | Entries a batch | p50 ms: ring, list, tree | KiB a batch: ring, list, tree | Instructions a batch: ring, list, tree |
|---|---|---|---|---|
| 1 | 1 | 1.07, 1.09, 1.13 | 4, 12, 20 | 2,600, 33,400, 106,700 |
| 1 | 40 | 1.06, 1.11, 1.18 | 8, 16, 33 | 46,400, 71,200, 262,000 |
| 1 | 655 | 1.03, 1.11, 1.39 | 100, 97, 123 | 737,600, 670,400, 1,648,400 |
| 24 | 1 | 1.02, 1.09, 1.20 | 4, 12, 20 | 2,600, 33,400, 106,600 |
| 24 | 40 | 0.97, 1.02, 1.33 | 8, 16, 33 | 46,300, 71,100, 261,500 |
| 24 | 655 | 1.43, 1.40, 1.87 | 100, 97, 123 | 737,600, 670,300, 1,646,600 |

The ring has two checksums for each entry, the list one seal for a block, so with large batches the list takes fewer instructions.

One transaction in pieces, a commit for each megabyte and one point at the end; then an open with nothing in the cache:

| Transaction | Written | On the disk | Blocks | Table made | Read | Dropped |
|---|---|---|---|---|---|---|
| 200 MB by 64 KiB | 104 ms | 201 MB | 401 | 8 ms | 99 ms | 5 ms |
| 1 GiB by 64 KiB | 509 ms | 1028 MB | 2,049 | 25 ms | 504 ms | 6 ms |
| 1 GiB by 1000 bytes | 522 ms | 1061 MB | 3,077 | 18 ms | 577 ms | 6 ms |

A tree took 3.7 s to drop 200 MB with a cold cache.

**Not measured**: the opening of 1 GiB in blocks of 4 KiB. By count it is some 8,200 reads one after another, about 0.6 s.

## 9. Steps

- **LL-a, built.** The container, its table, the walks, tests of the laws (`tests/unit/oltp_entry_log_test.cpp`).
- **LL-b, built.** The datascope: the relation `log_entries`.
- **LL-c, built.** `log_bench` with the list as a third form; a transaction of 200 MB; opening a log of 1 GiB.
