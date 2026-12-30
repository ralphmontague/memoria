# `now()` in incremental views, and the clock

**Status:** 2026-12-29, built (QS6a of [sql-queues-design.md](sql-queues-design.md), section 9, "Time"). That `now()` is allowed in such a view, and that the view may be up to a second late, is the user's; the rest is mine. It stands on [sql-datalog-views-design.md](sql-datalog-views-design.md), 12 to 17. Code: `lib/views/parts.cpp` (`by_time`), `lib/views/keeper.cpp` (`settle_at`, `next_due`), `Circuit::touch`, `Server::follow_time`. Tests: `[views-time]` of the unit tests, `ctest -R msqld.clock`.

```sql
-- The last hour: a row goes out of it by itself.
CREATE MATERIALIZED VIEW last_hour WITH (incremental = true) AS
SELECT sensor, avg(v) AS v FROM measured WHERE at > now() - interval '1 hour' GROUP BY sensor;

-- Minutes that are over, with ten seconds for those that come late: a row comes in by itself.
CREATE MATERIALIZED VIEW per_minute WITH (incremental = true) AS
SELECT m, sensor, count(*), sum(v)
FROM (SELECT date_bin('1 minute', at, '2000-01-01 00:00Z') AS m, sensor, v FROM measured) t
WHERE m <= now() - interval '1 minute 10 seconds'
GROUP BY m, sensor;
```

With `changes_of('last_hour')` a program is told of the row that went, though nobody wrote anything.

## 1. What may be written

A condition of a WHERE, or of a JOIN's ON, that compares a `timestamptz` of the row with the time:

| | |
|---|---|
| `E > now()`, `>=`, `<`, `<=`, either way round, BETWEEN | `E` is immutable and has no `now()` in it |
| `E > now() - interval '1 hour'`, `+` too | the interval is a constant |
| `now() - E < interval '1 hour'` | the same, said the other way |

`current_timestamp` and `transaction_timestamp()` are `now()`, and so is `clock_timestamp()` in this engine. The condition stands alone or beside others by AND. It may be in a subquery, in EXISTS, in an SQL view that is read.

**A day is 24 hours**, as everywhere in this engine's arithmetic of times. **Months are refused**: `now() - interval '1 month'` goes back when a month ends (28 February 01:00 comes after 28 February 23:00), and a row would come in twice. The hint says `30 days`.

**Refused (0A000), with the place and the way round:** `now()` anywhere else, under OR and NOT among it, and with `=`; `statement_timestamp()`; `current_date` and `localtimestamp`, which are of a zone; a `timestamp` or a `date` compared with `now()`, for the same reason: `at AT TIME ZONE 'UTC' > now()` says which one is meant. In a Datalog program there is no `now`; it may read an SQL view that has it.

Beside this, `E + interval '10 minutes'` of a `timestamptz` is allowed in every incremental view from now on when the interval is a constant without days and months: no zone could change its value.

## 2. The view's time

**All incremental views of a branch have one time**, that of their circuit's last step. A view is its query with this time in place of `now()` (W6).

- It never goes back. If the machine's clock does, the time stands until the clock has passed it, also when the state in the store cannot be taken and the circuit is filled anew. The memory store without its state knows no time of before, and begins with the clock's. REFRESH takes the clock's time whatever it was, for a clock that had been far ahead. The time is that of the views that have `now()`: when the last of them is dropped it may go too, and the next one begins with the clock's.
- A step takes the time when it begins, and brings in and out all that is due by then, for all views. A step is made with each statement that writes to a table that some view reads, as before, and by the clock.
- ROLLBACK and ROLLBACK TO bring back the time with the rows.
- `memoria_view_circuit` has it: `time`, and `next_due`, when the next row comes or goes.

So a view's reader sees it as of its last step. That is what "up to a second late" means, and why a query over the table itself may already say otherwise.

## 3. How it is kept

**A row does not know the time; its moment does.** For a condition `E > now() - i` the moment is the value of `E`, and at any time it is open or closed for all rows with this value. So the condition is a relation of open moments, joined to the rows by the value of `E`.

This relation is a **grouping from outside** (`circuit::Grouping`), the thing that computes SQL's aggregates:

- its group is the moment, and its rows' parts are how many rows have it, so a moment that nobody has is gone;
- asked for a group's rows, it gives one if the moment is open at the view's time, else none;
- the circuit takes a group's old rows from its own table and does not ask for them again. So the answer may be another at another time, if the group is touched then.

**A step at a later time touches the moments between the old time and the new one.** The grouping's table is sorted by the group, so they are found by a search, and nothing else has to be kept: no timers, no queue of rows by their times. What a step costs is what is due. The same search says when the next one is.

A touch is a row given to the grouping that adds no part. Rows and time come in one step: an INSERT of a row that is already over never shows it, and nothing is computed from it.

