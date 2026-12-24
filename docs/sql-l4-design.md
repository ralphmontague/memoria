# L4: the logical algebra between the binder and the engines (M5)

Status: draft 2026-12-24, decided under the standing instruction (nothing built). Stage M5 of
[sql-architecture-design.md](sql-architecture-design.md): "L4 between the binder and the row
engine. Planning moves out of the binder into `sql-core`; the row engine plans L4 into its
`Plan`. Datalog's front end lowers to the same L4." Exit: SQL and Datalog meet at L4; the binder
has no access-path choice.

L4's form is decided there (A3, A7, A8, Q4): a logical algebra over Z-sets, an operator DAG with
`LetRec`, its n-ary join a conjunctive block, every `LetRec` binding naming its merge. This
document says how the code gets there, in steps that each keep the suite green.

## 1. What exists (2026-12-24)

- **The binder plans.** `lib/analyze/from.cpp` (2.2k lines) holds all of it, about 1.3k lines:
  - `Binder::from_clause` flattens FROM into units and WHERE into conjuncts;
  - it picks each unit's access path (`choose_index`, `choose_part_read`, `gin_read`, an
    external relation's `best_pattern`);
  - it orders the joins greedily, choosing `bind_join` (an index nested loop) or a hash
    `join` at each step;
  - it places each conjunct when its units are joined;
  - `from_item`'s LEFT JOIN may become a `bind_join` too.

  The session picks UPDATE and DELETE's target access path itself (`dml.cpp`, `choose_index`).
- **The binder's output is the row engine's `Plan`** (`lib/exec/exec.hpp`: one tagged struct,
  23 `PK` kinds, `shared_ptr` children) with `BExpr` scalars. No tree is written for an
  ordinary query; L3 trees exist for stored queries only (M3).
- **No decorrelation.** A subquery is a nested `Plan` inside a `BExpr`, run per correlation
  frame and cached (`SubCache`).
- **No statistics.** The estimates are `Table::size_hint` (a row count kept by storage) and the
  fixed factors of `choose_index`. Unknown inputs count as 1000 rows.
- **Top-N, hash or nested loop, grace hash and spills** are decided by the executor at run time,
  not by the binder.
- **Datalog** (`ee::Program`, `ee::analyse` into strata) is planned by
  `DatalogEngine::compile_rule`. That function orders a rule's literals greedily by their bound
  columns and builds the same `Plan` kinds (plus `lookup`, `extend`, `range`, `apply`), run by the
  same `sql::run`. Its incremental mode (I3, counting) is to be replaced in M6 (A7).

## 2. Decisions

### L1. L4 is a Writ schema of its own, `lib/ir/l4.logos`

L4's nodes are Logos `pub schema` items in sql-ir, like L2 and L3 (A4). Their C++ views are
generated (`sql-ir-update`), and a document is a DAG by ids.

**Relations:**

| node | meaning |
|---|---|
| `Get(source)` | a table (its RID), a CTE binding, a worktable, an external relation, a Datalog relation |
| `Constant(rows)` | VALUES; one row of no columns for a FROM-less query |
| `Map(input, scalars)` | appends computed columns |
| `Filter(input, preds)` | |
| `Project(input, cols)` | keeps and orders columns |
| `Join(inputs, preds, equivs)` | the conjunctive block: inner joins of n inputs, their conditions, the equivalence classes of their equalities. Its order is not given: choosing one is planning |
| `OuterJoin(kind, left, right, pred)` | LEFT, RIGHT, FULL: not a block (their order is fixed) |
| `Reduce(input, keys, aggs)` | GROUP BY; DISTINCT is a `Reduce` without aggregates |
| `Window(input, specs)` | |
| `FlatMap(input, fn)` | set-returning functions in FROM and in a select list, JSON_TABLE |
| `Union(inputs)`, `Negate(input)`, `Threshold(input)` | Z-set sum, sign, positive part: UNION ALL; EXCEPT and INTERSECT [ALL] as their sums (A7, principle 1) |
| `TopK(input, order, limit, offset, ties)` | an ORDER BY with a LIMIT inside a query (a subquery's, a CTE's) |
| `Apply(input, inner, kind)` | a correlated subquery or LATERAL: `inner` read per row of `input` (kind: lateral, exists, in, scalar, array) |
| `LetRec(bindings, body)` | WITH RECURSIVE and a Datalog stratum; each binding names its merge (A8: `set`, `bag`; `lattice` refused by the verifier) |

