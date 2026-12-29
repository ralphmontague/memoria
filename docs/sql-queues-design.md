# Queues, channels and streaming in SQL

**Status:** draft 2026-12-29. QS0, `changes_of` for tables and materialized views (QS5a, [sql-changes-design.md](sql-changes-design.md)) and `now()` in incremental views (QS6a, [sql-views-time-design.md](sql-views-time-design.md)) are built, the rest is not. Queues themselves are put off, since actors do much of their work (sections 2 and 14). The second part of M6, after Datalog. It takes the place of what [sql-incremental-design.md](sql-incremental-design.md) left open; the incremental views themselves are built ([sql-datalog-views-design.md](sql-datalog-views-design.md)). What the user decided is marked **(user)**, the rest is proposed, and section 13 has the questions and their answers. **Decided 2026-12-29:** queues are an asynchronous mechanism; they may live in the same database for simplicity, and for performance have to be in a transaction domain of their own; a row that leaves a queue leaves the views over it; `now()` in an incremental view, up to a second late.

## 1. What it is for

Data that comes all the time, and somebody who acts on what follows from it:

    INSERT ---> queue ---> incremental view ---> its changes ---> a program, a service, a screen
                  |                                                  ^
                  +--------------------------------------------------+

The middle is there: a view with `incremental = true` follows its tables inside the writer's transaction. Both ends are missing:

- a place where a message waits until it was dealt with, after a crash too, and that others than actors can read: an actor has such a queue, for itself alone (section 2);
- a way for a program to wait for the next change, and to be told of it once;
- time: a view of "the last hour" could not be kept, since `now()` was refused in it (built since, QS6a).

**What is used from before.** One writer a store, so commits have one order and it is known when they are made. A row's number (RID) grows with every row and is never given again. Readers see only what is durable. Transactions are meant to be short, and nothing is locked in tables **(user)**. Actors are the only thing that runs without a session, and they have a domain of their own already, with an outbox between it and the database ([reeve-actors-design.md](reeve-actors-design.md), section 8). Queues follow the same way.

## 2. What there is today, measured

A queue made of a plain table, as clients of PostgreSQL make it, on msqld (`build/release`, pgbench, an NVMe disk with a flush of 3 ms, 2026-12-29; rows of 100 bytes):

| | 1 client | 64 clients |
|---|---|---|
| put a message, committed | 319 a second | 4,467 |
| put 100 in a statement | 9,921 rows a second | 146,206 |
| read 100 rows by their numbers | 7,552 to 8,784 a second | 8,123 to 8,950 |
| take one, `DELETE .. (SELECT .. ORDER BY id FOR UPDATE SKIP LOCKED LIMIT 1)`, of 20,000 | 122 | 192 |
| the same, of 200,000 | 34 | 46 |

Three things follow.

- **Taking is slow for a reason that is no queue's.** `ORDER BY id LIMIT 100` over the primary key reads the whole table and sorts it (EXPLAIN: `Sort` over `Scan`). Whoever has such a queue pays for all rows that wait with each message. Mended since (QS0, [sql-top-n.md](sql-top-n.md)): 181 and 4,954 a second, whatever the number that waits.
- **`SKIP LOCKED` cannot help.** A locking SELECT takes the writer, so takers follow one another, and one that calls a service before its COMMIT stops everybody's writes. A message under work must be held by something else than a transaction.
- **Queue and data stand in each other's way** under one writer: 4,467 puts a second are all that the database commits then. The shards of actors, stores apart whose writer takes what all senders have in one transaction, take 65,000 durable messages a second in one store and 297,000 in 24 ([actors-shard-design.md](actors-shard-design.md), section 10).

### What actors have already

Actors were built before this document (ML5, 2026-12-27; [actors-shard-design.md](actors-shard-design.md), [reeve-actors-design.md](reeve-actors-design.md)), and an actor is a queue with one reader that stands in a domain of its own:

| Wanted | With actors, today |
|---|---|
| a message waits on the disk, is taken in order and once, after a crash too | yes, laws B1 and S6 |
| it is sent from SQL and goes with the transaction | yes: `m.x_event(..)`, INSERT, the outbox |
| a writer of its own, commits shared by all who send | yes: the shards, with a flush in common |
| work outside that holds no transaction, with more tries | yes: actions, `retry`, `once`, `within`; they call services |
| a message that cannot be dealt with stops nobody | yes: `reeve_refused` |
| timers, state between messages, rules | yes |
| a program outside takes messages when it is ready | no: only the actor reads its queue |
| several readers of one stream, each at its own place; reading it once more from the beginning | no: an entry goes when the actor's state has it |
| SQL and incremental views over the messages | no |
| to be told of the changes of a table or a view | no |
| views in which time passes | no |

