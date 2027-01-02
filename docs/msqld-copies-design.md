# msqld on several servers

Status: 2026-12-30, draft; MC-a to MC-d built (sections 11, 13 and 16), and RD-e and RD-f. Steps RD-c and RD-d of [replication-ddl-design.md](replication-ddl-design.md), which is a part of RP6 of [replication-design.md](replication-design.md). It says how the parts that are there are put together: the commands of a transaction (RD-b), a group and its log (RP3, RP4), commits that are confirmed later (RP5).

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

**A large transaction** is given in pieces as it runs. Pieces of other databases go in between. If it is rolled back a part says so, and its number is used again.

**If the leader is lost** in the middle of a transaction, the next leader's entries have another term, and a follower drops what it had begun.

**An entry that the group confirmed can hold a transaction whose database failed to commit.** That must not be. So the order is: the last piece is given to the group after the store's commit.

## 4. The leader

1. The transaction runs. Its pieces go to the group's queue, all but the last.
2. The store commits, without a consistency point. The last piece goes to the queue. The writer is free, and the next transaction begins on top.
3. The group's thread writes an entry and sends it at the same time.
4. A majority has it. The group tells the database, and the database says `confirm()` to its store.
5. The commit is shown to the sessions, and the COMMIT returns.

**Shown, and later on the disk** (since 2026-12-31, [shown-commits-design.md](shown-commits-design.md)). When the group has a commit, the first session that waits shows it with all that are confirmed before it (`IOLTPStore::show()`). Its blocks are written, nothing is flushed, and no COMMIT waits for a consistency point. The group's log is what makes the commit durable. A point is made once a second by a fiber of the database's own, and after a crash the server takes what came after the last one from the log.

*Until then* a commit was shown by a point, and a COMMIT waited for the slower of two: the point's flush, or the log's flush and a majority.

**DDL does not run ahead.** A transaction that changed the catalog keeps the writer until it is confirmed. Then its catalog and its rows are shown together. Otherwise there would be two catalogs, the last one for writers and a confirmed one for readers, and plans of both. The price is that DDL statements of one database come one after another with a round each. This wait can't be cancelled, since the catalog that the session goes on with depends on its end.

**A COMMIT's wait can be cancelled.** The session gets 40003 and goes on. Its commit is shown later, when the group has it. If no session waits then, the database's part shows it (`show_agreed()`).

**What an open transaction sees may be unconfirmed**: rows of a commit that is under way. Its own COMMIT comes later in the log, so it can't be confirmed without the other. This is as today, where such a commit is not durable yet.

**Going too fast.** The queue has a bound in bytes. A transaction that gives more waits, and with it its database's writer.

## 5. A follower

The group's thread hands each confirmed entry to the databases, a part to each. Each database applies its parts in order, in a fiber on its home thread. So databases do not wait for each other (RL12).

- A part with a number that the database has already is passed over.
- A follower is given the entries up to which the leader has shown its database (docs/replica-reads-design.md, 4), and no further.
- A transaction is applied by `Follower` and committed with its place. It is confirmed, so it can be shown at once: several transactions together, each 10 ms, or at once one that changed the catalog. Points are made as on the leader, once a second.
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

A database's store opens at its last consistency point, which may be a second older than what its sessions saw. That one may have commits that nobody confirmed. So a server serves no one until it knows.

What it has: the point's place, the place of the point before, and the log. The log may begin before the points, so a file beside it says what the group's state had: the index of an entry, its term, the members, and for each database the place it surely had then.

The confirmed entries are gone through from that index on. For a database whose last point has the place (term t, number n):

| What comes | Then |
|---|---|
| the file says (t, n) for it | the point is confirmed |
| a part with n and the term t | the point is confirmed |
| an entry of a later term, and no part with (t, n) before it | it is not, `go_back()`: whatever is confirmed of the term t comes before |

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
4. **MC-d** (RD-d). The system database, statements on databases, states. Section 16.

## 11. What is built

**MC-a (2026-12-30).** The place is `SWMRPlace` (`memoria/api/store/swmr_place.hpp`): `place()` of a snapshot, `set_place()` of a write transaction before its commit. A commit that is given none has its parent's. A copy of the store has the place of the commit it was made of. A store with block counters gives no places. `IOLTPStore::open_point()` opens the last consistency point, confirmed or not.

