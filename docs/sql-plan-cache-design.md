# SQL: the cost of a prepare after L4

Status: built 2026-12-25 (C1, C2, K, then P and M; D dropped, by its profile). The order is the user's
("everything to L4, optimise later", then the plan below): C1 and C2 first, K and D after,
each measured on its own.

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
(docs/msqld-cache-budget-design.md); a server bounds its sessions' plans together (M, below).

**A DML's bind is not kept**, and need not be: in the repeated UPDATE above, profiled through
msqld, `Binder::bind_over_table` is 3.4 % of the instructions. A third of them are the table
leaf's run-length sequence written again when the row is taken out and put back
(`SSRLERunCommonTraitsBase::merge` 17 %, `compactify_runs` 8, `ssrleseq::ReindexFn` 6,
`as_vector` 4, their own). That is where an UPDATE of one row can be made cheaper.

## K and D

The cold prepare's instructions by what they do (perf on `prepare-point` and `prepare-view`,
2026-12-25, after C2):

| | point | view |
|---|---|---|
| the parse | 23 % | 21 % |
| Writ (documents, maps, sequences) | 13 % | 13 % |
| malloc and free | 11 % | 12 % |
| the binder's own | 8 % | 9 % |
| L2 written | 7 % | 7 % |
| nodes' keys (K) | 6 % | 6 % |
| L4 nodes written | 4 % | 5 % |
| L4 nodes read: type, kind (D) | 3 % | 4 % |

So K and D are worth a tenth of a cold prepare at most, with what malloc and memcpy they
cause. K goes first, being the larger.

### K: a node's key a number (built, 2026-12-25)

A node's key says which nodes are one expression: a GROUP BY item in the select list, a
window's partition, an index's expression. It is a text made of its operands' texts, so a
tree of depth d copies its leaves' keys d times, and L4 stores each copy.

- **The key is a 64-bit hash** of what the text has: the kind, type, payload, flags,
  collations and the operands' keys. L4's `key` is `Option<u64>`; 0 is none.
- **Equal is still exact**: `same_node(a, b)` is equal keys, then equal texts, the text being
  made then by the function that makes it now (`key_text`). Unequal keys, nearly all the
  comparisons, cost one compare; a collision cannot make two expressions one.