So jobs for a module's own code, calls of services and reactions to events are for actors, and nothing here is to do them a second time. The last two rows need no queue. For the three before them queues are designed here, and built when they are needed.

## 3. The words

| | What it is | Kept |
|---|---|---|
| **queue** | a table whose rows only come at its end | until its readers are done with them, or for a time |
| **reader** | what one consumer of a queue has not dealt with yet; a queue has any number of them | its place, in the store |
| **channel** | written to as a queue; its rows go to whoever listens at the COMMIT | no |
| **changes** | rows that came and went, of a table, a view, a queue or a channel, as an endless SELECT | no |

A queue with one reader is a queue of jobs. With many it is what others call a log or a topic. There is no need for two things.

## 4. Where they live: in the database, or in a domain of their own

**(user)** A queue is an asynchronous mechanism. It may live in the same database, for simplicity. For performance it has to be in a transaction domain of its own.

So there is **one contract and two places**. The contract is the asynchronous one, in both places, and a program cannot tell where its queue is but by the speed (law W10). Otherwise it would come to rely on what only the simple place gives, and could not move.

| `queue_store =` | | Built |
|---|---|---|
| `'database'` | a table of the database, under its writer. One commit has the data, the messages and the readers' places, and nothing is carried anywhere | first |
| `'apart'` | in `NAME.queues` beside `NAME.mdb`, with a writer of its own | after it |

### The contract

- What a transaction puts is in the queue after its COMMIT, for itself too. A rollback, ROLLBACK TO as well, takes it back.
- Another session may see the transaction's rows in tables before its messages. The same session finds its own messages after the COMMIT.
- Messages of one session are in the order of its commits. Those of different sessions are in the order in which they reached the queue, and from then on it is one order for everybody.
- A message taken in a transaction counts once, together with what the transaction writes.
- A statement that reads a queue and a table reads each by its own snapshot.

In the database all this holds by itself, some of it better than promised. That a program does not rely on more is seen to by a test mode in which the messages arrive late.

### The store apart

`NAME.queues` is beside `NAME.mdb` as `NAME.actors` is; msqld runs all of them in its process, and a client sees one database.

- **It is a store as the database's is**, with the same tables, indexes and views, and not a new format. So a queue is a table there, and an incremental view over a queue is kept there by a circuit under that writer. The load of a stream is no load of the database.
- **The definitions are in the database's catalog**: names, columns, rights, dependencies. The rows are in the queues' store. A change of a definition goes there with the database's commit, in its place among the messages.
- **One statement can read both**, as it reads a session's temporary tables today.
- **The writer takes what waits from all sessions in one transaction**, as a shard's turn does, and one flush makes all of it durable.
- **How many stores**: 1, or as `--queue-stores` said when the directory was made. A queue is in one of them, so its order is one.

### A transaction over two domains

There is one rule. **What touches one domain is committed there. What touches more is decided by the database's commit**, and the others are told of it as often as it takes.

| A transaction | Where it commits |
|---|---|
| puts messages, and writes nothing in the database | in the queues' store. The COMMIT waits for its flush, the database's writer is not taken |
| takes from one queue and puts into another | the same, one transaction there |
| writes tables and puts messages | in the database. The messages go into its **outbox** with the same commit and from there to the queue, each once, by their numbers |
| takes messages and writes tables | in the database, with the reader's **place** in the same commit. The queues' store is told after it |
| any of these, and sends to actors | in the database |

The outbox is there, for actors. The place is its mirror: **what says that a message was dealt with is where the outcome is.** After a crash the queues' store hears of the outbox and of the places before it gives anything to anybody. So a message counts once for the database, though two stores have a part in it, and no commit waits for the other store with its writer held.

## 5. A queue

```sql
CREATE TABLE orders_in (customer int, sku text, n int) WITH (queue = true, keep = '7 days');

INSERT INTO orders_in VALUES (7, 'nut', 2);                       -- put: there when the transaction is
SELECT queue_number, queue_time, * FROM orders_in;                -- look
```

It is written as a table with an option, as an incremental view is a view with one **(user, for views)**. So INSERT, COPY, GRANT, `psql \d`, drivers and pg_dump work, and a PostgreSQL server refuses the option by name.

