# The binder reads Writ (M4)

Status: draft 2026-12-23, decided under the standing instruction (B0 built). Stage M4 of [sql-architecture-design.md](sql-architecture-design.md)
(section 3): `sql_lower` becomes the normaliser (Writ to Writ), the binder reads L2 and
writes L3, and `ast.hpp` is removed. The decisions below were made under the standing
instruction to choose by the recommendations; nothing is built yet.

## 1. What exists

- **The parse (L1)** is a Writ tree built by the `%nodes` parser of `sql.peg`. Its items
  are `lib/ir/sql.logos` (R4 of [sql-ir-design.md](sql-ir-design.md); without the sums by
  role, which come with the reader of this stage).
- **`sql_lower`** (`lib/front/sql_lower.cpp`, 4.5k lines) reads the parse through
  `AnyVal` and the grammar's keys and builds `ast::` (`include/memoria/sql/ast.hpp`, 0.9k
  lines): `shared_ptr` nodes, positions in each node, the S6c text of a stored expression.
- **The binder** (`lib/analyze/`, 12k lines) reads `ast::` and writes `BExpr` and `Plan`.
  Since M3 it also records what it resolved (`Resolution`, sql-stored-queries-design.md
  Q1, Q10). `l3.cpp` turns `ast::` and that record into L3 (`lib/ir/l3.logos`) for the
  catalog, and turns a stored L3 tree back into `ast::` for the next bind.
