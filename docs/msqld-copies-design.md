# msqld on several servers

Status: 2026-12-30, draft; MC-a built (section 11). Steps RD-c and RD-d of [replication-ddl-design.md](replication-ddl-design.md), which is a part of RP6 of [replication-design.md](replication-design.md). It says how the parts that are there are put together: the commands of a transaction (RD-b), a group and its log (RP3, RP4), commits that are confirmed later (RP5).

Decided before **(user)**: one group for all databases of a msqld, with three rules (section 6 of replication-design.md); what is not deterministic is computed once, on the leader; no two-phase commit in a group (QD5); LISTEN is refused on a follower (QD4).

## 1. Who does what

| | Where | |
|---|---|---|
| **The group** | a thread of its own | has `replication::Group` with its log, hears the other servers, makes entries of what the databases give it, says to each database what is confirmed |
| **A database's part** | the database's home thread, a fiber | on the leader: confirms its commits and shows them; on a follower: applies the transactions; goes back when the lead is lost |
| **Sessions** | as today | a COMMIT waits until it is confirmed |

`replication::Group` waits for its disk, and the threads of msqld serve many sessions. So the group does not live in one of them. The parts talk by queues: a database never waits for the group's thread, but for a confirmation.

## 2. The number of a transaction

Each transaction of a database that is told gets a **place**: the term of the leader that made it and its number in the database, 1, 2, 3 and so on. Two transactions with one place are the same transaction, since a term has one leader and a leader does not give a number twice in one term.

The place is written with the commit, 16 bytes in the snapshot's superblock. So a store says by itself how far it is. It costs no block. They are the last 16 bytes of the area where the superblock has its metadata document. They are zero in every older store, so the format stays.

*Not taken: the index of the last entry*, as section 7 of replication-ddl-design.md had it. The leader commits before the entry has an index.

*Not taken: the field for the mark of a prepared commit.* A store with a mark there is in doubt for everybody who opens it, `msql` and the datascope too.

## 3. An entry

An entry has parts, and a part belongs to one database:

| | |
|---|---|
| the database | its OID |
| the number of the transaction | |
| flags | the first piece of it; the last piece |
| the bytes | a piece of its commands |

**One entry takes what waits**, up to 1 MiB: pieces of several databases, several transactions of one. Each entry is one flush of the log. While it is written more comes together, so the group commit is there without a wait.

**A large transaction** is given in pieces as it runs. Pieces of other databases go in between. If it is rolled back nobody needs to be told: its number is used again, and a part with "first" takes the place of what was begun.

**If the leader is lost** in the middle of a transaction, the next leader's entries have another term, and a follower drops what it had begun.

**An entry that the group confirmed can hold a transaction whose database failed to commit.** That must not be. So the order is: the last piece is given to the group after the store's commit.

## 4. The leader

1. The transaction runs. Its pieces go to the group's queue, all but the last.
2. The store commits, without a consistency point. The last piece goes to the queue. The writer is free, and the next transaction begins on top.
3. The group's thread writes an entry and sends it at the same time.
4. A majority has it. The group tells the database, and the database says `confirm()` to its store.
5. The commit is shown to the sessions, and the COMMIT returns.

**Points.** Readers of other threads see consistency points only, so a commit is shown by a point. The first session that waits makes one, as today, of all commits that are there. While it is written the entries are under way. The point is shown when its last commit is confirmed, and then the next one can be made. So a COMMIT waits for the slower of two: the point's flush, or the log's flush and a majority. A commit that the group has confirmed can also wait for later ones that are in the same point.

*Put off:* a COMMIT that returns when the group has it, without the point. The log is durable, so it could. It is a matter of speed, for RP7.

**DDL does not run ahead.** A transaction that changed the catalog keeps the writer until it is confirmed. Then its catalog and its point are shown together. Otherwise there would be two catalogs, the last one for writers and a confirmed one for readers, and plans of both. The price is that DDL statements of one database come one after another with a round each. This wait can't be cancelled, since the catalog that the session goes on with depends on its end.

**A COMMIT's wait can be cancelled.** The session gets 40003 and goes on. Its commit is shown later, when the group has it. If no session waits then, the database's part shows it (`show_agreed()`).

**What an open transaction sees may be unconfirmed**: rows of a commit that is under way. Its own COMMIT comes later in the log, so it can't be confirmed without the other. This is as today, where such a commit is not durable yet.

**Going too fast.** The queue has a bound in bytes. A transaction that gives more waits, and with it its database's writer.

## 5. A follower

The group's thread hands each confirmed entry to the databases, a part to each. Each database applies its parts in order, in a fiber on its home thread. So databases do not wait for each other (RL12).

- A part with a number that the database has already is passed over.
- A transaction is applied by `Follower` and committed with its place. It is confirmed, so it can be shown at once: a point after several transactions, or at once after one that changed the catalog.
- A piece that can't be applied, or a RID that differs, is an error of this database alone. It stops, says so in the log and in `msql_copies`, and serves no one until it gets a state (RD-d). The others go on.

**Sessions on a follower read.** What they see is confirmed and may be old. A statement that writes is refused with 25006, and the message names the server that leads. `transaction_read_only` and `in_hot_standby` are `on` and `pg_is_in_recovery()` is true, so a client of libpq with several hosts and `target_session_attrs=read-write` finds the leader.

LISTEN is refused, as on a standby of PostgreSQL. `changes_of` is refused too, with 25006: it begins by taking the writer, to know from which commit on it tells. The clock of the incremental views does not run.

## 6. The lead is lost

