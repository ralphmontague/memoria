# Incremental queries: DBSP as a rewrite of L4 (M6, part 1)

Status: draft 2026-12-25; second in M6. The user decided the same day that Datalog comes first
([datalog-reasoning-design.md](datalog-reasoning-design.md)) and that SQL follows, with
streaming extensions (queues, channels). This document is to be written again then. Kept of it:
the surface (`WITH (incremental = true)`) and the view following at each statement's end, both
decided by the user. Superseded by the other document: D1's step run by the row engine; D3 (a
join that keeps no state is weaker than RETE); D6 and steps N4, N5 (Datalog); Q1 and Q4. A part of
stage M6 of [sql-architecture-design.md](sql-architecture-design.md) (A7, principle 4). It replaces I3 of
[sql-engine-design.md](sql-engine-design.md), 8.2 (Datalog's counting, continuation and
recomputation) and gives SQL what it does not have: a materialized view kept up to date by
the changes of its tables. Logos's Deem did the same for its plans (its ADR 0033, built);
what it learned is taken here and named where it is.

## 1. What exists

- **L4** (sql-l4-design.md): SQL's queries and Datalog's rules in one algebra, thirteen
  relation nodes, a document per statement. The planner (`lib/exec/row_planner`) reads it
  after the binder, so a rewrite L4 → L4 has a place to stand.
- **Datalog's incremental mode**: `DatalogEngine::step(changes)`, a Z-set in and out per
  relation. Its law runs over the corpus (`ctest -L datalog-dbsp`, 144 tests). Inside it
  chooses per stratum among three ways; a deletion into a recursion, and any change under an
  aggregate, evaluates the stratum again.
- **SQL**: a materialized view is a table filled by REFRESH, which runs the whole query.
- **Changes of tables**: every row written goes through `Storage::insert`, `update` and
  `remove` with the old row at hand. No container gives the difference of two snapshots (C17
  of sql-engine-design.md, section 12).

## 2. Decisions

### D1. A rewrite of L4, not an engine

`incremental(Q)` takes a query's L4 and gives a *step*: an L4 document that reads the changes of
Q's sources and gives the change of Q's result. The step goes through the planner and the row
engine like any query, so indexes, join orders, spills and the JIT serve it with no code of
their own.

A node the rewrite has no rule for is a **gap**: the rewrite fails and names the node and the
missing rule at its place in the query. There is no list of admitted shapes (Deem's first
design had one, with 24 grounds of refusal, and was thrown away for it).

### D2. A weight is a column

A change is a relation with one more column, `w bigint`: +n, the row appeared n times; −n, it
disappeared n times. The rules are then L4 the engine already runs:

| Node of Q | Its change |
|---|---|
| `Filter`, `Map`, `FlatMap` | itself over the input's change, `w` carried |
| `SetOp` UNION ALL | the changes one after the other |
| `Join`, a block of n inputs | n terms: term i reads input i's change, the inputs before it as they are now, those after it as they were; `w` is the product |
| an outer join | the inner join, and the unmatched rows through the anti join's rule |
| `Apply` anti (NOT EXISTS) | per left key the number of matches; a change where it crosses 0 |
| `Distinct`, UNION, INTERSECT, EXCEPT | the row's multiplicity a side; a change where the result's crosses |
| `Reduce` | per group touched, the old row out, the new row in (D4) |
| `LetRec` | nested time (D6) |