**The envelope** (A7, principle 5) is the root's, not an operator: `Result(body, order, limit,
offset, ties, locking)`. ORDER BY, LIMIT and FOR UPDATE of the query's top level are there.

**Scalars** are L4's own: `Col(i)` (an input's column by position), `Outer(depth, i)` (an
`Apply`'s outer row), `Lit(type, value)`, `Param(n)`, `Call(function, args)` (a function by its
catalog id or built-in id, resolved), `Op`, `Cast(type, how)`, `Case`, `Agg` (in `Reduce` only),
`Sub(relation)` (a subquery not yet made an `Apply`). A scalar's type is in the node. Every node
carries its source location (A4, `ORIGIN`).

*Why not L3's expressions:* L3 names columns by range and name for the catalog's stored trees.
Its consumers want names that survive a rename. L4's consumers want positions.

### L2. The verifier and the printer come first

`l4::verify(doc)` checks:
- arities: a `Col(i)` within its input's columns;
- the types of a node's columns;
- a `LetRec` binding's merge;
- `Apply`'s depth;
- that a DAG has no cycle outside `LetRec`.

A violation is an internal error (A7, principle 2). It runs between passes in the dev build and
in the tests, and not in release.

`l4::print(doc)` gives a stable text for golden snapshots and the tests.

### L3. The migration's law: lifting and lowering keep the plan

Stage M4 moved a tree a family at a time behind a law over the regression inputs. M5 does the
same with `plan_fingerprint` (already the Q2 round trip's measure):
- `lift(Plan) → L4`: the binder's plan, read back as L4 (a test-only bridge, and the first
  step's producer);
- `lower(L4) → Plan`: the row engine's planner.

The laws:
- **L3a:** `lower(lift(p)) ≡ p` for every plan of the regression inputs, before planning moves.
- **L3b:** after planning moves, `lower(lift_logical(p)) ≡ p`. `lift_logical` forgets the chosen
  join order and access paths (a `Join` block, a `Get` with its conjuncts), and the planner
  chooses again.
- **L3c:** when the binder makes L4 itself, `lower(bind(q)) ≡ old_bind(q)`.

Each law stands until the old path is deleted.

### L4. Where the decisions go

- **Access paths and join order go to the row engine's planner** (`engine-row`: L4 → `Plan`), as
  `from_clause` makes them today. That covers B-tree, GIN, partitions, external patterns,
  `bind_join` against a hash `join`, and the greedy order. They are interleaved: an index
  nested loop is chosen while ordering. So they move together, unchanged (law L3b).
- **`sql-core`** (a new module, `lib/core/`) holds L4's verifier, printer and rewrites. M5's
  rewrites are the ones the binder does in passing today:
  - flattening inner joins into a block;
  - pushing a conjunct into the block;
  - `count(*)` of a whole table.

  Join order moves into core (cost on access patterns and estimates, A5) when a second engine
  needs it (M6). Until then it is the row planner's.
- **Decorrelation is not in M5.** `Apply` keeps today's run-per-frame semantics. Decorrelation
  is a later L4 → L4 rewrite in core, measured on its own.
- **Statistics are not in M5.** The planner uses `size_hint` and the fixed factors, as now.

### L5. Datalog lowers to L4

`ee::Analysed` → L4:
- a rule becomes a `Join` block of its atoms (a negation an anti `Apply`, a constraint a
  predicate, an aggregate a `Reduce` under an `Apply`), then the head's `Project`;
- a stratum's rules are a `Union`;
- a recursive stratum is a `LetRec` of merge `set`.

The row planner plans each block, replacing `compile_rule`'s literal order. Semi-naive
evaluation stays `engine-datalog`'s: it plans each block once per delta literal (A7, principle
3: one program, translated). The counting incremental mode (I3) is left as it is and replaced
in M6.

### L6. The module graph changes last

Until the binder makes L4 for every statement, `sql-analyze` still includes `sql-exec` (the
`BExpr` it builds for a subquery's frame, a function's call). The last step moves `sql-exec`
above `sql-core` in `scripts/sql-modules.py`'s ORDER. The binder includes no `lib/exec` header
any more, and the check (`ctest -R sql.modules`) holds it.

### L7. Costs

A prepare gains a pass: L4 written, verified (dev only), lowered. Budget: within **5%** of M4's
end on the probes (prepare-insert 44.18, point 125.46, join3 511.67, ddl 820.35, update 70.47,
view 224.81 M), measured at each step. A step over budget stops the plan until it is paid back.
A query's run is unchanged: the `Plan` is the same (law L3).

## 3. Steps

| step | what | exit |
|---|---|---|
| P0 | **Measures.** The share of planning in a prepare (callgrind of the six probes: `from_clause`, `bind_query`); a Writ document's cost per prepare (M0's numbers). | numbers here |
| P1 | **L4's schema, verifier, printer** in sql-ir and a new `lib/core/` (OBJECT library, sql-core in the module list). A law suite on hand-made documents. | `sql.ir.fresh`; the verifier's tests |
| P2 | **`lift` and `lower`, mechanical**: every `PK` kind lifted to L4 with its decisions kept (an annotated `Get`, an ordered `Join`), `BExpr` lifted to L4 scalars and lowered back. | L3a over the regression inputs |
| P3 | **Planning moves**: `from_clause`'s choices become the row planner's, and `lift_logical` drops them. UPDATE and DELETE's target read goes through it too. | L3b; the binder calls no `choose_*` |
| P4 | **The binder makes L4**, a part at a time: FROM and WHERE (blocks), then SELECT's pipeline (Reduce, Window, TopK, Result), set operations, CTEs and `LetRec`, subqueries (`Apply`, `Sub`), set-returning functions, DML's reads. `lift` is deleted when nothing calls it. | L3c per part; D6 within L7 |
| P5 | **Scalars**: the binder writes L4 scalars, and the row engine compiles them to `BExpr`. The binder builds no `BExpr`. | the binder includes no `exec.hpp` |
| P6 | **Datalog lowers to L4** (L5); `compile_rule` deleted. | the Datalog suites; mdatalog's outputs unchanged |
| P7 | **The module graph**: `sql-exec` above `sql-core`; `sql.modules` checks it. | M5's exit |

P4 and P5 are the bulk (the binder's expressions and pipeline, about 12k lines). P1 to P3 come
first because they build the schema and the planner against the plans that exist, and the law
checks them before the binder changes.

## 4. Open questions

- **Q1.** `EXPLAIN` of L4 (a `FORMAT L4` option, or a function) for users, or for the tests
  alone. Proposed: the tests alone until a user asks.
- **Q2.** A prepared statement keeps its L4 document (for a replan when the estimates change,
  for EXPLAIN), or only the `Plan`. Proposed: only the `Plan` in M5. Keeping the document costs
  memory per statement, and nothing replans yet.
