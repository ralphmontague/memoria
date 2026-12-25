# SQL: the cost of a prepare after L4

Status: C1 and C2 built 2026-12-25, K and D to come; the order is the user's ("everything to L4, optimise later", then
the plan below). C1 and C2 first, D and K after, each measured on its own.

M5 made L4 the binder's only representation and accepted its price
([sql-l4-design.md](sql-l4-design.md), S4): a prepare costs +34% (point), +27% (join3), +42%
(view). This document pays it back:

| Step | What | Whom it helps |
|---|---|---|
| C1 | a text is parsed once per Query and per Parse | every statement msqld runs |
| C2 | a session keeps the parse and the plan of a text it saw before | a statement repeated |
| D | a handle keeps its node's type and key | a prepare that is not repeated |
| K | keys are numbers, not texts | the same |

## What there is

- `Database::prepare` parses and binds. A `Statement` runs any number of times, and binds
  again when the catalog's version changed since its bind.
- msqld parses a Query's text to see its statements, then gives each one's text to `prepare`,
  which parses it again. Parse does the same.
- **Only a SELECT is bound at prepare.** INSERT, UPDATE, DELETE and MERGE bind when they run,
  at every run, a prepared statement's too. C2 saves them the parse and not the bind; keeping
  a DML statement's bind is a step of its own, to be measured before it is proposed.

## C1: one parse

`Database::parse(text)` gives the statements and `Database::prepare(StmtP)` takes one of them.
A statement that is the whole script (one statement at place 0) is used as it was parsed.
Another one is parsed from its own text, as today: its places and `?` numbers are the
script's, not its own.

## C2: a session's plans

`PlanCache` (`lib/session/plan_cache.{hpp,cpp}`), one an `Engine`. An entry is a text, its
parse and, for a SELECT, up to two bound `Prepared`s.

**A plan is lent, not shared.** A `Prepared` holds its run (rows, pools, a producer's fiber),
so two statements never use one at once. `prepare` lends the entry's plan. When its last
holder lets it go, the run's state is freed (the rows, the pools, the producer and with it
the snapshot) and the plan can be lent again. A statement of the text made meanwhile takes or
makes the second plan; one more is bound on its own and is not kept. Two, because in a
transaction the extended protocol's unnamed portal holds its statement until the next Bind,
after the next Parse of the same text: with one plan, a driver that never names its
statements would find it always held.

**When a plan is lent.** All of these hold, or the statement is bound afresh:
- the text and the declared parameter types are the same;
- the catalog's version is the one it was bound at, compared after `refresh()`. The version
  only grows within a session: DDL, another session's commit, a rollback, `SET search_path`
  and a change of roles each raise it. This is the check a prepared statement's re-plan has;
- the settings are the ones it was bound under. The binder reads none itself, but it folds a
  literal's cast, and `extra_float_digits` reaches that. So all are compared, except those
  that cannot reach a bind: `application_name`, `transaction_*`, and a client's own (a name
  with a dot the engine does not know, `app.user_id`), which a client may set in each
  transaction.

**What is not kept**: a SELECT whose bind gave notices (they belong to each parse), one with a
data-modifying CTE (its statements hold runs of their own), a script of several statements, DDL
(seldom repeated, and its parse is the largest), a statement that failed.

The time is no input: the engine refuses `'now'` and `'today'` as literals, and `now()` is a
call, evaluated at the run.

**What is admitted**: a text seen twice. The first time only its hash is kept, in a ring of
256. A client that writes its values into the text would otherwise fill the cache with plans
nobody asks for again. At most 32 texts of at most 8 KiB each; the least recently used goes.

`Database::set_plan_cache(size_t texts)` sets the limit, 0 turns it off: for the probes of a
cold prepare, and for an embedder that counts its memory.

### Laws

- **PC1**: a plan lent is the plan a fresh bind makes. `PlanCache::on_lend`, when a test sets
  it, is given the lent `Prepared` and a fresh one of the same text
  (`tests/unit/plan_cache_law.hpp`). Over the regression inputs, run once for this law and
  M5's L3 together, each SELECT is prepared until its plan is lent: the plans' texts, names,
  types and parameters are equal, but for what a run leaves (compiled code, an index's place).
- **PC2**: a cached statement sees what an uncached one would: tests for DDL, a rollback of
  DDL, another session's DDL, `search_path`, a temporary table over a table, roles and
  policies, a setting that a folded cast reads.
- **PC3**: nothing of a run outlives its statement: an unfinished SELECT's snapshot is let go
  when the `Statement` goes.

### C1 and C2 as built (2026-12-25)

M instructions for 1000 prepares (`sql_bench`, `prepare-X` with the cache off, `reprepare-X`
with the text seen before):

| probe | a new text | a text seen before |
|---|---|---|
| point | 139.79 | 1.64 |
| join3 | 553.21 | 1.66 |
| view | 266.54 | 1.64 |
| insert (its parse alone) | 38.09 | 2.35 |
| update (its parse alone) | 61.74 | 2.35 |

The cold prepare costs what it did. Through msqld, thousands of instructions a query, the
server's whole work (`perf stat` on the process, one client, a memory store; the machine was
busy, so to a few percent):

| `SELECT s FROM a WHERE id = 5` | a new text | the same text |
|---|---|---|
| a simple Query | 336 | 199 |
| Parse, Bind, Describe, Execute, Sync, unnamed | 475 | 319 (216 in a transaction block) |
| `UPDATE a SET s = 'y' WHERE id = 5`, a simple Query | 758 | 723 |

So for a SELECT the prepare is no longer the larger part of a short query, and for an UPDATE
it never was.

**Memory** (`sql_bench 1000 plan-memory`, malloc's bytes a text): point 8 KiB, view 14, join3
20, an INSERT or an UPDATE 1. A session that repeats 32 SELECTs like these holds 0.25 to 0.6
MiB, twice that at most when each has its second plan. An idle session of msqld is 46 KiB
(docs/msqld-cache-budget-design.md), so a server of thousands of sessions may want a budget
for them all; there is none yet.

## D and K

After C2, with a profile of the cold prepare.
