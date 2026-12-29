# SQL: top-N sort under a LIMIT

Status: accepted 2026-12-13 (the user: «Делай top-N»).
Origin: msqld's memory measurements (docs/msqld-cache-budget-design.md, "A server's
memory"). The step after streamed results (docs/sql-streaming-results.md).

## Why

`ORDER BY ... LIMIT n` sorted its whole input: `PK::sort` kept every row in `Rows`, sorted
them all, and `PK::limit` then took n. A query for the ten newest of a million rows held a
million rows. PostgreSQL's executor passes the bound down to the sort (`ExecSetTupleBound`):
a top-N heapsort keeps n + offset rows.

## The rule

A `PK::limit` whose input is a `PK::sort` passes its bound, LIMIT + OFFSET, to the sort. The
sort keeps at most about twice the bound:

- Rows are appended while there are fewer than `max(2·bound, bound + 1024)`. At that size
  the kept rows are sorted (stable) and the first `bound` are copied to new `Rows`; the
  rest go.
- After such a trim, the last kept row is the **boundary**. A row whose keys do not order
  strictly before the boundary's is not kept. A row tied with the boundary came later, so
  it orders after the boundary, beyond the bound.
- At the end the kept rows are sorted again and the first `bound` are given.

No LIMIT (OFFSET alone), a NULL LIMIT (ALL), or a bound beyond the size type: the sort is
whole, as before. LIMIT 0 runs nothing, as before.

## Laws

- **T1.** The rows given are those of the whole sort then the limit, in the same order,
  ties included. The sort is stable: rows that tie keep their input order. A row kept
  across trims came before any row appended after it, and a stable sort of [kept, new]
  keeps that order.
- **T2.** The rows held at once are at most `max(2·bound, bound + 1024)` plus a batch's
  slack. They do not depend on the input's size.
- **T3.** NULLS FIRST/LAST, DESC, several keys, and keys that are expressions give the same
  order as the whole sort. The boundary test uses `compare` and the null rule of
  `Rows::order`.

The test is tests/unit/sql_top_n_test.cpp. It checks T1 and T3 against the whole sort
(LIMIT > the rows, LIMIT ALL, OFFSET alone, ties, nulls) on random inputs, and T2 through
the server's memory.

## Costs

A row that does not pass the boundary costs its keys' comparison and nothing else: it is
not encoded.

Probe: `sql top-N: cost probe` in tests/unit/sql_top_n_test.cpp (hidden; build/dev, -O2,
`perf stat -e instructions:u`). The input is 1M rows `(k int, s text)` of the memory store,
`ORDER BY s` with a 32-character md5 as the key. The baseline (`count(*)`, the table made)
is 27,541 M instructions.

| query | before | after |
|---|---|---|
| `ORDER BY s LIMIT 10` | 31,168 M (3627 a row over the baseline) | 27,623 M (81 a row) |
| `ORDER BY s LIMIT 1000` | 31,170 M (3628 a row) | 27,660 M (118 a row) |

The sort's buffer is gone too: max RSS went from 426 MB to 400 MB, which is the table's
size.

msqld (tests/msqld/msqld_test.py, `top_n`): 5 of 3M rows from `generate_series` with an
integer key. The server's peak grows under 24 MiB. The whole sort held 3 words a row,
about 70 MiB (an estimate).

## What it does not bound

The strings a statement computes, such as `md5(x)` or `x::text`, go to its `TextPool` and are
kept until the statement ends. `SELECT count(*) FROM (SELECT md5(x::text) FROM
generate_series(1, 2000000) x) s` peaks at +250 MiB in msqld, with no sort at all. Freeing
them per row needs every operator that keeps a value across rows (aggregates' states, a
cached subquery's value, ...) to copy it into its own storage first, as PostgreSQL's
per-tuple memory contexts require. That is part of the next step, bounded statement memory
(work_mem).

`FETCH FIRST n ROWS WITH TIES` (X-R4) is not bounded either. The rows tied with the n-th
can lie past any bound, so the sort under it sorts every row, as PostgreSQL's does
(`compute_tuples_needed` returns -1 for WITH TIES).

## An index's order

**Built 2026-12-29** (QS0 of [sql-queues-design.md](sql-queues-design.md)). `SELECT .. FROM q ORDER BY id LIMIT 100` read all of `q`, so
a queue made of a table paid for every message that waits with each one that was taken.

An index's keys are in SQL's order of the values, NULLs last, then by row number (`dense_key.hpp`). So a sort under a LIMIT whose keys are the
order of an index gets its rows by that index, forward or backward, and none is read that nobody asks for. EXPLAIN says it at the sort:
`Sort (1 keys; by index (id) backward)`.

**When** (`order_read`, `lib/exec/row_planner.cpp`):
- the sort is over one table, through filters and projections, views and CTEs included, and each key is a column of it;
- the columns that WHERE gives one value come first in the index, then the keys, all in one direction. Those with one value may stand anywhere
  among the keys. After a unique key without NULLs nothing is left to order, so what follows it does not matter;
- NULLs are where the index has them: last, or first with DESC; any way if the column is NOT NULL;
- a text's collation orders by bytes. An ICU collation does not;
- a range in WHERE is of the first key, `id > 500 ORDER BY id LIMIT 100`;
- WHERE is not served by another index: `a = 5 ORDER BY id` reads the rows of 5 and sorts them, unless there is an index `(a, id)`.

Not yet: partitioned tables, joins, `min` and `max`, indexes on expressions or of some rows, a sort without a LIMIT.

**When few rows are wanted.** A row found by an index costs ten times one that a scan comes by. So a read in place of a whole scan gives up after a
64th of the table was read in vain, or an 8th at all. The rest then comes as from a scan, without what was read, and the sort sorts it: in the index's order all of it is
behind what was given. The rows' order does not show where that happened.

**Laws.**
- **T4.** The keys of the rows given are those that the whole sort then the limit gives. Which of the rows with equal keys come, and in which order, the
  index says, as in PostgreSQL.
- **T5.** No row is given twice, and none left out, wherever the read changed over.

Tested against a table without indexes: thirteen types, both directions, NULLs, equalities, ranges, rare and frequent conditions, clustered
and not, on the three stores (`[index-order]` in `tests/unit/sql_top_n_test.cpp`).

**Costs**, `build/release`, `perf stat -e instructions:u`, a memory store, 1M rows `(id int primary key, r int, body text)`, an index on `r`, a million
instructions less the table's making; the sort's by a key `id + 0`:

| | by the index | by the sort |
|---|---|---|
| `ORDER BY id LIMIT 10`, `ORDER BY r LIMIT 10` | 10 (within the noise of the rest) | 1,018 |
| `ORDER BY r LIMIT 50000` | 663 | 1,808 |
| `WHERE body = 'n' ORDER BY id LIMIT 10`, no such row | 1,365 | 1,201 |
| the same by `r`, by `r DESC` | 1,394, 1,393 | |

So the worst is 16 % over what it was. In msqld, pgbench, an NVMe disk, 200,000 rows of 100 bytes:

| | before: 1 client, 64 | after |
|---|---|---|
| `ORDER BY id LIMIT 100` | 43, 44 a second | 7,517, 8,011 |
| `DELETE .. WHERE id = (SELECT id .. ORDER BY id FOR UPDATE SKIP LOCKED LIMIT 1)` | 34, 46 | 181, 4,954 |