The database is opened by `DatabaseAccess::open_copied()`, and whoever speaks for the group calls these on the database's home thread (`lib/storage/storage.hpp`):

| | |
|---|---|
| after the open | `last_place()`, `place_before()`, `settle_doubt(confirmed)` |
| the lead | `lead(term)`, `next_place()` for what is being told, `agreed(number)`, `show_agreed()` |
| the lead is lost | `stop_leading()`, `set_leader(who)`, then `go_back()` as soon as `can_go_back()` |
| a follower | `follow()`, `Follower::commit(place)`, `show_applied()` |

A follower's rows are seen after `show_applied()`, a change of the catalog at once.

`lead()` is refused with CONFLICT while a COMMIT of the last lead has not seen yet that it is lost. A COMMIT of a transaction that wrote nothing gets 40003 too if it saw what was taken back.

Tests: `tests/unit/sql_copied_test.cpp` (`[copied]`), among them a random schedule of commits, confirmations and lost leads, and `tests/unit/oltp_confirmed_test.cpp`.

**MC-b (2026-12-30).** `memoria/sql/copies.hpp`: `Copies`, a server's part of the group, and `Copy`, a database's. The code is in `lib/copies/`:

| | |
|---|---|
| `copies.cpp` | the group's thread: the log, proposing, the state's file |
| `feed.cpp` | what that thread knows of one database: which entry it was given, which it still needs, whether it is led here |
| `channel.cpp` | the queues of the two threads, an entry's bytes, the state's file as text |
| `copy.cpp` | the database's part: the sink of the leader's transactions, the follower, points, the way back |

Who uses it: `Copies::open_database()` for each database, `Copies::open()`, `attach()` for each, `start()`, then `Copy::run()` in a fiber of each database's home thread. At the end the sessions end, `Copy::stop()` for each, `run()` returns, `Copies::stop()`. `Copies::halt()` ends as SIGKILL does.

What a database's part does after `Copies::halt()`: it waits for `Copy::stop()`. A COMMIT that waits then gets 40003.

**A difference between two copies is noticed only in part.** A follower stops if a piece can't be applied, if a RID is taken, or if a number is left out or has another term. A row with other contents is noticed when a transaction changes or removes it: the leader sends a number of the rows as they were (RD-e, **check**), and a copy that has others stops and gets the database from the leader. Rows that nobody touches are not compared. `Follower::difference()` compares two whole databases, and only tests call it. *Since 2027-01-02 the servers compare whole databases from time to time: [copies-compared-design.md](copies-compared-design.md).*

Tests: `tests/unit/sql_copies_test.cpp` (`[copies]`). The last one is random: servers stop, are killed and cut off, messages are lost, doubled and delayed, and each writer notes what it was told. `MEMORIA_COPIES_SEED` and `MEMORIA_COPIES_SECONDS` give another run or a longer one.

*Mutants of `lib/copies` (2026-12-30).* Every fourth of 761 was tried: a condition that never holds, a boundary moved by one, a call that is gone. Those that lived and were not the same program gave tests: nothing goes to a database past a statement that is not done, the pieces of a transaction of two databases, a log that fails under a statement on databases, a server that has lost a database's file and knows its name, a statement when the group has stopped. Not tested still: the flushes of directories when a state's files take their places (it needs a power failure), and that the state's file is gone just then.

*A session's temporary relations* are committed after the database. If that fails the COMMIT waits for the group all the same: what the group has is there for everybody, the session keeps what it had before, and is told 58030. If the lead is lost meanwhile it is 40003.

**MC-c (2026-12-30).** msqld itself: section 13, which also says what was built otherwise than proposed. `dsl-engine/msqld/group.{hpp,cpp}`, `--make-group`, `--copies`, `--copy`, `--copies-plain`, the relations `msql_group` and `msql_copies`, `ctest -R msqld.copies`.