- **Two columns more**, not in `*`, as `ctid` is: `queue_number`, the row's RID, and `queue_time`. Both only grow, and are given when the row reaches the queue. So `RETURNING` does not have them.
- **The number is a reader's whole memory.** In PostgreSQL a sequence's numbers become visible out of order, and a reader that remembers one number loses messages. Here a lower number never comes later.
- **What the statement checks**: types, NOT NULL, CHECK, defaults, that there is room (`53400`, a queue is full). These are its errors, as nobody can be told of one after the COMMIT.
- **Not on a queue**: UPDATE, DELETE, UNIQUE, foreign keys, AFTER triggers, a change that writes all rows anew (`ALTER COLUMN TYPE`). TRUNCATE is there.
- **`once_by = 'request_id'`**: a message whose value a kept one has already is dropped when it arrives. So a client that is not sure may send twice.

**When a row goes.** When all readers are done with it and it is older than `keep` (0 if not given). A queue without readers and without `keep` keeps all, as a table. `keep_at_most = '30 days'` takes rows away even from a reader that is behind; it is off by default, so nothing is lost without a word. A reader that lost rows so gets an error that says how many, once, and goes on after `queue_seek`.

Rows are taken away by the store's writer, a bounded number a transaction, and by the clock when nothing comes. They are a range at the table's beginning, so whole leaves go.

## 6. A reader

```sql
CREATE VIEW billing WITH (reader = true) AS SELECT * FROM orders_in WHERE n > 0;

SELECT * FROM billing;                                            -- what it has not done yet; changes nothing
SELECT * FROM queue_take('billing', 100);                         -- the next 100, done with this transaction
```

A reader is a view of its queue, less what it is done with. Its WHERE leaves messages out, which count as done, and its columns may be computed. It begins with the first row that is kept, or with `start = 'end'` with the next one.

### In one transaction

What is taken without `hold` is done when the transaction commits, and was never taken if it does not:

```sql
WITH got AS (SELECT * FROM queue_take('billing', 100))
INSERT INTO bill (customer, n) SELECT customer, sum(n) FROM got GROUP BY customer
ON CONFLICT (customer) DO UPDATE SET n = bill.n + excluded.n;
```

Each message counts exactly once, whatever crashes when: the reader's place is in the same commit as `bill` (section 4). The messages are read before the database's writer is taken, and are held till the transaction is durable or gone.

### Work outside

A model, a mail, a payment: the message is **held** for a time, and no transaction is open meanwhile.

```sql
SELECT * FROM queue_take('billing', 10, hold => '5 min', wait => '20 s');
-- .. the work ..
BEGIN;
INSERT INTO answer ..;
SELECT queue_done($hold);
COMMIT;
```

- `queue_take` with `hold` gives four columns before the reader's: `queue_number`, `queue_time`, `queue_tries`, `queue_hold`. The last is a uuid, one for each message.
- `wait` waits for messages if there are none, without a snapshot and without the writer.
- `queue_done(hold)` is part of the transaction that writes the outcome. **If the hold is over, it is an error (55000)**, so a worker that was too slow cannot write its outcome beside that of the one who came after.
- `queue_extend(hold, '5 min')` holds longer. `queue_back(hold, after => '1 min', why => '..')` gives it back.
- **Holds are in memory.** Taking writes nothing and waits for no flush. After a crash of the server all holds are over, the messages are given again, and a `queue_done` of before is the error above. A hold is not bound to a session, so it works through a connection pool.
- **A hold ends when the outcome is durable**, not when its COMMIT is given: a taker reads the durable snapshot, where the message still waits until then. A take without `hold` passes over what others hold.

So the outcome is written once, and the work outside may be done twice. More nobody can promise; the message's number is the key by which the other side can know it again.

### Order

`in_order` says what must not be under work at the same time:

| | |
|---|---|
| `in_order = 'all'`, if nothing is said | one hold at a time; the next messages come when it is done |
| `in_order = 'customer'` | those with the same value of the column one after the other, others beside them |
| `in_order = 'none'` | any |

The place of a reader is one number, and for the two latter ones the numbers above it that are done already. The database has the place of a reader whose outcomes are written there, the queues' store that of any other, and what the database told it.

### What does not go

With `tries = 5` (the default) a message that was given back or whose hold ran out five times is **refused**: set aside for this reader, with the last `why`. The reader goes on with the next one, as an actor does. It stays in the queue, so it has its columns and types; `memoria_queue_refused` shows it, `queue_again('billing', number)` gives it once more and `queue_drop('billing', number)` is done with it.

