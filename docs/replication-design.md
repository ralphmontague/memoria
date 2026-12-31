# Copies on other servers

**Status:** draft 2026-12-28. RP1 to RP6 are built (section 13), the rest is not. What the user decided is marked **(user)**. The rest is proposed; the questions are in section 12.

A shard of topics and actors, and msqld's databases, are kept on several servers. If one is lost, the others go on with everything that was confirmed. Topics and msqld get this together **(user, 2026-12-27)**. It takes the place of what [queues-design.md](queues-design.md), section 10, says about copies, and answers Q7 of [actors-design.md](actors-design.md).

## 1. In short

- **The protocol is Raft**, with a core of its own that does no I/O.
- **The log is a list of blocks in an OLTP store of its own**, one flush for a batch. It is never in the store whose state it leads to.
- **A shard's log holds what came in.** Each server does the work itself.
- **msqld's log holds the rows that a transaction changed.** Only the leader runs SQL.
- **msqld's leader runs ahead of the confirmation**, so a store must be able to go back to its last confirmed commit.

Servers fail by stopping, by losing the network or by a damaged disk. Servers that lie are out of scope.

## 2. The protocol

**A group** has 3 or 5 servers, a leader among them, and one log. An entry has an index and a term. It is **confirmed** when a majority has it on disk.

| A group | Its log | What it is |
|---|---|---|
| a shard | its own | topics' partitions, queues, actors |
| the data directory of a msqld (`--data DIR`) | one for all its databases (user, 2026-12-29; section 6) | the databases and the system database |

A server with 24 shards is in 24 groups. Heartbeats to one server go in one message for all groups, and the logs share their flushes ([shared-device-design.md](shared-device-design.md)).

**Why Raft.** Other protocols were looked at:

- *Kafka's ISR* needs no flush for a batch. A small consensus group remembers which copies have everything, and only these may lead. Records are lost if all of them lose power at once.
- *Viewstamped Replication* can work without a disk as well, with the same loss. A group of one server has nobody to recover from.
- *Protocols without a leader* gain in groups spread over regions, and are much harder.

**Taken over from others:**

- **Pre-vote**: a server that comes back asks whether it could win before it raises the term, so it does not depose a working leader.
- **Recovery of a damaged log**, from "Protocol-Aware Recovery for Consensus-Based Storage" (FAST 2018): the vote of a server whose log is damaged does not count for a majority until it has the entries from the others.
- **The table of clients** of Viewstamped Replication (section 8).

**The core is a function.** In: a message, a tick, the end of a write. Out: messages to send, entries to write, entries that are confirmed. It has no clock, no threads and no I/O. A whole group then runs in one process with a time and a network of the test, and a failure is repeated from its seed.

**A group of one** is the same code. Its entry is confirmed when its own disk has it. A single machine and a cluster then run the same way.

**Changing the members** goes one server at a time. A new leader changes nothing before an entry of its own term is confirmed; without that rule two majorities could exist side by side. A new server takes a state first (section 7), follows without a vote, and votes when it has caught up.

## 3. What is in an entry

Copying blocks is out, because of the amount of data **(user)**: one row makes a commit write several blocks. Two methods are used:

| | Shard | msqld |
|---|---|---|
| The entry | what came in | what was changed, or a command that changes it |
| Who does the work | each server | the leader |
| The order | confirm, then do | do, then confirm |
| Needs | the same outcome everywhere | a way back (section 6) |

The log does not look into an entry. It has a kind, and whoever applies it knows the kinds.

### A shard

An entry is a message to an actor, a record of a topic, a move of a cursor, a removal from a queue. The actor's message `add(5)` is a few bytes, whatever the step makes of it. This works because a step is a function of the state and the entry (S1 of [reeve-design.md](reeve-design.md)).

**The leader decides what a server could decide differently**, and the decision is in the entry:

- the time. It is never less than that of the entry before, also under a new leader;
- which record a draw by chance gave, which record was marked and until when;
- up to which number a topic is cut by its limits;
- that a reader's time is over and its partition goes to another, with the new epoch.

A `do` runs on the leader only, and its result comes back as an event. If the leader is lost in the middle, `retry` and `once` say what happens, as after a crash today.