*Found by its tests, in MC-b:* a server that had led and then followed read the catalog of the time before, if its last commit was on the disk already. It did not know the tables that its own sessions had made, and its copy stopped ("it has no table of RID n"). `Follower::begin()` refreshes the catalog now, with the writer in its hands.

**MC-d (2026-12-30).** Section 16, all three parts. `lib/copies/states.{hpp,cpp}` gives and takes states, `Copies::confirm()`, `next()`, `done()` carry the statements on databases, `Server::run_statements()` in msqld does them. The log's beginning goes now: `Copies::Settings::keep` and `keep_bytes`, msqld's `--copies-log MIB`, 1024 if it is not given. A server that was away for longer than that gets the databases instead of the entries.

*Found by its tests, and why each was not seen before:*

| | |
|---|---|
| A copy was sent with the place of the last commit, and `copy_to()` copies the last confirmed one. The server that took it did not open its database after a crash | the test's messages were so small that a state hardly ever came in time |
| A state in hand was of an older entry than the log had left, on both sides | likewise. `Group::held()` counts the state that is being made and the one that is coming |
| The demand for a copy was an event that could be lost, and a new one waited in the fiber that the old one waited for | likewise |
| Two entries made databases with the same OID: a new leader had not done yet what the old one had made | rare; section 16.2, "What contradicts" |
| msqld crashed: the division of the caches ran through a database that a statement closed | rare, once in twenty runs |

## 12. MC-b in detail

*2026-12-30, before the code. The decisions are mine, by what sections 1 to 7 ask for.*

**Where.** `lib/copies/` of the engine, the module `sql-copies`, with the header `memoria/sql/copies.hpp`. It stands on the storage, on `dsl-engine/replication` and on `actors::Links`, and knows nothing of msqld.

| | Thread | |
|---|---|---|
| `Copies` | the group's, one a server | the log, the links, the entries, the state's file |
| `Copy`, one a database | the database's home thread, two fibers | `run()` takes what the group's thread says, in its order; the other fiber shows what nobody waits for (`show_agreed()` can wait for the next confirmation, which comes by the first one) |

**The two talk by two queues with one mutex for a database.** To the group: pieces. To the database: events.

| Event | When |
|---|---|
| `Part` | a confirmed piece of another leader's transaction, or of an older term |
| `Agreed(n)` | this server's transactions up to n are confirmed |
| `Lost` | this server does not lead any more |
| `Reached(term)` | everything confirmed up to some entry of this term was given |
| `Lead(term)` | this server leads, and the database was given all there is |
| `Leader(name)` | for the errors |

**One cursor for each database.** The group's thread goes through the confirmed entries for each database apart, while the database's queue has room (4 MiB). A slow database holds up nobody. For an entry of the term in which the database is led here the event is `Agreed`, for any other it is `Part`. After `Lost` the cursor goes back to the first piece of the transaction that is not finished: the next leader may have confirmed it.

**An entry**: its term, the number of parts, for each part the database's OID, the transaction's number, flags and a size, then the bytes of all. So a thread that looks for one database's parts reads the heads only. The heads of the entries that this server proposed stay in memory until they are confirmed.

**The flag "gone"** (it changes section 3). A transaction that was rolled back after pieces of it were given is told as gone. Without that a follower would keep it open, and the log could not lose its beginning until the number is used again.

**Going too fast.** A piece waits while the database's queue has 4 MiB. The group's thread proposes nothing while 64 MiB of its entries are not confirmed. The wait ends by a cancel or by a lost lead. The last piece is kept by the sink until the commit and never waits.

**The start in doubt.** The database's place is (t, n). It is confirmed if the state's file says so or a last piece with (t, n) comes. It is not if `Reached` comes first with a later term: whatever is confirmed of the term t is before that. Then the database goes back and asks to be given everything again from the file's index on. Parts with a number that the database has are passed over; the last of them has to have the same term. A number that is left out is an error.

**What the log keeps.** For each database the group's thread has a list of the transactions that are past its last point on the disk, with the entry in which each begins. The state's index is the entry before the first of all these. A database says two places: what its sessions see, for what a follower may be asked, and where its last confirmed point is, for this list.

