# L4: the logical algebra between the binder and the engines (M5)

Status: built (P0 to P7, 2026-12-25); drafted 2026-12-24, decided under the standing instruction; Q1, Q2 decided by the user the same day. P0 measured, P1, P2 and P3 built the same day; P4 measured over budget (+35% or more) alone; the user approved on 2026-12-25 a fixed-layout Writ record (Logos's work) and one budget for P4 and P5 together (an estimated +2-3%); S1, S2 and S3 of that step built 2026-12-25; the record was declined by Logos's user the same day, and the user decided to go on with L4 alone and optimise after ("After S3"); S4 built the same day: S4a (L4 the only representation), S4b (no `lift`), S4c with P7 (the binder without `exec.hpp`, sql-exec above sql-analyze); P6 built 2026-12-24. Stage M5 of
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
  `DatalogEngine::compile_rule` (until P6). That function orders a rule's literals greedily by their bound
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
view 224.81 M; the base of 2026-12-25 is in "What P4 and P5 cost together"), measured at each step.
A step over budget stops the plan until it is paid back. P4 and P5 share one budget, judged at
P5's end on the fixed-layout Writ record (the user, 2026-12-25; the record was declined later that
day: "After S3").
A query's run is unchanged: the `Plan` is the same (law L3).

## 3. Steps

