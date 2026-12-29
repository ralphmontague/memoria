# Queues, channels and streaming in SQL

**Status:** draft 2026-12-29, for discussion; nothing of it is built. The second part of M6, after Datalog. It takes the place of what [sql-incremental-design.md](sql-incremental-design.md) left open; the incremental views themselves are built ([sql-datalog-views-design.md](sql-datalog-views-design.md)). What the user decided is marked **(user)**, the rest is proposed, and section 12 has the questions.

## 1. What it is for

Data that comes all the time, and somebody who acts on what follows from it:

    INSERT ---> queue ---> incremental view ---> its changes ---> a program, a service, a screen
                  |                                                  ^
                  +--------------------------------------------------+

The middle is there: a view with `incremental = true` follows its tables inside the writer's transaction. Both ends are missing:

- a place where a message waits until it was dealt with, after a crash too;
- a way for a program to wait for the next change, and to be told of it once;
- time: a view of "the last hour" cannot be kept today, since `now()` is refused in it.

**What is used from before.** One writer a branch, so commits have one order and it is known when they are made. A row's number (RID) grows with every row and is never given again. Readers see only what is durable. Transactions are meant to be short, and nothing is locked in tables **(user)**. Actors are the only thing that runs without a session.

## 2. What there is today, measured

A queue made of a plain table, as clients of PostgreSQL make it, on msqld (`build/release`, pgbench, an NVMe disk with a flush of 3 ms, 2026-12-29; rows of 100 bytes):

| | 1 client | 64 clients |
|---|---|---|
| put a message, committed | 319 a second | 4,467 |
| put 100 in a statement | 9,921 rows a second | 146,206 |
| read 100 rows by their numbers | 7,552 to 8,784 a second | 8,123 to 8,950 |
| take one, `DELETE .. (SELECT .. ORDER BY id FOR UPDATE SKIP LOCKED LIMIT 1)`, of 20,000 | 122 | 192 |
| the same, of 200,000 | 34 | 46 |

Two things follow.

- **Taking is slow for a reason that is no queue's.** `ORDER BY id LIMIT 100` over the primary key reads the whole table and sorts it (EXPLAIN: `Sort` over `Scan`). Whoever has such a queue pays for all rows that wait with each message. This is to be mended first, for plain tables (QS0).
- **`SKIP LOCKED` cannot help.** A locking SELECT takes the writer, so takers follow one another, and one that calls a service before its COMMIT stops everybody's writes. A message under work must be held by something else than a transaction.

## 3. The words

| | What it is | Kept |
|---|---|---|
| **queue** | a table whose rows only come at its end | until its readers are done with them, or for a time |
| **reader** | what one consumer of a queue has not dealt with yet; a queue has any number of them | its place, in the store |
| **channel** | written to as a queue; its rows go to whoever listens at the COMMIT | no |
| **changes** | rows that came and went, of a table, a view, a queue or a channel, as an endless SELECT | no |

A queue with one reader is a queue of jobs. With many it is what others call a log or a topic. There is no need for two things.

## 4. A queue

```sql
CREATE TABLE orders_in (customer int, sku text, n int) WITH (queue = true, keep = '7 days');

INSERT INTO orders_in VALUES (7, 'nut', 2);                       -- put: there when the transaction is
SELECT queue_number, queue_time, * FROM orders_in;                -- look
```

It is a table with an option, as an incremental view is a view with one **(user, for views)**. So INSERT, COPY, `RETURNING`, GRANT, `psql \d`, drivers and pg_dump work, and a PostgreSQL server refuses the option by name.

- **Two columns more**, not in `*`, as `ctid` is: `queue_number`, the row's RID, and `queue_time`. Both only grow. The time is taken when the transaction's first message is put, with the writer held.
- **The order of the numbers is the order of the commits.** In PostgreSQL a sequence's numbers become visible out of order, and a reader that remembers one number loses messages. Here one number is a reader's whole memory.
- **Not on a queue**: UPDATE, DELETE, foreign keys, a change that writes all rows anew (`ALTER COLUMN TYPE`). TRUNCATE is there.
- **UNIQUE is there**, among the rows that are kept: with `ON CONFLICT DO NOTHING` a message that a client sends twice is put once.

**When a row goes.** When all readers are done with it and it is older than `keep` (0 if not given). A queue without readers and without `keep` keeps all, as a table. `keep_at_most = '30 days'` takes rows away even from a reader that is behind; it is off by default, so nothing is lost without a word. A reader that lost rows so gets an error that says how many, once, and goes on after `queue_seek`.