**The state's file** is text with a checksum: the server, the index, its term, the members, and for each database its place on the disk or why it stopped. It is written aside, flushed and renamed, every 5 seconds if something changed, before the group is opened again and at the stop. `Group::point()` comes after that.

**A new group.** The log is made as `group.log.new`, then the state's file is written, then the log gets its name. A log without a state's file, or a state's file without a log, is refused: the server does not know what it has promised.

**After an error of the log** the group is opened again with the last state, each second until it works. Databases that were led get `Lost`.

**A database that can't go on** (a piece that can't be applied, a failed disk) says why and takes nothing more. The server gives the lead away (`Group::want_state(false)`), since it can't lead for this database. It can still be the group's leader until others have the entries that only it has. `Group::leads()` is false then, so no database hears of it. If every server has such a database, nobody leads. That is right: no two of them would agree.

**Additions to `replication::Group`**: `entry(index)`, a confirmed one, none for the group's own; `term_at(index)`; `state_at(index)`; `has_all()`, for a user that keeps its own cursors.

**Tests.** Three servers in one process, all databases on the test's thread, each group's thread its own. The links lose, delay, double and cut. A server stops as by SIGKILL: its group's thread ends without a word, and what the files have then is copied. Each writer notes what its COMMIT was told, and MC1 to MC5 are checked at the end.

## 13. MC-c: msqld

*2026-12-30. Built: `dsl-engine/msqld/group.hpp`, `server.cpp`, `tests/msqld/copies_test.py`. Where the code is not what was proposed, it is said here why.*

**A directory enters a group by a command.** `msqld --data DIR --make-group` opens the databases as ever, does what a start does (OIDs that two databases share, temporary schemas that a crash left, roles that move to the cluster), writes `Names` and `Depends` of each database anew from its documents, takes back the place that a database has of a group it was in, and writes `global/group.id` with a new UUID. Then it ends. That server starts alone, and the others come to it by `msql_group_add()`, each with an empty directory ([group-servers-design.md](group-servers-design.md), 17; until 2027-01-01 the directory was copied to them). It is refused if a database is not in an OLTP store or has actors (`NAME.actors`). A directory that is of a group already begins a new one: first its databases get all that the old one's log has, and then the log and the state go. The file says after the first start which server the directory is of (`server N`): another `--copy` is refused then, since the server would vote as somebody else, and so is a directory whose `group.state` is gone, since the server would not know what it has promised.

*Not taken: that each server does this at its first start with `--copies`* (section 8). The copies would be equal only if the same steps gave the same bytes everywhere. With the UUID, directories of different origins never form a group: it is the name of the group in `HrpcLinks::Settings::group`. A start without `--copies` of a directory that has a `group.id` is refused, since it would write what no other server has.

**Options.** `--copies "1=HOST:PORT,2=HOST:PORT,3=HOST:PORT"` and `--copy ID`, both or none, only with `--data`. Refused with them: `--no-sync`, `--db`, a new store that is not OLTP. The servers know each other by certificates: `--copies-cert`, `--copies-key` and `--copies-ca`, all three, and `ID=NAME@HOST:PORT` if a certificate is not of the address ([group-links-design.md](group-links-design.md), 4 and 8, which also says how to make them). Or the connections are TCP, and whoever can reach the port is believed. That has to be said (`--copies-plain`). HOST is an IPv4 address or a name, which is asked for at each new connection, so the address of a server may change. A server listens at its HOST, or on all addresses if that is a name; `--copies-listen ADDRESS` says something else, and has to with a name and `--copies-plain`.

**The start.** `Server::host()` opens each database by `Copies::open_database()`, and no database is made. After `open_cluster()` all databases are attached, each on its home thread. `Copies::start()` waits for a thread of the reactor, and `HrpcLinks::start()` may not run in a fiber of the thread that has the connections. So `start()` and `stop()` run in the reactor's thread pool, and the main fiber waits. Then each database gets a fiber with a stack of 8 MiB for `Copy::run()`. The fiber that `run()` makes for `show()` writes to the store, so it needs such a stack too.

**Who may log in.** `Copy::usable()`, on any thread: false while the database is in doubt and after it has stopped. The login ends with 57P03 then, before the server asks who it is, and the calls over HRPC (`ServedModules`) look at the same before they join the database.