`queue_back` writes the count of tries. That of a hold that ran out is written with the store's next transaction, so a crash of the server may forget one.

## 7. Channels

```sql
CREATE TABLE cursor_moved (page uuid, who text, x int, y int) WITH (channel = true);
INSERT INTO cursor_moved VALUES (..);
```

A NOTIFY with columns, types and rights, and without its 8,000 bytes. What a transaction puts goes to the listeners at its COMMIT, in order, and a rollback drops it. Nothing is written, so a transaction that does nothing else needs no writer and no flush. A SELECT from it is an error that names `changes_of`.

LISTEN and NOTIFY stay as they are.

## 8. Changes: an endless SELECT

```sql
SELECT * FROM changes_of('per_minute');
SELECT * FROM changes_of('orders_in', after => 117) WHERE customer = 7;
```

The statement does not end by itself. It gives rows as they are committed and are durable, `change` (+1, the row is there; -1, it is gone), `commit` (a number, the same for all of one transaction) and the relation's columns.

| Of | It begins with | A listener that is too slow |
|---|---|---|
| a queue | the rows after `after`; all that are kept, if not given | reads on from the store; an error only if the rows are gone |
| a channel | the next commit | gets an error with the number of rows that it missed |
| a table, a materialized view | the rows there are, as +1, then what changes; no gap and no row twice between the two | as a channel's |

- **An incremental view is the useful case**: a screen that shows a query's result and is told of each change. Such a listener costs what changes, not what the view has.
- An UPDATE is -1 and +1 of one commit.
- A client reads it as any large result: psycopg's `stream()`, `COPY (..) TO STDOUT`; not some rows at a time by a portal or a cursor, which would hold what is not read yet. A cancel or a LIMIT ends it. It holds no snapshot while it waits.
- Over it are allowed a WHERE and computed columns, no joins and no groups at first: those belong in an incremental view.
- A relation that nobody listens to pays nothing but one test a statement.

**Changes that are kept** go into a queue:

```sql
CREATE TABLE per_minute_log (LIKE per_minute) WITH (queue = true, changes_of = 'per_minute');
```

A table's changes go with the transaction that made them, by the outbox; those of a view over a queue are written beside it, in one transaction. Nobody else can put into it. `queue_change` is +1 or -1. Readers, holds and tries are those of any queue.

## 9. Streaming SQL

A view that reads a queue lives where the queue is and is kept by the writer there: at each of its transactions, together with the messages, so that the two always agree. With a store apart the database's writer has nothing to do with it. Views over tables alone stay as they are, in the database and in its transaction.

### A row that leaves the queue

**It leaves the view too (user).** The view is its query over the rows that are kept, as for any table (law V1 of the views), and `keep = '7 days'` is a window of seven days that slides. A view that went on counting rows that are gone could never be computed again, neither after an error nor by REFRESH, and nobody could check it.

What is to stay for good is written down by a reader, as in section 6, or comes out of a window that has closed, below.

### Time

`now()` is allowed **(user)** in the WHERE of an incremental view where it is compared with an expression of the row's columns:

```sql
-- The last hour: a row goes out of it by itself.
CREATE MATERIALIZED VIEW last_hour WITH (incremental = true) AS
SELECT sensor, avg(v) AS v FROM measured WHERE at > now() - interval '1 hour' GROUP BY sensor;

-- Minutes that are over, with ten seconds for those that come late: a row comes in by itself.
CREATE MATERIALIZED VIEW per_minute WITH (incremental = true) AS
SELECT m, sensor, count(*), sum(v)
FROM (SELECT date_bin('1 minute', at, '2000-01-01 00:00Z') AS m, sensor, v FROM measured) t
WHERE m + interval '1 minute 10 seconds' <= now()
GROUP BY m, sensor;
```

Each row has a time from which on, or until which, it counts. The keeper has the rows by these times, and a step at time *t* adds and takes away those that are due. The rest of the circuit sees rows come and go, as always.

- **This is all there is of windows and late rows.** Other systems have watermarks, triggers and kinds of windows. Here a window is a grouping by a computed column (`date_bin` works in such views today), a sliding one is the first form, and "only when it is over" the second. A row that comes later than allowed changes its minute, and `changes_of` says so by -1 and +1.
- **When the step is made.** With each transaction that writes to the view's tables, and by msqld's clock when the next row is due, not more often than once a second. So a reader sees the view as of its last step, at most about a second old; `memoria_view_circuit` tells the time of it. In a program that has the engine linked in, the clock is a call, `Database::tick(now)`.
- `now()` elsewhere in such a view is refused as before.

