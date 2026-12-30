# Adversarial testing of `changes_of` and of `now()` in views

Status: done 2026-12-29. Of [sql-changes-design.md](sql-changes-design.md) and [sql-views-time-design.md](sql-views-time-design.md), which msqld's users have already. As [replication-review.md](replication-review.md): what breaks is fixed with a test, what held is logged.

## Broken and fixed

- **What a function beside `changes_of` wrote was lost without a word.** `SELECT f(k) FROM changes_of('t')` with an INSERT in `f` gave its rows as if all was well. But each wait of the statement lets go of its transaction, and only what was written after the last wait was committed. With `nextval` the numbers that the client got were given again to other sessions, and a table that `f` made was there for the session's catalog and not in the store. Nothing beside `changes_of` writes now (25006). Test: `sql changes_of: nothing beside it writes`.
- **A row could be left out without an error.** `BEGIN; ALTER TABLE t ADD COLUMN z int; INSERT ..; ALTER TABLE t DROP COLUMN z; COMMIT`: the row has other columns than what the listener was promised, so it was skipped, and at the commit the table looked as before. The listener ends with 55000 now, as after any other ALTER. Test: `sql changes_of: another relation in the middle of a transaction`.
- **A listener was ended for nothing** when an ALTER .. TYPE was taken back by ROLLBACK TO (the memory store). That a relation is another is now an entry among the transaction's rows, and goes back with them.

## Made clear

- The time of the views is that of those that have `now()`. If the last of them is dropped, the next one may begin with an earlier time, after an open. No view that is there goes back. The random test took it for a violation of T2.

## Held

- **Every way to write a row**, `sql changes_of: every statement that writes`, on the three stores: ON CONFLICT, MERGE, writing CTEs, views, cascades and SET NULL, triggers, EXCEPTION blocks, savepoints that are released and rolled back twice, TRUNCATE, a procedure's own COMMIT and ROLLBACK, statements that fail half-way.
- **In msqld**: what it may not stand in (37 statements), an error in WHERE, clients that read nothing (the slowest INSERT of 2 MB beside three of them took 0.05 s, and then they are told what they lost), REVOKE, row security, a role without LOGIN, `pg_terminate_backend`, a transaction that commits in two databases, VACUUM FULL, REINDEX, CHECKPOINT, DROP DATABASE .. WITH (FORCE), 80 listeners (told within 2 ms), statements behind it in the connection.
- **Views by the time at random**: about 860 new seeds on each store. **At the ends**: infinities, the first and the last timestamp, intervals below zero and of 2,000,000,000 hours, a condition that no row can have.
- **Writers, the clock and listeners at once**, 30 s with two seeds on each store, views over views: each view is its query, and what listeners were told adds up to it.
- **100,000 rows due at once** go in one commit within 2 s. Another session's SELECT does not notice.

## Known, and left

- While many rows go, a writer waits: 0.9 to 1.3 s for those 100,000, since the step is one transaction.
- A statement whose client reads nothing does not hear a cancel while the socket is full, as in PostgreSQL. `pg_terminate_backend` ends it.
- FOR UPDATE beside `changes_of` is taken and locks nothing.
- Where `now() - interval '2000000000 hours'` is out of range, a query fails and a view with this condition does not: it compares without computing it.