**The lead is lost.** Two things end with 57P01: a session that has the writer, and one that listens (LISTEN). `end_writers` finds the first ones by `Storage::writer_holder()`. For the second ones there is `Copy::Hooks::lost`, called once at each lost lead; a session that began to listen at that very moment is found by the clock's round of `Server::follow_time`. A session that listens would otherwise miss what the next leader's sessions notify, and not know it. `changes_of` ends with 25006 for the same reason: the ears are told in `Storage::stop_leading()`.

**A follower's session.**

| | |
|---|---|
| a statement that writes, `nextval`, a locking SELECT in a block | 25006 with the leader's name; it is there, `Impl::writer()` |
| a locking SELECT outside of a block | 25006 too; today it runs and locks nothing |
| LISTEN, NOTIFY | 25006; UNLISTEN goes on, since pools send it |
| `transaction_read_only`, `in_hot_standby` | `on`, in SHOW and in what the start reports |
| `SET transaction_read_only = off`, `BEGIN READ WRITE` | 0A000 "cannot set transaction read-write mode during recovery" |
| `pg_is_in_recovery()` | true. It is a constant of the plan today, and plans outlive a change of the lead, so it is a call, `Fn::in_recovery`. It speaks of the snapshot that the statement reads: one that was taken while the server followed stays a follower's, though the server leads meanwhile |
| temporary tables | 25006: their rows are in the session's own store, but a statement that makes one takes the writer |

`Copied::role` is read by sessions of other threads, so it is an atomic, and the leader's name has a mutex. `Storage::stands_by()` and `standby_error()` are the one place that says it.

**Refused until RD-d** with 0A000: CREATE, DROP and ALTER DATABASE, and what writes the system database (roles, settings of roles and databases, a two-phase commit). An actor of a module is refused for longer: its shards are no part of this group.

**The rest of the server.** The clock of the incremental views (`Server::follow_time`) runs only while the database is led here. `Server::checkpoint_if_due` is right as it is: `Storage::save()` knows of the lead.

**What one can see.** `msql_group`: a row for each server of the group with its address, whether this one is connected to it, and whether it leads; of this one also the term and the entries, confirmed and last, and in `trouble` that it has no vote: a server whose process was killed may have lost the end of its log (one flush a commit), and does not vote until it has those entries again. While that lasts no other one of three may go. `certificate_until` is when the certificate ends, of this server and of those that it is connected to. `role` and `waits` are of [group-servers-design.md](group-servers-design.md) (8): whether a server votes, comes or goes, and what that waits for. `msql_copies`: a row for each database here: whether it is led here, follows, is in doubt or has stopped, the term and the number of its last transaction, the last one shown, and why it stopped. Two more are of [replica-reads-design.md](replica-reads-design.md) (6, 7): `entry`, the place in the group's log up to which it shows all, and `behind`, how many milliseconds ago that was all there was.

**The stop.** The sessions end first, then the databases' parts, then the group, then the stores are closed. A leader gives the lead to a server that lacks nothing before it goes (`Group::lacks()`, `Group::hand_over()`), so the others do not wait for an election. While that is under way `Group::propose()` is a CONFLICT, which `Copies::Impl::propose()` has to expect then: it proposes nothing while the lead is given away. `Copies::Settings::leave` bounds the wait, 2 s.

**A store that takes no writers.** After a failed write to the device a store refuses writers until it is opened again (docs/msqld-disk-review.md). A leader like that would keep the lead and commit nothing. `Copy` asks the store twice a second (`IOLTPStore::writers_refused()`) and stops the database's part: the server gives its lead away and the others go on. The database is opened again when the disk works, and goes on with its own file and the log (SH-a of [self-healing-design.md](self-healing-design.md)). Until MC-d it took a restart, and then a whole copy from the leader (section 16.3), which is left for a file that is damaged.

**Tests.** `tests/msqld/copies_test.py` with three servers: a write on the leader is read on the others, a client with three hosts finds the leader, the table above, SIGKILL of the leader while clients write, a server that comes back, a server that is stopped as asked. Each writer notes what it was told, as in the random test of MC-b. A leader that is stood still (SIGSTOP) and goes on is there for the sessions that are open when the lead is lost.