### A stream and a table

- **In a view** the join is kept true: when a customer's city changes, so do yesterday's orders in the result. With a store apart the table is in the other domain, and its changes come to the view as messages, by the outbox: in the order of the commits, each once. The circuit has the columns that it reads of a table in any case, so nothing is kept twice. The view is then a little behind the table, and says of which commit of the database it is.
- **In a reader's statement** it is what it was then: the row is written with the city of this moment and stays.

Both are wanted, and the place says which one it is. A write to a table that such a view reads costs the database a row in the outbox then, and not the view's step.

## 10. Who runs it: consumers in Reeve

A client can wait with `queue_take`. A message for one receiver goes to an actor, and needs no queue. For a queue that has other readers too a module has a consumer:

```reeve
consumer bill on orders_in batch 100 {
    sql insert into bill (customer, n) select customer, sum(n) from $rows group by customer
        on conflict (customer) do update set n = bill.n + excluded.n;
    for r in $rows { if r.n > 1000 { send clerk(r.customer).large(r.n); } }
}
```

msqld runs it when there are rows, one transaction of the database a batch, with the rights of the module's owner, as actions are. The reader's place moves in the same transaction, and messages to actors and to other queues go with it, so all of it happens once. It is a reader like others: `m.bill` in the same relations, with `tries` and refused messages. When a batch fails, its messages are tried one by one, so that one bad message does not take the others along.

It is a transaction, and one that writes holds the database's writer, so a service cannot be called in it. For that it sends to an actor, whose action does it with `retry` or `once`. The other way an action puts into a queue by INSERT.

## 11. What can be looked at

- `memoria_queues`: a queue, its rows and bytes, the first and the last number, the time of the first.
- `memoria_queue_readers`: a reader, its place, how many messages wait and since when, how many are held and refused.
- `memoria_queue_holds`: who holds what, until when. `memoria_queue_refused`: section 6.
- **Rights**: INSERT on the queue to put; SELECT on a reader, or any relation, to look and for `changes_of`; DELETE on a reader to take.
- `memoria_queue_stores`: each store apart, its writer's load, what waits in the outbox and since when.
- **A branch and a point of history** have no queues (0A000), as they have no actors: a message is taken once, and not once a branch.
- **DROP and RENAME DATABASE** take `NAME.queues` along, by the way that `NAME.actors` goes. A copy by CREATE DATABASE has the definitions and no messages. A database in memory has its queues in memory.
- **pg_dump** has queues with their rows, and readers. The numbers begin anew, and a reader sees all rows that were kept, those too that it was done with.

## 12. Laws

- **W1. Order.** All readers of a queue get its messages in one order, in which each session's are in the order of its commits; with `in_order` a column this holds for each value.
- **W2. Nothing early.** What was given with `hold`, or by `changes_of`, is durable.
- **W3. Once.** With crashes between any two writes of either store, each message is done for each reader once, together with what its transaction wrote, or refused once.
- **W4. A hold is one's own.** No two holds of one message and reader are valid at a time, and only the valid one can finish it.
- **W5. Nothing is lost silently.** A row goes only when all readers are done with it, or by `keep_at_most`, which its reader is told.
- **W6. A view is its query** over the rows that the queue has, the tables as of the commit that it names, and the time of its last step.
- **W7. Changes add up.** What `changes_of` gave up to a commit, summed, is the relation at that commit.
- **W8. Who does not use it does not pay**: `sql_bench` within 0.1 % where no queue is; a database without queues has neither the files nor the threads.
- **W9. The domains do not wait for each other** with a writer held.
- **W10. The place does not show.** The same history gives the same messages to the same readers with either `queue_store`.

They are tested with random histories against a model, on the three stores, W3 with the server killed.

## 13. Questions

**All answered 2026-12-29**: the user accepted what is recommended here. Q1, Q4 and Q7 to Q11 are of steps that are put off now (section 14); the answers hold for when they come.