**What may differ**: the blocks, the moments when points and images are written, when a collector runs. So copies are compared by their contents.

**Floating numbers are a danger.** Memoria is built with `-march=native` (`MEMORIA_NATIVE_ARCH`). On another CPU the compiler may join a multiplication and an addition into one operation with one rounding, and the last bit differs. See Q5.

### msqld

An entry is one transaction that committed: the database, and its changes in their order. A change is a **delta** or a **command** **(user, 2026-12-28)**. A delta is a row: the table, the RID and the new row, or that it is gone. A command says what to do with the data that are there. It is far below SQL, and it gives the same on each server. The statement's text would not do: `random()`, `now()` and the order of rows without ORDER BY differ from server to server, and triggers and checks would run again.

- **The source** is a recorder in the storage, under every operation that writes to the store. `ChangeListener`, by which incremental views are kept, is told of rows only, and not of those that DDL writes anew.
- **Indexes are not sent.** Each server derives them from the rows.
- **Sequences** are sent as their new values.
- **Temporary tables** stay with their session.
- **DDL** is documents of the catalog and commands, below. What each statement writes is in [replication-ddl-design.md](replication-ddl-design.md).
- **Messages to actors** need nothing of their own. They are in an outbox of the main database, written by the same commit (RA4), so they are copied with it.

A transaction that changes a million rows is written in pieces as it runs, and they become valid with the last one (section 4).

**Commands** (the list is a proposal):

| Command | What it has |
|---|---|
| put or remove an object of the catalog | its number and its document, as the store keeps it |
| make or drop a container | its number |
| empty a table | the table |
| fill an index | the index; the rows are the table's |
| write a table anew | the old and the new container, for each new column the old one it is or an expression, the columns of values that they need |
| change or remove many rows | the table, ranges of RIDs or keys, the expressions of the new values, the columns of values that they need |
| make or drop a database | its number, its name, the template and the template's last entry |

DDL and rows are in one sequence, so a row always comes to a table of its own form.

**Why a command gives the same everywhere.** Three rules, checked when the leader makes one:

1. It names everything by number: tables, containers, columns, functions. It looks up no name, and reads no setting of a session.
2. It reads the state before it and its own arguments. What the leader found by chance or by the clock is an argument: the time, a random number, a new RID, a sequence's value.
3. Its expressions are L3 trees of built-in functions that are immutable (`immutable_expr()` knows them). Floating numbers wait for Q5.

**What is not deterministic is computed once, on the leader (user, 2026-12-28).** The leader takes such parts out of an expression and puts their values in their place. The command that is sent has none of them left:

| The part | What takes its place |
|---|---|
| has one value for the statement: `now()`, `current_user`, a setting | a constant |
| depends on a setting and on the row: a `timestamptz` as text | the same function with the setting's value as an argument, if there is such a one; else as the next |
| has a value for each row: `random()`, `gen_random_uuid()`, `clock_timestamp()`, `nextval()`, a function of a user | a column of values, one for each row that needed it, in the order of the rows |

- The values are noted down as the leader's own run computes them. So a part in a branch of CASE that was not taken has none, nothing is computed twice, and what a user's function writes is a change of its own in the transaction.
- A function of a user is a column of values also when it says IMMUTABLE. That is what its author says, and nobody checks it.
- Conditions are not sent. The leader has found the rows, and the command has their ranges. So `WHERE random() < 0.1` needs nothing.
- `UPDATE t SET k = random()` then sends 8 bytes a row and not the row. *Later, if it is worth it:* `random()` and UUIDs from a seed and the row's number, and `nextval()` from its first value. Then nothing is sent for a row.

**The leader chooses**, for each statement and table. A few changed rows go as deltas. Many go as a command, unless its columns of values are as large as the rows; then they are deltas in pieces. A command is never needed for a result to be right, so the kinds can be built one after another. A row trigger that changes rows makes them deltas.

**Checks, triggers and constraints run on the leader only.** A command can't fail for a reason of SQL on another server.

**A command says what came out**: the number of rows and a checksum of them. A server that got something else stops, says so, and takes a state from the leader. Without this a difference would stay unseen until that server leads.