## 14. What is left

1. MC-c, section 13.
2. MC-d, section 16. A server whose `global/catalog.mdb` is damaged or gone asks the others for it, as for any database's file: [self-healing-design.md](self-healing-design.md), 16.
3. A comparison of whole databases between servers from time to time: only rows that a transaction touches are compared (section 11). *Built: [copies-compared-design.md](copies-compared-design.md).*
4. Q5 of the same document: the cost of `-ffp-contract=off` and what the math library does. Until it is decided a command does not compute with floating numbers.
5. Connections with certificates: QUIC for `HrpcLinks`, [group-links-design.md](group-links-design.md). Built: `--copies-cert`, `--copies-key`, `--copies-ca`.

## 15. Costs

*2026-12-30, `build/release`, `benchmarks/commands_bench 2000`.* Thousands of instructions of the program for each row, in an OLTP store in memory. "One": each row is a statement of its own; "many": one statement for all.

| | nobody is told | told | more | a follower applies it | bytes a row |
|---|---|---|---|---|---|
| insert, one | 207.1 | 211.2 | 2.0% | 134.4 | 54 |
| update, one | 211.6 | 222.2 | 5.0% | 108.0 | 58 |
| update of an indexed column, one | 253.6 | 268.5 | 5.9% | 144.3 | 34 |
| delete, one | 220.0 | 228.0 | 3.6% | 148.0 | 15 |
| insert, many | 11.86 | 12.01 | 1.2% | 9.4 | 50 |
| update, many | 35.6 | 36.6 | 2.6% | 30.5 | 42 |
| delete, many | 62.3 | 62.5 | 0.4% | 59.1 | 1 |
| a table of 8 columns: insert, many | 15.5 | 15.7 | 1.3% | 9.7 | 131 |
| update of one column, one | 240.7 | 258.7 | 7.5% | 120.5 | 34 |
| update of one column, many | 37.8 | 39.3 | 3.8% | 36.2 | 18 |
| ADD COLUMN .. DEFAULT 1 | 9.6 | 12.6 | 31% | 9.8 | 4 |
| ALTER COLUMN .. TYPE | 10.7 | 14.0 | 32% | 10.6 | 27 |
| DROP COLUMN | 9.1 | 11.4 | 25% | 10.0 | 3 |

A follower's work for small transactions is half of the leader's to two thirds, for large ones about as much: the writes to the store are what costs.

Before RD-e an update cost 2% more and a delete 2.5%. What is new are the comparison with the row as it was and the number of it (**check**), about 6 thousand instructions for a statement of one row and 0.5 for each of many. A changed row of one column was as long as the whole row before. A table written anew is compared with the old one column by column, a quarter to a third more for the leader; its rows are not sent.

**A group** (`benchmarks/msqld_copies_bench.py`, release; a server alone, and three of a group, all on one machine with 32 threads; files in `/dev/shm`, so a flush costs nothing; 3 s a line). The processors' time is of the server for each commit, reading and planning the statement included; of a group the leader's and that of each follower.

| | clients | alone: commits/s | median, ms | CPU, µs | a group: commits/s | median, ms | CPU, µs | each follower |
|---|---|---|---|---|---|---|---|---|
| INSERT of a row | 1 | 2,861 | 0.35 | 623 | 2,851 | 0.35 | 755 | 380 |
| | 8 | 9,629 | 0.81 | 207 | 9,381 | 0.83 | 295 | 150 |
| | 32 | 13,306 | 2.39 | 123 | 11,586 | 2.67 | 223 | 131 |
| UPDATE of a row | 1 | 2,925 | 0.34 | 619 | 2,737 | 0.36 | 990 | 385 |
| | 8 | 10,445 | 0.75 | 207 | 9,438 | 0.82 | 299 | 141 |
| | 32 | 12,837 | 2.45 | 131 | 10,935 | 2.79 | 240 | 133 |
| INSERT of 1,000 rows | 1 | 616 | 1.57 | 1,938 | 556 | 1.71 | 2,552 | 1,260 |
| | 8 | 137 | 61.6 | 7,902 | 135 | 60.9 | 8,424 | 7,670 |