- **Users of `ast::`**: 963 references in 56 files (2026-12-23): `lib/analyze` 20 files
  (the binder, and the printers `ruleutils.cpp` and `query_sql.cpp`, which print `ast::`
  and the record), `lib/session` 17 (the statements' handlers), `lib/storage` 4,
  `lib/exec` 4, `lib/front` 3, msqld and msql one each.

So every statement is parsed into one tree, copied into a second (`ast::`), and a stored
object's tree goes through a third (L3) and back. M4's exit: one tree per parse, no
`ast::`.

## 2. Decisions

- **D1. L2 is L3's items plus the unresolved forms.** One set of items (`l3.logos`):
  - nodes both layers have (operators, calls, CASE, casts, literals, sort keys, window
    definitions, a query's clauses) are written by the normaliser and kept by the binder;
    the binder fills their empty resolution fields in place while the tree is the
    statement's own (A4: "annotations fill in place"): a call's `fn_rid`, a type's OID;
  - the names the binder resolves are nodes of their own L2 items: a column by name
    (`ColName {schema, qual, name}`), a relation by name (`RelName`), a type by name. The
    binder replaces each by its resolved node (`Var`, `RelRange`, `TypeRef` with its OID)
    in the L3 it writes, sharing every untouched subtree (A4: "rewrites copy and share");
  - the catalog stores L3 only: a stored tree has no L2 node (a check at store, an
    error in the developer's terms if one is left);
  - a field L2 needs and L3 lacks (a position, below) is an optional field of the item:
    the catalog's format number does not change, a stored tree without it reads as
    before (as G18's `within_group`).
  The reader and the printers then serve both layers, and what M3 stores is what the
  binder leaves.
- **D2. Positions.** An L2 node carries `pos: Option<u32>` (the byte offset of its first
  token), the one an error needs. Before a tree is stored, `l3.cpp` drops them into the
  source map it writes today (S6c's `*_src` texts stay as they are). A stored tree
  reloaded for a bind has no positions; its errors go through `placed_in_source` as now.
- **D3. The binder reads views.** The generated owning views (`l3_ir.hpp`), `visit` over
  an IR's node types for dispatch. Decided in the architecture's Q1: owning views, an
  atomic increment per copy; this stage measures it (D6) and asks Logos for borrowed
  views only if the measure says so.
- **D4. The record goes.** Once the binder fills L3 itself, `Resolution` and its map are
  deleted (sql-stored-queries-design.md Q10 said so). The printers read the filled fields.
- **D5. Order: expressions, queries, DML, DDL by family, then the session API.** Each step
  leaves the suite green, viewdiff and pgdiff as they were, and the golden snapshots
  unchanged. Between the steps an adapter turns L2 into `ast::` for what has not moved:
  `l3.cpp`'s reader already does it for stored trees.
- **D6. Costs.** A statement's parse and bind is the path of short statements (msqld's
  OLTP clients). A probe is added before anything moves (B0); every step states its
  instructions before and after. Budget: a step may cost at most 3 % of a short
  statement's prepare; past that it stops and the cause is found (callgrind), as the
  cost of G18's first build was found.

## 3. Stages

| Stage | What | Done when |
|---|---|---|
| B0 | **A prepare probe** (built 2026-12-23, below). `sql_bench` gets probes that count `Database::prepare` alone (parse, lower, bind, plan) of a point SELECT, an INSERT of values, an UPDATE by key, a join of three tables and a 40-column CREATE TABLE. | the probes' counts in this document |
| B1 | **The normaliser writes L2 for expressions.** `sql_lower`'s `expr()` builds `ir::Expr` nodes (D1, D2); `l3.cpp`'s reader turns them into `ast::Expr` for the binder. The items get `pos`. | every expression goes through L2; the reader is the only maker of `ast::Expr`; B0's counts |
| B2 | **The binder reads expressions from L2.** `Binder::expr` and the functions it calls take `ir::Expr` views; resolutions go into the tree's fields; the printers read them. The expression adapter and `Resolution` for expressions go. | no `ast::Expr` in `lib/analyze/expressions.cpp`, `functions.cpp`, `json.cpp`, `coercion.cpp` |
| B3 | **Queries.** `ir::Query` from the normaliser; `from.cpp`, `queries.cpp` read it. `rewrite` passes over queries (views' references) work on L3 copies (A4: copy and share). | no `ast::Query`; views and functions' bodies stored as the binder leaves them, without `l3.cpp`'s writer |
| B4 | **DML.** INSERT, UPDATE, DELETE, MERGE, COPY get L3 items; the session's handlers read them. | no `ast::` in `lib/session/dml.cpp`, `copy.cpp` |
| B5 | **DDL by family**, a commit each: tables and constraints, indexes, types and domains, functions and triggers, roles and grants, the rest. | no `ast::` in `lib/session/`, `lib/storage/` |
| B6 | **The session API.** msqld and msql ask a prepared statement what they need (its kind, its parameters' types, its result's columns, whether it is a transaction's statement) instead of reading `ast::`. `ast.hpp` is deleted. | `ast.hpp` gone; one tree per parse |

**B0 as built (2026-12-23).** `sql_bench`'s probes `prepare-point`, `prepare-insert`,
`prepare-update`, `prepare-join3`, `prepare-view` and `prepare-ddl` count 1000 calls of
`Database::prepare` (`q_run_prepare`). scripts/perf-probe.sh on `build/release`, tables
of 1000 rows, medians of 5, instructions a prepare:

| probe | instructions | statement |
|---|---|---|
| prepare-insert | 43.5 K | `INSERT INTO d VALUES ($1, $2)` |
| prepare-update | 69.7 K | `UPDATE b SET w = w + 1 WHERE id = $1` |
| prepare-point | 147.6 K | `SELECT s FROM a WHERE id = $1` |
| prepare-view | 273.4 K | a GROUP BY over a view |
| prepare-join3 | 646.3 K | three tables, a filter, ORDER BY, LIMIT |
| prepare-ddl | 825.3 K | a CREATE TABLE of 40 columns, defaults, checks |

Where `prepare-point`'s 149.7 K go (callgrind, `--toggle-collect=*q_run*`):
- the parse, 63.6 K (42 %): the grammar 36.2 K, `sql_lower` (the second tree, what B1–B3
  remove) 15.6 K, `check_nesting` 6.4 K;
- the bind, 74.3 K (50 %): `from_clause` 65.2 K, in it the relation's lookup 16.2 K and
  the index choice 11.0 K; `set_key` 25.2 K (17 % of the prepare: a `BExpr`'s canonical
  key text, built by `std::format`), `remap` 11.1 K;
- the prepared statement's release, 8.1 K.

So the second tree is a tenth of a short statement's prepare, and M4's budget (D6, 3 %) is
a third of what removing it saves. `set_key`'s text keys are not M4's (they belong to
`BExpr`, which M5 replaces) but are the largest single item.

**What does not change in M4.** `BExpr` and `Plan` stay the binder's output (M5 puts L4
between the binder and the row engine); the catalog's format number stays 2 unless a stage
changes what is stored, which none plans to; `sql.peg` stays a `%nodes` grammar until B1
moves its expressions to `%schema` mode (sql-ir-design.md's plan), one family at a time.

## 4. Laws and tests

- **The round trip.** For every statement of the regression inputs (slt, pgdiff, viewdiff,
  the PL/pgSQL suite), `print(normalise(parse(s)))` parses and normalises to an equal tree
  (`writ_equal` after the positions are dropped). The law suite runs on L2 from B1 on.
- **One bind, one tree.** From B2 on, a bound statement's L3 is the tree the catalog
  stores: storing a view writes the same bytes as binding its definition again
  (`writ_equal`, positions dropped).
- **Positions.** A test per error family that its position is the one before the stage
  (the slt and unit suites check positions; they run unchanged).

## 5. Open questions

- **O1. The normaliser's errors.** `sql_lower` reports some errors by `literal_error`
  after the whole tree is built. With L2 they could be nodes of an error schema the binder
  raises where it meets them (the source position kept). Proposed: keep `literal_error`
  in B1, decide in B4 where DML's errors move.
- **O2. Borrowed views.** If B2's counts exceed D6's budget because of the views' atomic
  counts, ask Logos (the peer session) for a borrowed view type in `idl_cxx`; until then
  none is written in Memoria.
