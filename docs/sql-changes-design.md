# `changes_of`: a SELECT that goes on with what changes

**Status:** 2026-12-29, built (QS5a of [sql-queues-design.md](sql-queues-design.md), whose section 8 says what it is for). The decisions here are mine and built so; what the user decided is in that document. Code: `lib/storage/changes.hpp` (who hears), `lib/session/changes.cpp` (the statement), `Binder::changes_of`. Tests: `sql changes_of` of the unit tests, `ctest -R msqld.changes`.

```sql
SELECT * FROM changes_of('per_minute');
SELECT * FROM changes_of('orders', start => 'end') WHERE customer = 7;
```

The rows that a table or a materialized view has, and then each change of them, as it is committed. The statement ends by a LIMIT, a cancel, or an error.

## 1. What it gives

| Column | |
|---|---|
| `change` int | +1: the row is there. -1: it is gone |
| `commit` bigint | the same for all rows of one transaction, and it grows. The rows of the beginning have that of the snapshot they were read from. It counts from the start of the server, so it is nothing to keep |
| the relation's | as `SELECT *` has them |

- **`start => 'end'`** leaves out the rows of the beginning.
- **Of one commit** the rows that are gone come first, then the new ones. So who keeps the rows by a key can take each as it comes. An UPDATE is one of each.
- **They are net.** What came and went within one transaction is not told, nor an UPDATE that left a row as it was. Two equal rows are two.
- An incremental view's changes come with those of the tables under it, in the same commit.

## 2. What it may stand in

A statement that does not end can only pass rows on. So `changes_of` is the one thing in FROM of a SELECT that is sent as it is, or in `COPY (SELECT ..) TO STDOUT`, with WHERE, computed columns, OFFSET and LIMIT. Joins, ORDER BY, GROUP BY, DISTINCT, window functions, UNION, subqueries beside it, views, functions, INSERT and cursors are refused when the statement is planned (0A000), and the message says to put it into an incremental view.

**Nothing in it writes** (25006): a function beside it that does, or `nextval`. While the statement waits it holds nothing of the database, so it has no transaction to write in. Until 2026-12-29 such rows were lost without a word, and the numbers of a sequence were given twice.