Rows are taken away by transactions that put or finish messages, a bounded number each, and by msqld's clock when nobody writes. They are a range at the table's beginning, so whole leaves go.

## 5. A reader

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

Each message counts exactly once, whatever crashes when. It is a write, so it takes the writer, and is right for work that is in the database.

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
- **A hold ends when the outcome is durable**, not when its COMMIT is given: a taker reads the durable snapshot, where the message still waits until then. For the same reason a take without `hold` holds its messages too, until its transaction is durable or gone, and passes over what others hold.

So the outcome is written once, and the work outside may be done twice. More nobody can promise; the message's number is the key by which the other side can know it again.

### Order

`in_order` says what must not be under work at the same time:

| | |
|---|---|
| `in_order = 'all'`, if nothing is said | one hold at a time; the next messages come when it is done |
| `in_order = 'customer'` | those with the same value of the column one after the other, others beside them |
| `in_order = 'none'` | any |

The place of a reader is one number, and for the two latter ones the numbers above it that are done already.

### What does not go

With `tries = 5` (the default) a message that was given back or whose hold ran out five times is **refused**: set aside for this reader, with the last `why`. The reader goes on with the next one, as an actor does. It stays in the queue, so it has its columns and types; `memoria_queue_refused` shows it, `queue_again('billing', number)` gives it once more and `queue_drop('billing', number)` is done with it.

`queue_back` writes the count of tries. That of a hold that ran out is written with the next transaction that touches the reader, so a crash of the server may forget one.

## 6. Channels

```sql
CREATE TABLE cursor_moved (page uuid, who text, x int, y int) WITH (channel = true);
INSERT INTO cursor_moved VALUES (..);
```

A NOTIFY with columns, types and rights, and without its 8,000 bytes. What a transaction puts goes to the listeners at its COMMIT, in order, and a rollback drops it. Nothing is written, so a transaction that does nothing else needs neither the writer nor a flush. A SELECT from it is an error that names `changes_of`.

LISTEN and NOTIFY stay as they are.

## 7. Changes: an endless SELECT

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
- A client reads it as any large result: psycopg's `stream()`, a portal or a cursor read a few rows at a time, `COPY (..) TO STDOUT`. A cancel or a LIMIT ends it. It holds no snapshot while it waits.
- Over it are allowed a WHERE and computed columns, no joins and no groups at first: those belong in an incremental view.
- A relation that nobody listens to pays nothing but one test a statement.

**Changes that are kept** go into a queue:

```sql
CREATE TABLE per_minute_log (LIKE per_minute) WITH (queue = true, changes_of = 'per_minute');
```

It is written in the transaction that changed the relation; nobody else can put into it. `queue_change` is +1 or -1. Readers, holds and tries are those of any queue.

## 8. Streaming SQL

An incremental view over a queue is a view over a table. Two questions are special.

### A row that leaves the queue

**It leaves the view too.** The view is its query over the rows that are kept, as for any table (law V1 of the views), and `keep = '7 days'` is a window of seven days that slides. A view that went on counting rows that are gone could never be computed again, neither after an error nor by REFRESH, and nobody could check it.

What is to stay for good is written down by a reader, as in section 5, or comes out of a window that has closed, below.

### Time

`now()` is allowed in the WHERE of an incremental view where it is compared with an expression of the row's columns:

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
- `now()` elsewhere in such a view is refused as before. So is `clock_timestamp()`.

### A stream and a table

- **In a view** the join is kept true: when a customer's city changes, so do yesterday's orders in the result.
- **In a reader's statement** it is what it was then: the row is written with the city of this moment and stays.

Both are wanted, and the place says which one it is.

## 9. Who runs it: consumers in Reeve

A client can wait with `queue_take`. For work that needs no client a module has a consumer:

```reeve
consumer bill on orders_in batch 100 {
    sql insert into bill (customer, n) select customer, sum(n) from $rows group by customer
        on conflict (customer) do update set n = bill.n + excluded.n;
    for r in $rows { if r.n > 1000 { send clerk(r.customer).large(r.n); } }
}
```

msqld runs it when there are rows, one transaction a batch, with the rights of the module's owner, as actions are. The reader's place moves in the same transaction, and messages to actors go with it, so all of it happens once. It is a reader like others: `m.bill` in the same relations, with `tries` and refused messages. When a batch fails, its messages are tried one by one, so that one bad message does not take the others along.

It holds the writer, so a service cannot be called in it. For that it sends to an actor, whose action does it with `retry` or `once`. The other way an action puts into a queue by INSERT.

## 10. What can be looked at