The group's thread sees another term, or that it does not lead any more. It tells the databases. Each one:

1. gives the writer to nobody any more; a statement that waits for it gets 25006;
2. ends the sessions that have a write transaction, with 57P01. Their transaction can't be saved, and a client has to go to another server for the next one. *Not taken: to keep them with an error.* It would need a transaction that is taken from a session in the middle of a statement. One that comes to its COMMIT before that gets 40001;
3. tells the COMMITs that wait that their outcome is not known, 40003. The next leader may have the entry and confirm it;
4. goes back to the last confirmed commit, `go_back()`. The catalog is read again and the incremental views' circuit is forgotten;
5. applies what comes, as a follower.

**A new leader** has all entries that were confirmed. Each database applies what it was given and then takes writers, with the new term.

## 7. A start

A database's store opens at its last consistency point. That one may have commits that nobody confirmed. So a server serves no one until it knows.

What it has: the point's place, the place of the point before, and the log. The log may begin before the points, so a file beside it says what the group's state had: the index of an entry, its term, the members, and for each database the place it surely had then.

The confirmed entries are gone through from that index on. For a database whose last point has the place (term t, number n):

| What comes | Then |
|---|---|
| the file says (t, n) for it | the point is confirmed |
| a part with n and the term t | the point is confirmed |
| a part with n and another term | it is not: `go_back()` |
| an entry of a later term, and nothing with n before it | it is not: whatever is confirmed of the term t comes before |

A new leader's first entry has no parts and its own term. So the answer comes as soon as there is a leader.

After `go_back()` the database lacks what was passed over because the point had it. These parts are kept until the answer is known.

**When the log may lose its beginning.** A database says when a point of its with a confirmed commit is on the disk. The file gets a new index when all databases have points past it. The first piece of an open transaction is not passed. Then the log may drop what is before the index. In RD-c nobody can be given a state, so the log also keeps what another server lacks.

**A database that stopped** holds up nothing: its place in the file is marked, and it needs a state.

## 8. What msqld needs

- `--copies ID=HOST:PORT,...`, `--copy ID`: the servers and which one this is. Only with `--data`. The connections are `actors::HrpcLinks`, with a listener of its own.
- `global/group.log` and `global/group.state` in the data directory.
- **How a group begins.** One directory is made by a msqld as ever, and is copied to the others while the server is stopped. The group's first state is that. A server that joins an old group needs states (RD-d).
- `Names` and `Depends` are written anew from the documents when a database enters a group, since a database made before RD-a may have wrong ones. It is done before the copy, by the first start with `--copies`, so all begin with the same.
- `msql_copies`: a row for each database and server with what it knows: who leads, the term, the last number, how many are not confirmed, what is wrong.
- **Refused in a group**: `--no-sync`, stores that are not OLTP, `--db`, and an `actor` of a module, since its shards are not copied. In RD-c also what writes the system database or changes the list of databases; that is RD-d.

## 9. Laws

RL1 to RL9 of replication-design.md and RD1 to RD6 of replication-ddl-design.md, and what these parts add:

- **MC1. A COMMIT that returned is on a majority**, and every later leader has it.
- **MC2. Nobody is shown what is not confirmed**: no session outside of the transaction, no listener of NOTIFY or `changes_of`.
- **MC3. After any crash and any change of leaders the databases of two servers are equal** as soon as both have applied the same entry.
- **MC4. A COMMIT with 40003 is there everywhere or nowhere.**
- **MC5. A database that stops does not stop another one.**

They are checked by several servers in one process with links that lose, delay and double messages, with a stop of a server at any moment, and by a run of msqld with SIGKILL. The contents are compared by `Follower::difference`, and each writer notes what it was told.

## 10. Steps

1. **MC-a.** The place in the superblock. The storage: commits that are shown when they are confirmed, DDL that waits, going back, a start in doubt.
2. **MC-b.** The group's thread, the entries, the databases' parts, the state's file. Several servers in one process, MC1 to MC5.
3. **MC-c.** msqld: options, links, refusals on a follower, `msql_copies`. SIGKILL.
4. **MC-d** (RD-d). The system database, statements on databases, states.

## 11. What is built

**MC-a (2026-12-30).** The place is `SWMRPlace` (`memoria/api/store/swmr_place.hpp`): `place()` of a snapshot, `set_place()` of a write transaction before its commit. A commit that is given none has its parent's. A copy of the store has the place of the commit it was made of. A store with block counters gives no places. `IOLTPStore::open_point()` opens the last consistency point, confirmed or not.

The database is opened by `DatabaseAccess::open_copied()`, and whoever speaks for the group calls these on the database's home thread (`lib/storage/storage.hpp`):

| | |
|---|---|
| after the open | `last_place()`, `place_before()`, `settle_doubt(confirmed)` |
| the lead | `lead(term)`, `next_place()` for what is being told, `agreed(number)`, `show_agreed()` |
| the lead is lost | `stop_leading()`, `set_leader(who)`, then `go_back()` as soon as `can_go_back()` |
| a follower | `follow()`, `Follower::commit(place)`, `checkpoint()` |

A follower's rows are seen after `checkpoint()`, a change of the catalog at once.

`lead()` is refused with CONFLICT while a COMMIT of the last lead has not seen yet that it is lost. A COMMIT of a transaction that wrote nothing gets 40003 too if it saw what was taken back.

Tests: `tests/unit/sql_copied_test.cpp` (`[copied]`), among them a random schedule of commits, confirmations and lost leads, and `tests/unit/oltp_confirmed_test.cpp`.