**A long command** holds up what comes after it in its database on a follower, and a new leader has to end it before it serves that database. What is measured in RP6 says from which size on deltas are better.

## 4. The log

### Where it is

**Not in the store whose state it leads to.** A store goes back to an earlier commit (section 6), and the log would go back with it:

1. The leader A and the server B have written entry X. That is a majority, so X is confirmed. A has not learned it yet and is deposed.
2. A's store goes back to the last commit that A knows to be confirmed. With the log inside, A forgets X.
3. B is lost. A and C elect a leader, and neither has X.

The term and the vote are kept with the log for the same reason.

**In an OLTP store of its own (user).** The first draft had a ring of a fixed size. Transactions have no bound, so neither has the log. A store grows, finds free space, keeps what a reader still needs, and has its tools and tests.

The price was a reason against it, and it is mostly the second flush of a commit. With one flush ([oltp-single-flush-design.md](oltp-single-flush-design.md)) a batch takes nearly as long as in a plain ring of blocks. p50 in ms, batches of entries of 100 bytes, `benchmarks/log_bench`; the store keeps the log in a heap table's container, and its one flush is a trial of the price, without the check at an open:

| Writers | Entries a batch | Store, two flushes | Store, one flush | Plain ring |
|---|---|---|---|---|
| 1 | 1 | 2.93 | 1.14 | 1.10 |
| 1 | 40 | 2.96 | 1.20 | 1.10 |
| 1 | 655 | 3.05 | 1.46 | 1.08 |
| 24 | 1 | 2.91 | 1.21 | 1.05 |
| 24 | 40 | 3.08 | 1.38 | 0.98 |
| 24 | 655 | 3.73 | 2.34 | 1.52 |

What is left is the container. A batch of one entry writes 20 KiB, against 4 in the ring. And cutting 200 MB off the beginning took 3.7 s with a cold cache, since every leaf is read to look for children.

**The place.** A shard has two parts of the shards' file, one for the store and one for the log. msqld's log is a file in the data directory at first.

### The form

**A list of blocks instead of a tree (user).** Each block has the position and the seal of the block before it. The superblock names the newest block, and the newest block says which entry is the first that still counts **(user)**. So the superblock's format stays, and a store can have any number of lists.

```
 superblock:                                          newest block --+
                                                                     v
   (freed)  <--  [ ... ] <-- [ ... ] <-- [ ... ] <-- [ ... ] <-- [ ... ]
                      ^                                              |
                      +---------------- first entry -----------------+
```

A written block never changes, and no operation has a path to copy:

- **Adding** writes new blocks and the superblock. If the newest block is of 4 KiB and has room, its copy with the new entries takes its place: the same one block to write, and small batches lie densely.
- **Freeing the beginning** changes the first entry in the newest block. A batch writes that block anyway; without a batch its copy is written, one block. The blocks freed are not read, they go to the eviction queue.
- **Cutting the end**, when a follower's entries differ from the leader's, writes a copy of an older block without the entries that go, and names it as the newest. The block as it is would not do: it has the first entry of its time. No confirmed entry is ever among those cut.

A batch of one entry writes 12 KiB: the list's block, the snapshot's superblock and the header. In time the list is within 0.1 ms of a plain ring (measured, [log-list-design.md](log-list-design.md), section 8).

**A block's size follows the batch**, from 4 KiB to 1 MiB. A transaction of 200 MB is some 200 blocks, and as many entries in the eviction queue when it goes.

**Freed blocks are used again** by later batches. A log of a steady length goes round in the same space, as a ring does, and grows when it has to.

### Reading from old to new

The links lead from new to old. Applying entries after a crash and sending them to a follower go the other way, and Raft asks for an entry by its index. Links forward are no way out: after the end is cut, a block that stays would point to one that is gone, and correcting it would copy the whole list.

So the writer has **a table in memory**: for each block its position and its first entry. It is searched by index, and it gives the positions of freed blocks without reading them.

The table is made at an open by a walk along the links. One block after another, 1 GiB in blocks of 4 KiB would take some 18 s at 70 us a read. So every 32nd block also lists the 32 before it, and the walk reads these only: about 0.6 s by the same count. In the blocks of large batches 1 GiB takes 25 ms (measured). The lists are never corrected, since all they name is older.