So a group commits as many small transactions as a server alone while there are few clients, and 13% to 15% fewer with 32. On a disk and between machines the flush and the network come on top; that is not measured.

**One database beside another** (the same group). A client commits one row after another, and a transaction of a million rows goes on in another database: the median stays at 0.34 to 0.36 ms, 99% of the commits take up to 0.50 ms and not 0.37, the longest 11 ms. The million rows are inserted in 1.0 s and updated in 3.6 s, and the followers show the update 1.3 s after the leader. So pieces of 256 KiB are small enough.

## 16. MC-d in detail

*2026-12-30, before the code of parts 2 and 3. The decisions are mine, by what sections 1 to 7, [replication-design.md](replication-design.md) (6) and [replication-ddl-design.md](replication-ddl-design.md) (6, 7) ask for.*

### 1. The system database

It is a database of the group like any other, with the number 1, and `Copy` runs on the main thread. A transaction that writes roles alone is one of this database.

**A transaction of two databases is one entry.** A commits first, then the system database, both without a point:

1. All that can fail except the disk comes first: the keys of the system database's catalog, its last piece.
2. A's store commits. A's last piece is not sent. It is handed to the sink of the system database (`CommandSink::committed_with()`).
3. The system database's store commits, and its last piece goes to the group with A's in it (`Piece::with`). `waiting()` puts the two into one entry, after all pieces that A gave before.
4. Both wait until the entry is confirmed, each on its own thread.

A has its writer until the end, and so has the system database, so nothing of either comes between. If step 3 fails A's commit is there and nobody was told. Only a lost lead takes a commit back, so the server gives its lead away (`Channel::resign()`), and the COMMIT gets 40003.

There are no two phases in a group (QD5). A follower applies the two parts each in its database, on two threads. A session there may see one of them a moment before the other.

### 2. Statements on databases

*QD1: confirmed first and done after, on every server.* Such a statement is an entry of a kind of its own, `KIND_DATABASES`, with one statement:

| Statement | What it has |
|---|---|
| make | the OID, the name, the locale, a mark (a UUID); the template's OID and the number of its last transaction, or 0 |
| drop | the OID |
| rename | the OID, the new name |

**One after another, and everybody waits.** On a server that follows no database is given an entry past a statement that is not done. So the template is at the number that the statement names, and a dropped database gets nothing more. *Not taken: that only the template waits.* It is more to get right, and these statements are rare. Databases that are led here do not wait: the leader's have no entries to apply.

**The leader's template runs ahead**, so the leader makes the copy before the entry: it holds the template's writer, waits until all of the template is confirmed, copies it to `global/MARK.made`, durably, and gives the group the statement. The writer is free when the entry is confirmed. When the leader does the statement, or does it again after a crash, it takes this file. A mark that no statement has any more is removed at the start.

**Done once.** The state's file says up to which entry the statements are done, and the list of databases there is what they left. It is written after each statement, and before the new database is served. After a crash in between the statement is done again:

| What is there | |
|---|---|
| make, and a file with the OID | it is as it was made, since nobody was served: it is used |
| drop, and `NAME.mdb.dropped` | at the start it gets its name back, since the state has the database, and is dropped again |
| rename, and the name is right | nothing to do |

So a file whose OID the state's file does not know belongs to a statement that comes again, and a database whose file is not there is one that stopped. Until it comes from another server its name gives 57P03, and not 3D000, and `msql_copies` has it as `stopped`.

**An OID is given once.** A new database gets a higher one than any database of the group ever had; the state's file keeps the highest, as `oid`. When it was the highest of those in use, a server that had been away took the file of a dropped database for that of the new one ([replica-reads-review.md](replica-reads-review.md)).

**A dropped database's file goes last** (2026-12-31). A DROP gives it the name `NAME.mdb.dropped`, the state's file is written without the database, and then the file is removed. Until that day it was removed first. A server that was killed in between started with a database less than its state's file had, and such a server does not lead. It heard of the DROP from the server that led. But if all servers were killed so, one after another, nobody led, and nobody could be told of the DROP: the group stood still for good. The window is as long as a flush of the state's file, which on a busy disk is long. `copies_test.py`, `dropped_by_all`.