- **A node that equals no other** (`own_key`: random(), a volatile function's call) has the
  key's top bit and a number of its document's, no address. Its text has that number too. A key
  computed has the top bit clear.
- **A subquery** is not in the hash, as its identity is an address; the text has it, so two
  nodes over different subqueries differ as before. The keys of a plan are then the same in
  each bind of a text.
- **A user function** is in the hash and the text by its OID. Today its key gets the OID after
  `set_key`, and a node remapped later loses it.
- **An index's expression** (`GinIndex`) is matched across documents, by the text.

Checked: the 44 172 plans of the regression inputs are the same but for their keys before and
after; a plan's text has no address any more, so `scripts/sql-plans-diff.py` and PC1 compare
it as it is.

M instructions for 1000 cold prepares:

| probe | text keys | numbers | |
|---|---|---|---|
| point | 139.79 | 132.44 | -5.3 % |
| join3 | 553.21 | 521.99 | -5.6 % |
| view | 266.54 | 250.29 | -6.1 % |

A kept plan is 3 to 4 % smaller too (point 7.8 KB, view 13.4, join3 19.3).

### D: a node's type and kind in the handle (dropped, 2026-12-25)

The binder reads a node's type from its document at each `get_type()`, which looked like a
cost of L4 worth removing by keeping it in the handle. The profile says otherwise:
`get_type()` is 1.2 % of a point SELECT's cold prepare and 1.5 % of a view's, `get_kind()`
0.4 and 0.5 %. Handles of one node are many, and a type set through one would have to reach the
others. A percent does not pay for that.

## P: the parse

38 000 instructions for `SELECT s FROM a WHERE id = $1`, 29 % of its cold prepare
(2026-12-25, after K; perf with call stacks on `prepare-point`), by what they do:

| | |
|---|---|
| the grammar's rules (generated) | 32 % |
| the tree's reader (`Lower`) | 23 % |
| L2 written | 12 % |
| Writ: documents, their pool, maps, strings | 11 % |
| `check_nesting`, `blank_nested_comments` | 6 % |
| malloc and free | 5 % |
| the lexer | 4 % |
| the rest | 7 % |

No function has more than 6 % of it. The lexer is a DFA with its tokens kept, a rule's
alternatives are chosen by the next token, so what is left in the rules is their number:
twelve levels of precedence an operand, sixty kinds of statement. Two trees are made, the
grammar's and L2; to make L2 at once is another generator, not an optimisation.

*Since 2027-01-01 `check_nesting` is gone: the parser does not recurse on the stack
([heap-stack-design.md](heap-stack-design.md), 10).*

So one thing is done here: `check_nesting` takes 45 instructions a byte, as it asks libc for
each byte's class and compares each word with twenty others. The word goes into a number and
the classes of bytes into a table. A repeated text pays for none of this (C2). Compared with
the version before on 483 000 texts (the repository's SQL, pieces of it, random words, 11 916
of them too deep): the same depths.

M instructions for 1000 cold prepares:

| probe | before | after | |
|---|---|---|---|
| point | 132.44 | 129.92 | -1.9 % |
| join3 | 521.99 | 514.72 | -1.4 % |
| view | 250.29 | 246.47 | -1.5 % |
| insert (its parse alone) | 38.09 | 36.52 | -4.1 % |
| update (its parse alone) | 61.74 | 59.56 | -3.5 % |

## M: one budget for the plans of a server's sessions (built, 2026-12-25)

A session's plans take up to 0.6 MiB, twice that with second plans, and nothing bounded their
sum: 1000 sessions of msqld could hold a gigabyte.

`PlanBudget` is a limit in bytes and what is taken of it, two atomics; every session's
`PlanCache` of a server has the same one. An embedded `Database` has none, and keeps the
bound of 32 texts alone.

- **What is counted**: an entry's text and parse, and each plan kept, by the nodes the
  plan has and a constant for the structures around them. A plan given up while lent is its
  statement's from then on and is not counted.
- **A plan is kept when its bytes can be taken.** When they cannot, the session gives up its
  own texts, the least recently used first, and takes again. When it has none left the
  statement runs as an uncached one does, and the budget is marked `pressed`.
- **Plans nobody asks for go to those who ask.** A session cannot touch another's cache, which
  is its thread's. So each thread of msqld, once a second and only when the budget is pressed,
  gives up the texts its idle sessions did not use for 10 seconds, each session's oldest first,
  until an eighth of the budget is free. The time is a number the tick writes, so a
  statement reads no clock.
- `msqld --plan-cache-budget MiB`, 64 by default; 0 keeps no plans.

**Laws**:
- **PC4**: what is taken is the sum of what the caches hold, and never more than the limit; it
  is 0 when the sessions are gone.
- **PC5**: a statement's result does not depend on the budget (PC1 and PC2 with a budget of a
  few plans).
- **PC6**: under pressure, a session that asks gets a place within a tick after others have
  been idle for 10 seconds.
- An entry's estimate is within a factor of two of malloc's bytes. Measured (`sql_bench 1000
  plan-memory`, bytes a text, malloc's and counted): point 7 799 and 7 182, join3 19 380 and
  16 854, view 13 444 and 12 466, an INSERT 1 074 and 648, an UPDATE 1 083 and 669.

Seen through msqld with a budget of 1 MiB: eight sessions fill it with 32 texts each and go
idle, a ninth repeats a join. For the first seconds a query costs it 234 000 instructions, its
plan made each time; once the others had been idle for 10 seconds, 110 000, as with a budget
of 64 MiB from the start.
