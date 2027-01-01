# Where a plan's conditions are computed

Status: built (P1 to P5), 2026-12-27. For round R10 of [datalog-views-review.md](datalog-views-review.md).

The binder says what a query means, in L4; the row planner (`lib/exec/row_planner.cpp`, called while L4 is lowered,
`lib/exec/l4_row.cpp`) says how it is computed. It puts a condition of WHERE on the unit of FROM that it reads, or on the
first join that has all of its columns. Three things it did not do, and R9 found each of them by its time.

| | the query | before | PostgreSQL |
|---|---|---|---|
| P1 | `a LEFT JOIN b ON .. WHERE a.x = 5` | the whole join, then the filter (only `column = value` goes below, V-f, and is computed again above) | the filter below the join |
| P2 | `EXISTS (SELECT 1 FROM u, v WHERE outer.x > 5 AND ..)` | `outer.x > 5` for every row of `u` | once, before `u` is read |
| P3 | `EXISTS (SELECT 1 FROM u WHERE u.k = outer.k)`, no index on `u.k` | all of `u` for each row outside: 3,000 by 3,000 rows are 1.27 s | a semi-join: 3 ms |

## P1. Below an outer join

A join of kinds LEFT, RIGHT and FULL keeps the rows of one side or of both, and pads the other's.

- A condition of WHERE that reads the kept side only is computed below the join, on that side.
- A condition of ON that reads the padded side only is computed on that side (LEFT, RIGHT; not FULL).
- A condition of WHERE that is not true when the padded side's columns are all NULL refuses the padded rows: the join is an
  inner one, and takes part in the choice of the order as other inner joins do. FULL becomes LEFT or RIGHT, by the side.

What is not true of NULLs is known of few expressions: a comparison, LIKE, arithmetic and casts over a column (a NULL gives a
NULL), `IS NOT NULL` of such, `AND` of one of them, `OR` of all. Everything else says nothing.

Only a **steady** condition moves (`steady_expr`): no volatile function, no subquery. It moves, it is not computed twice.
An error in one can come where it did not before, or not come: `1 / b.x` on a row that the join would have refused. PostgreSQL
moves conditions so too, and says that the order is not promised.

## P2. Once, before the rows

A steady condition that reads no column of its FROM (constants, parameters, columns of outer queries) is the same for all
the rows of one run. `Plan::once` of a filter: the condition is computed before its input is run, and the input is not run
when it is not true. PostgreSQL's "One-Time Filter".

It stands above the block's joins, not above its first unit, so that nothing at all is read.

## P3. An index for the statement's time

A subquery's result is kept already by the outer values it was given (`SubCache`): the same values are not computed twice.
Different values are, each by reading the table.

Where a table of a subquery's or a LATERAL item's FROM has equalities `column = f(outer columns)` that an index of it would be read by, and
there is none, the scan makes one for itself: the pairs (hash of the columns' index key, row id), sorted, 16 bytes a row.
A run finds its key's row ids and reads those rows, as by an index. The equalities stay conditions of the filter above, so a
hash's collision gives no wrong row, and what is equal is what an index says is equal (`key_compatible`, no
nondeterministic collation).

- **When.** Not at once: a subquery may be run twice, or stop at its first row. The runs before count the rows they read; the index is
  made when they have read as many as the table has. So the cost is never more than twice that of the better way, but for the
  sort.
- **Where.** The statement's (`Ctx`), as the results of subqueries are; a table kept as it was at the index's making is what the
  statement should see anyway.
- **How large.** `work_mem`; past it the pairs go to a spill, sorted (2027-01-01, [query-core-design.md](query-core-design.md), QC2c; they were given
  back before, and each run read the table).
- It is a property of a scan (`Plan::keyed` with `bind_cols` and `exprs`), not a kind of node: what walks plans knows it as an
  index scan.

An input that is no table is kept with its rows, and found in the same way ([query-core-design.md](query-core-design.md), QC2b).

It is not a semi-join: the outer rows come in their order and one by one, a scalar subquery with an aggregate gains as EXISTS
does (PostgreSQL computes that one for each row: 542 ms for the example above), and so do subqueries in the select list, in CASE
and in SET. A semi-join would save the lookups: not now.

## P4. UPDATE .. FROM and DELETE .. USING

The statement runs FROM's join with the target's rows found by a hash join. When the join has few rows beside the target's, and
a unique index finds the target's row, its rows are read by that key: fewer than one joined row for eight of the target's.
Several joined rows may name one target row; the first one is taken, as before. A target without a unique key is read whole.

The join itself must not read the target whole either, and the target is written first. So a block whose first table would be
scanned begins with another unit, when that one has few rows (one for eight of the table's) and an index of the table is read
by its values. It is the index nested loop that the other order in FROM had already, and queries have it too.

## P5. The hash table that stays

The inner plan of a hash join is read and hashed at each run of the join. When it reads the same rows each time (nothing of
the queries around it, nothing volatile: `same_each_run`), the table is kept from the second run on (`Plan::keep_build`,
`Ctx::builds`), within `work_mem`. The first run keeps nothing: most joins run once. The keys of that side must be the same
too: one that reads the query around makes the table anew (`same_build`, 2027-01-01; it was kept, and gave wrong rows).

The step of `WITH RECURSIVE` is such a join, one run for each level. It gains when the kept side is the edges' and not the
level's rows, so in a block that reads the recursion the recursion's rows are the first unit (`reads_recursion`).

A block nested loop is what remains for a join by an expression that no hash can take. It computes the right row's keys once
a row, not once a pair.

## Laws

- A query gives the same rows wherever its conditions are computed. A condition `c` and `(c OR random() < 0)` are the same, and
  the second is not steady, so it stays where it is written: the unit test (`tests/unit/sql_plan_conditions_test.cpp`) asks random
  queries both ways. No switch of the planner is needed for it.
- The same against PostgreSQL: `sqldiff.py --deep` and `--dml`, and `waysdiff.py` over the three stores.
- EXPLAIN shows each: `One-Time Filter`, a scan's `(statement's index: k)`, the filter below the join.
- A key that reads the row of the frame is another at each row, so no index of the statement is made by it (found by `--dml`).

## What it gives

Milliseconds, the release build on the memory store, one thread; PostgreSQL 19 with its statistics gathered beside it.

| query | before | now | PostgreSQL |
|---|---|---|---|
| EXISTS by a column without an index, 3,000 rows × 3,000 | 596 | 2.4 | 0.4 |
| `(SELECT count(*) ..)` in the select list, the same | 776 | 3.8 | 229 |
| NOT EXISTS, 18,000 × 20,000 | 20,754 | 27 | 3 |
| EXISTS with a condition of the outer query only, 3,000 × 3,000 | 754 | 0.8 | 0.2 |
| `s LEFT JOIN r ON s.x = r.x AND r.k < 10`, 8,000 rows, 2,000 of one key | 234 | 1.1 | 0.7 |
| the same with `s.k < 10`: a condition of ON on the kept side stays in the join | 236 | 239 | 123 |
| UPDATE .. FROM of one row, a target of 20,000 | 3.8 | 0.1 | 0.1 |
| WITH RECURSIVE along 5,000 edges without an index | 1,826 | 4.3 | 704 |

What it costs, instructions of `sql_bench`: a prepare of a view 251.3 → 266.0 M (+5.8 %: the conditions of its joins are looked at from both sides), of a join of three tables +3.0 %, of a point query +1.0 %, of an INSERT and an UPDATE
nothing; a point query's run 102,635 → 102,728; joins, filters and groups the same.