PREPARE and EXECUTE work, where the client takes the rows as they come. An Execute of the protocol that asks for some rows at a time (a driver's fetch size) is refused (0A000): between two of them the statement would hold what it has not given.

**Not in a transaction block** (25001). Its transaction would have one snapshot, or a writer, for as long as somebody listens. A driver that opens one by itself has to be told not to (`autocommit`).

## 3. The beginning

There is no gap between the rows of the beginning and the changes, and no row is in both.

1. The statement takes the branch's writer and says that it listens. A transaction under way before it is waited for, as any writer waits, since what it wrote so far was told to nobody. Then the writer is let go; nothing was written and there is no commit.
2. It waits until the last commit is durable and opens a snapshot. The storage knows the number of the commit that a snapshot stands at.
3. The snapshot's rows are given. Then come the commits with higher numbers. Lower ones that were heard meanwhile are dropped.

If the relation is another one by step 2 than when the statement was planned, it is an error (40001).

## 4. Hearing

The storage tells of each changed row already, to the keeper of the incremental views and to runs of Reeve (`ViewKeeper`, `ChangeListener`). `Changes` (`lib/storage/changes.hpp`) is a third one, one for each branch:

- A transaction's rows are kept in the order they came, for relations that somebody listens to. A savepoint is a place in this list, and ROLLBACK TO cuts it there.
- At the commit the list becomes net and is put behind those of earlier commits with its number. It is one for all listeners and is not written any more.
- **It is given when the commit is durable** (law W2), so when those that wait for the same flush are told.
- What every listener has had is dropped.

Whether anybody listens is looked at when a transaction takes the writer. It cannot change while it has it, by step 1 above.

**A listener has no snapshot while it waits** and holds no block. For each commit's rows one is opened, as a function in WHERE may read tables, and is let go after them. It has no place among the statements that `--max-active` counts then either.

**Rows go out before it waits**, however few. The function given to `Database::set_waiting` is told that a wait begins, and msqld sends there what it has for the client. `step()` is given what there is. A session that begins another statement while one listens ends it (55000), as there is no rest of its rows to keep.

## 5. One that is too slow

What waits for a listener is bounded by its setting `changes_work_mem` (64 MB). Beyond that it loses its place: it gets what it had not read only as a number, in an error (53400), and has to begin again. A writer never waits for a listener and never fails for one. A transaction keeps no more than the largest bound of those who listen, and counts the rest.

So a transaction larger than the bound ends its listeners. For a bulk load that is right: to begin again is cheaper than to be told of all of it.

## 6. When the relation changes

| | A listener |
|---|---|
| TRUNCATE, REFRESH | -1 for each row that is gone, +1 for each that came, net |
| DROP | error 42P01 |
| ALTER that changes the columns or the values | error 55000: begin again. Also if the transaction takes it back by another ALTER and wrote rows between the two |
| other ALTER, CREATE INDEX | nothing |
| a commit whose half in the session's own store failed | error 55000: that commit has no number to be told with |
| REVOKE, or row security that is turned on | error 42501, before any row of a later commit |

## 7. Rights

SELECT on the relation. Where **row security** holds for the user it is refused (0A000): a policy may ask other tables, and whose changes would have to be told too.

## 8. Not yet

- Partitioned tables, temporary ones, catalog relations, views that are not materialized, a point of history, databases of a cluster's other servers: 0A000.
- The numbers as a place to go on from after the connection is lost: that is a queue's.
- `PREPARE TRANSACTION` is not there for a client in any case.
- Listeners run on the database's thread, beside its writer. If they are many their work should be on others.

## 9. Laws

- **W7. Changes add up.** The rows given up to the end of a commit, summed, are the relation at that commit, its WHERE applied.
- **W2. Nothing early.** What was given is durable.
- **C1. Whole commits, in order.** The numbers do not go down, and no commit comes twice or is left out without an error.
- **C2. Net.** Within a commit no row is both given and taken.
- **C3. A writer does not notice.** No statement fails or waits because of a listener, but for the moment of step 1.
- **W8. Who does not use it does not pay.**

W7, C1 and C2 are tested with random histories against the table itself, savepoints and incremental views among them, on the three stores.

## 10. Costs

`benchmarks/changes_bench`, 2,000 statements, thousands of instructions a row. "One" is an INSERT of a row as a statement of its own, "other" the same into a table that nobody listens to, "bulk" one INSERT of 2,000 rows.

| Store | Listeners | one | other | bulk | a listener, for each row it is told of |
|---|---|---|---|---|---|
| memory | 0 | 187.9 | 188.9 | 10.70 | |
| | 1 | 197.6 | 193.9 | 12.57 | 2.44 |
| | 10 | 198.8 | 194.8 | 12.57 | 2.17 |
| oltp | 0 | 161.7 | 166.0 | 11.46 | |
| | 1 | 175.9 | 174.7 | 13.34 | 2.44 |
| | 10 | 177.8 | 175.4 | 13.34 | 2.16 |
| swmr | 0 | 400.7 | 455.9 | 11.60 | |
| | 1 | 416.8 | 470.6 | 13.49 | 2.42 |
| | 10 | 418.7 | 470.1 | 13.49 | 2.16 |

- A writer pays 4 to 9 % for a statement of one row when somebody listens, and 16 to 18 % a row in a bulk one. Ten listeners cost it as much as one.
- A transaction that writes other tables pays 3 to 5 %: what is listened to is looked up when it takes the writer.
- **W8**: twelve probes of `sql_bench` (scan, filter, join, group, sort, point, range, ixjoin, insert, update, distinct, rows) differ by at most 0.5 % from the build before this and QS0 (`sort` +0.48 %, `insert` +0.05 %, `update` +0.06 %, `point` -0.06 %).
- In msqld three listeners beside a writer, on one machine: all are told within 0.3 ms of the COMMIT's answer, in 20 of 20 commits, on each store.