- `memoria_queues`: a queue, its rows and bytes, the first and the last number, the time of the first.
- `memoria_queue_readers`: a reader, its place, how many messages wait and since when, how many are held and refused.
- `memoria_queue_holds`: who holds what, until when. `memoria_queue_refused`: section 5.
- **Rights**: INSERT on the queue to put; SELECT on a reader, or any relation, to look and for `changes_of`; DELETE on a reader to take.
- **A branch** has the queues and readers of its moment, and goes on by itself. Holds are of one branch. A point of history shows what waited then.
- **pg_dump** has queues with their rows, and readers. The numbers begin anew, and a reader sees all rows that were kept, those too that it was done with. CREATE DATABASE from a template copies exactly.

## 11. Laws

- **W1. Order.** A reader gets messages in the order of their commits; with `in_order` a column, those of each value.
- **W2. Nothing early.** What was given with `hold`, or by `changes_of`, is durable.
- **W3. Once.** With crashes at any commit, each message is done for each reader once, together with what its transaction wrote, or refused once.
- **W4. A hold is one's own.** No two holds of one message and reader are valid at a time, and only the valid one can finish it.
- **W5. Nothing is lost silently.** A row goes only when all readers are done with it, or by `keep_at_most`, which its reader is told.
- **W6. A view is its query** over the rows that the queue has. With `now()`: over the rows and the time of its last step.
- **W7. Changes add up.** What `changes_of` gave up to a commit, summed, is the relation at that commit.
- **W8. Who does not use it does not pay**: `sql_bench` within 0.1 % where no queue is.

They are tested with random histories against a model, on the three stores, W3 with the server killed.

## 12. Questions

- **Q1. An option of CREATE TABLE and CREATE VIEW, or statements of its own** (`CREATE QUEUE`, `CREATE READER`)? *Recommended: options.* pg_dump, drivers and `\d` know tables and views. A statement of its own reads better, and all these tools would have to learn it.
- **Q2. Are queues in the database, under its one writer?** *Recommended: yes.* A message that goes with the data's transaction is what they are for. The price is the limit of section 2: some thousands of small commits a second, 150,000 rows with batches. Who needs more puts them into a database of their own; the shards of actors take 300,000 messages a second, each durable, and stay what they are.
- **Q3. A row that leaves the queue leaves the views**, section 8? *Recommended: yes.*
- **Q4. Holds in memory, for a time, bound to no session?** *Recommended: yes.* In the store each take would cost a flush, and after a crash nobody could use the hold anyway.
- **Q5. A channel as a relation with columns**, beside NOTIFY? *Recommended: yes.*
- **Q6. `now()` in an incremental view, up to a second late?** *Recommended: yes.* The other way is to compute the condition when the view is read; that is right to the microsecond, but does not work under a group and gives nobody a change to be told of.
- **Q7. Consumers only in Reeve**, no statement for plain SQL? *Recommended: yes.* A body in `sql` is one line there.
- **Q8. `in_order = 'all'` and `tries = 5` if nothing is said?** *Recommended: yes*: the order that cannot surprise, and a bad message that stops nobody for ever.

**Not now:** a message that is due later when it is put (a table and a view with `now()` do it), priorities (two queues), replies, and a change of a queue's columns that rewrites its rows.

## 13. Steps

Each leaves the suite green and states its costs.

1. **QS0. Rows in an index's order under a LIMIT**, for plain tables, `FOR UPDATE` and subqueries too. Section 2's last two rows again.
2. **QS1. Queues and readers in the transaction**: the options, the two columns, `queue_take` without `hold`, `queue_seek`, `keep`, `memoria_queues`, `memoria_queue_readers`, pg_dump. W1, W3, W5, W8.
3. **QS2. Holds**: `hold`, `wait`, `queue_done` and the rest, `in_order`, tries, refused messages. W2, W4.
4. **QS3. `changes_of` and channels.** W7.
5. **QS4. Streaming**: views over queues, `now()`, the clock, `changes_of = ..` into a queue. W6.
6. **QS5. Consumers** in Reeve, in tests too, where `pass` runs them.
7. **QS6. Between databases**: a queue that follows one of another database or server. Its last number is written with its rows, as the shards do it among themselves, so each comes once. Over HRPC, with a document of its own first.

QS1 and QS2 are of use by themselves. QS3 and QS4 do not need each other, except for the changes that are kept.

**Probes to state:** a put beside a plain INSERT; a take and a done, one and by 100, with 0, 1 and 10 readers, of 1,000 and of 1,000,000 messages that wait (the cost must not depend on it); a listener's cost for a commit; a step of the clock with 0, 10 and 10,000 rows due.
