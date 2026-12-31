# Reading in a replicated group

Status: done 2026-12-31. RR-a to RR-e and RR-g are built (section 11), RR-f is measured (section 12), RR-h has a design of its own and is built without its third step, [shown-commits-design.md](shown-commits-design.md). RP7 of [replication-design.md](replication-design.md) (section 9 there): what a read is promised, on the server that leads and on the others, and what that costs. The questions are in section 9.

## 1. What was found

1. **msqld's leader may show what is old, and nobody says so.** Section 9 of replication-design.md asks for a proof before each read that the server still leads. Shards of actors have it (`Shards::look()`, by `Group::ask_round()`). msqld does not: `lib/copies` never asks. A leader that is cut off steps down when it has heard from no majority for 10 to 20 ticks, 1 to 2 s, and the others may have a leader and new commits before that. A SELECT there shows the database without them, though the server says that it leads.
2. **A round for each read is what actors pay.** All that wait share one, but each waits for the network.
3. **A client that writes on the leader and reads on a follower may not find what it wrote**, and has no way to wait for it.
4. **A follower that is cut off shows what is old for as long as that lasts.** Nothing says how old.
5. **A lease on the core as it was would be wrong**, for the reasons in section 3.

## 2. What a read is promised

| Where | What it sees |
|---|---|
| the leader | every COMMIT that anybody was told of before the statement began, whichever server told it: by a COMMIT that returned, or by rows that were read, also on a follower. Always; there is no switch |
| a follower | a state of the database that was confirmed, whole, and maybe old. A session does not go back in time on one server |
| a follower, after `WAIT FOR LSN` | that, and at least all up to the place that was named |
| a follower, with `follower_reads = fresh` | what a read on the leader is promised |

"The statement" is the one that takes the snapshot: in REPEATABLE READ the transaction's first.

A statement that writes asks for the proof too. It needs none, since its COMMIT would fail, but so it is refused before it did anything (40001), and not with an outcome that is not known (40003).

## 3. The lease

**The rule.** A server that heard the leader helps nobody else to lead for `patience`: as long as `election_ticks` take, 1 s. The leader sends a heartbeat with each tick. If a majority has answered one that went out at the time T, nobody else leads before T + `patience`. The leader counts on nine tenths of that, 900 ms, by its own clock. The rest is the room for clocks that run at different speeds: they may differ by a tenth.

So the clocks have to run at about the same speed. They need not show the same time. The clock is `CLOCK_BOOTTIME`, which goes on while a machine sleeps.

**Time and not ticks.** The core counts ticks for its elections, and the first draft of this counted them here too. A thread that was held up, by a point of 160 ms for example, may tick right after it took a message, so ten ticks can be much less than ten of their periods. So the driver tells the core the time before each call (`Core::clock()`).

**What the core needs besides**, each a reason of its own:

1. **A VOTE is refused like a PRE_VOTE** by a server that hears a leader, without taking its term. Before, only PRE_VOTE was, and a server could say yes to that, hear the leader again, and then get the VOTE.
2. **A server that was started helps nobody for `patience`**, since it may have heard a leader before. A group of one voter waits for nobody.
3. **A server votes for itself no sooner than for others.** Its own timeout is in ticks, and those may be short.
4. **A server that was told to lead (LEAD_NOW) says so in its VOTE**, and that one is not refused for a leader. So the leader has no lease from the moment on in which it hands over.
5. **A hand-over that came to nothing** may still arrive. LEAD_NOW has the number of the leader's round and of the receiver's opening, and is obeyed only if no later round was seen since that opening. The leader has a lease again when that server has answered a later round.
6. **A leader that takes itself out of the group** has no lease from then on: a majority of the others is enough without it.
7. **Each heartbeat is a round**, and the first entry of a term is the first one, so a new leader has its lease with the first thing that it confirms. Any entry that a majority answers renews it as well.

**A leader that steps down** gives up the lease before any message leaves it. The lease is of a term: a server that lost the lead and got it again may have a database that lacks what came in between.