- **Q1. An option of CREATE TABLE and CREATE VIEW, or statements of its own** (`CREATE QUEUE`, `CREATE READER`)? *Recommended: options.* pg_dump, drivers and `\d` know tables and views. A statement of its own reads better, and all these tools would have to learn it.
- **Q4. Holds in memory, for a time, bound to no session?** *Recommended: yes.* In the store each take would cost a flush, and after a crash nobody could use the hold anyway.
- **Q5. A channel as a relation with columns**, beside NOTIFY? *Recommended: yes.*
- **Q7. Consumers only in Reeve**, no statement for plain SQL? *Recommended: yes.* A body in `sql` is one line there.
- **Q8. `in_order = 'all'` and `tries = 5` if nothing is said?** *Recommended: yes*: the order that cannot surprise, and a bad message that stops nobody for ever.
- **Q9. Where a queue is, if nothing is said?** *Recommended: `'apart'` in msqld, once it is built*, as speed is what most queues are for, and `'database'` in a program that has the engine linked in: one file, no threads.
- **Q10. A view over a queue and a table follows the table a little behind**, section 9? *Recommended: yes*; it follows from the domains being apart. The other way, the queue's rows brought into the database first, would give its writer the stream's load again.
- **Q11. One store apart, if nothing is said**, more by `--queue-stores`? *Recommended: yes.* One takes some ten thousand messages a second, and the views over its queues stand together with them. With one for each core a view over two queues would mostly have to follow one of them from afar.

**Decided by the user, 2026-12-29**: Q2, both places: the same database for simplicity, a domain apart for performance, and the mechanism is asynchronous; Q3, a row that leaves the queue leaves the views; Q6, `now()` up to a second late.

**Not now:** a message that is due later when it is put (a table and a view with `now()` do it), priorities (two queues), replies, and a change of a queue's columns that rewrites its rows.

## 14. Steps

**Changed 2026-12-29 (user): the plan takes into account what actors do already** (section 2). A queue of SQL comes when somebody needs what an actor's queue does not give; what needs no queue comes first. The steps keep their names. Each leaves the suite green and states its costs.

**Built**

1. **QS0. Rows in an index's order under a LIMIT**, for plain tables, `FOR UPDATE` and subqueries too ([sql-top-n.md](sql-top-n.md), "An index's order").

2. **QS5a. `changes_of` a table and a materialized view**, incremental ones of SQL and of Datalog among them: section 8 without queues and channels. W2, W7, W8. [sql-changes-design.md](sql-changes-design.md).
3. **QS6a. `now()` in incremental views** over tables, and the clock: section 9, "Time". W6. [sql-views-time-design.md](sql-views-time-design.md), which goes before section 9 where they differ. With QS5a a program is told when a row goes out of the last hour, though nobody wrote anything.

**Next, needs no queue**

4. **QS5b. Channels**, section 7, and `changes_of` them. NOTIFY does the simplest part of it today, so this may wait.

**Put off, until there are takers outside of the database, or several readers of one stream**

5. **QS1. Queues in the database**, with the contract of section 4: the options, the two columns, a put at the COMMIT, a SELECT, `keep`, `once_by`, `memoria_queues`, pg_dump, the test mode of late messages. W1, W5, W8.
6. **QS2. Readers in a transaction**: the view with `reader = true`, `queue_take` without `hold`, `queue_seek`. W3, with the server killed.
7. **QS3. Holds**: `hold`, `wait`, `queue_done` and the rest, `in_order`, tries, refused messages. W2, W4.
8. **QS4. The store apart**: `NAME.queues`, its host and writer, a put straight and by the outbox, the place in either store, a SELECT over both, DROP and RENAME. All tests of QS1 to QS3 once more there, W3 with the server killed between the two commits, W9, W10. Before it begins, its document says what it takes from the actors: the outbox with its numbers, the link that passes over what comes again, one file with a common flush, the directory's way through DROP and RENAME. None of these is to be built a second time.
9. **QS6b. Streaming over queues**: views over them, `changes_of` a queue and `changes_of = ..` into one; then tables of the database in views that stand apart. W6.
10. **QS7. Consumers** in Reeve. For messages that are sent to somebody an actor is the consumer already, so this is only for a queue that has other readers too.
11. **QS8. Between databases**: a queue that follows one of another database or server. Its last number is written with its rows, as the shards do it among themselves, so each comes once. Over HRPC, with a document of its own first.

Of those put off, QS1 to QS3 are of use by themselves; the others stand on them.

**Probes to state:** a put beside a plain INSERT, straight and by the outbox, 1 and 64 clients; a take and a done, one and by 100, with 0, 1 and 10 readers, of 1,000 and of 1,000,000 messages that wait (the cost must not depend on it); what a stream of puts costs a client that only writes tables, and the other way round; a listener's cost for a commit; a step of the clock with 0, 10 and 10,000 rows due.