Readers in other fibers take the table with their snapshot. The eviction queue holds the blocks that they still read.

### An entry

**Its head** has the index, the term, the kind and the length. The blocks have seals, so an entry needs no checksums of its own. An entry may go on in the next block.

**A large transaction is written as it runs**, in pieces with the transaction's number. The last piece makes it valid, and only this one waits for a flush. Another entry cancels a transaction that was rolled back; a new leader cancels those that its predecessor left open. The numbers are needed because one log serves several databases, each with its own writer. A follower may do the pieces as they come, in a write transaction that it commits with the last one.

The beginning of the log is not freed past the first piece of an open transaction.

### Damage and the end

A batch is written after the flush of the one before it. So:

- a bad block that is not of the last batch was on disk once. It is damage;
- a bad block of the last batch may be a write that never ended, or damage. This can't be told (the paper above proves it). The store opens at the batch before and says so. In a group this counts as damage and the others are asked. After a power failure of the whole group that is all of them ([raft-core-design.md](raft-core-design.md), section 5). In a group of one it is the end, since nobody can be asked.

### What it needs in the store

- **Walks that know the list.** The store frees, checks and copies a tree by going to a node's children, a call within a call. A list would be as many calls deep as it has blocks. And the first block's link leads to a block that is freed, so every walk has to stop at the first entry.
- **A relation in the datascope**, or the log can't be read by SQL.

**Its price.** A topic's record is written twice, in the log and later in its partition. This answers Q9 of queues-design.md: partitions keep their own containers.

## 5. A shard

1. The leader gathers what came in, gives it its time and its decisions, and writes a batch. At the same time it sends the batch to the others.
2. A majority has it on disk: it is confirmed.
3. Each server applies it, in order, in a commit without a point. The commit holds the index of the last entry applied.
4. The leader answers.

**Points become rare.** Without a log each answer waits for a commit of the store. Here it waits for the log's one flush and for the fastest other servers, and a point is made now and then in the background. After a crash the store opens at its last point, and the log gives the rest.

A shard's store never holds anything unconfirmed, so it never goes back.

## 6. msqld

**The leader runs ahead.** A transaction is run and committed in the store, and then its entry is written and sent. The next transaction begins on top of it without waiting, as today it begins before the flush. If the leader is deposed, its store may have commits that nobody confirmed.

### Nobody sees them

Today a commit is seen by other sessions once it is durable (`durable_view`). It will be seen once it is confirmed. The COMMIT returns then, too.

`flush_head()` publishes a point to the readers of other threads as it writes it. In a store whose commits are confirmed apart the two are separated: the point is written, and published after its confirmation. This and the rest of the store's part is built: [confirmed-points-design.md](confirmed-points-design.md).

### Points

A store keeps its last two points, and blocks that either of them reaches are not reused (CL2, [msqld-cluster-design.md](msqld-cluster-design.md)). One rule makes this enough:

**A new point is made only when everything in the last one is confirmed.** Then the point before the last is always confirmed, and a crash leaves something to return to.

- The writer does not wait. Commits gather in memory until the next point.
- The entries of a point's commits are in the leader's own log before the point is written.
- Readers of other threads see points only, so msqld's points stay as frequent as now: one for each round of flush and confirmation.
- A commit that changes the catalog is a point at once today. It has to wait until the last point is confirmed, and its catalog is published after its own confirmation.

*Not taken: a point on an older commit than the head.* A block that was made after the last point and is replaced already is reused without waiting for the next point (O7, [oltp-store-design.md](oltp-store-design.md)). The rule looks at readers only, because no point can fall between the two moments. A point on an older commit would.

### Going back

A deposed leader puts its store back to the last confirmed commit, R, while it runs:

1. The open write transaction is rolled back.
2. If the last point is later than R, its header slot is made invalid, durably. The point before it is R or older.
3. R becomes the head. What came after it leaves the history.
4. What one writer hands to the next is not taken from a dropped commit: the roots of containers, the list of new blocks. New commits get higher numbers than the dropped ones had.

R's blocks are all there, since the store holds every commit that waits. The queue of blocks to be freed and the pool are in R's superblock and come back with it.