**Who sees it.** `Group` publishes the core's word in a `Proof` (`memoria/replication/proof.hpp`), three numbers that any thread may read: the term, the time `proved` at which this server surely led, and the time `until` which nobody else can.

A read takes its snapshot first. Then it notes the time `at` and looks:

- `at` < `until`: it is good;
- `at` <= `proved`: it is good, without any trust in clocks;
- else it waits for one of the two, or for the end of the lead.

**The other order would be wrong**: a thread may stand still between the look and the snapshot for longer than the lease.

**What it does not cover**: a virtual machine that is stopped and goes on with a clock that stood still too. The others may have a leader by then, and the lease looks good until the next message or tick, at most 900 ms. Whoever moves machines like that has to let the guest's clock go on.

*Not taken: LeaseGuard* (MongoDB, 2025; [arXiv 2512.15659](https://arxiv.org/html/2512.15659v2)), which replication-design.md named as the model. There the log is the lease: whoever leads next waits before it confirms anything until the last entry of the one before is old enough, and elections stay as they are. That moves the wait to the writes after each change of leaders, needs entries while nobody writes, and clocks whose times can be compared. Its gain is a new leader that reads at once. Here the new leader has its first proof with the first entry of its term, which it needs anyway.

*Not taken: a setting that turns the lease off* for those who trust no clock. `election_ticks` and the tick are settings of the group already, and a bound of a tenth is far from what clocks do. A machine whose clock is broken by more than that is a fault like a disk that lies.

## 4. msqld's leader

`Storage::Impl::open_view()` is where a statement gets its snapshot, on the home thread and on others. After it, if the database was led here just before: the look of section 3, with the database's term. The storage knows an interface, `LeadProof`, and nothing of groups.

**While there is no proof the statement waits**, a fiber as in any other wait: it can be cancelled and has the statement's timeout. In a sound group it never happens. If the server is cut off the wait ends after 2 s at most, when it steps down. If the disk of the group's log stands still, so does the group's thread, and the statement waits as long as that.

**If the lead is lost** the statement ends with 40001, once: "this server does not lead the group any more". The next statement is one of a follower. *Not taken: to go on as a follower without a word.* The client was promised the leader's view. *Not taken: 57P01, as for those who write.* A session that only reads need not go.

Heartbeats go out with each tick, so there is no round on demand. Without a lease, as after a hand-over that came to nothing, a read waits for the next one, up to 100 ms.

**Not covered:** the roles that a session's rights are checked by come from the system database as this server last had it. A right that was taken away on another leader may hold for 2 s here, if the server is cut off. The rows are not old, or there are none.

**The leader shows a commit after the group has it**, and after it has written its blocks. The followers must not be faster, or somebody reads a row there, asks the leader, and it is not there. So a follower shows only what the leader has shown (RR-g). The leader tells the others for each database up to which entry its sessions see all, and which statements on databases are done: with each tick, 10 ms after a change, and at once to a server that has just asked (section 7). It is a note and no message of the group. The group's thread gives a follower's database its entries up to that one and no further, and does the statements likewise.

- A note may be lost, late or from a leader of before. The greatest entry that was heard counts, whoever said it. What an earlier leader showed was confirmed, so each later one shows it before it reads with a proof.
- A server that leads the group has no bound: it needs all that is confirmed. The one before can't read with a proof any more by then.
- While nobody leads the followers stay where they are.

*Not taken: a read on the leader that waits until all that is confirmed is shown.* Where somebody always writes to a disk each statement would wait for a point, some 5 ms, and it takes 0.03 now.

## 5. Actors

`Shards::look()` has the same two ways: with a lease it looks at once, without one it asks a round as today. The shard's thread has the state and the lease, so nothing else changes.

*Put off:* questions that a follower answers from its own state. It would be the state before the last turn or two. Nobody has asked for it.

## 6. A place to wait for

**The number is the group's entry.** A COMMIT returns when its entry is confirmed, so the leader's last confirmed entry is a place that has it. It is one number for all databases of the group, as PostgreSQL's LSN is one for a cluster, and also covers roles and statements on databases. It never goes back.

*Not taken: the number of the database's last transaction* (section 2 of [msqld-copies-design.md](msqld-copies-design.md)). It would be a number for each database, and two for whoever makes a role.

It is shown as PostgreSQL's type `pg_lsn`, so the pools and libraries that know that way work here too:

| | |
|---|---|
| `pg_current_wal_lsn()` | on the leader: the last confirmed entry. On a follower 55000, as in PostgreSQL |
| `pg_last_wal_replay_lsn()` | on a follower: up to which entry this session's database shows all |
| `pg_wal_lsn_diff(a, b)` | how many entries lie between: not bytes |
| `WAIT FOR LSN '0/1A2B' [WITH (TIMEOUT '1s', NO_THROW, MODE 'standby_replay')]` | PostgreSQL 19's. It waits until this session's database and the system database show all up to there |

Of the modes only `standby_replay` is there. The others tell of files that a client can't read from, and are refused with that explanation. The command runs outside of a transaction block, since a snapshot that is there would not change.

**On the leader it returns at once**, where PostgreSQL has an error. A client that waits need not know whether the server that it is connected to has become the leader meanwhile.

**Without a group** `pg_current_wal_lsn()` and the command are errors, 55000: there is no place. The two `pg_last_wal_..` functions are NULL, as on a PostgreSQL that never was a standby.

**How a follower knows.** The group's thread gives a database its entries in order (`Feed`), and knows which of its transactions are not shown yet and where each ends: it keeps the log for them. So a database's place is the entry before the end of the first of those, or the last one that it was given (`Feed::shown()`). Nobody is woken for it, and nothing is added to what the two threads say to each other.

An entry with a statement on databases is given to nobody before this server has done it, so the place stops before it by itself. It has to stop until the database is on the server's list again, and not only until the group's state says that the statement is done (section 11): msqld asks for the next statement (`Copies::next()`) when it has served the last one, and till then no place on this server passes it. `WAIT FOR LSN` looks at the session's database and at the system database, which has the roles.

**On the leader** the place is the last confirmed entry. The group's thread writes it before it tells any database of the confirmation, so a COMMIT that has returned is never past it. The statement that asks for it has a proof of the lead (section 4), or an old leader would name a place that lacks commits which others have made.

**What can't be reached** is waited for, as in PostgreSQL, until TIMEOUT or a cancel. A session whose database stops ends as ever.

## 7. A follower that is as fresh as the leader

`SET follower_reads = fresh` (or in the connection's options); `old` is the default. Before a snapshot the follower asks the leader what its databases show, and waits until its own ones show that.

- The question goes to the leader over the group's connections, as a note (`actors::Links::tell()`, as shards pass on calls): the group's own messages stay as they are. The leader answers when it has a proof that it led after the question came: at once with a lease.
- One question of a server is under way at a time. All statements that come meanwhile share the next one.
- A question or an answer may be lost, and the leader may be another one by then: with each tick the question goes again, to whoever leads now. Any answer to it will do, the first or a late one: each was confirmed after the question had begun.
- Questions are numbered, and have a random number of the server's life. An answer to an earlier life would else be taken for one to a new question, and its place may be old.
- The answer has a place for each database that is led there: no session of the leader's was shown more. It is told before a commit is shown, and the bound of section 4 after it. For any other database it is the last confirmed entry.
- With the answer the leader tells that server what is confirmed (`Core::tell()`), and the bounds. Else a follower hears it with the next heartbeat, 100 ms later, if nobody writes any more. `WAIT FOR LSN` asks too, for the same reason.
- A follower's sessions see points, which are made each 10 ms at most. If somebody waits, the next one is made as soon as all that came is applied (`Channel::wanted`).
- If nobody answers within the statement's timeout it ends with 57014; if there is no leader known for 2 s, with 57P03, "no server leads the group".

**Where.** Before the snapshot is taken, in `Storage::begin_statement()`: of a statement of its own, of BEGIN, and of the transaction that a driver's batch is. Within a transaction nothing is asked, since its snapshot is there. For the same reason `follower_reads` is not set to `fresh` within a transaction that reads on a follower, nor in a batch of statements, which is one (25001). A statement that can't be bound is bound once more after a question: the relation that it names may be new. SHOW and SET ask nothing.

**On the leader** nothing is asked: it has its proof (section 4). If it turns out that it led no more when the snapshot was taken, the statement is a 40001.

It costs a way there and back, and the time that the follower is behind. It takes the work of reading from the leader, not the waiting.

*Not taken: a lease for followers.* The leader would have to wait with each COMMIT until all that have one confirm it or have lost it, so one slow server would hold up all writes.

**How old a follower's view is.** Each heartbeat says what is confirmed. When the database shows that entry its view is as young as that message: by its arrival, since the clocks of two servers are not compared. `msql_copies` gets two columns: `entry`, up to which it shows all, and `behind`, how long ago that was all there was, in milliseconds; empty on the leader.

## 8. Laws

They go on from RL12 of replication-design.md.

- **RL13. One leader reads.** At no moment has a server a valid lease while another one has confirmed an entry of a later term. With clocks that run up to a tenth apart, threads and machines that stand still, servers that stop and start, hand-overs that are late, messages that are lost, doubled and delayed.
- **RL14. The leader's reads are not old.** A statement on the leader sees each COMMIT that ended, on any server, before it began.
- **RL15. What was waited for is there.** After `WAIT FOR LSN` returned, and with `follower_reads = fresh`, a statement sees each COMMIT that ended before the place was asked for.
- **RL17. Nobody is ahead of the leader.** A statement on the leader sees all that a statement on any server had seen that ended before it began. So does one with `follower_reads = fresh`.
- **RL16. A session on one server does not go back**, also over a change of leaders, of the state, or of the catalog.

RL13 is checked in the simulation of the core, where each server gets a clock of its own speed. Each rule of section 3 is taken out once, and a test has to find it. RL14 to RL16 are checked by the random test of `[copies]`: writers note when a COMMIT returned, readers note when they began and what they saw.

## 9. Questions

- **Q1. Leases by default?** *Recommended: yes*, without a switch (section 3).
- **Q2. What becomes of a read whose server has lost the lead?** *Recommended: 40001, once* (section 4).
- **Q3. PostgreSQL's names for the place?** *Recommended: yes*, `pg_lsn` and `WAIT FOR LSN`, though the number counts entries and not bytes.
- **Q4. A COMMIT that returns before its point is on the disk** (put off in section 4 of msqld-copies-design.md). The log is durable, so it could. But readers of other threads see points only, so either they wait then or the promise of section 2 is gone. *Recommended: measure on a disk first how long a COMMIT waits for the point alone, then decide.* Measured, section 12: not so, and another way is proposed.

## 10. Steps

1. **RR-a. The lease in the core** (built): the rules, the clocks in the simulation, `Proof`. RL13.
2. **RR-b. msqld's leader** (built): first a test that shows section 1.1, then the look in `open_view()`. RL14, RL16. The instructions of a SELECT of one row before and after.
3. **RR-c. Actors** (built) read by the lease. `benchmarks/copies_bench` before and after.
4. **RR-d. The place** (built): `pg_lsn`, the functions, `WAIT FOR LSN`, `msql_copies.entry` and `behind`. RL15.
5. **RR-e. `follower_reads = fresh`** (built). RL15.
6. **RR-f.** Q4: measured, then decided (section 12).
7. **RR-g. Followers are not ahead of the leader** (section 4; built). RL17.
8. **RR-h. Commits that are shown before they are on the disk** (accepted, SC-a and SC-b built: [shown-commits-design.md](shown-commits-design.md)).

## 11. What was built and found

**The simulation** of the core gave time to nobody, and its random schedules hardly ever have two servers that lead at nearly the same moment: with them 13 of 16 broken rules went unseen. `core: leases` is another one. Its servers tick by clocks of their own that run up to a tenth apart, their threads stand still, messages are late, and whoever leads is cut off from some of the others again and again. It found:

- the own vote (rule 3), which was not in the draft: once in some thousand schedules;
- **an old error in the core.** A server answers a leader of an earlier term with "no", its own term, and the number of the round it was asked in. If the same server led again in the newer term, it took that for an answer to a round that was still to come. So `Core::read()`, by which actors were read, could be answered without anybody having been asked, and a leader that was cut off could show what was old. The answer has no round now if the terms differ;
- RC3 was asked for too much: votes that come late can make a leader of a term that is over, and that one does not know what a later one confirmed. The test says "later leaders" now, as the law does.

After that 76,800 schedules went through, and each of 18 broken rules is found by a test.

**msqld.** Before RR-b a leader that was cut off showed the old number of rows in five of five tries, after another server had confirmed a new one (`copies: a leader that is cut off shows nothing old`). The random test of `[copies]` got readers that look for RL14 and RL16. It did not see the error at first, since all its writers waited for the server that was cut off and nobody committed at the next one; with a commit there it saw it in 7 of 9 runs. `msqld.copies` stops a leader by SIGSTOP and lets it wake up when another one has written.

**The list of databases.** A server that does a statement on databases says that it is done before the database is on its list again (`Server::run_statements()`). For some milliseconds, as after a start, `pg_database` lacks a database that was renamed, though a role that was made later is there. It is from RP6 and was seen once in 12 runs of `msqld.copies`. It is so still for who does not wait; a place that was waited for covers it.

**The place** (RR-d). The random test of `[copies]` asks the leader for a place, waits for it on any server and looks for all that anybody was told of before. `msqld.copies` does the same with rows and with statements on databases. Two mistakes were made on purpose: a place that says what a database was given and not what it shows is found by the first, one that does not wait for the list by the second, in 3 of 4 runs.

`pg_lsn` is a type as any other: columns, keys, arrays, `min` and `max`. Its operators `+` and `-` are not there; `pg_wal_lsn_diff()` is. A session that waits looks once a millisecond.

`msql_copies` read a database's place on the session's thread at first, and not on the database's: when the state of another server came at that moment there was no database, and msqld crashed. `msqld.copies` found it, once in some ten runs.

**Fresh reads** (RR-e), `lib/copies/fresh.cpp`. The random test of `[copies]` reads so on any server and looks for all that anybody was told of before. Of four rules that were broken on purpose it found one: the others need messages that are late at just the right moment. `copies: questions for what is fresh, a model` runs the questions of three servers without databases, with notes that are lost, doubled, late, and from an earlier life of a server, and finds each of six: an answer without a proof, a statement that joins the question under way, lives or numbers that are not told apart, a place that is not waited for, a question that is not asked again.

In msqld on one machine, in memory, a follower that reads right after a commit on the leader:

| | |
|---|---|
| `old`, or nothing was written since | 0.03 ms |
| `fresh`, nothing was written since | 0.09 ms |
| `fresh`, after a commit | 0.25 ms |
| the same before the leader told what is confirmed with its answer | 99.6 ms |
| and before a follower made its point at once | 9.8 ms |

**Followers that were ahead** (RR-g), `lib/copies/bounds.cpp`. A check on real servers, 4 writers and 6 readers that note all that anybody was told of or saw, found the leader behind a follower in 1 to 2 of 100 reads, without any fault: the group has a commit before the leader's point is written. No read lacked a COMMIT that had returned. On the way two mistakes of the first attempt were found by the same check, once in some thousand reads each:

- what the leader may have shown was computed before the questions were taken from the queue, and a COMMIT returned in between;
- an entry has several transactions, and a point may end in the middle of it. The bound names the entry before, the answer has to name that entry.

After that 9 runs, 7 of them with servers that stood still or were killed, had none. The check is a part of `msqld.copies` (`seen_by_all`), and found followers without a bound in 3 of 3 runs. The model of the questions has entries of two transactions and points that end in the middle; it finds an answer that is too low. The random test of `[copies]` looks for RL17 too, and saw followers without a bound in 2 of 4 runs.

**A database that closes while its server leads** (found 2026-12-31 by the random test on a full machine, in 6 of 72 runs). A server that is stopped closes its databases first, and its group leads on till another server takes over. A COMMIT that the group had confirmed returned at that moment without a point of its own, so the group did not know that it was shown, and an answer to a question of these milliseconds named an entry before it: a `fresh` read lacked a COMMIT that had returned. Now the database says before it lets its COMMITs go that all that is confirmed may be shown (`Channel::may_show_all`). 840 runs of the same kind had none. The test had two mistakes of its own: it read on servers whose last commit was in doubt, where msqld opens no session (`Copy::usable`), and it took a read for one on the leader though the lead was lost before the snapshot.

A fresh read after a commit takes 0.23 ms as before. `msql_copies.behind` counted from the last heartbeat whose entry is shown; while somebody always writes the last one never is, so the last 600 are kept.

**Costs**, 2026-12-30:

| | before | after |
|---|---|---|
| a row by its key, `commands_bench read 5000`, instructions | 43,540 | 43,660; with RR-e and RR-g 43,750 |
| questions to actors, 3 servers, 3 shards, 64 clients, `copies_bench`, answers a second | 360,000 | 1,130,000 |
| the same, one waits | 0.17 ms | 0.05 ms |
| half questions and half calls, answers a second | 107,000 | 103,000 |
| calls only | 68,700 | 72,500 |

The last two are the same within what two runs differ by.

**What it costs an election.** A server that was started a moment ago has no vote for others for 1 s. If a leader is lost just then, the group is without one for that much longer. `msqld.copies` kills a server about every half a second and counts the statements on databases that are done meanwhile. On a disk it was 22, 34 and 34 with leases, 21, 24 and 24 without.

## 12. A COMMIT and its point

2026-12-30, release, an INSERT of a row a transaction, three msqld on one machine, 6 s a line. The leader's files are on a SATA SSD (Samsung 860 EVO), those of the two others in memory, as if each had a disk of its own. "Confirmed": from the store's commit till the group has it. "Then the point": what the COMMIT waits after that, for its point alone.

| Clients | commits/s | COMMIT, median | confirmed, median | then the point: median | mean |
|---|---|---|---|---|---|
| 1 | 170 | 5.7 ms | 2.8 ms | 2.7 ms | 2.7 ms |
| 8 | 800 | 10 ms | 9.4 ms | 0.05 ms | 0.3 ms |
| 32 | 1800 | 16 ms | 9.5 ms | 0.3 ms | 2.0 ms |

With one client the point is half of a COMMIT. With more it is hardly waited for, but the disk writes it while it is to write the log, so the log waits. What a point costs altogether shows if only the log is on the disk, and the databases are in memory:

| Clients | commits/s now | without the points' flushes | COMMIT, median, now | without |
|---|---|---|---|---|
| 1 | 170 | 310 | 5.7 ms | 3.3 ms |
| 8 | 800 | 1200 | 10 ms | 6.6 ms |
| 32 | 1800 | 4200 | 16 ms | 6.7 ms |

**Decided: a COMMIT does not return before its point.** It would help one client that only writes. The promise of section 2 stays, so whoever reads next would wait for the point instead. On a server where somebody always writes that is each statement, 5 ms where it is 0.03 now. And the disk would write as many points as before.

**Proposed instead, a step of its own: points that are shown and not flushed.** In a group the log is what makes a commit durable. A point is needed to show commits to the readers of other threads, and to open the store after a crash. Only the second one needs a flush, and not with each commit: the log has what came after the last point on the disk, and a start goes through it already. So a database would write its points as now and show them without a flush, and flush one now and then. It gives up to 2.4 times the commits, and the followers would flush less too. *Corrected 2026-12-31:* that number is for databases in memory, so it leaves out their writes as well. Without the flushes alone it is 1.1 to 1.8 times. It was built another way, without such points at all: [shown-commits-design.md](shown-commits-design.md).

It changes a contract of the OLTP store: it has to keep the blocks of the last point on the disk until a later one is there, while readers go on with newer ones, and `on_disk` and `shown` would be two places. Its design is [shown-commits-design.md](shown-commits-design.md), which does without the first of these.