In `lib/views`: a condition with `now()` makes a `Part::moments` (`Query::by_time`, in `parts.cpp`, after all else is read): the branch gets a source more, the open moments, and the condition becomes an equality with its column, which `rules.cpp` orders and looks up as any other. `Circuit::touch` and `Circuit::next_group` are the searches. Of the sources only those that `E` reads fill the moments, with their own conditions. The constant intervals are the part's `Due::shift`, not the moment's, so a sum past the last year there is does not come up.

**What the actors have** is a timer for each actor, kept with its state, and rule machines have `timer` relations. Neither fits: they wake a program for one event, and here a statement of another session may have to bring in the same rows first.

**In the store.** The state that is kept (17) has the time that it is of. Its moments were touched up to then, so after an open the first step goes on from there. It is one more of the marks that the state has of its tables, so a store of before is read as it is.

## 4. The clock

**`Database::tick(now)`**, for a program that has the engine linked in: a transaction of its own that makes the step, if something is due at `now` (none: the machine's time), and says when the next one is. If nothing is due it takes no writer and writes nothing. After an open it brings the circuit in if some view has `now()` in it, as nobody else may do so before the next write.

**msqld calls it once a second** for each database, in a fiber of its own on the database's thread. It waits for the writer as any session does. So a row is late by up to a second, and by as long as somebody else's transaction holds the writer.

- What is due is one commit, however many rows it is.
- A step that fails (a view divides by a column of a row that has come due) leaves all as it was. The server says so in its log, once for each message, and tries again, after 1, 2, 4 seconds and so on, at least once a minute. A statement that writes to a table of these views meets the same error, since its step has the same rows, unless it takes the row away. `memoria_view_circuit.error` has it.

## 5. Laws

- **W6. A view is its query** at the time of its last step: after any statement and any tick the rows are those of the query with the view's `time` for `now()`.
- **T1. One way to a time.** Ticks at t1, t2, .. tn leave what one tick at tn leaves, and what a REFRESH at tn does.
- **T2. The time does not go back**, but with a ROLLBACK, and with it the rows.
- **T3. Nothing due, nothing done.** A tick with nothing due takes no writer and makes no commit; one with rows due costs what these change, whatever the table has.
- **W8. Who does not use it does not pay**: a view without `now()`, and a database without such views.

**Tests.** W6 and T1 at random, as V2 is tested: tables with times around the view's, NULLs, infinities, equal times; one to three such conditions, in joins, groups, EXISTS, outer joins, views over views of both languages; statements, savepoints, rollbacks, ticks, the store opened again, on the three stores. The view is compared with its query, `now()` replaced by its `time`. The statements' steps have a clock of the test (`Database::set_view_clock`), which is put back a little at times. In msqld: a row goes with nobody writing, a listener of `changes_of` is told, a writer that holds the lock, SIGKILL.

## 6. Costs

Instructions, `build/release/benchmarks/views_bench memory 100000 time`: a table of 100 000 rows, one a millisecond. "A row" is an INSERT of one row by a statement of its own, with the view kept; the rest are ticks with so many rows due at once. `rows` and `groups` are the same views without `now()`.

| | bytes a row | a row | nothing due | 1 | 10 | 100 | 1000 | 10 000 |
|---|---|---|---|---|---|---|---|---|
| no view | | 688 K | 20 K | | | | | |
| `rows` | 372 | 951 K | 20 K | | | | | |
| `rows` of the last hour | 613 | 1053 K | 20 K | 472 K | 1574 K | 13 M | 129 M | 1239 M |
| `groups`, 1000 sensors | 162 | 1002 K | 20 K | | | | | |
| `groups` of the last hour | 474 | 1100 K | 20 K | 422 K | 1114 K | 3.7 M | 34 M | 84 M |

- **T3**: with a million rows in the table a tick with nothing due costs the same 20 K, one with one row due 586 K, and 1494 M with 10 000, which is a fifth more for ten times the table.
- The condition costs an INSERT 100 K and the circuit 240 to 310 bytes a row here, where each row has a moment of its own. Rows with equal moments share one: `date_bin('1 second', at, ..) > now() - interval '1 hour'` has one a second.
- A row of the view that goes costs about 125 K: it is a row deleted from the view's table, and one from the circuit's. In a view of groups many rows that go make one change of a group.
- On the OLTP store a tick with nothing due is 10 K, one with one row due 360 K.
- **W8**: views without `now()` (`views_bench memory 100000 600 sql-filter sql-count sql-left`) are as before, within 0.2 %.

## 7. Not yet

- **All rows of the table are in the circuit**, those that are over too, as with any view: a view of the last hour over a year of rows has the year's columns in memory. Rows that are over for good (`E > now()`, `E` a column of a table) need not be; that is a filter where the table's rows come in, for later.
- `now()` in the SELECT list ("how long ago"), `date_trunc('day', now())`, `current_date`.