**Sessions stay.** They saw confirmed commits only. A transaction that was writing gets an error. A COMMIT that waited gets an error that says its outcome is not known: the new leader may have the entry and confirm it.

The log is not touched. Its last entries stay until the new leader confirms or replaces them, and the server applies them as any follower does.

**After a crash** a server does not know which of its entries are confirmed until it hears from a leader. It opens the store at the last point and serves nobody until then. If the point has something that was not confirmed, the store goes back to the point before.

### A follower

It applies confirmed entries only, so it makes points when it likes and never goes back. A session on it can't write.

### Many databases in one group

*Decided (user, 2026-12-29): one group for all databases of a msqld, with the three rules below.*

Databases have no transactions in common, and the group gives them none. It gives an order of the entries. Each database is a store with its own writer and its own snapshots, and an entry says which database it is of. Confirming and going back are done in each store by itself. The one tie is the one there is today: a transaction that writes its database and roles or rights is an entry of two databases, that one and the system database.

What they share is work: the order in which entries are confirmed, the leader, the disk and the network of the log, and its beginning, which is not freed past the last point of the database that is furthest behind. Three rules keep one database from holding up the others:

1. **Entries of different databases are applied side by side.** Only those of one database have an order. An entry of two databases waits for its turn in both. Making a database from a template waits for the template's last entry.
2. **A state is that of one database.** Where a database differs from the leader's, or can't be read, that database stops on that server, says so, and is taken from the leader. The others go on.
3. **A large transaction goes in pieces of a bounded size**, and commits of other databases go between them.

For the first two each store keeps the index of the last entry applied in it. An entry is applied where that index is lower, so a server can stop between the two stores of one entry, and a database that was taken from the leader may be ahead of the others.

*Not taken: a group for each database.* Databases could then have leaders on different servers, and losing one would not stop the writes of all. A transaction that writes roles or rights as well would need an agreement between two groups. Entries are marked with their database, so a group can be divided later, but that is a step of its own.

## 7. A state for another server

A server that is new, or too far behind, gets a copy of the store. `copy_to()` writes one while the writer goes on. The copy has the index and the term of the last entry applied, the members and the table of clients. The log gives the rest. In msqld it is a copy of each database, or of the one that is wrong (section 6).

This is the one place where blocks are sent. The copy's points have to be confirmed ones.

## 8. Requests that come twice

A client that got no answer asks again, perhaps another server, and Raft would take the request as a new one.

- **Shards**: a sender has a number, and its requests are numbered. The last number and its answer are a part of the state, so all servers know them. The links between shards have this already.
- **msqld**: PostgreSQL's protocol has no such numbers. After "outcome not known" the client has to look, as with PostgreSQL when a connection breaks in a COMMIT.

## 9. Reading

At first only the leader answers. Before it does, it makes sure that it still is the leader, by a round of heartbeats that serves all reads waiting at that moment.

Later, each a step of its own:

- a lease, so that the leader reads without the round. It needs clocks that run at about the same speed (built: [replica-reads-design.md](replica-reads-design.md), which also says why LeaseGuard was not taken);
- reading from followers, with a state that may be old, for those who ask for it.

## 10. What the stores need

1. Publishing a point apart from writing it.
2. Going back to a commit, with two things to be looked at:
   - **Numbers of commits** would be given twice, and the read contexts clean their caches by them. *Proposed:* go on from a higher number.
   - **The file** may have grown in a dropped commit, and R's superblock has the old size.
3. A test of the return to the point before the last when the last was made by `flush_head()`. The one for points made by commits exists (`tests/unit/swmr_rollback_cp_test.cpp`).
4. The index of the last entry applied, in the state.

## 11. Laws

- **RL1. Confirmed stays.** A confirmed entry is in the log of every later leader, as long as a majority of the group has its disks.
- **RL2. One order.** Two servers that applied the entry with the same index applied the same entry.
- **RL3. One state.** After the same entry the contents of two servers are equal.
- **RL4. Promises are durable.** A server answers with a term, a vote or "I have it" only when that is on its disk.
- **RL5. Damage is not the end.** A server never takes a damaged entry for the end of its log in a group with others.
- **RL6. Nobody sees what is not confirmed**: no session, no actor, no receiver of a message.
- **RL7. Going back does not show** to a reader: its snapshot stays the same and stays readable.
- **RL8. One of the last two points is confirmed**, at any moment, with a crash at any write.
- **RL9. Once.** A numbered request has its effect once, however often it is sent and to whomever.
- **RL10. A group of one** gives the same contents as a store without a log.
- **RL11. A command is its deltas.** The same transaction sent as commands and sent as deltas leaves the same contents.
- **RL12. Databases do not wait for each other** on a follower: with one that is stopped, or in a long command, entries of the others are applied.