**A server that can't do it** (its disk is full) says so. The database is then one that stopped on this server, and part 3 brings it. The others go on. The statement has succeeded when the leader has done it.

**What contradicts.** A new leader has the entries of the old one, and perhaps has not done them yet. It would give a new database an OID or a name that is taken. So a session's statement waits until all that was ever confirmed is done (`Copies::Status::settled`). If two entries contradict each other all the same, the group's thread of each server refuses the second one, by the list of names that is the same everywhere at that entry (`Copies::Impl::goes()`): 40001, 42P04, 3D000. Nothing stops, and whoever asked is told.

**A new database's places begin at 0**, also that of a copy: its number is its own, and the entries of its template are none of its.

**The owner and the other attributes** are in the system database and are written there before the statement, as today. A statement that is not done leaves attributes of no database, as a crash does today, and `DROP ROLE` removes them.

**While others write** (corrected 2026-12-31). A statement that was asked for in the very step in which some transaction was confirmed was refused by the group: its state had not been told of that entry yet. The client got 40003, and the server gave up its lead and opened the group again. With four writers that was one statement in eight, in a group of one server each second. Now an entry goes after all that is confirmed by then (`Copies::Impl::add`); the test is `statements on databases while others write`.

### 3. A state

A server needs one if a database stopped there, if a database's file is damaged or gone, or if the log of the others no longer has the entries that it lacks. `replication::States` carries it: pieces that are sent again, one server at a time.

**Of single databases.** The server that asks says of each of its databases that is sound the place of its last commit. The leader compares, and gives the others only. *It changes `replication::States`: what is asked for goes with the question, as bytes of the user (`States::has()`), and `copy()` is given them.*

What the leader gives:

1. the index I that its state's file could have now (`Feed::needs()` of all), with its term and members;
2. the list of all databases: OID, name, place, and whether the file follows;
3. the files, each a copy by `copy_to()` of the database at a confirmed commit.

A copy may be ahead of I, since each database passes over what it has. Its place in the list is what was shown when the copy began. A database that goes on without a file keeps the place that it has on the server that asks. A database that the other server has in the same place is confirmed there too: that ends a doubt that no entry could end any more.

**Taking it.** The files go to `global/incoming/`. When all are there and flushed, `global/incoming/list` is written, by a rename. From then on the state is taken, also after a crash: the databases of the list that have a file there are closed, their files replaced, databases that are not in the list removed, names set right, the state's file written with the new index, and the directory removed. Then the group is opened again with that state (`Group::Settings::taken`). Databases that got no file go on without a stop. If the system database has a file, all others are closed for a moment and opened with it.

**Not without end, and not onto a bad disk** (2027-01-01). Another server is asked at once, and then after pauses that grow; nobody is asked while the disk takes no writes or has no room; files that are here and can't be put in their places are tried again without a restart. [self-healing-design.md](self-healing-design.md), 5 and 14. A server with a damaged block asks for a copy too and goes on meanwhile; if it leads, another server is to lead first (15 there).

**The log keeps what a state needs** while the copies are made (`States::needs()`), or a busy leader would never have one that is not older than its log. The server that takes it keeps the entries after it too, since it goes on with them meanwhile. If the one that asked asks no more, the copies go after 50 ticks, and the log with them.

**What nobody can help.** Only a server whose databases are all sound leads and gives states. If two of three servers have lost a database each, not the same one, and the third one is so far behind that it needs a state itself, nobody leads. The way out is by hand: stop the servers and copy the file of the lost database from the one that has it. *Not built: that a server with a lost database leads and asks a follower for it.*

**The log may lose its beginning now.** `Copies::Settings::keep_bytes` says how much of it stays for the others, 1 GiB. There is no limit of entries, as a shard of actors has one of 2^20: with small commits that would be 100 MB. *Measured* with `--copies-log 1`: a server that missed 4,000 commits of one client, a short row each, got the entries, one that missed 16,000 got the databases.