| step | what | exit |
|---|---|---|
| P0 | **Measures** (done 2026-12-24: section 4). The share of planning in a prepare (`perf record` of the six probes, the user's choice over callgrind: `from_clause`, `bind_query`); a Writ document's cost per prepare (M0's numbers). | numbers here |
| P1 | **L4's schema, verifier, printer** (built 2026-12-24: below) in sql-ir and a new `lib/core/` (OBJECT library, sql-core in the module list). A law suite on hand-made documents. | `sql.ir.fresh`; the verifier's tests |
| P2 | **`lift` and `lower`, mechanical** (built 2026-12-24: below): every `PK` kind lifted to L4 with its decisions kept (an annotated `Get`, an ordered `Join`), `BExpr` lifted to L4 scalars and lowered back. | L3a over the regression inputs |
| P3 | **Planning moves** (built 2026-12-24: below): `from_clause`'s choices become the row planner's, and `lift_logical` drops them. UPDATE and DELETE's target read goes through it too. | L3b; the binder calls no `choose_*` |
| P4 | **The binder makes L4** (goes on with P5, one budget: the user, 2026-12-25; the way S1-S4 below, not this row's parts), a part at a time: FROM and WHERE (blocks), then SELECT's pipeline (Reduce, Window, TopK, Result), set operations, CTEs and `LetRec`, subqueries (`Apply`, `Sub`), set-returning functions, DML's reads. `lift` is deleted when nothing calls it. | L3c per part; D6 within L7 |
| P5 | **Scalars**: the binder writes L4 scalars, and the row engine compiles them to `BExpr`. The binder builds no `BExpr`. | the binder includes no `exec.hpp` |
| P6 | **Datalog lowers to L4** (L5; built 2026-12-24: below); `compile_rule` deleted. | the Datalog suites; mdatalog's outputs unchanged |
| P7 | **The module graph**: `sql-exec` above `sql-core`; `sql.modules` checks it. | M5's exit |

P4 and P5 are the bulk (the binder's expressions and pipeline, about 12k lines). P1 to P3 come
first because they build the schema and the planner against the plans that exist, and the law
checks them before the binder changes.

### P1 as built (2026-12-24)

`lib/ir/l4.logos` (category `0x0004`), its views `lib/ir/l4_ir.hpp` (`sql-ir-update`,
`sql.ir.fresh`); `lib/core/` the module `sql-core` (`MemoriaSqlCore`), between sql-catalog
and sql-exec in `scripts/sql-modules.py`'s ORDER; `tests/unit/sql_l4_test.cpp` the verifier's
rules on hand-made documents, each with its message, and the printer's text.

What the schema settles that L1 left open, each to keep P2's lift and lower mechanical:
- **A document's environment.** L4 is transient (Q2), so what it names outside itself is the
  engine's, by index: a literal's value (`Lit(v)`), a table, a function, an external relation,
  JSON's resolved specifications, the planner's GIN and partition reads. Values are not
  encoded into the document (no cost of their texts, as P0 asked). The verifier and the printer
  need none of them; the printer names them by the caller's functions.
- **Types** are a `SqlType` packed in an `i64`; `identity` drops the collation, which is not a
  column's type (SqlType's `==`).
- **`Map(input, scalars)`** is the general projection: its columns are its scalars. A plain
  projection is a `Map` of `Col`s; there is no separate `Project`.
- **`Join(kind, inputs)`** holds the outer joins too: `kind` left, right or full takes two inputs
  in order, inner and cross n. No separate `OuterJoin`.
- **`Distinct(input, on)`** stands apart from `Reduce`: DISTINCT ON keeps each group's first row,
  every column, which a `Reduce` does not express.
- **`TopK`** is ORDER BY with OFFSET and LIMIT; `presorted` says its input is in its keys'
  order already (a LIMIT alone; its keys WITH TIES').
- **`SetOp(op, all, inputs)`** keeps SQL's set operations as the row engine runs them. The
  Z-set forms (`Union`, `Negate`, `Threshold`) come with the engine that needs them (DBSP, M6),
  as a core rewrite; encoding them now and matching them back costs and gains nothing in M5.
- **`LetRec(bindings, body)`**: a `Binding(work, merge, init, step)` read by `Get(work)`; no
  body: the one binding's rows (WITH RECURSIVE's recursive union).
- **Scalars** keep the run-time details a `BExpr` has (a built-in function's number, an index,
  NOT, a flag, the collation's details, the canonical text and a column's name) in optional
  fields, so that lowering gives back the same `BExpr`. `Slot` is the binder's place-holder of
  an aggregate, a window function or a set-returning function.

### P2 as built (2026-12-24)

`lib/exec/l4_row.{hpp,cpp}`: `RowEnv` (a document's environment as the row engine holds it),
`lift(Plan) → L4`, `lower(L4) → Plan`, `plan_diff` (every field of every node and expression;
an object by its identity, a value by its bytes), `verify_l4`, `l4_text`. A lift that meets a
field its L4 node does not keep fails, naming it ("L4 lift: a scan node's pred, which L4 does
not keep"), so a field is not lost in silence.

The law L3a is `Binder::check_l4` (tests): each plan `bind_query` makes is lifted, verified and
lowered back, and `plan_diff` is empty; `tests/unit/sql_m5_test.cpp` runs the regression inputs
(182 files, 23 487 statements) under it: 47 315 plans, all held. Nearly every plan is made by
`bind_query`; UPDATE and DELETE's target read is the session's (P3).

What the corpus taught the schema: a call keeps a value besides its arguments and scalars
(a domain check's domain and its constraints' texts: `Call.v`, `Call.items`), and a domain
check's CHECKs are over a row of its value alone (`Call.scoped`, which the verifier scopes).
The verifier's type rules held as written: a relation that keeps its input's columns has their
types, a collation aside.

Cost: none; the law is off outside the tests (probes 44.19 / 125.51 / 511.68 / 820.19 /
70.47 / 224.88 M, M4's end within 0.05%).

### P3 as built (2026-12-24)

`row_planner.{hpp,cpp}` (`lib/analyze` until S4c, then `lib/exec`), the row engine's planner, has no binder in it. Its inputs
are plans and predicates:
- `plan_block(st, units, conjuncts, width)` plans an inner join block. It covers what
  `from_clause` did after binding: each unit's access path (B-tree, GIN, a partitioned table's
  leaves, an external relation's pattern), the greedy order with bind joins and hash joins,
  each conjunct's place, LATERAL units, and the canonical column order.
- `plan_outer_join(st, kind, l, r, cond, lo, mid, width)` covers what `from_item` did for a
  join of two inputs in order: hash keys, and a LEFT join by an index or by partitions.
- `plan_target_read(st, t, where)` is UPDATE and DELETE's target read, which the session
  calls.
- `choose_index`, `choose_part_read`, `gin_read`, `table_rows`, `column_ranges` and
  `column_equalities` moved there with them.

The binder binds the FROM items and calls these two functions; it calls no `choose_*`.
`l4_row` moved to `lib/analyze` beside the planner, because lowering an unplanned join plans
it (`RowEnv::st`). The planner moves to the row engine at P7.

The schema gained the unplanned join:
- `Join.unplanned`, with `preds` for a block's conjuncts and `pair` for an inner join inside
  an outer one;
- an `Apply` without input, which is a block's LATERAL unit, its frame over the block's row.
  The verifier scopes that frame.

L3b is `Binder::bind_query_l4`. While a query binds, a thread-local `BlockLog` records each
block and each outer join as given to the planner, keyed by the plan it became. `lift(p, env,
log)` lifts those nodes unplanned, so their decisions are forgotten, and `lower` plans them
again. Over the regression inputs: 47 315 plans, 47 309 of them planned again, all held.
`plan_diff` compares the planner's GIN and partition reads by their contents, since they are
made anew. It compares an expression's key with its subqueries' plan addresses left out
(`set_key`'s `s0x...`), since the subqueries themselves are compared under `.sub`.

Cost: probes 44.18 / 125.45 / 513.70 / 820.53 / 70.46 / 224.94 M. join3 is +0.4%, the rest
are unchanged.

### P6 as built (2026-12-24)

`lib/datalog/dl_l4.cpp` writes a rule as L4: its head a `Map` over its body, a `Join` with
`dl` (`lits`: each input's literal).
- **The body's row** is each positive atom's columns in the body's order, then the columns
  that assignments, ranges and aggregates compute.
- **A variable's value** is its first atom column. Another occurrence in an atom is a
  predicate `Col = Col` (Datalog's `=`), which the planner reads as one variable (a union
  of the columns' classes).
- **A variable no atom binds** is bound by an `Apply` without input, found in the order
  Datalog's evaluation would bind it: `X = e` over a `Map`, `X = range(...)` over a
  `FlatMap`, an aggregate over a `Reduce` of its own body (its outer variables its frame,
  its witnesses columns).
- **An atom** with constants or expressions among its arguments is a `Get` of the relation
  by key (`bind_cols`, `keys`). Keys over other columns are an `Apply`'s frame.
- **A negation** is an anti `Apply` (`kind` 5, no columns).
- The schema gained `Get.dl` (a Datalog relation, the environment's), `Join.dl` and
  `Join.lits`, and the anti `Apply`.

The engine writes a rule's document at its first plan and lowers it for each plan: the
base, each delta literal, a counting term, a continuation (`RowEnv::dl`, a `DlMode`; since M6 only the base and the delta literals, `RowEnv::delta_lit`).
- `plan_dl_block` in `row_planner` is `order_literals` ported to units and predicates:
  the delta literal first, then the atom with the most bound columns; constraints,
  negations, assignments, ranges and aggregates as soon as their values are bound.
- An atom takes the new columns read after it. When there are none it is a semi-join (in
  a counting term, a count).
- `compile_rule`, `order_literals`, `hoist` and `aggregate` are gone from
  `datalog_engine.cpp` (−475 lines).

What the corpus taught:
- An aggregate that binds a variable already bound (`Y = min ..., Y = max ...`) is an
  equality, not a second binding.
- A `_` is not a new variable, so a lookup takes only the columns read after it. Taking
  them all cost emp 7%.
- `recompute` plans over relations set aside, so the environment's relations are read at
  each lowering.

The law L5 (`dl_check_l4`, `ctest -R "sql m5"`): every rule of the Datalog corpus (144
programs, 112 run to the end) writes a document that verifies. The Datalog suites hold
(451 tests, mdatalog's outputs and incremental steps unchanged).

Cost (`datalog_bench`, which now has perf's control around `q_run`; `scripts/perf-probe.sh
build/release/benchmarks/datalog_bench NAME`):

| program | before | after | change |
|---|---|---|---|
| tc_chain | 345.61 | 346.07 | +0.13% |
| tc_random | 416.40 | 417.02 | +0.15% |
| tc_symbols | 119.82 | 119.99 | +0.14% |
| emp | 282.55 | 278.80 | −1.3% |

- The plans of the recursive programs are the same node for node. Their +0.13% is a fixed
  cost per program: writing each rule's L4 and lowering each plan.
- emp gains because an aggregate's body reads its frame directly, where before it extended
  its row with the frame's values first.
- SQL's probes are unchanged (44.18 / 125.52 / 514.08 / 820.11 / 70.45 / 225.05 M).

### P4's budget, measured (2026-12-24): over, P4 stops (L7)

P0 set a condition: P4 is measured first on point and join3. The measure here is the nearest
one to "the binder writes L4, the row engine lowers it". After `bind_query`, a temporary
patch in `build/release` lifted the plan to L4 and lowered it back, then used the lowered
plan. The verifier and `plan_diff` were not run. Probes (`scripts/perf-probe.sh`, 1000, 5
runs):

| probe | as built | through L4 | change |
|---|---|---|---|
| prepare-point | 126.39 | 180.59 | +43% |
| prepare-join3 | 514.85 | 679.52 | +32% |
| prepare-view | 225.85 | 337.94 | +50% |

Where it goes (`perf record --call-graph dwarf`, point): `lift` is about 42% of a prepare
without the patch, and `lower` about 19%. Of the lift:
- the Writ writes are about 16 points (`TinyMapView::put`, `make_array`, `make_tiny_map_view`,
  `make_str_in`, the arena);
- the bridge's own checks are about 9 points (`unkept`, the memo maps);
- the rest is the conversion itself.

Of the lower, the Writ reads are about 4 points and building `Plan` and `BExpr` the rest. The
binder writing L4 itself saves the bridge's checks and not much more. Lowering is a second
allocation of the plan the binder used to make once. So the floor is about +35% of a point
prepare, seven times L7's 5%. A step over budget stops the plan until it is paid back (L7),
and P0 asked for the budget to be revisited with numbers. These are the numbers.

What could pay it back, each a decision of its own:
1. **A cheaper Writ node.** The cost is a tiny map per node, a field a put. A fixed-layout
   record for a schema (a bump allocation and stores, reads as loads) would bring writing
   near a C++ struct's cost. That is Logos's work, so ask. Even then, lowering stays (about
   +10–20%).
2. **L4 as an interface, Writ one of its sinks.** The binder emits L4 through a builder
   interface (sql-core). The row engine's sink plans directly on the hot path. The Writ sink
   makes documents for the laws, EXPLAIN, extensions (A6) and other engines. A law holds the
   two equal. The binder still needs expressions of its own to analyse, which is P5's
   question in another form.
3. **A plan cache by statement text** removes parse and bind for repeated statements. It does
   not change the cold prepare that the probes measure.
4. **A larger budget.**

Decided under the standing instruction:
- P4 waits.
- Option 1 is asked of Logos with these numbers. It helps any choice, and L2's writing (6–7%
  of a prepare) gains from it too.
- P6, Datalog lowered to L4, goes on. It is not on SQL's prepare path, and the planner and
  `lower` it needs exist.
- P4's way (option 1, 2 or 4) is the user's decision.

Logos's answer (2026-12-24, measured on a node of L4's shape, 40 nodes a document, `-O3`):
- **Cost now.** A node written and read back costs about 1 900 instructions, about 77 000
  for a document:
  - `make` is ~140 (two arena allocations);
  - a scalar field's `set_x` is ~100 (a u32 wider than 16 bits is boxed, which is one more
    allocation);
  - a 4-element `WSeq<i64>` plus a `&str` is ~700;
  - a field's read through a `Ref` is ~95.
- **Small fixes**, about a day: an unboxed u32, a fast read of an integer, a single
  allocation per map, a key-ordered append, `Seq` from a span. They give 2–3×, which is
  not enough for 5%.
- **A fixed-layout schema encoding** (an opt-in attribute on `pub schema`, the same
  generated API) is feasible. Writes would be ~15–25 instructions a node and a read one load
  a field, 50–100× cheaper. It is a new Writ kind on both producers: an ADR and about a week
  of Logos's work, on Logos's user's approval.

So option 1 means the fixed layout. With it, writing L4 is nearly free and what is left is
lowering, a second allocation of the plan until P5 removes the first.

### What P4 and P5 cost together (2026-12-25)

The +35% above is the price of P4 alone, while the binder still builds `Plan` and `BExpr`.
P5 ends that, so the budget is judged at P5's end. A temporary patch (reverted) measured
the parts, in one binary: `lift`; `lower` once more; and a deep copy of the plan (allocated,
filled, freed), which stands for the construction the binder no longer does after P5. The
Writ share comes from `perf record` (calls into `logos::` and the generated views).

The machine moved to Ubuntu 26.04 (glibc 2.43) that day and the probes have a new base:
43.02 / 115.29 / 476.46 / 812.41 / 69.23 / 203.59 M (insert, point, join3, ddl, update, view),
Datalog 346.59 / 418.14 / 120.08 / 274.82 M (tc_chain, tc_random, tc_symbols, emp). Numbers
before 2026-12-25 do not compare with later ones.

| part, % of a prepare | point | join3 | view |
|---|---|---|---|
| `lift` and `lower`, as measured on 2026-12-24 | +41.9 | +31.0 | +49.9 |
| Writ writes, within `lift` | 11.2 | 8.3 | 13.9 |
| `lower` | 15.3 | 11.5 | 18.9 |
| of it Writ reads | 3.1 | 2.5 | 3.7 |
| the plan built once (the deep copy) | 9.6 | 7.5 | 13.4 |

The estimate at P5's end is writes + `lower` − the plan built once:

| Writ | point | join3 | view |
|---|---|---|---|
| as it is | +17% | +12% | +19% |
| Logos's small fixes (writes and reads 2.5× cheaper) | +8% | +6% | +9% |
| fixed layout (50× cheaper) | +3% | +2% | +2% |

- **Only the fixed layout fits L7's 5%**, and only when P4 and P5 are measured as one step.
  P4 alone stays over: the binder still builds `BExpr`, which is then converted to L4 and
  back.
- It is an estimate, not a bound. The deep copy leaves out what the binder builds and drops
  on its way (in P5's favour), and what a binder on L4 scalars must keep beside them (type
  and collation analysis, `BExpr::coll_*`, `key`: against it).
- The first part of P4 (FROM and WHERE) with its scalars checks the estimate before the rest
  is written.

What is asked of Logos: an opt-in fixed layout for a `pub schema`, the same generated C++
API (`make`, `set_x`, `Ref`, `visit`, `id()`), so that `l4.logos` changes by an attribute and
its users do not change. Needed: optional scalars, `&str`, `WSeq` of integers, bytes and
refs, `WRef` to a schema or a `schema enum`, shared nodes (a DAG). L4 documents are not
stored, so neither compatibility with documents written before nor evolution of a node's
fields is needed.

## 4. P0, measured (2026-12-24)

Method: `perf record -e instructions:u -c 20000 --call-graph dwarf` around `sql_bench`'s
`q_run`, controlled like `scripts/perf-probe.sh` (1000 prepares, `build/release`), then
`perf report --children --no-inline`. Shares are of `Database::prepare`'s inclusive count.
INSERT, UPDATE and DDL bind at execution, so their prepare is the parse alone.

| share of a prepare | insert | point | update | join3 | view | ddl |
|---|---|---|---|---|---|---|
| parse (`parse_sql`) | 96 | 52 | 98 | 45 | 56 | 100 |
| PEG parse | 42 | 20 | 39 | 18 | 22 | 48 |
| lowering (L1 to L2, its writing included) | 28 | 21 | 33 | 20 | 23 | 26 |
| `check_nesting` | 5 | 5 | 6 | 3 | 5 | 9 |
| binding (`bind_query`) | | 45 | | 57 | 41 | |
| `from_clause`, names and expressions included | | 36 | | 50 | 53 | |
| planning proper (`from_clause`'s own code, `choose_index`, `column_ranges`, its lambdas) | | ~8 | | ~16 | ~6 | |
| `operator new` | 5 | 10 | 3 | 12 | 13 | 2 |

What it says for M5:
- **Planning proper is small**: 6–16% of a prepare. Moving it to the row engine's planner
  moves that code and does not add to it.
- **M5's new cost is the L4 document**: written by the binder, read by the planner. The nearest
  measure is L2's writing in the lowering: about 6–7% of point's prepare (`L2Writer::query`,
  `finish`, `TinyObjectMap::put`, `make_pooled_doc`), for a tree with names and strings. An L4
  document holds positions and ids, and its strings only in literals, so it should cost less.
  This is still close to L7's 5%.
- **So L7 holds with a condition**: the step that makes the binder write L4 (P4) is measured
  first on point and join3. If writing L4 costs more than the `Plan` and `BExpr` allocations it
  replaces (`operator new` is 10–13% of these prepares), the budget is revisited with numbers
  before going on.
- **The parse is the larger half of a prepare** (45–100%). It is not M5's work. A plan cache
  keyed by the text would remove it for repeated statements, and would be a separate decision.

### P4 and P5: the way (2026-12-25)

One step with one budget, so one change of representation. The binder's functions pass
`BExprP` among themselves: a part of the binder on L4 scalars and a part on `BExpr` would
convert at each call between them. A part at a time by clause (P4's row above) does not
work for scalars. A part at a time by *access* does.

What the binder does with a scalar (counted in `lib/analyze`, the row planner and `l4_row`
apart):
- It reads fields about 1 200 times, `type` 764 of them, and writes about 140 times. Most
  writes finish a node just made.
- It copies a node 14 times to change it (`remap`, `regroup`, a retyped literal).
- It knows a node by its address in four maps (`literal_pos_`, `rec_src_`, `origin_pos`,
  `multi_subs_`'s values).
- It evaluates at bind time in few places (a constant checked in `queries.cpp`; the placing
  of a stored expression's error; a partial index's rows in `table_def.cpp`). These are the
  row engine's work, on a compiled scalar.
- The session takes scalars through the public `bind_*` functions and makes about ten
  `BExpr`s of its own (`dml.cpp`, `plpgsql_exec.cpp`): a column of a row, a constant.

**The interface.** A scalar's functions, a field each: `get_type()`, `set_type(t)`,
`get_args()`, `set_args(v)`, ..., with `clone(e)` and the makers `mk`, `constant`, `colref`,
`call`. The binder names no field. In S1 they are `BExpr`'s own functions and the handle stays
`BExprP`: a handle type of its own would have to be converted wherever a `Plan`, an `AggSpec`,
a `WinSpec` or an `SrfCall` holds one. The handle becomes `SExpr`, over an L4 node, in S3, with
the same functions. The same for relations: `RExpr`, and a maker a node (`filter`, `project`,
`aggregate`, ...) taking everything the node holds, where the binder now fills a `Plan`'s
fields after making it (56 places, 37 of them in `from.cpp`).

**The representation behind it** is `BExpr` and `Plan` first, then the L4 document. The
interface has no virtual call and the switch is at build time (`MEMORIA_SQL_BIND_L4`), so
that both can be built, compared and measured until one goes.

**The boundary.** `compile(SExpr) → BExprP` and `compile(RExpr) → PlanP` are where the row
engine begins: at the end of `bind_query`, in each public `bind_*`, and at the evaluations
above. With `BExpr` behind the interface they are the identity; with L4 they are `lower`.

| step | what | exit |
|---|---|---|
| S1 | The binder's scalars through functions (built 2026-12-25: below) | the suites; probes within noise; no field of `BExpr` named in `lib/analyze` outside the planner and `l4_row` (`sql.binder.fields`) |
| S2 | Relations: a maker a node (built 2026-12-25: below) | the same, for `Plan` |
| S3 | `SExpr` and `RExpr`, L4 behind the interface, `compile` at the boundary (built 2026-12-25: below); both builds give the same plans over the regression inputs (L3c) | L3c; the suites on both; the cost on today's Writ, against the estimate |
| S4 | L4 the only representation (the user, 2026-12-25: "everything to L4, optimise later"; no budget, the cost is recorded): **S4a** the row engine's nodes out of the binder; **S4b** `lift`, L3a and L3b's bridge deleted, Datalog writes L4's scalars itself; **S4c** the binder includes no `exec.hpp`, with P7 | S4a: L3c, the suites; S4b: the law of "S4 as built"; S4c: `sql.modules` |

S1 and S2 change no cost and do not need the new Writ record. S3 can be built before it and is
off by default until S4: nobody pays for today's Writ meanwhile.

What S3 has to settle, seen now:
- **A subquery's key** holds its plan's address (`set_key`, "s0x..."). In a document it holds
  the node's id.
- **Growing arguments** (`args.push_back` after the node is made): a `WSeq` does not grow, so
  the makers take the arguments complete, and a change is `set_args`.
- **The document's life.** An `SExpr` lives as long as its binder's document. What outlives
  the binder (a partition key's `bound`, a table's checks, a prepared statement) is compiled.
- **A volatile call's key** holds its own address ("#..."), to be the node's id too.

### S1 as built (2026-12-25)

`BExpr` has the functions; the binder's 1 344 uses of its fields go through them. Arguments
are set whole (`set_args`), never grown, as an L4 sequence is written once; `remap`, `regroup`,
`resrf` and `rewin` build a node's new children and set them.

`scripts/sql-binder-fields.sh` (gone at S4c: the binder does not see the fields' definitions)
compiled the binder's files with the fields private, no code made, and listed each field still
named as FILE:LINE:COL. The same list drove the change. The planner and L4's
lowering, the row engine's own, read the fields.

Probes (base, S1; M): insert 43.02, 43.02; point 115.29, 115.52; join3 476.46, 477.42; ddl
812.41, 812.58; update 69.23, 69.23; view 203.59, 204.31. At most +0.4%.

The full suite: the known failures alone (the 12 of pgdiff with the same differing units as
the commit before S1, built apart), and `sql.ir.fresh` until Logos's LLVM 22 build
(`logosc` does not start without libMLIR 20). `pgdiff.spills_hostile` passes or fails by time:
one join gives 97 M rows, near psql's 300 s limit on a loaded machine; its instructions are the
same before and after S1 (18.02 and 18.01 G on a part of it).

### S2 as built (2026-12-25)

`lib/analyze/relation.{hpp,cpp}` (`make::`): `one`, `values`, `scan`, `external`, `worktable`,
`series`, `project_set`, `project`, `filter`, `aggregate`, `window`, `setop`, `recursive`,
`sort`, `distinct`, `limit`, `lateral`. The binder's 56 hand-filled nodes are calls of them
(526 lines gone, 303 written, the makers apart), and it reads a `Plan` through `get_`
functions. What it still changes in a node after making it, S3's to place beside the L4 node:
- the names of its columns (a CTE's or a view's column list) and their origins;
- `cols_used`, the marks of a scan's columns read, moved to a row security filter or a
  snapshot's work table;
- the ON of a LATERAL join (`set_pred`), a node of the planner's.

`sql.binder.fields` checks `Plan`'s fields too. `resolutions.cpp` is out of the check: its
fingerprints of plans are the laws', over the row engine's plan.

Probes (base, S2; M): insert 43.02, 42.95; point 115.29, 114.04; join3 476.46, 477.81; ddl
812.41, 811.90; update 69.23, 69.16; view 203.59, 202.89; emp 274.82, 274.88. The suite: as
at S1.

### S3 as built (2026-12-25)

`lib/analyze/bound.hpp` names what the binder makes: `SExpr`, `RExpr`, and over them `SAgg`,
`SWin`, `SSrf`, `SUnit` (the row engine's `AggSpec`, `WinSpec`, `SrfCall` and the planner's
`Unit`, made templates of the scalar or plan they hold). Two representations, chosen by the
CMake option `MEMORIA_SQL_BIND_L4`, off by default:
- **The row engine's nodes**: the names are aliases of `BExprP` and `PlanP`, `compile` is the
  identity.
- **L4** (`bound_l4.{hpp,cpp}`): a handle is a document and a node's address, 16 bytes. A
  Writ tiny map has a fixed capacity and does not move, so the address is the identity
  (`node_id`) and a field set is seen through each handle. What S3 had to settle is settled by
  it: the keys of a volatile call and of a subquery hold `node_id`.

How it works:
- **The document** (`BindDoc`) is the binder's: made at its first use, current on the thread
  while a public function of the binder runs (`BindScope`), shared by a binder made meanwhile
  over the same store. A bind runs under the thread's statement lock, so fibers do not mix.
- **A FROM block is an unplanned `Join`** (`make::block`, `make::outer_join`,
  `make::lateral_join`). The row planner runs in `compile`, where before it ran inside the
  binder. In the default build the same makers call the planner at once.
- **The marks** of a scan's columns read stay beside the document until it is compiled, as
  the binder shares and moves them.
- **`compile`** lowers a node once; a node lowered again is the same expression. A node is not
  changed after it (an assertion in the setters).
- **The boundary**: what is run or kept as it is comes out compiled (`bind_query`,
  `bind_checks`, `bind_returning`, `rls_checks`, an index's part, CALL's call); what a caller
  goes on with (`bind_scalar`, `bind_over_table`, `coerce_assign`, ...) is an `SExpr`, which
  it compiles. The sessions make no `BExpr` for the binder any more (`Binder::row_slot`,
  `value_of`).

**L3c holds**: 47 315 plans of the regression inputs, the two builds' the same. A plan is
compared by its L4 text and by what that leaves out: keys, collations, places, names, marks,
origins, and which nodes are shared.

```
MEMORIA_SQL_PLANS=a.txt build/dev/tests/unit/memoria_unit_tests "sql m5: L3a*"
MEMORIA_SQL_PLANS=b.txt build/l4-dev/tests/unit/memoria_unit_tests "sql m5: L3a*"
scripts/sql-plans-diff.py a.txt b.txt
```

The suites: the default build has the known failures alone. The L4 build, over the SQL,
pgdiff, msqld and Datalog tests, has the same, the 12 of pgdiff with the same differing units.

The cost (instructions, M):

| probe | base | S3, default | S3, L4 | L4 to base |
|---|---|---|---|---|
| insert | 43.02 | 42.95 | 43.01 | |
| point | 115.29 | 113.99 | 160.90 | **+40%** |
| join3 | 476.46 | 477.36 | 634.94 | **+33%** |
| ddl | 812.41 | 811.97 | 811.89 | |
| update | 69.23 | 69.16 | 69.23 | |
| view | 203.59 | 202.77 | 310.48 | **+53%** |
| emp (Datalog) | 274.82 | 274.70 | 275.28 | |

The estimate for today's Writ was +17, +12 and +19%. It was wrong by more than two times: it
counted a node written once and read once by `lower`, and the binder reads its nodes many
times as it analyses them (types, collations, keys) and drops many it makes. The profile is
flat: no function to repair, the work is spread over the document's reads and writes and the
allocations around them.

### After S3 (2026-12-25)

Logos's user declined the fixed-layout record on 2026-12-25. S4 as written (L4 the only
representation within 5%) has no way to its budget: S3's cost is 6 to 10 times it. The
ways given to the user: A, the row engine's nodes stay and L4 is made of them where it is
wanted; B, L4 alone, the cost accepted.

**The user, 2026-12-25: B, everything to L4, optimised after.** The 5% budget of L7 no longer
holds. The cost to start the optimisation from, on Logos's writ-speed series (its getters and
setters inline, a map one allocation), M instructions for 1000 prepares:

| probe | the row engine's nodes | L4 | |
|---|---|---|---|
| point | 104.61 | 139.87 | +34% |
| join3 | 437.53 | 553.54 | +27% |
| view | 187.65 | 266.76 | +42% |
| insert, update, ddl | 37.93, 61.58, 694.02 | the same | |

A run costs what it did: the plan is the same. Where to look, when it is time: a plan cache by
statement text (a repeated statement pays nothing); the binder's rereads of a node's type and
key (kept in the handle); keys as numbers, not texts.

### S4 as built (2026-12-25)

**S4a.** `lib/analyze/bound.{hpp,cpp}` is L4's alone; the option `MEMORIA_SQL_BIND_L4`, the
aliases of `BExprP` and `PlanP` and the row engine's makers (`relation.cpp`) are gone.

**S4b.** `lift`, `ScalarLift` and the planner's `BlockLog` are gone.
- Datalog's `dl_l4` wrote its scalars as `BExpr` and lifted them; it writes them to the rule's
  document itself.
- **The law L3** is now of the document the binder made (`Binder::check_l4`, `BindDoc::check`):
  it verifies, and a copy of it in a document of its own lowers to the same plan, field by
  field. So the plan is a function of the document and its environment alone: nothing kept
  beside them, no node's address, changes it. `ctest -R "sql m5: L3"` runs it over the
  regression inputs, in 8 parts at once.
- Plans of two builds are compared as before (`MEMORIA_SQL_PLANS=PREFIX`,
  `scripts/sql-plans-diff.py`): a plan's text is made by reflection of every field
  (`tests/unit/plan_text.hpp`), where it was the lifted L4's text and a second dump.

### S4c and P7: the way

What the binder took of sql-exec (by symbols and types, 2026-12-25), a step a row:

| | what | where it goes |
|---|---|---|
| 1, built | the vocabulary: `Fn`, `BK`, `PK`, `AggFn`, `WinFn`, `SrfKind`, `AggSpecT`, `WinSpecT`, `SrfCallT`, `JsonExprSpec` | sql-core (`core/vocab.hpp`): what an L4 document's numbers mean is L4's |
| 2, built | the signatures of text search, JSON's sets, bit strings, `aclexplode`; the implicit casts | sql-core (`core/signatures.hpp`). Text search's list is `core/tsearch_signatures.inc`: sql-core takes its signatures, the row engine its functions too, so an index means one function in both |
| 3, built | a user function's definition, the registry of C++ functions; `make_external`, `scan_pattern_of` | sql-catalog (`catalog/functions.hpp`) |
| 4, built | `reg_in`, the value of a constant, the compiled expressions a partition tree keeps | `RowEngineOps` (`analyze/bound.hpp`), three functions the row engine fills. What evaluates went to sql-exec: `placed.cpp`, `index_keys.cpp`, `partition_srf_rows` |
| 5, built | `BExprP` and `PlanP` in what the binder returned | the binder returns L4 (`SExpr`, `RExpr`, handles of its document); who runs it compiles it (`exec/compile.hpp`) |
| 6, built | `row_planner`, `l4_row` | sql-exec, above sql-analyze |

**As built (2026-12-25).** The order is types, front, catalog, core, analyze, exec, datalog,
storage, session. `lib/analyze` includes nothing of `lib/exec`; `BExpr` and `Plan` are names
without definitions there, so `scripts/sql-binder-fields.sh` and its test, which kept the binder
from their fields, are gone.
- `exec/compile.hpp` is the boundary: `compile`, the law L3 (run by each `compile` of a relation
  while `Binder::check_l4`), the errors placed in a stored expression's source.
- What is compiled of a document is kept by it as an object of the engine's
  (`BindDoc::Compiled`): the binder asks only whether a node was compiled.
- `AnalyzeOps` is gone: the row engine is above the catalog's texts and calls them.
- JSON_TABLE's columns are scalars of L4 in the environment (`JsonTableSpecT<SExpr>`), compiled
  with the plan; they were the row engine's in it.
- The operations both representations have (keys, remapping, collations, immutability) are
  `analyze/scalar_ops.hpp`, instantiated by each module for its own.
- The laws of M3 that compare two bindings (Q2, Q4) compare their L4 texts (`l4_text`), not
  the plans' fingerprints.
- Checked: `sql.modules` by includes and by symbols; the suite's known failures alone (18, the
  same differing units); the probes as at S4b (point 139.33, join3 553.54, view 267.19 M).
  The plans of the build before step 6 and after it are the same (44 172 over the regression
  inputs; the law saw 47 315 at S4b, when it ran at each binding: a query bound and not
  compiled, a view's text or a dependency's, is not counted now).
- `Session`, the interface the catalog's relations and the engines call, is the catalog's
  (`catalog/session_calls.hpp`).

## 5. Questions decided

- **Q1 (decided 2026-12-24 by the user, as proposed).** `EXPLAIN` of L4 is for the tests alone
  until a user asks; no `FORMAT L4` option, no function.
- **Q2 (decided 2026-12-24 by the user, as proposed).** A prepared statement keeps only its
  `Plan` in M5, not its L4 document; keeping it comes with a replan.