RL1, RL2, RL4 and RL9 are checked by random schedules over the core with a simulated network and disk; RL5 and RL8 with a crash or damage at each write; RL3 by comparing contents while a cluster runs; RL11 by running msqld's SQL tests with a follower for each way; RL12 by stopping one database while others are written.

## 12. Questions

- **Q1. Where is the log's first entry named?** In the newest block (user, 2026-12-28).
- **Q2. A flush before "I have it"?** *Recommended: yes.* Without it a loss of power in the whole group loses confirmed data. A shard could later be made without it by its owner's choice.
- **Q3. One group for msqld's whole directory**, or one for each database? One, with the rules of section 6 (user, 2026-12-29). A transaction that writes a database and the system database is then one entry, and a client finds all databases at one leader. The price is one log and one leader for all.
- **Q4. How does DDL travel?** As deltas and commands, mixed (user, 2026-12-28; section 3). What each statement writes, and which commands it is: [replication-ddl-design.md](replication-ddl-design.md) (draft).
- **Q5. Floating numbers on different CPUs?** *Recommended: build what a step runs with `-ffp-contract=off`*, measure what that costs, and require the same version of Memoria in a group. Whether the functions of the mathematical library differ is to be checked.
- **Q6. How does a group take a new version of Memoria?** Servers are replaced one by one, so two versions run side by side for a time, and a step must give the same in both. Not thought through.
- **Q7. How long may the log become** for a follower that is behind? *Recommended: a setting.* Past it the follower gets a state. An open transaction is no reason to stop: the log grows.
- **Q8. Where are the term and the vote?** They change rarely. *Recommended: in a small container of the log's store.*

## 13. Steps

1. **RP1. The log**: a commit with one flush (built: F1 and F2 of [oltp-single-flush-design.md](oltp-single-flush-design.md)), then the list (built: [log-list-design.md](log-list-design.md)): adding, both ends, the table, opening, damage. RL4 and RL5 with crashes and damage at each write.
2. **RP2. The core** (built: [raft-core-design.md](raft-core-design.md)): elections with pre-vote, confirming, changing members, in a simulation. RL1, RL2. With it the core's log on the disk (section 7 there).
3. **RP3. Shards on a group of one** (begun: [shard-log-design.md](shard-log-design.md)): the log before the store, rare points. RL10. This step pays by itself if answers get faster.
4. **RP4. Shards on several servers** (built, without QUIC: [shard-copies-design.md](shard-copies-design.md)), over HRPC: batches, states for others, the table of clients. RL3, RL6, RL9.
5. **RP5. The stores** (built: [confirmed-points-design.md](confirmed-points-design.md)): publishing apart, going back. RL7, RL8.
6. **RP6. msqld** (built, over TCP and without actors: [replication-ddl-design.md](replication-ddl-design.md), [msqld-copies-design.md](msqld-copies-design.md)): deltas from the storage's recorder, the documents of the catalog, the leader ahead of the confirmation, followers that apply databases side by side; then the commands, one kind after another. RL11, RL12.
7. **RP7. Reading** by leases and from followers, built: [replica-reads-design.md](replica-reads-design.md), and commits that are shown before they are on the disk, [shown-commits-design.md](shown-commits-design.md).

**To measure.** In RP3: answers a second and their p99 from 1 and 24 shards with 64 and 512 clients, against today's (`benchmarks/actors_bench`), with points being written beside the log. In RP4: the same with 3 servers; the time without a leader after one is lost. In RP6: a COMMIT of one row and of 10,000 with 3 servers; the bytes of an entry against the bytes of the rows; a COMMIT in one database while another writes a transaction of a million rows, for the size of a piece.