*Consolidation* (equal rows' weights summed, zeros dropped) is a `Reduce` over all columns. The
rewrite puts one where a rule needs a normal form: before `Distinct` and `Reduce`, and on the
output.

### D3. A table is its own integral

DBSP's join keeps an integral of each side. A base table is that integral already, and its
indexes with it. In a step a table is read as it is **now** (its rows after the change); as it
**was** is now less its change, one more anti-probe of the change. So a join of base tables
keeps no state, and its step costs one index lookup a changed row and input.

State is kept only where a rule names it: `Distinct`'s multiplicities, `Reduce`'s groups, an
anti join's counts, and the integral of a join's input that is not a table (a subquery with a
`Reduce`, say). A state is a hidden table of the store, keyed by the node's key, written in the
transaction that made the change: it is atomic with it, survives a restart, and is rolled back
with a savepoint.

### D4. Aggregates

- **count, integer and numeric sum, avg of them, bool_and / bool_or** (as counts): the group's
  accumulators, a change added or taken away.
- **min, max**: read again from the group's input when the best is taken away. Where the input
  is a table with an index on (keys, value), that is one lookup; otherwise a multiset of the
  group's values is kept.
- **Everything else** (float sum and avg, string_agg, array_agg, ordered sets, user aggregates):
  the touched group is computed again from its input. A float's sum is not a group under
  rounding (`x + y − y ≠ x`), so an inverse would drift from what the query gives. Computing
  the group again gives the query's own answer, up to the order of its rows, which PostgreSQL
  does not promise either.

### D5. The surface: a materialized view with an option

```sql
CREATE MATERIALIZED VIEW mv WITH (incremental = true) AS SELECT ...;
ALTER MATERIALIZED VIEW mv SET (incremental = false);
```

- PostgreSQL has no such view. An option in WITH keeps the grammar PostgreSQL's, pg_dump
  carries it, and a PostgreSQL server refuses it by name instead of ignoring it.
- A query with a gap is refused at CREATE (0A000), the message naming the construct at its
  place: `an incremental materialized view cannot hold LIMIT`.
- **When.** The view follows at the end of each statement that changed a table it reads, after
  the foreign keys' checks, inside the transaction: a later statement of the transaction reads
  it up to date, and other sessions see it at COMMIT with the change. The writer pays; a table
  no incremental view reads pays one test a statement.
- REFRESH fills it again from scratch, its states too.
- Refused as gaps at first: volatile functions, now() and its kind, `Window`, LIMIT inside the
  query, DISTINCT ON, tables with row level security. A `Window` can come later, computed
  again a touched partition at a time.

### D6. Datalog and recursion

`DatalogEngine::step` keeps its interface. Inside, each stratum's rules, L4 since P6, go
through the same rewrite: a relation is `Distinct` over the union of its rules.

A recursive stratum runs in nested time, as Deem's does: a row keeps the rounds its derivations
enter at, and is in round r while their sum up to r is positive. A deletion then removes a
cycle that only supports itself, with no stratum evaluated again. Evaluating again stays as a
choice of the planner where it is estimated cheaper, and the plan says so.

SQL's WITH RECURSIVE uses the same rule for UNION. UNION ALL is a gap.

### D7. Changes of tables

Captured where rows are written: `insert`, `update` and `remove` append (row, w) to the
statement's change of the table, if a view reads it. The log spills like any intermediate. A
cascade's and a trigger's writes are in it, as they go through the same calls. TRUNCATE and a
table's rewrite (ALTER COLUMN TYPE) refresh the view.

The difference of two snapshots (C17) would serve a consumer that lags behind. It waits for
SWMRStore's redesign, and nothing here depends on it.

## 3. Laws

- **L1.** `batch(D ⊕ Δ) = incremental(batch(D), Δ)`: after each of a sequence of random changes,
  the maintained view equals its query, as multisets. Sequences of many steps: a single step
  does not catch a state read before it was written.
- **L2.** `Δ` then `−Δ` restores the view and every state, row for row.
- **L3.** The step's L4 is well-formed (`l4::verify`), as every rewrite's result.
- **L4.** A state has no row of weight 0 and none of negative multiplicity.
- **L5.** A statement that fails, and ROLLBACK TO, leave the view and its states as they were.
- **Corpora.** L1 for SQL: each query of the regression inputs the rewrite takes, over random
  changes of its tables; the gaps counted by node, a number a test pins. For Datalog:
  `datalog-dbsp` as it is, and Soufflé's results as the independent check.

## 4. Steps

Each leaves the suite green and states its costs.

1. **N1. The rewrite without state.** `lib/core/l4_delta`: `Filter`, `Map`, `FlatMap`, UNION ALL,
   inner joins. L1 to L3 on a harness that keeps the output in memory.
2. **N2. Capture and the view.** D7, the option, the end of a statement, the output as a
   multiset in the view's table; pg_dump's round trip.
3. **N3. State.** `Reduce`, `Distinct`, set operations, anti and outer joins; hidden tables; L4
   and L5; REFRESH.
4. **N4. Datalog's strata without recursion** through the rewrite; the counting of I3 removed.
5. **N5. Nested time**; continuation and recomputation of I3 removed; WITH RECURSIVE.

M6's first part is done when I3's code is gone and both corpora hold L1.

## 5. Costs

Instruction counts by `perf`, on `build/release`, before and after:

| Probe | What it guards | Bound |
|---|---|---|
| plain insert, update, delete (`sql_bench`) | a table no view reads | no change (within 0.1 %) |
| an insert into a table with one incremental view: a filter; a join by an index; a group's sum | a step's cost | measured at N2 and N3; reported against REFRESH at 10k, 100k and 1M rows |
| `cep_bench`, 1 and 100 events a step | Datalog's step (3.07 and 2.27 µs an event with the JIT, 2026-12-05) | not over 10 % at N4 |

The last is the risk: today's counting terms are compiled for their shape, and a rewrite's step
carries `w` as a column and consolidates. If N4 is over its bound, it stops there and the
numbers come back to the user before anything of I3 is removed.

## 6. Questions

- **Q1. DBSP first, or the columnar engine?** *Recommended: DBSP.* It removes the one part of
  the engine that contradicts the architecture (I3), and it tests L4 as a source of rewrites
  before a second engine depends on it. The columnar engine is the larger gain for analytical
  queries, and the larger work.
- **Q2. When does a view follow: at the end of each statement, or at COMMIT?** *Recommended: the
  statement.* A transaction reads its own changes, as with an index. At COMMIT is cheaper for a
  transaction that writes one row many times, but its own reads of the view would be stale.
- **Q3. The option's form**, `WITH (incremental = true)`. *Recommended.* The alternative, a
  keyword (`CREATE INCREMENTAL MATERIALIZED VIEW`), is a grammar PostgreSQL does not have.
- **Q4. SQL before Datalog** (N2 and N3 before N4)? *Recommended: yes.* SQL gains a feature,
  while Datalog's step works today and only changes its inside.
