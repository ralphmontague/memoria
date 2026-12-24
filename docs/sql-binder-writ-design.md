# The binder reads Writ (M4)

Status: built 2026-12-24 (drafted 2026-12-23), decided under the standing instruction (B0, B1, B2a, B2b, B2c1, B2c2a, B2c2b, B2c2c, B2c3a, B2c3b, B2c3c, B2c3d, B3a1, B3a2, B3b, B3c, B3d1, B3d2, B3d3a, B3d3b, B3d4, B3e, B3f1, B3f2, B2c4a, B2c4b, B2c4c1, B2c4c2, B2c4d, B4a, B4b, B4c, B4d, B4e, B5a, B5b, B5c, B5d, B5e1, B5e2, B5f, B5g1, B5g2, B5g3, B6a, B6b, B6c, B6d, B6e1, B6e2, B6e3a, B6e3b, B6e4 built). Stage M4 of [sql-architecture-design.md](sql-architecture-design.md)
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
  unchanged. A family moves at both ends in one stage (the normaliser writes it, the
  binder reads it), so no adapter costs a prepare in between; B1's law proves the items
  before the first switch. A family not yet moved keeps its `ast::` nodes, holding the
  moved families' trees as views (an `ast::Query`'s WHERE an `ir::Expr` after B2).
- **D6. Costs.** A statement's parse and bind is the path of short statements (msqld's
  OLTP clients). A probe is added before anything moves (B0); every step states its
  instructions before and after. Budget: a step may cost at most 3 % of a short
  statement's prepare; past that it stops and the cause is found (callgrind), as the
  cost of G18's first build was found.

## 3. Stages

| Stage | What | Done when |
|---|---|---|
| B0 | **A prepare probe** (built 2026-12-23, below). `sql_bench` gets probes that count `Database::prepare` alone (parse, lower, bind, plan) of a point SELECT, an INSERT of values, an UPDATE by key, a join of three tables and a 40-column CREATE TABLE. | the probes' counts in this document |
| B1 | **L2's items for expressions, and a law.** The unresolved forms (`ColName`, a parameter by number, ...) and every field `ast::Expr` holds that L3 lacks (positions, `parens`, ...) become items of `l3.logos`; `l3.cpp` writes an `ast::Expr` as L2 (no binder, no catalog) and reads it back. The law: every expression of every statement of the regression inputs reads back as itself, positions included. No statement's path changes. | the law green over the pgdiff inputs; the items cover every `EK` |
| B2 | **Expressions in L2, both ends at once.** `sql_lower` writes L2 expressions into the statement's document; the binder's expression functions (`expressions.cpp`, `functions.cpp`, `json.cpp`, `coercion.cpp`, ...) read the views; resolutions go into the tree; the printers read them. Until B3 the AST's queries and statements hold their expressions as `ir::Expr` views. No adapter: one (L2 written, then `ast::Expr` made of it) would cost a short statement's prepare about a tenth (B0's `sql_lower` share) against D6's 3 %. | no `ast::Expr`; `Resolution` gone for expressions; B0's counts |
| B2a | **`ExprRef`, the binder's reading of an expression** (below). A handle with `ast::Expr`'s fields as accessors, implicitly made of a `const ast::Expr&`, a pointer in B2a (no cost); the binder's functions take it, file by file, a commit each; `.ast()` the way to what has not moved. | no `const ast::Expr&` parameter in `lib/analyze/` but `ExprRef`'s |
| B2b | **The binder's own expressions through a builder.** What the binder makes (named arguments reordered, a rewritten call, a qualified column, PL/pgSQL's variables) goes through `ExprBuilder` instead of `make_shared<ast::Expr>` and copies; `.ast()` gone from `lib/analyze/`. | no `ast::Expr` made or copied in `lib/analyze/` |
| B2c1 | **Expressions held as `ExprH`.** The AST's containers (a query's WHERE, a select item, a column's DEFAULT, ...) hold `ast::ExprH`, an owning handle (its owner and an `ExprRef`), instead of `ExprP`; their readers in `lib/front`, `lib/analyze`, `lib/session` read through it. `ast::Expr`-backed only. | no `ExprP` field in `ast.hpp` |
| B2c2a | **ExprRef reads an L2 node.** `ExprRef::of_l2(map)`: its accessors read the item's fields (a branch on the half), `Args` an item's fixed operands and its sequence's. Law: every corpus expression L2 holds as ExprRef reads it, written by `l2_of` and read as an L2 node, gives its AST's accessors. | the law over the corpus |
| B2c2b | **The statement's expressions as L2.** The parse's AST is written as L2 into the statement's document once it is whole; an `ExprH` holds an L2 node; the bridges (`ast()`, the conversion to `ExprP`; `get()` removed) turn it into an AST handle, made of its ExprRef, for the code that changes it or keeps an `ExprP`. What an L2 node does not hold (a query, a window, an aggregate's ORDER BY, SQL/JSON) stays in the AST. | the suite; the cost stated |
| B2c2c | **`sql_lower` writes L2**, not the AST it converts: the cost of B2c2b's second pass goes. | B0's counts within D6 |
| B2c3a | **One L2 writer** (`lib/ir/l2_write.hpp`, sql-ir: headers only): `sql_lower`'s node writer, a document and the finish of a node (an L2 item over L2 operands, else an AST node). `ExprBuilder` makes through it, into the binder's document; operands kept as they are. | the suite; the laws; the cost stated |
| B2c3b | **The session's and the definitions' makers**: `dml.cpp`'s rewrites, `sequence.cpp`, `partitions.cpp`, `types.cpp`, `table_def.cpp`, `queries.cpp`'s, `databases.cpp`'s; an edit of a tree (`ast_edit.cpp`: a rename, a qualifier dropped, a clone) makes a new one: no tree changed through `ast()`. | the suite |
| B2c3c | **The stored trees' reader** (`l3.cpp`'s `Reader`, `to_ast`, `l2_to_ast`) makes L2 items: a view's, a default's, a policy's expression read into the reader's document. After B2c3b: the catalog's trees are every session's, and a bridge's AST made of a shared L2 node (a write to `ExprH`'s mutable members) would race; with no tree changed through `ast()` and no `ExprP` kept, the bridges go first (decided 2026-12-23). | B1's and M3's laws |
| B2c3d | **The makers left** make L2: the session's (DML's rewrites, MERGE's), the definitions' (`nextval` defaults, a domain's NOT NULL, a partition's NULL default), an edit's new nodes; a writer's document keeps its operands' documents. (datalog has its own IR and PL/pgSQL's expressions come from the parser, L2 already: neither makes an `ast::Expr`; checked 2026-12-23.) | the suite; no `make_shared<ast::Expr>` of a form L2 holds |
| B2c4 | **`ast::Expr` goes**, and `ExprRef`'s other half; resolutions go into the tree, the printers read them. After B3: an `ast::Expr` holds a query, a window, an aggregate's ORDER BY and SQL/JSON until L2 holds them (decided 2026-12-23). | B2's row above |
| B2c4a | **Every statement's expressions L2**: the parse's L2 scope is the script's, a document a statement (DDL's, CALL's, SET's, ON CONFLICT's, PL/pgSQL's statements too). | the suites as before; `prepare-ddl` stated |
| B2c4b | **The parse's AST edits go**: a stored expression's text (`src`, L2's key 46), a row's operands split, a field assignment, a position moved: written into the L2 item or made of handles, not `ExprH::ast()`'s copy. | no `.ast()` in `sql_lower.cpp` on an L2 node (the AST's while `lower_writes_l2` can be off, B2c4f's) |
| B2c4c1 | **A nested data-modifying WITH query L2's**: a `Cte` item's mark (`modifies`, key 4; no query, its statement not held), read as `CteRef::modifies()`; the binder's 0A000 from it. A statement's own WITH with one stays the AST's (`L2Writer::query`'s `top`), B4's. | every expression of the corpus an L2 item (B1's, B2c2c's laws) |
| B2c4c2 | **`ExprH` an L2 node's handle**: its AST half goes (`ExprH(ExprP)`, `ast()`, `made_ast`, `make_ast`, `held()`'s aliasing); `lower_writes_l2` and the law that compared the two lowerings go; a writer's failure is out of memory (it terminates); an operand of a document the writer does not keep is copied. The laws compare `ExprRef`s. | no `shared_ptr<ast::Expr>` |
| B2c4d | **`ExprRef` an L2 node's reading**: its AST branches go from every accessor. | the probes stated |
| B2c4e | **`ast::Expr` goes**: what is left of it is the writers' input on the stack (the parse's `Node`, `ExprBuilder`'s, `make_node`'s); it moves to sql-ir as `L2Writer`'s, with B6. | no `ast::Expr` |

| B3a | **`QueryRef`, the binder's reading of a query** (as B2a's `ExprRef`): a query's, a FROM item's (`RangeRef`), a target's, a WITH query's and a window's fields as accessors of `ast::Query`'s names, over an AST node; `from.cpp`, `queries.cpp`, the printers and the walkers read through them. No behaviour changes. In two: B3a1 the binder (built), B3a2 the printers and the walkers (built) (`ruleutils`, `query_sql`, l3's writer, the record's check, dml's and the databases' walks). | the suite; B0's counts |
| B3b | **L2's query forms** (`l3.logos`): what L2 needs beyond L3's `Query`: a relation by its name (`RelName`: schema, name, alias, column aliases, ONLY, place), a target as written (an alias or none, `*` and `q.*` with their places), a function in FROM by its name, a WITH query's DML (none: the AST's until B4), places on a query and its items. `l3::l2_of` writes a query, its law (B1's) reads each of the corpus's queries back as itself. | the law; the catalog's format unchanged (L2 is never stored) |
| B3c | **`QueryRef` reads an L2 query item**, and `ExprRef` an L2 `SubLink`, an aggregate's ORDER BY and an OVER (they hold their query or window as L2). | B2c2a's law, over queries |
| B3d | **The parse writes L2 queries** (`sql_lower` through `L2Writer`): a statement's queries and every expression with a subquery or a window are L2 items; `ast::Query` made only by what B3e moves. B2c2's order again (decided 2026-12-23): | the suite; B0's counts within D6 |
| B3d1 | **An AST of any QueryRef** (`query_ast`, sql-ir's, query_ref.hpp): a query's parts made AST, its expressions the L2 handles they are (`ExprH::l2`), as `node_value` is of an expression; `node_value` of an L2 `SubLink`, a call with an OVER or an ORDER BY fills them by it. | B3b's law over `query_ast` of the L2 reading |
| B3d2 | **`QueryH`**: `Stmt::query` (the parse's root query; the AST's own query fields stay `QueryP`: only makers make them, and a maker takes an L2 query in by `query_ast`) holds an AST or an L2 query with what keeps its document, as `ExprH`; `*`/`->` a `QueryRef`, `ast()` the bridge (made once by `query_ast`, for the makers). Every reader goes through `QueryRef`. | the suite; probes unchanged |
| B3d3a | **The parse writes them**: the L2 query writer in sql-ir (`L2Writer::query`, its ranges, items, windows, sort keys; the expressions with a query, an OVER, an ORDER BY, SQL/JSON clauses L2 items); `sql_lower` writes a SELECT's and an INSERT's query as an L2 item (`QueryH::l2`), and their expressions' subqueries. l3's L2 path stays the laws' second writer until B3f. | the suite; the parse's L2 queries read as its ASTs; D6 |
| B3d3b | The other statements' queries (CREATE VIEW, CREATE TABLE ... AS, DECLARE, EXPLAIN) written L2. | the suite; D6 |
| B3d4 | **JSON_TABLE's L2 form** (`JsonTableRange`, `JsonTableCol`; a column's function a `Json` with its holes, the row's item and PASSING's values). `sql_lower` writing L2 queries directly, no AST query made, is B6's (decided 2026-12-23: the L2 write stays either way, only the AST's making goes; `ast.hpp`'s removal makes the parse write L2 anyway). | the suite; B3b's law without JSON_TABLE's exception; D6 |
| B3e | **The makers of queries** make new trees (copy and share): the views' rewrite, the hidden columns of UPDATE ... FROM and DELETE ... USING, MERGE's join, the data-modifying CTEs' rewrite, the binder's `\x01` items. | no `ast::Query` changed in place |
| B3f1 | **l3's L2 writer goes**: `l2_of` (the laws') writes with sql-ir's `L2Writer`, deep (an AST node written, an L2 one of another document copied); `l3.cpp`'s writer writes L3 alone. | the laws, B2c2a's over every expression |
| B3f2 | **Stored as the binder leaves them**: a stored view's and function body's query read as an L2 query (`View::query` a `QueryH`), not an `ast::Query`; written L3 from the L2 tree with its resolutions (the writer reads `QueryRef`, B3a2). | M3's laws; no `ast::Query` held by the catalog |
| B4 | **DML.** INSERT, UPDATE, DELETE, MERGE, COPY get L3 items; the session's handlers read them. | no DML or COPY statement read in `lib/session/` but through `DmlRef` and `CopyRef`; no `ast::` in `copy.cpp` (restated 2026-12-24: what `dml.cpp`'s makers build, `ast::Expr`, `ast::Query`, `ast::SelectItem`, `ast::TableRef`, is the writer's input, B2c4e's with B6) |
| B4a | **`DmlRef`, a DML statement's reading** over the AST (B3a's way): INSERT's, UPDATE's, DELETE's and MERGE's target, columns, source, SET items, FROM, WHERE, ON CONFLICT, RETURNING, MERGE's WHEN clauses; `CteRef::dml()`. The binder and `dml.cpp` read it. | no DML field of `ast::Stmt` read in `lib/session/dml.cpp` but by `DmlRef` |
| B4b | **L2's DML forms** (`l3.logos`: `Insert`, `Update`, `Delete`, `Merge`, a SET item, ON CONFLICT, a WHEN clause; a `Cte`'s data-modifying statement), `L2Writer`'s; `DmlRef` reads them (B4a's family, both halves), and their law: every DML statement of the corpus, written and read as L2, reads as its AST through `DmlRef`. | the law green |
| B4c | **The makers read `DmlRef`**: what `dml.cpp` copies or rewrites (a view's ON CONFLICT, UPDATE ... FROM, MERGE's passes) is a writer's input made of its reading (`dml_value` and its parts); WITH's list the binder keeps is its readings (`CteRef`s). | no `DmlRef::ast()` in `lib/session/` |
| B4d | **The parse writes DML as L2**, a statement's data-modifying WITH query included (`Stmt` holds a `DmlH`); a maker's statement written by a deep writer; a SELECT's data-modifying WITH queries L2's too. | no DML statement held as an AST |
| B4e | **COPY an L2 item** (`Copy`, `CopyOption`), the parse's; `CopyRef` reads it; `CopyDef` and `CopyOpt` leave `ast.hpp`. Its statement (COPY (query) TO) is the `Stmt`'s until B6. | no `ast::` in `copy.cpp`; no COPY field of `ast::Stmt` |
| B5 | **DDL by family**, a commit each: tables and constraints, indexes, types and domains, functions and triggers, roles and grants, the rest. | no `ast::` in `lib/session/`, `lib/storage/` |
| B5a | **A session's small statements** (transaction control, savepoints, SET / RESET / SHOW, SET TRANSACTION, SET CONSTRAINTS, DISCARD, CHECKPOINT, LISTEN / UNLISTEN / NOTIFY, DECLARE / FETCH / MOVE / CLOSE, PREPARE / EXECUTE / DEALLOCATE, EXPLAIN, CALL, TRUNCATE, LOCK, ANALYZE / VACUUM / REINDEX): a `Utility` item, `UtilRef`. Decided 2026-12-24: a family's form has its own numbering (a TinyObjectMap holds keys 0-51, fewer than the statements' fields), its reader the AST's field names; the parse seals a statement as B4d's (the AST made, written, its fields cleared; B6 writes L2 directly). | the family's statements L2 items (a law over the corpus); their fields read through `UtilRef` |
| B5b | **Objects by name**: schemas, sequences, databases, DROP TABLE / VIEW / INDEX, RENAME, ALTER ... OWNER, REFRESH, collations, extensions, text search, ALTER VIEW / INDEX options: a `Named` item, `NamedRef`. (COMMENT ON names functions by signature: B5e's.) | as B5a's |
| B5c | **Roles and grants**: CREATE / ALTER / DROP ROLE, GRANT, REVOKE, ALTER DEFAULT PRIVILEGES, REASSIGN / DROP OWNED: a `Grant` item, `GrantRef`; a function's signature a `FnSig` (B5e's too). | as B5a's |
| B5d | **Types and domains**: CREATE / ALTER / DROP TYPE and DOMAIN: a `TypeDef` item, `TypeDefRef`; a column's definition a `ColumnSpec`, a CHECK a `CheckSpec` (B5g's too). | as B5a's |
| B5e | **Functions, triggers, policies**: CREATE / ALTER / DROP FUNCTION and PROCEDURE, DO, triggers, policies, COMMENT ON. Two commits: | as B5a's |
| B5e1 | Triggers, policies, COMMENT ON: an `Attached` item, `AttachedRef`; a trigger's definition a `TriggerSpec`, a policy's a `PolicySpec`. | as B5a's |
| B5e2 | CREATE / ALTER / DROP FUNCTION and PROCEDURE, DO: a `Routine` item, `RoutineRef`; a function's definition a `FnSpec` (BEGIN ATOMIC's statements the `Stmt`'s `atomic` until B6). | as B5a's |
| B5f | **Indexes**: CREATE INDEX (ALTER INDEX's options and ATTACH are B5b's): an `IndexStmt` item, `IndexRef`. | as B5a's |
| B5g1 | **Views**: CREATE VIEW, a `ViewStmt` item (its query the Stmt's until B6), `ViewRef`. | as B5a's |
| B5g2 | **Tables**: CREATE TABLE (AS, PARTITION OF, LIKE, MATERIALIZED VIEW), a `TableStmt` item, `CreateTableRef`; its parts' forms ALTER TABLE shares. | as B5a's |
| B5g3 | **ALTER TABLE** (its actions, ATTACH / DETACH PARTITION): an `AlterStmt` item, `AlterRef`. `ast::Stmt`'s fields stay the parse's scratch until B6 (each family's seal reads them). | as B5a's |
| B6 | **The session API.** msqld and msql ask a prepared statement what they need (its kind, its parameters' types, its result's columns, whether it is a transaction's statement) instead of reading `ast::`. `ast.hpp` is deleted. Planned 2026-12-24 as B6a-B6e: | `ast.hpp` gone; one tree per parse |
| B6a | **A statement's kind out of `ast::`**: `SK` and `StmtH` in `memoria/sql/statement.hpp` (`sql::SK`; `ast::SK` an alias until B6e); msqld names `sql::SK`. | no `ast::` in msqld |
| B6b | **The families' fields leave `ast::Stmt`**: the parse fills a draft (`ast::Draft`, the fields as they were), its seal makes the statement (kind, text, place, truncated names, its query, its item, its statements: `more`, `inner`, `atomic`); `alter_unsealed` and `seal_alter` work on a draft. Decided: the draft is the parse's and the writer's input, not a statement: nothing past the seal names it. | `ast::Stmt` of those fields alone; the suite; D6 |
| B6c | **Queries in the items**: SELECT (and VALUES, TABLE) a `SelectStmt` item; a view's, a table's AS, EXPLAIN's, DECLARE's, COPY's query in its item; `Stmt::query` goes. | no `QueryH` in `ast::Stmt` |
| B6d | **A statement's statements in its item**: ALTER TABLE's other actions, CREATE SCHEMA's elements, BEGIN ATOMIC's, EXPLAIN's and PREPARE's inner statement as items of the one document. | `more`, `inner`, `atomic` gone |
| B6e | **The parse writes L2** (with B2c4e; planned 2026-12-24 as B6e1-B6e4, the parse's nodes the writer's input in `lib/ir` as B2c4e decided, not a second tree): no draft, no `ast::Query`, no `ast::Expr`; `ast.hpp` deleted, `sql::Stmt` the kind, text, place and item. | `ast.hpp` gone; one tree per parse; D6 |
| B6e1 | **The readers' values out of `ast.hpp`** (planned 2026-12-24): `memoria/sql/kinds.hpp` (a place, a type's name, the expressions', literals', joins', set operations' and frames' kinds, a trigger's events, LIKE's options) and `memoria/sql/defs.hpp` (what a reader returns by value: a column's, a check's, a key's, a partition's, a sequence's, a role's, a privilege's, a function's, a trigger's, a policy's definition, a cursor's, a FETCH's), in `sql::`; the `ast::` names aliases until B6e4. | `ast.hpp` the AST's alone; the suite |
| B6e2 | **The engine's makers write L2**: `dml.cpp`'s rewritten statements and queries, `ExprBuilder`'s nodes, `l3.cpp`'s, `json.cpp`'s and `partitions.cpp`'s made queries are written by a deep writer (as `written` is) and read as items; the binder's AST copies (`query_ast`: `View::query`, `cte_main`, B3e's rewrites) become documents. | no reader made over an AST outside `lib/front` and `lib/ir`; D6 |
| B6e3 | **The readers lose their AST halves** (`ExprRef`'s node, `QueryRef`'s, `RangeRef`'s, `CteRef`'s, `DmlRef`'s draft); `ast::Expr`, `Query`, `TableRef`, `Cte` and `Draft` move to `lib/ir` as the writer's input, the parse's alone. | readers of L2 alone; D6 |
| B6e3a | **The readers L2's alone** (planned 2026-12-24): `QueryRef`, `RangeRef`, `CteRef`, `ItemRef`, `SortRef`, `WindowRef`, `SetRef`, `ConflictRef`, `WhenRef` and `RefList` read an L2 item only; `DmlRef` of a draft deleted (a draft is written, its item read); `QueryH` holds an L2 query only (`ast()` gone: `query_ast` makes an AST of one). | no reader over an AST; D6 |
| B6e3b | **The AST the writer's input in `lib/ir`**: `ast::Expr`, `Query`, `TableRef`, `Cte`, `Draft` and the bridges (`query_ast`, `range_ast`, `dml_value`, ...) out of the public headers. | the public headers name no AST node |
| B6e4 | **`ast.hpp` deleted**: the aliases go, `sql::Stmt` (kind, text, place, item) in `statement.hpp`. | `ast.hpp` gone |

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

**B1 as built (2026-12-23).** `lib/ir/l3.logos` holds L2's forms beside L3's: `ColName`
(0x1E: a column by its name, its qualifier as written, `x.*`), `ParamRef` (0x1F: `$n`) and
`DefaultExpr` (0x23), variants of `Expr`; every expression item has `pos` (key 40) and
`parens` (41), the other positions are fields of their items (a cast's `op_pos`, a type's
`pos` and `coll_pos`, a window's and a frame bound's `pos`, the SQL/JSON clauses' `ret_pos`,
a format's `pos` and `enc_pos`, a behavior's `pos`), a call has `arg_name_pos` and `qual`
(AT TIME ZONE's `pg_catalog.timezone`, for its errors), a `Field` with `star` 1 is
`(x).*`. Codes stay unique within the IR (A4, the law of d97b69792). `Scope::l2` puts
`l3.cpp`'s writer and reader in L2's mode: `l3::l2_of(ast::Expr)` writes the expression as
parsed (no catalog, no binder's record), `l3::l2_to_ast` reads it back; the reader reads the
keys 40 and 41 only in that mode, so stored trees' reads cost what they did.

The law (`tests/unit/sql_l2_test.cpp`, `[l2]`): every expression of every statement of
the pgdiff inputs that `parse_sql` takes, 30 699 of 182 files, written as L2 and read back,
is itself field by field, positions included; 30 490 do, the other 209 have a subquery
(B3's: their queries' own expressions are checked). Two things are outside B1's items:
- `Expr::src`, a stored expression's text (S6c): L1's, a span of the statement's text;
  B2 gives the statement's document its text and the root a span.
- UPDATE's targets, which the parse writes as calls of `"\x01array_set"`,
  `"\x01field_set"`, `"\x01multiassign"` and `"\x01set_error"` (C++'s `\x` takes every
  hex digit: the first two names begin with the characters 0x1A and 0x1F; the engine
  compares the same literals) and whose subscripts have no base (`subscript_spec`): B4
  gives them items; the law checks their operands.

No statement's path changes. The prepare probes against d97b69792 (scripts/perf-probe.sh
on `build/release`, medians of 5): insert 43.50 → 43.52 K, update 69.70 → 69.71 K, point
147.54 → 147.53 K, join3 646.1 → 646.6 K (+0.08 %), ddl 825.0 → 825.2 K, view 273.3 →
274.3 K (+0.34 %). Callgrind places view's difference in glibc's `_int_malloc` and
`malloc_consolidate`, with the same calls of `malloc`: the heap's layout, not the
writer's or the reader's code.

**B2a, first step (2026-12-23).** `lib/analyze/expr_ref.hpp`; the expression binder's
entry and its callees take `ExprRef`: `Binder::expr`, `expr_body`, `subquery`,
`row_subquery`, `window`, `column`, `func`, `builtin_func`, `user_func`, `ordered_set_agg`,
`bind_call`, `json_ctor`, `json_context`, `json_func`, `is_json`, `array_expr`,
`subscript_one`, `any_all_rest`. The functions that make expressions (`named_args`,
`row_stars`, `row_compare`) keep `const ast::Expr&` for B2b; their callers pass `.ast()`, as
do the places that copy a node to change it. `text()`, `qual()` and `op()` return
`const std::string&` until the helpers they feed (`resolve`, `missing_rte`, ...) take
`string_view`s. The handle's address is refused (`= delete` with its message): a map keyed
by `&e` would key by the handle. The prepare probes do not move (point 147.53 → 147.50 K,
update 69.71 → 69.69 K, view 274.28 → 274.35 K, join3 646.60 → 646.77 K).

**B2a's rest and B2b (2026-12-23).** The binder's entries (`bind_scalar`, `bind_over_*`,
`bind_check_over`, `bind_index_part`, `bind_table_check`, `bind_policy_expr`) and walkers
(`first_subquery`, `expr_has_subquery`, `col_name`, `leftmost_pos`, ...) take `ExprRef`;
`text()`, `qual()`, `op()` are `string_view`s and `resolve`, `missing_rte`, `user_named`,
`agg_type` take them. `lib/analyze/expr_builder.hpp`: what the binder makes goes through
`Binder::made_`, an `ExprBuilder` (`literal`, `column`, `unary`, `binary`, `cast`, `field`,
`call`, `json`, `subquery`; `with_args`, `with_type`, `with_call`, `call_with_clauses`,
`copy`), which owns its nodes for the binder's life: a cast to a domain's base type, the
typed literals of `ARRAY[...]::t[]`, a row comparison's pairs and a row `IN` list's
disjunction (`row_compare`), `row_stars`, `named_args` (now an `ExprRef`), a SQL/JSON
aggregate's call and `JSON_ARRAY(query)`'s, a FROM function's call, an array assignment's
subscripts. `ExprBuilder::held` gives an AST container (a query's item) a node without
owning it, until B3. The binder's maps (`multi_subs_`, the record's) key by `id()`. Left:
`domain_check_over` (a DDL helper, B5's). The prepare probes do not move (point 147.53 K,
update 69.70 K, view 274.15 K, join3 646.45 K, insert 43.52 K).

**B3's steps (decided 2026-12-23).** B2's order again: the reading interface first, over
the AST (B3a), then the L2 forms and their law (B3b), the reading of them (B3c), the parse
(B3d), the makers (B3e) and what the catalog stores (B3f). B3d is where `ExprRef`'s L2
half takes every expression, so B2c4 follows B3f.

**B3a2 as built (2026-12-23).** The printers and the walkers read through the same
family: `query_sql`'s printer, `ruleutils`' deparser, l3's writer (a level's ranges are
`RangeRef`s, found by the record's ids), the record's check (`resolutions_missing`), the
databases' walk of a view's relations (`table_refs_of`, `query_relations`,
`rewrite_view_refs`' callbacks take a `RangeRef`), dml's `from_quals`, `shadowed` and
`reads_from_query`, and the sessions' look for a data-modifying WITH query. A list of
sort keys is `Sorts` (a window's and an aggregate's ORDER BY read as one); `RefList`'s
iterator holds the vector, not the list, so an iterator of a temporary list stays good.
What still reads `ast::Query` directly: its makers (the parse, `sql_lower`, l3's reader,
the DDL and DML rewrites), which B3d and B3e change. Prepare probes against B3a1: point 152.50 →
152.53 K, update 70.47 → 70.50 K, view 277.62 → 277.62 K, join3 648.53 → 648.56 K, insert
42.87 → 42.88 K.

**B3b as built (2026-12-23).** `l3.logos` holds L2's query forms beside L3's: a `Query`'s
`items` (L2's targets as written; L3's are `targets`, named) and its place; an `Item` (an
expression and its alias, or `*` and `q.*` with the relation's name, at its place); a
`RelName` range (a relation by its name as written, schema, ONLY, alias, column aliases,
its place and its name's end: a table's, a view's, a WITH query's and a catalog relation's
alike, the binder tells them apart); a function in FROM by its name (`FuncRange`'s
`schema_name`, LATERAL, its places; its `cols` empty, the binder's); the places of a WITH
query, a subquery's range and a join. The new fields are optional and the new schemas
L2's: the catalog's format does not change. l3's writer and reader take a query in L2
(`Scope::l2`; `l3::l2_of(QueryRef)`, `l3::l2_query_ast`), and an expression's subquery,
`ARRAY(query)` and `JSON_ARRAY(query)` with it. Two parts are not held yet (0A000): a
data-modifying WITH query (B4's, as the plan has it) and JSON_TABLE (B3d's: the parse's
queries must all be L2 then). The law (`sql l2: B3b`) writes each of the regression
inputs' 11487 statement queries and reads it back as itself, positions included: 11445,
the rest 32 data-modifying WITH queries and 10 JSON_TABLEs; B1's law now sees the
expressions with a subquery too (30698 of 30699). Prepare probes, on the Logos snapshot
of the varint fix (the same build before the step: point 152.44, update 70.45, view
277.50, join3 647.73, insert 42.84 K): point 152.02 K, update 70.38 K, view 277.21 K,
join3 649.33 K, insert 42.77 K.

**B3c as built (2026-12-23).** The `QueryRef` family holds an AST node or an L2 item
(`of_l2`), as `ExprRef` does: `QueryRef` (a `Query`), `ItemRef` (an `Item`), `RangeRef` (a
`RelName`, `QueryRange`, `JoinRange` or `FuncRange`, its kind by its schema), `CteRef`,
`SortRef` and a new `WindowRef` (an OVER's or a WINDOW entry's: `name`, `partition`,
`order`, `mode`, `start` and `end` as `Bound`s, ...; `def()` the `ast::WindowDef` the
binder's resolution makes new windows of, an L2 item's expressions borrowed). `RefList`
reads a vector or an L2 sequence (`L2Element` makes an element's Ref: a `Name` a
`TextRef`, a `Row` an `ExprRef::Args`). `ExprRef::query()` is a `QueryRef`, `over()` a
`WindowRef`, `agg_order()` a `Sorts` (a `SubLink`'s, a call's, a SQL/JSON aggregate's);
`query_ref.hpp` is included at `ast.hpp`'s end. Accessors that copied or that an L2 item
cannot lend return by value or as Refs: `RangeRef::arg_names` (`NameRefs`),
`arg_name_pos`, `col_defs`, `QueryRef::grouping_sets` (with `has_grouping_sets` for the
test); `QueryRef::windows` is a `Windows` list. The binder's named windows are a
`Windows` and `resolved_window` reads `WindowRef`s; the printers, l3's writer, the
record's walk and the databases' walk read windows through `WindowRef`. What reads
`ast()` still (an AST's alone): the makers, a SQL/JSON constructor's query. The law (`sql
l2: B3c`): each of the corpus's 11445 queries L2 holds, read as an L2 item, gives its
AST's accessors, its parts' and its expressions' (56141 nodes, each an L2 item's);
`Alike`, B2c2a's comparison, now compares queries, windows and sort keys, so B2c2c's
law compares the parse's subqueries too. Prepare probes against B3b: point 152.02 →
152.76 K, update 70.38 → 70.43 K, view 277.21 → 279.02 K, join3 649.33 → 647.88 K, insert
42.77 → 42.84 K (a branch in each accessor; point now 3.5% over B0).

**D6 regained (2026-12-23).** A profile of prepare-point (callgrind) gave 18% of its
instructions to `std::format`: `rel_key` (the catalog's "schema/name", 16 a prepare, about
620 instructions each) and `set_key` (a bound node's key, every node). Both now append
`std::to_chars`' digits; the keys are the same text. Prepare probes: point 152.76 → 125.06
K, update 70.43 → 70.27 K, view 279.02 → 216.95 K, join3 647.88 → 505.37 K, insert 42.84 →
42.67 K: against B0, −15.3%, +0.8%, −20.6%, −21.8%, −1.9%.

**B3d1 as built (2026-12-23).** `query_ast(QueryRef, doc)` (query_ref.hpp, sql-ir's) makes
the AST of an L2 query: its parts AST (`range_ast`, `exprs_ast`, `sorts_ast`, a window's
`WindowRef::def(doc)`), its expressions the handles they are (`operand_of`: an L2 node's
`ExprH::l2` over `doc`); an AST query's is itself, owning nothing. `node_value` of an L2
node fills its query, OVER, ORDER BY and SQL/JSON clauses by it (declared in ast.hpp,
defined in query_ref.hpp). `ExprRef::json()` reads an L2 `Json` item (as l3's Reader
makes its clauses) and returns the pointer (an L2 item's clauses are made: a caller holds
the pointer, not a reference into it). B3b's law reads each query a second way,
`query_ast` of its L2 reading: 11445 alike. Prepare probes against the key change: point
125.06 → 125.18 K, update 70.27 → 70.27 K, view 216.95 → 217.28 K, join3 505.37 → 506.28 K,
insert 42.67 → 42.66 K.

**B3d2 as built (2026-12-23).** `QueryH` (query_ref.hpp; ast.hpp includes the file before
`Stmt`) is `Stmt::query`: an AST query (a maker's: implicit from a `QueryP`) or an L2
query with what keeps its document (`QueryH::l2`); `*` and `->` a `QueryRef`, `ast()` the
bridge (an L2 query's AST made once by `query_ast` and held beside it: `*` stays the L2
reading, the identities a binder's record keys); the implicit
`QueryP` and `get()` are deleted with a message. The readers of a statement's query read
it as a `QueryRef`: a reparsed expression's (`SELECT <expr>`: a default, a trigger's WHEN,
a policy's, a cast's type), INSERT's VALUES rows, a function's inlinable body, the
data-modifying WITH queries' check. What keeps an AST takes `ast()`: a view's and a
materialized view's query (`View::query`, `mv_query`; B3e's rewrites read them), the
data-modifying WITH queries (B4's), a renamed policy's expression handle. A function
body's statements (`l3::BodyStatement`) hold a `QueryRef`. Prepare probes against B3d1:
point 125.18 → 124.61 K, update 70.27 → 70.33 K, view 217.28 → 215.91 K, join3 506.28 →
507.20 K, insert 42.66 → 42.69 K.

**B3d3a as built (2026-12-23).** `L2Writer` (lib/ir/l2_write.hpp) writes L2's queries:
`query(const ast::Query&)` with its WITH queries, set operations, VALUES rows, items,
ranges (`RelName`, `QueryRange`, `JoinRange`, `FuncRange`), GROUP BY as parsed with its
grouping sets' ordinals, windows and sort keys; and the expressions that hold a query
(`SubLink` kinds 1–4), an OVER, an ORDER BY, WITHIN GROUP, SQL/JSON clauses (`Json`). An
operand is taken through `operand()`: an L2 item, or (a writer made by `L2Writer::deep`)
an AST node written too. What it does not hold leaves the node or the query an AST: a
data-modifying WITH query (B4's), JSON_TABLE (B3d3b's), a column definition list of a
table, a subquery or a join (the binder's syntax error, PB1). `sql_lower`'s
`stmt_query` writes a SELECT's and an INSERT's query as an item of the statement's
document. The binder's record hook (`resolutions_seen`) takes a `QueryRef`;
JSON_ARRAY(query)'s made nodes (an AST copy of its query, `query_ast`) are bound
unrecorded, the record keeping the entries of the query bound as written. The law
B2c2c reads each statement's L2 query against the AST parse's (`Diff`): 10840 queries
alike. Prepare probes against B3d2: point 124.61 → 128.79 K (+3.4%), update 70.33 →
69.97 K, view 215.91 → 222.19 K (+2.9%), join3 507.20 → 519.41 K (+2.4%), insert 42.69 →
44.58 K (+4.4%): the parse makes the AST query, then writes it. Against B0 −12.7%, +0.4%,
−18.7%, −19.6%, +2.5%, inside D6. The parse writing L2 directly (no AST query made) is
B3d4's.

**B3d3b as built (2026-12-23).** `sql_lower`'s `l2_query` lowers EXPLAIN's, CREATE VIEW's,
CREATE TABLE ... AS's (a materialized view's too) and DECLARE's query with L2 on and
writes it as an item. A view binds and writes its statement's L2 query (its record's
keys the L2 nodes'); `View::query` is the AST copy (`QueryH::ast()`) the expansion
binds. B2c2c's law: 11370 statements' queries L2, alike; 60334 of 62286 expression nodes
L2. JSON_TABLE's L2 form moved to B3d4: its columns' functions hold placeholders an L2
`Json` cannot (an argument is an item), so it needs a form of its own. Prepare probes
against B3d3a: point 128.79 → 129.46 K, update 69.97 → 69.98 K, view 222.19 → 226.22 K,
join3 519.41 → 519.63 K, insert 44.58 → 44.59 K; against B0 −12.3%, +0.4%, −17.3%,
−19.6%, +2.5%.

**B3d4 as built (2026-12-23).** `l3.logos`: `JsonTableRange` (code 0x51: context, FORMAT,
path, path name, PASSING's names, values and formats, ON ERROR, columns, alias, places)
and `JsonTableCol` (0x50: kind, name, function, NESTED's path and columns, places), a
`Range` variant `JsonTable`; `Json.holes` (21): the operands' places no item holds, `args`
the rest. `L2Writer` writes JSON_TABLE (a column's function by `json(e, holes)`, placed as
`write` places an item); `RangeRef::jtable(doc)` makes the `ast::JsonTable` of an L2 range
(its expressions the items, a column's function an AST node with its holes put back) and
returns the pointer (`has_jtable()` the test); l3's Reader reads it for the laws.
`l3::l2_of(QueryRef)` writes with sql-ir's writer, deep (l3's L2 query path no law's from
now: it goes in B3f). The laws compare JSON_TABLE (`Diff::jtable`). B3b: 11455 of 11487
queries read back, the 32 left data-modifying WITH queries (B4's); B2c2c: 11380 queries
L2. The writer's setters of an absent value (a flag false, a text empty) are not called:
each removed a key it did not have. Prepare probes against B3d3b: point 129.46 → 128.59
K, update 69.98 → 69.66 K, view 226.22 → 224.89 K, join3 519.63 → 517.77 K, insert 44.59
→ 44.35 K; against B0 −12.9%, −0.1%, −17.7%, −19.9%, +1.9%.

**B3e as built (2026-12-23).** The makers already copied before they changed (the DML
rewrites' `make_shared<ast::Query>(*q)`, G6's main query, MERGE's and UPDATE ... FROM's
made queries, JSON_ARRAY(query)'s); the types now say so. `ast::QueryP` and
`ast::TableRefP` hold a `const` tree; a maker's own, while it makes it, is an
`ast::QueryM`, `ast::TableRefM` (the parse's `query`, `select`, `query_expr`, `table`,
`json_table` return one). With the change only the parse's query lowering (13 places,
one a test's) changed a held tree: a held query changed in place is a compile error
(the law "B3e, a held query is not changed in place" holds it with static_asserts). The
binder's `\x01` items are expressions, made by `ExprBuilder` (B2c3a's). Probes unchanged
(point 128.59 K, update 69.66 K, view 224.93 K, join3 517.84 K, insert 44.36 K).

**B3f1 as built (2026-12-23).** `l3::l2_of(ExprRef)` and `l2_of(QueryRef)` write with
`L2Writer::deep`: an AST node written, an L2 operand of another document copied
(`node_value` of it, written), so the tree's document is its own. `l3.cpp`'s Writer lost its
L2 path (`l2_node`, `clauses_of`, `l2_items`, `l2_range`, the `s_.l2` places): −245
lines; `Scope::l2` is the reader's. B2c2a's law covers the expressions with a query, a
window or SQL/JSON clauses (it skipped 487): 30698 of 30699 read alike, the one left an
UPDATE's target (B4's). The prepare path is not touched (no probe).

**B3f2 as built (2026-12-23).** `View::query` and `Table::mv_query` are `QueryH`s: a view
created or re-parsed holds its statement's L2 query (the statement's document kept); one
loaded from its stored tree holds `l3::query_l2(def)`, the reading made L2 by the deep
writer (a document of its own; at the load, not at a prepare). The catalog's queries are
every session's: nothing calls `ast()` on them (it fills a member), their readers read a
`QueryRef` (`push_target`'s levels, `view_level`'s updatability checks, the binds). The
stored tree is written from the L2 query with the binder's record by `l3.cpp`'s writer
(it reads a `QueryRef` since B3a2). Prepare probes against B3e: point 128.59 → 128.93 K,
update 69.66 → 69.89 K, view 224.93 → 227.81 K (+1.3%: the view's query bound as L2),
join3 517.84 → 518.64 K, insert 44.36 → 44.54 K; against B0 −12.6%, +0.3%, −16.7%,
−19.8%, +2.4%.

**B2c4a as built (2026-12-23).** `Lower::script` opens the L2 scope for each statement
(a document each); the scopes of INSERT, UPDATE, DELETE, SELECT and `l2_query` went, and
ON CONFLICT's AST scope with them. Nothing else changed: the readers took `ExprRef`
already (B2a–B2c3), and the pgdiff suites differ from PostgreSQL in the same units as
before. `prepare-ddl` (a 40-column CREATE TABLE) 744.73 → 777.30 K (+4.4%; B0 825.3 K,
−5.8%): half of it `stored()`'s `ExprH::ast()` (the root copied to set its `src`),
B2c4b's. The other probes do not move (point 128.68 K, update 69.65 K, view 227.04 K,
join3 517.36 K, insert 44.34 K).

**B2c4b as built (2026-12-23).** A stored expression's text is L2's: key 46 (`src`) of
every L2 expression schema, `ExprRef::src()` reads it, `ExprH::with_src` writes it into
the item (its maker's own) or copies an AST node; `L2Writer` writes an AST node's. The
parse's edits are made of handles: `group_cols` takes a row's operands by
`ExprH::operand`, `field_assignment` and SET's array and field assignments, an index's
and ON CONFLICT's COLLATE keys take `ExprH`s (`column()` names one), `set_pos` writes a
finished item's position in place; POSITION(a IN (subquery)) makes its query AST
(`query_ast`) to write it again, a rare form. `placed_in_source` takes the handle. A
side member on `ExprH` (tried first) cost every probe 0.6–1.0 % (ExprH copied wider);
the key costs nothing. `prepare-ddl` 777.30 → 750.51 K (−3.4 %); point 129.05 K, update
69.94 K, view 227.79 K, join3 519.50 K, insert 44.54 K (+0.3–0.45 %, a build's spread).

**B2c4's order (decided 2026-12-23/24).** The builder, the stored trees' reader and the
session's handlers write L2 already (B2c3a–B2c3d): what they hold of `ast::Expr` is a
writer's input on the stack. The AST half of `ExprH` was left as the writers' fallback for
one form: an expression holding a query with a data-modifying WITH query
(`SELECT (WITH d AS (DELETE ... RETURNING id) SELECT count(*) FROM d)`, B1's one
expression not held). PostgreSQL refuses it (0A000, "must be at the top level"), and the
binder needs only that it is one and where: L2 marks it (B2c4c1) rather than waiting for
L2's DML forms (B4). So B2c4c–B2c4e come before B4, as planned.

**B2c4c1 as built (2026-12-24).** `l3.logos`' `Cte`: `query` optional, `modifies`
(key 4). `L2Writer::query(q, top)`: a data-modifying one nested is a mark; at the top (a
statement's query: `stmt_query`, `l2_of(QueryRef)`) none, the query left the AST's.
`ast::Cte::modifies` holds a mark read back; `CteRef::modifies()` is what every reader
asks (the binder's 0A000, ruleutils', query_sql's, the materialized view's 0A000, G6's
checks). The laws: B1 30698 of 30698 expressions read back, B2c2c's 62285 of 62285 nodes
L2 items, B3b's 29 not held the statements' own data-modifying WITH queries (B4's). The
prepare path writes one more key on the rare form; no probe.

**B2c4c2 as built (2026-12-24).** `ExprH` is an L2 node's handle: a node and what keeps
its document (16 bytes less); `ExprH(ExprP)`, `ast()` and the implicit AST are deleted
with messages, `made_ast` and `make_ast` are gone. `L2Writer::finish` never makes an AST: a
write's failure is out of memory and terminates (an assertion says so in a debug build);
an operand of a document the writer does not keep is copied into its own (`fits` false:
a deep writer's every foreign one, another's of a document none keeps). Two forms L2 did
not hold got items: an assignment's subscript (`SET a[i] = v`: `Subscript`'s `arg`
optional, `spec`, key 6; `ExprRef::spec()`), and an UPDATE target's call's text
(`"\x01field_set"`'s field, ...: `Func`'s `text`, key 47). A JSON_TABLE column's call is a
writer's input (`shared_ptr<const ast::Expr>`: its holes are no operand). The parse's AST
mode (`lower_writes_l2`) is gone, and with it B2c2c's law that read the parse's L2 trees
as the AST parse's: B1's and B3b's laws read every expression and query back from its
copy, `Diff` comparing expressions by `Alike` (`ExprRef`s). CALL's call (PL/pgSQL's OUT
arguments) and ON CONFLICT's keys are read as `ExprRef`s. Prepare probes against B2c4b:
point 129.05 → 126.92 K (−1.7 %), update 69.94 → 68.87 K, view 227.79 → 226.41 K, join3
519.50 → 512.45 K, insert 44.54 → 44.08 K, ddl 750.51 → 741.47 K; against B0 −14.0 %,
−1.2 %, −17.2 %, −20.7 %, +1.3 %, −10.2 %.

**B2c4d as built (2026-12-24).** `ExprRef` reads an L2 node only: its `ast::Expr` pointer,
the constructors of one (deleted with a message) and `ast()` are gone, and every accessor
lost its AST branch. `Args` keeps its container form (an AST query's GROUP BY, a VALUES
row: their items L2 nodes) and gained holes: a `Json` item's key 21, read as null operands
in their places, so a JSON_TABLE column's call reads as L2 (`JsonTableCol::call`, which
`RangeRef::jtable` fills; the parse's AST query's, a data-modifying WITH query's
statement's, is written into a document of its own, `L2Writer::finish_column_call`).
`node_value` reads L2 alone; `l3::l2_of(ExprRef)` copies. Prepare probes against B2c4c2:
point 126.92 → 126.81 K, update 68.87 → 68.73 K, view 226.41 → 224.56 K (−0.8 %), join3
512.45 → 511.60 K, insert 44.08 → 44.01 K, ddl 741.47 → 741.39 K.

**B4a as built (2026-12-24).** `include/memoria/sql/dml_ref.hpp` (sql-ir's, included at
`ast.hpp`'s end): `DmlRef` (INSERT, UPDATE, DELETE, MERGE: kind, place, target's schema,
name, place, alias and ONLY; INSERT's columns, their places, field paths and subscripts,
source and OVERRIDING; SET items and their places; FROM; WHERE; ON CONFLICT; RETURNING;
MERGE's WHEN clauses; WITH; a MERGE pass's marks), `ConflictRef`, `WhenRef`, `SetRef`
(read as the pair it replaced: `const auto [name, e] = set`) and `Positions`; an
expression reads as an `ExprH` (a maker builds on it). `dml.cpp`'s handlers read the
statement through it, and the binder's DML entry points take readings
(`bind_returning(Items)`, `bind_array_assignment(Exprs)`, `bind_field_assignment(NameRefs)`).
What is copied or rewritten reads `ast()`: a view's ON CONFLICT, UPDATE ... FROM's
statement (`plan_from`), MERGE's passes, and WITH's list the binder keeps
(`Binder::StmtCtes`); they are B4d's (the makers write L2) and B4c's. COPY's WHERE is
B4's last step. A test reads the three statements' parts; static assertions hold the
deleted members. Prepare probes: unchanged (insert 44.01 → 43.99 K, update 68.73 →
68.72 K).

**B4b as built (2026-12-24).** `l3.logos`: `Insert`, `Update`, `Delete`, `Merge` (codes
0x55-0x58; one numbering of their keys, so `DmlRef` reads a key whatever the kind: WITH
1-2, the target 3 as a `RelName`, INSERT's columns, places, field paths and subscripts
4-7, OVERRIDING 8, source 9, ON CONFLICT 10, RETURNING 11, a MERGE pass's marks 12-13 and
19, SET items and places 14-15, FROM 16, WHERE / ON 17, WHEN clauses 18), `Names` (0x52, a
field path), `SetItem` (0x53), `OnConflict` (0x54: its keys' expressions with `holes`, the
places of a column's key), `MergeWhen` (0x59), the sum `Dml`; `Cte.stmt` (5), a
data-modifying WITH query's statement beside its mark. `L2Writer::dml` writes them (a DML
statement's WITH with its statements; an INSERT's L2 source taken when it is of the
document, else copied), `ctes`, `items`, `ranges` and `positions` shared with the queries'.
`DmlRef`, `ConflictRef`, `WhenRef`, `SetRef`, `Positions` read L2 items (`of_l2`);
`CteRef::stmt()` a WITH query's statement. An expression reads as an `ExprH` by value: an
AST's handle, or an L2 node borrowed (the statement keeps its document; a maker's writer
copies a borrowed operand). The law: 3265 DML statements of the corpus (2273 INSERT, 609
UPDATE, 301 DELETE, 82 MERGE), written by a deep writer and read through `DmlRef::of_l2`,
read as their ASTs (`Alike::dml`: every part, place and expression node, 14822 of them, an
L2 item's); a test reads the forms directly. B4c is now the makers (the reading of L2 was
B4b's). Prepare probes: insert 43.99 → 44.06 K (+0.2 %: `where()` and the SET items'
values copy a handle), update 68.72 → 68.74 K, the others unchanged.

**B4c as built (2026-12-24).** `dml_ref.hpp`: `dml_value` (a statement's reading made a
writer's input, as `query_ast` is of a query: an AST statement's queries, ranges and WITH
statements aliased, owning nothing; an L2 one's expressions borrowed), `item_value`,
`sets_value`, `positions_value`, `conflict_value`, `when_value`, `cte_value`, `ctes_of`.
`dml.cpp`'s makers build of them: a view's ON CONFLICT (`conflict_value`, `dml_value`),
UPDATE ... FROM (`dml_value`, `range_ast`, `item_value`), MERGE's passes (`item_value`,
`sets_value`, the source by `range_ast`). `Binder::StmtCtes::with` is the readings
(`std::vector<CteRef>`); `prepare_ctes` takes them, a data-modifying query's statement by
`CteRef::stmt()` (an L2 one's made a writer's input, B4d's); MERGE's join CTE is the
statement's (`Prepared::merge_join`). Triggers read RETURNING's presence through `DmlRef`.
No `ast()` of the DML readings is left in `lib/session/`. The B4b law also reads
`dml_value` of every L2 reading as the statement. Prepare probes: insert 44.06 → 44.04 K,
update 68.74 → 68.76 K, point 126.76 → 127.18 K (+0.3 %) and view 224.56 → 225.18 K
(+0.3 %): no code of theirs changed (the binder's object code moved); within D6's
budget (−13.8 % and −17.6 % against B0).

**B4d as built (2026-12-24).** The parse writes a DML statement as an L2 item of the
statement's document (`Lower::seal`, after the statement is made: its expressions and
source are items of that document already, a WITH query's statement is written in it),
held as `Stmt::dml` (a `DmlH`: the item and what keeps its document); the AST's DML fields
are then none, and `DmlRef` reads the item. PREPARE's statement is sealed too. A statement
L2 does not hold keeps its AST (none in the corpus: the B4b law now also checks that each
of its 3265 parsed statements is an L2 item with no AST fields). The target is in the
statement's item (keys 3 and 20-23: name, schema, alias, ONLY, place), not a `RelName` of
its own: an item fewer per statement. `L2Writer::query` writes a statement's query's
data-modifying WITH queries with their statements (B2c4c's nullopt is gone), and
`query_ast` makes a WITH query's statement too (`cte_value`). `dml_stmt` makes the
statement of an L2 WITH query's item; `prepare_ctes` takes the document that keeps it
(a SELECT's query's, a DML statement's). A maker's statement (a view's ON CONFLICT, UPDATE
... FROM's, MERGE's passes) is written by a deep writer (`written`: a document of its own,
borrowed operands copied). What read the DML fields directly reads `DmlRef`: COPY's
RETURNING check, `temp_only`, the trigger cycle's relations, `writes_in_with`. The test
walker (`Roots`) reads DML statements through `DmlRef`. Criterion: no DML statement the
parse makes is held as an AST (the makers' input still is, until B6). Writing the item
costs the parse about 1.0 K instructions per INSERT (it builds the AST first; the parse
writing L2 directly is B6's), paid for by `TextPool`: its deque is made by the first
`keep` (a libstdc++ deque allocates when made; a prepared statement's pool keeps
nothing). Prepare probes against B4c: insert 44.04 → 43.58 K (45.08 K before the pool's
change), update 68.76 → 69.89 K (+1.6 %; B0 +0.3 %), point 127.18 → 124.43 K, view
225.18 → 223.20 K, join3 511.03 → 508.84 K, ddl 740.76 → 740.06 K. Execution probes with
the pool's change (100000 rows): numeric 359.13 → 359.22 M, group 189.85 → 189.95 M,
insert 1136.40 → 1136.50 M, point 121.6 → 119.3 K.

**B4e as built (2026-12-24).** `l3.logos`: `Copy` (0x5A: the relation's name 3, schema
20 and columns 4; WHERE 17 and its place 25; FROM 26, PROGRAM 27, STDIN / STDOUT 28, the
file 29, the place of PROGRAM's STDIN / STDOUT error 30, the options 31; its place 40) and
`CopyOption` (0x5B: name, argument's kind, value, list, place), `export Copy` (logosc
emits what an export reaches). The parse writes COPY's item directly (`copy_stmt`: its
options gathered, then written into the statement's document; its WHERE the expression's
item), held as `Stmt::item`; `DmlH` is `StmtH`, `Stmt::dml` is `Stmt::item`, one item
for a statement whatever its kind. `CopyRef` reads it (`from`, `program`, `stdio`,
`file`, `program_stdio_pos`, `schema`, `name`, `cols`, `where`, `where_pos`, `opts`,
`inner`), `CopyOptRef` an option (`CopyArg` its argument's kind) through `CopyOpts`.
`ast::CopyDef`, `ast::CopyOpt` and `Stmt::copy` are gone; `copy_options` takes a
`CopyRef`; `bind_copy`, `open_copy_file`, `run_copy_from`, `Statement::copy_direction`, the COPY
handler and `temp_only` read it. COPY (query) TO's statement is the `Stmt`'s `inner`
(sealed as any statement) until B6 makes a statement an item. The test walker reads COPY
through `CopyRef` (B1's law: 30742 expressions, COPY's WHERE among them, 30698 before); a
test reads the forms. B4's criterion is restated: no DML or COPY statement read in
`lib/session/` but through `DmlRef` and `CopyRef`; the makers' inputs are B2c4e's.
`copy_options` compares an option's name as a string, as before: as a `string_view` it
cost `CopyReader::split` (the same unit) its inlined compare, copy-from +0.5 %. Probes
against B4d's build: copy-from 695.04 → 695.85 M (100000 rows), copy-to 363.56 → 363.58
M, copy-from-binary 548.05 → 547.35 M; prepare insert 43.56 → 43.73 K, update 69.89 →
70.03 K, point 124.43 → 124.86 K, join3 508.76 → 510.14 K: all in glibc's `_int_malloc`
(callgrind, prepare-point: +360 instructions a prepare, no code of the parse's or the
binder's changed), `ast::Stmt` 16 bytes smaller (no `copy`) and the heap's bins other.

**B6a as built (2026-12-24).** `SK` moved to `memoria/sql/statement.hpp` (sql-ir), with
`sql::StmtP`; `ast::SK` is an alias of it until B6e. msqld names `sql::SK` and
`sql::StmtP`: no `ast::` left in it.

**B6b as built (2026-12-24).** `ast::Stmt` holds the kind, place, text, truncated names,
the query, the item and the statements (`more`, `atomic`, `inner`); the families' fields are
`ast::Draft`'s, a `Stmt` with them, beside it in `ast.hpp` rather than in `lib/ir` (a WITH
query's data-modifying statement, `Cte::dml`, is a draft and `ast::Cte` is in `ast.hpp`
until B6c). The parse makes drafts (`make()`); `Lower::seal` writes a draft's item and
returns a new `Stmt` moved out of it, and a statement L2 does not hold is a lowering error
(XX000; none in the corpus) where it stayed an AST before. `DmlRef` reads a `Stmt`'s item
only (an assertion), a draft's fields through its own overload; `dml_value` makes a draft,
`written` takes one (a maker's statement L2 does not hold terminates), `alter_unsealed`
returns one and `seal_alter` makes the statement from it. A parse's WITH statement in a
SELECT's query is written when the query is prepared (`prepare_ctes`). The unit tests'
"AST fields kept" checks became one law: `static_assert(!HasFamilyFields<ast::Stmt>)`.
CREATE SCHEMA's CREATE TRIGGER read its schema from the AST, none since B5e1: it reads the
item's. Probes (D6): insert 44.21, point 124.68, join3 513.66, ddl 820.63 M (B0: 43.5,
147.6, 646.3, 825.3): a statement is smaller, copied for less.

**B6c as built (2026-12-24).** `l3.logos`: `SelectStmt` (0x7B, exported: a SELECT's,
VALUES', TABLE's query) and a `query` key in `Utility` (26: EXPLAIN's, DECLARE's),
`ViewStmt` (11) and `TableStmt` (29: AS, a materialized view's). `Stmt::query` is the
draft's; `statement_query(const Stmt&)` (stmt_ref.hpp) reads the item's as a `QueryH` of
the item's document, by the item's kind, not the statement's: a cursor's query statement
(execute.cpp) is a SELECT holding its DECLARE's item. An INSERT's source stays
`DmlRef::query()`. The handle is by value (its `ast()` made at each call: kept in a local
where held). `L2Writer::stmt_query` takes a query of the document as it is, copies another
(B4d's, now shared by the DML writer). A statement whose item cannot be written, a query L2
does not hold among them, is the parse's XX000 (`unwritten`), not a terminate. The one
query L2 did not hold, a table's or a subquery's column definition list (PB1), is now the
parse's syntax error, as gram.y's (`alias()`); the binder's check stays for an L2 range.
Law: 9199 statements' queries of 5 kinds, every one its item's (the corpus had none left
an AST). Probes (D6): insert 44.35, point 125.30 (+0.6 M: the SELECT's item), join3 513.86,
ddl 819.92 M.

**B6d as built (2026-12-24).** `l3.logos`: `Statement` (0x7C, exported: a kind, its text,
its item, its place) and `StmtItem`, a schema enum of the families' forms; a `stmts` key (41)
in `AlterStmt`, `TypeDef`, `Named`, `Grant`, `Utility`, `Copy` and `Routine`. `more`,
`inner` and `atomic` are the draft's; `Lower::seal` writes them, sealed first, as the item's
statements (`L2Writer::statements`, through `done()`; COPY's item, the parse's, gets its
statement written in it afterwards). `statements_of(const Stmt&)` (dml_ref.hpp) makes each
statement at the call, its item of the parent's document; `inner_of` takes the first.
`RoutineRef::fn().atomic`, CREATE SCHEMA's elements, ALTER TABLE's and ALTER TYPE's actions,
PREPARE's, COPY's, ALTER ROLE / DATABASE ... SET's and ALTER DEFAULT PRIVILEGES' statement
read them. `run_ddl` splits an ALTER TABLE into its actions itself and runs each through
`run_ddl_action` (the first is the statement: a copy can no longer drop its actions, which
are its item's). msqld reads a PREPARE's statement's kind with `sql::inner_of`. The law is
a `static_assert` that a statement holds no statements; a reader test covers each family.
Probes (D6): insert 44.26, point 125.38, join3 513.73, ddl 820.58 M.

**B6e1 as built (2026-12-24).** `memoria/sql/kinds.hpp` (sql-ir, standalone): `Pos`,
`NoMod`, `TypeName`, `EK`, `Lit`, `BoundKind`, `FrameMode`, `JoinKind`, `SetOp`, the trigger
event and LIKE option flags. `memoria/sql/defs.hpp` (sql-ir): `SeqOpt`, `DbOpt`, `ColumnDef`,
`PrivSpec`, `RoleOpt`, `CursorDef`, `FetchDef`, `TableLike`, `CheckDef`, `PartKeyDef`,
`PartSpecDef`, `PartBoundDef`, `FkDef`, `FnArgDef`, `FnDef`, `TriggerDef`, `PolicyDef`,
`FnRef`, all in `sql::`. `ast.hpp` names each with a using-declaration until B6e4 and
includes `defs.hpp` after `ExprH`: the definitions hold expression handles, and the
handles move out of `ast.hpp` with the readers in B6e3. `ast.hpp` keeps the AST (the
expression, query, range, WITH query, select item, JSON clause and JSON_TABLE nodes, a
window, a sort key, MERGE's WHEN, ON CONFLICT, the draft), the readers of an expression and
the statement. A move only: no code changed, no probe.

**B6e2 as built (2026-12-24).** `written_query(const ast::Query&)` (l2_write.hpp): a
maker's query, its AST the writer's input, written by a deep writer in a document of its
own and read as an L2 query (`QueryH`, which keeps the document; `l3::query_l2` is it over a
stored tree's reading). What read an AST through a reader now reads that: the G6 main query
without its WITH (`Prepared::cte_main` a `QueryH`), UPDATE / DELETE ... FROM's column
lists and its join J (`FromJoin::join_query`, kept with J's plan), MERGE's join
(`Prepared::merge_join_query`), the H-R1 rewriter's subqueries (read as L2 to ask whether
they read the FROM), a view's, a materialized view's and a function body's printing and
the Q2 round trip (`query_l2`, `l3::func_body_l2`; `body_sql` takes `QueryH`s). MERGE's
join CTE is an L2 `Cte` item of a small document (a borrowing writer's: its statement the
MERGE's item), not an `ast::Cte`. A probe deleting every reader's AST constructor
(`QueryRef`, `RangeRef`, `CteRef`, `ItemRef`, `SortRef`, `WindowRef`, `ConflictRef`,
`WhenRef`, `QueryH`'s) finds no use outside `lib/front`, `lib/ir` and the readers'
own AST halves but the drafts' queries (`Draft::query`, the writer's input: B6e3). Probes
(D6): insert 44.21, point 125.28, join3 513.56, ddl 820.69, update 70.44, view 224.92 M;
the paths changed (UPDATE ... FROM, MERGE, data-modifying WITH, printing a definition) have
no probe and now write their made queries once more.

**B6e3a as built (2026-12-24).** The readers of a query and of a DML statement read an L2
item only: their AST pointers, their constructors over AST nodes and their `ast()` are gone,
and `RefList<R>` reads an L2 sequence alone (its element type no longer names an AST
node). `DmlRef(const Draft&)` is deleted with a message (a draft is the writer's input:
write it, read its item); the writer takes a written draft's item as `DmlRef::of_l2`.
`QueryH` holds an L2 query and its document, nothing else: a draft's query is L2's (the
parse writes it in the statement's document and a query it cannot write is the lowering's
error XX000; `dml_value` borrows its reading's; MERGE's INSERT actions write their made
query, complete, with `written_query`), and `query_ast` makes an AST of one for a maker.
`CteRef::dml()` is gone (a data-modifying WITH query's statement is `stmt()`, L2's). Tests:
the L2 walker of the regression inputs enters a query by its reading (`QueryRef`) and walks
the AST `query_ast` makes of it; B3a's test reads a query's L2 item; `HasAst<QueryH>` is
false. Probes (D6): insert 44.18, point 125.47, join3 511.62, ddl 820.35, update 70.45,
view 224.79 M.

**B6e3b as built (2026-12-24).** `lib/ir/ast.hpp` holds the AST: `ast::Expr`,
`SelectItem`, `TableRef`, `Cte`, `Query`, `MergeWhen`, `OnConflict` and `Draft` (and
`QueryP`, `TableRefP`, `ExprP`), and the bridges that make one of what a reader reads
(`node_value`, `query_ast`, `range_ast`, `sorts_ast`, `item_value`, `conflict_value`,
`when_value`, `cte_value`, `dml_value`, `alter_unsealed`). The values the readers return
moved to `defs.hpp` as B6e1's did (`OrderItem`, `FrameBound`, `WindowDef`, `JsonFormat`,
`JsonClause`, `JsonTableCol`, `JsonTable`, `RangeColDef`), a FROM item's kind to
`kinds.hpp` (`RangeKind`; `ast::TableRef::K` names it). The public headers define no AST
node: `ast::Expr` and `ast::Draft` are declared only (a JSON_TABLE column's function, the
parse's, is the writer's input by pointer; `DmlRef`'s deleted constructor names a draft).
lib's headers that named `memoria/sql/ast.hpp` include `lib/ir/ast.hpp`; msqld, msql, the
C API and datascope build with the public headers alone.

**B6e4 as built (2026-12-24).** `memoria/sql/ast.hpp` is deleted. `expr_ref.hpp` holds
the reading of an expression (`TextRef`, `l2`, `ExprRef`, `ExprH`; it includes `defs.hpp`
and `query_ref.hpp` at its end), `statement.hpp` the statement (`Stmt`: kind, place,
text, truncated names' notices, `StmtH` item; `StmtP`). The `ast::` aliases of
`kinds.hpp`'s, `defs.hpp`'s and `statement.hpp`'s names are gone (their uses name
`sql::`'s); `ast::` is the writer's input alone (`lib/ir/ast.hpp`, nested in `sql::`, so
its nodes name the values unqualified). `parser.hpp` includes `stmt_ref.hpp`;
`scripts/sql-modules.py` lists `expr_ref.hpp` in sql-ir. PL/pgSQL's executor, which uses
`plpgsql::`, names its own `Stmt` (`sql::Stmt` is a SQL statement). A test fails the build
if `memoria/sql/ast.hpp` comes back. Probes (D6, M4's end): insert 44.18, point 125.46,
join3 511.67, ddl 820.35, update 70.47, view 224.81 M (B0: 43.5, 147.6, 646.3, 825.3).

**B5g3 as built (2026-12-24).** `l3.logos`: `AlterStmt` (0x7A, exported), an ALTER TABLE's
action with B5g2's parts (`ColumnSpec`, `KeySpec`, `CheckSpec`, `FkSpec`, `BoundSpec`,
`SeqOption`); several actions stay an ALTER TABLE each, the first's `more` the rest (B6).
`AlterRef`. Code that changes an action reads it out and writes it again:
`alter_unsealed` (its fields from its item) and `seal_alter` (`l2_write.hpp`: a document
of its own, the fields cleared as the parse's seal clears them, `clear_alter_fields`):
ADD CONSTRAINT's chosen name and text, CREATE SCHEMA's foreign keys as ALTER TABLE ADDs.
Converted: `run_alter_table`, `apply_alter_body` (the catalog's replay of a table's ALTER
TABLEs too), `alter_pass`, ATTACH / DETACH PARTITION, `alter_partition`,
`partition_command_target`, `enable_trigger`, `add_table_constraint`,
`add_partitioned_key`, `type_conversion`, `alter_column_type`, `drop_table_key`,
`alter_constraint`, the ownership and privilege checks, `temp_only`, command tags.
`key_include` of a statement asserts it holds no item (a dangling pointer into a list
read by value was the hazard: its callers keep the list). `ast::Stmt`'s fields stay:
the parse writes them and each family's seal reads them, until B6 has it write L2. The
law: 1082 actions (41 heads of several; 25 kinds), each an AlterStmt item; a test reads
each kind and changes one. Probes unchanged (insert 43.60 K, point 123.76 K, join3
508.74 K, ddl 820.63 K).

**B5g2 as built (2026-12-24).** `l3.logos`: `TableStmt` (0x79, exported) with the parts
ALTER TABLE will share: `KeySpec` (a unique key or a dropped duplicate's name, columns,
INCLUDE), `LikeSpec`, `FkSpec`, `PartBySpec` and `PartKeySpec` (PARTITION BY), `BoundSpec`
and `HashItem` (FOR VALUES); the stored forms `PartSpec`, `PartKey` and `PartBound` are
L3's, hence the names. Columns and CHECKs are B5d's `ColumnSpec` and `CheckSpec`. The
reader is `CreateTableRef` (`TableRef` is a FROM range's); `l2::fk_value`,
`part_spec_value`, `part_bound_value`, `like_value`, `exprs_value` read the parts, the
`L2Writer` methods of the same names write them. Converted: `run_create_table`,
`table_of`, `partition_table_of`, `expand_like` (its statement reparsed: the caller reads
the rest from the one written; two primary keys refused before it, without a place),
`create_partition`, `create_table_as`, `keep_on_commit` and `creation_schema` (their
overloads), the catalog's reload of a table and a partition (its bound read once) and its
redefinitions (`has_part_bound`), `legacy_keys_of` (a partition's statement kept by its
table), CREATE SCHEMA's table: its foreign keys still ALTER TABLE ADDs after, the CREATE
told by `Prepared::fkeys_later` (its item is not rewritten), the privilege and schema
checks, command tags. B5g1 missed `creation_checks`' TEMP for a view (a TEMP VIEW refused
for want of a schema's CREATE): it reads each family's TEMP now, with a test in
`sql_cluster_test.cpp`. The law: 2122 CREATE TABLE (2775 columns, 381 keys, 236 foreign
keys, 53 LIKEs, 344 partitioned, 556 partitions, 95 AS), each a TableStmt item; a test
reads every part. Probes: insert 43.58 K, point 123.74 K, join3 508.87 K unchanged; ddl
(a 40-column CREATE TABLE prepared) 738.87 K to 819.99 K, within B0's 825.3 K: the item's
writing, about 1.6 K instructions a column (its `TypeRef` 835), while the AST's building
(`Lower::column`, 18.5 % of it) stays until B6 has the parse write L2.

**B5g1 as built (2026-12-24).** `l3.logos`: `ViewStmt` (0x71, exported): CREATE VIEW's
name, OR REPLACE, TEMP, columns, options (WITH CHECK OPTION's among them) and its query's
offsets in its text; the query stays in `Stmt::query` (B6 moves the queries). `ViewRef`;
`creation_schema` has its overload. Converted: `run_create_view`, the stored view's SQL
with its options and with its query reprinted (`view_sql_with`, `with_query_text`; a
materialized view never had offsets: its text alone, as before), the catalog's reload of a
view (its columns and options; a stored SQL not CREATE VIEW is corrupt data), CREATE
SCHEMA's view, the schema checks, `temp_only`. `query_at` and `query_end` stay the parse's until B6. The
law: 227 CREATE VIEW (53 with options), each a ViewStmt item whose offsets lie in its
text; a test reads the form. Prepare probes unchanged.

**B5f as built (2026-12-24).** `l3.logos`: `IndexStmt` (0x6F, exported; `IndexDef` is
the stored index's name already) with `ParamList` (0x70, an operator class's parameters).
A key's expression or none, by key: the given expressions in `exprs`, their keys in
`expr_at`, the keys' count in `key_count`; `IndexRef::index_exprs()` rebuilds the vector
with nones. `l2::params_value` and `l2::nums_value` read lists of parameters and numbers.
Converted: `run_create_index`, the catalog's reload of an index (its expressions and
predicate keep the item's document), CREATE SCHEMA's index (its table's schema checked; the
search path finds it), the ownership check, `temp_only`. The test walker reads the B5d-B5f
families' expressions through their readers. The law: 411 CREATE INDEX (103 key
expressions, 33 partial), each an IndexStmt item; a test reads the forms. Prepare probes
unchanged (insert 43.58 K, point 124.79 K, join3 509.26 K, ddl 738.87 K).

**B5e2 as built (2026-12-24).** `l3.logos`: `Routine` (0x6C, exported) with `FnSpec`
(0x6D: the arguments and RETURNS TABLE's columns as `FnArg`s, the result as a `TypeRef`,
the body, RETURN as an expression and as written, the options; COST and ROWS as their
numbers' shortest text, read back by `from_chars`; each option kind's first place as two
sequences, names and places; the lowering's `seen` not kept) and `FnSetting` (0x6E; RESET
has no value). `l2::fn_args_value` and `L2Writer::fn_args` read and write arguments (a
signature's too). BEGIN ATOMIC's statements move to a new `Stmt::atomic` and are sealed
like the parse's others (their DML was not sealed before); `RoutineRef::fn()` reads the
definition into an `ast::FnDef` by value with them. Converted: `function_of_def` and
`function_of_sql` (sql-exec), `create_function`, `drop_function`, `alter_function`,
`body_offset`, `run_do_block`, a stored BEGIN ATOMIC body's statements, the command tags,
the creation check, `has_function_privilege`'s lookup. `create_function` gave its `Stmt` to
`creation_schema`, whose name is now in the item: the schema was lost (`t2.f` found `f`
of another schema), so `creation_schema` has a `RoutineRef` overload and its `Stmt`
overload asserts that the statement has no item. The law: 1534 statements (1 BEGIN
ATOMIC, 50 DEFAULTs), each a Routine item, BEGIN ATOMIC's DML sealed; a test reads the
forms. Prepare probes: insert 43.78 K, point 124.67 K (+0.5%, +0.4%: `Stmt` 24 bytes
larger; within D6's budget), join3 510.44 K, ddl 738.98 K.

**B5e1 as built (2026-12-24).** `l3.logos`: `Attached` (0x68, exported) with
`TriggerSpec` (0x69; WHEN as an expression and as written; `TrigTable` 0x6A a
REFERENCING item) and `PolicySpec` (0x6B; USING and WITH CHECK as expressions and as
written; `has_roles` tells TO given from none). Field names avoid Logos words (`for_row`,
`when_cond`, `is_constraint`, `from_table`, `using_expr`, `check_expr`, `is_old`). COMMENT
ON's functions are `FnSig`s. `AttachedRef::trig()` and `policy()` read the definitions into
the AST's structs by value, their expressions given the item's document. Converted:
`create_trigger`, `drop_trigger`, `alter_trigger`, `trigger_table`, `run_policy`,
`run_comment`, the catalog's reload of a policy and a trigger (sql-storage), the ownership
and creation checks, the command tags. The law: 719 statements (27 WHENs), each an
Attached item; a test reads the forms. Prepare probes unchanged (insert 43.58 K, point
123.79 K, join3 510.75 K, ddl 738.98 K).

**B5d as built (2026-12-24).** `l3.logos`: `TypeDef` (0x67, exported) with `ColumnSpec`
(0x65: a column's type as a `TypeRef`, its constraints, DEFAULT and generation
expressions, an identity's options as `SeqOption`s; its DEFAULT key `dflt`, `default` a
Logos word) and `CheckSpec` (0x66). `l2::column_value`, `l2::checks_value` and
`l2::seq_opts_value` read them into the AST's structs (`NamedRef::seq` shares the last);
`L2Writer::column`, `check`, `seq_opts`, `type_def` write them. An expression read from
an item is given the item's document (`ExprH::l2(doc, ...)`): a borrowed one, kept by a
`UserType` past its statement, dangled (the domain tests crashed); `TypeDefRef` and
`GrantRef` keep a pointer to the statement's document for it. Converted: `create_type`,
`alter_type`, `drop_types`, `alter_composite` (ALTER TYPE's further commands each a
`TypeDefRef`), `user_type_of` and `apply_alter_type` (sql-analyze; the catalog's reload
of a type replays them), `creation_schema` (an overload), the ownership and creation
checks, the command tags, the catalog's choice of a domain's definition. Found on the way:
B5a's ALTER ROLE ALL IN DATABASE read the database from the `Stmt` (none since B5a: the
SET's item holds it), so it changed the global settings; it reads `UtilRef` now, with a
test in `cluster_test.py`. The law: 374 statements (284 columns, 46 checks), each a
TypeDef item; a test reads the forms. Prepare probes unchanged (insert 43.58 K, point
124.16 K, join3 510.56 K, ddl 738.86 K).

**B5c as built (2026-12-24).** `l3.logos`: `Grant` (0x60, exported) with `RoleOption`
(0x61; its NULL `is_null`, `null` a Logos word), `Privilege` (0x62), `FnSig` (0x63) and
`FnArg` (0x64: mode, name, type as a `TypeRef`, a DEFAULT as an expression of the
document and as written). `l2::fn_ref_value` reads a signature into an `ast::FnRef` (the
functions' lookups take one until B5e); `L2Writer::fn_sig` writes one. `GrantRef` reads
the family by the AST's names; `Lower::seal` writes every `is_grant` statement, ALTER
DEFAULT PRIVILEGES' GRANT and CREATE SCHEMA's too. Converted: `run_role_stmt`,
`run_grant`, `priv_objects`, `run_default_privs` (its GRANT through `GrantRef`). A reader
of one form given another form's item reads garbage: `run_role_stmt` also runs ALTER ...
OWNER (a `Named` item), and its list read at the function's top crashed the role tests,
so the list is read for the family's kinds only, and the readers' list accessors assert
the item's form (`build/dev`). The law: 623 statements of the 10 kinds, each a Grant
item; a test reads the forms. Prepare probes unchanged (insert 43.56 K, point 124.18 K,
join3 510.58 K, ddl 738.98 K).

**B5b as built (2026-12-24).** `l3.logos`: `Named` (0x5D, exported) with `SeqOption`
(0x5E, a sequence's option: its `AS` type a `TypeRef`, OWNED BY's names) and `DbOption`
(0x5F); reloptions are `Param`s, their kinds and places sequences of numbers.
`NamedRef` (stmt_ref.hpp) reads the fields by the AST's names; a list of small structs
(`seq()`, `db_opts()`, `reloptions()`, `option_kinds()`, `option_pos()`) is returned by
value, so a handler keeps it in a local (`s_reloptions`): an element of the temporary
bound by reference dangled (`const auto& [k, v] = s.reloptions()[i]`, found by the text
search tests). `L2Writer::named`; `Lower::seal` writes every `is_named` statement, CREATE
SCHEMA's elements too. Converted: the family's handlers; `alter_index_options`,
`attach_index`, `attach_key`; `creation_schema` (takes the name as written, a
`CreationName`, with overloads for a `Stmt` and a `NamedRef`); `ownership_checks`,
`creation_checks`, ALTER ... OWNER in `run_role_stmt`; `temp_only`, `write_word`,
`command_tag`, ALTER DATABASE's attributes; `collation_of_stmt` (sql-analyze) and the
catalog's reload of a sequence and a collation from their SQL (sql-storage). CREATE
SCHEMA's sequence is only checked for its schema: the search path its elements run under
has the new schema first. msqld keeps a statement's name for DEALLOCATE only. The law:
1458 statements of 15 kinds, each a Named item; a test reads the forms. Prepare probes
unchanged (insert 43.57 K, point 124.16 K, join3 510.46 K, ddl 739.42 K).

**B5a as built (2026-12-24).** `l3.logos`: `Utility` (0x5C, exported): the AST's fields
of the small statements (name, names, schemas, values, object_kind, target, alter_op,
LOCAL, OR REPLACE, CONCURRENTLY, CASCADE, RESTART IDENTITY, TRUNCATE's ONLY flags, the
reloptions' place, PREPARE's types as `TypeRef`s, EXECUTE's and CALL's expressions,
EXPLAIN EXECUTE's name, a cursor's options, FETCH's direction). `stmt_ref.hpp` (sql-ir,
included after `dml_ref.hpp`): `is_utility`, `UtilRef` (accessors of the fields' names;
`cursor()` and `fetch()` the AST's small structs by value), `TypeRefs`;
`l2::type_value` a `TypeRef`'s type name (a cast's too). `L2Writer::utility` writes the
form; `Lower::seal` writes every such statement (PREPARE's included, `inner` sealed
first) and clears its fields. The handlers (`control_*`, `prepare_named`,
`execute_named`, `declare_cursor`, `fetch_cursor`, `fetch_lazy`, `run_maintenance`,
`set_constraints`, `run_set_transaction`, `run_discard`, `run_truncate`, `lock_table`,
`run_call`), `bind`'s EXECUTE, FETCH, EXPLAIN, SHOW and CALL, `bind_exec_args` (takes
the arguments, `Exprs`), `change_config` (a SET's `UtilRef`), SQL functions' SET and
CALL, the command tags, `temp_only`'s TRUNCATE, the savepoint handlers, and msqld's
DEALLOCATE read `UtilRef`. A query (EXPLAIN's, DECLARE's) and PREPARE's statement stay
the `Stmt`'s until B6. The readers were found by renaming the fields (a build, not
kept). The law: 2997 small statements of the corpus, 26 kinds, each a Utility item with
its AST fields none; a test reads the forms. Prepare probes unchanged (insert 43.73 K,
update 70.04 K, point 124.80 K, view 222.56 K, join3 509.89 K, ddl 739.38 K).

**B3a1 as built (2026-12-23).** `include/memoria/sql/query_ref.hpp`: `QueryRef`,
`RangeRef` (a FROM item), `ItemRef` (a target as written), `CteRef`, `SortRef`, over the
lists `RefList<V, Ref>` (a list read as its items' references; `NameRefs` of names as
`TextRef`s, `strings()` for a copy). Each holds an AST node now; its accessors are the
node's field names; `ast()` is the way to what has not moved (a window, a JSON_TABLE, a
DML WITH query, the record's check, l3's writer). A reference's identity is its node's
`id()`, the address the record (`Resolutions`) and l3's writer key by; `operator&` is
deleted with a message, so a key of a copy's address does not compile (a law test holds
it, with a test of the readings against the AST). The binder's `bind_query`, `query`,
`set_query`, `select`, `from_clause`, `from_item`, `relation`, `relation_body`,
`json_table`, `col_def_fields`, `col_defs_applied`, `cte_plan` take them; a scope's level
and a relation's FROM item are `const void*` ids, a WITH query's body a `QueryRef`.
Prepare probes against B2c3d: point 152.41 → 152.50 K, update 70.48 → 70.47 K, view
277.30 → 277.62 K, join3 648.05 → 648.53 K, insert 42.87 → 42.87 K.

**B2c3d as built (2026-12-23).** An `L2Writer`'s document (`L2Doc`) keeps the documents of
its items' operands (each operand handle's `doc()`), so a maker's item over another
tree's items is as long-lived as they are; a borrowed operand (no `doc()`) is taken only
by a writer made to borrow (`ExprBuilder`'s), another makes an AST node over it.
`make_node` finishes one node in a small document of its own. Through it, or one writer
for a maker's few nodes: `rewrite`'s new nodes, `renamed_column`'s, `unqualified`'s;
dml's `and_of`, `column_ref`, the hidden columns' copies, an ON CONFLICT SET's base,
MERGE's `lit`/`binary`/`is` and its action CASE; `nextval_default`; a domain's NOT NULL;
the NULL defaults of partitions and `ALTER ... DROP DEFAULT`; a `(x).*` target read back.
What stays an AST node: a form L2 does not hold (a query, a window, SQL/JSON, a function
of a control-character name such as `\x01merge_when`) and a stored root's source. A test
holds the kept documents and the borrowing rule. Prepare probes against B2c3c: point
151.38 → 152.41 K, update 69.85 → 70.48 K, view 276.92 → 277.30 K, join3 645.94 → 648.05
K, insert 42.55 → 42.87 K (under 0.7 % of B0's each). Callgrind (prepare-update, against
B2c3c's binary): `fits`, the operands' check, about 700 a statement; the rest an inlining
GCC no longer does (`box_in` of an item's position called from `L2Writer::put`, about
1000; `[[gnu::flatten]]` on `put` costs a long compile and does not recover it).

**B2c3c as built (2026-12-23).** `l3.cpp`'s `Reader` makes each node by value and
finishes it through its own `L2Writer`: a stored tree's expressions (a view's query, a
default, a check, an index's keys, a policy's, a function body's) are L2 items of one
document per read, the tree's alone (no operand of another document, so nothing to copy),
where L2 holds the node; a subquery, a whole-row or outer column (`Var`), SQL/JSON stay
AST nodes over L2 operands. `to_ast` and `l2_to_ast` give `ExprH`. `with_src` makes the
root an AST node of its own (an L2 node has no source; its operands stay the reader's)
instead of writing into the read node. A catalog's trees are then read by every session
as L2 through `ExprRef` only (B2c3b: no `ast()` of them). A test holds the one document.
Prepare probes against B2c3b: point 152.05 → 151.38 K, update 70.02 → 69.85 K, view
277.25 → 276.92 K, join3 647.47 → 645.94 K, insert 42.71 → 42.55 K.

**B2c3b as built (2026-12-23).** No tree is changed through `ast()`, and no `ExprP` is
kept of an expression: `ExprH`'s implicit `const ast::ExprP&` is deleted, its message
saying what to use (a test holds both deletions by concepts). The catalog's expressions
(`Column::default_`, `generated`, a check's, an index's keys and predicate, a policy's,
a partition key's, a domain's) are `ExprH`; the functions over them take `ExprRef` or
`ExprH`. An edit makes a new tree: `rewrite` (lib/front/front.hpp: f gives a node's
replacement or reads on; a node with a replaced operand is a new AST node, the others
shared, the tree itself when nothing is replaced) and over it `renamed_column`,
`unqualified`; `clone_expr` and `rename_column` are gone (their copies were for edits in
place). `ExprH::operand` gives an operand's handle that keeps its document; `node_value`
(an `ExprRef`'s node by value) moved into `ast.hpp`, `make_ast` made of it. dml's
makers (`and_of`, `column_ref`, `merge_ast`, the hidden columns' `Hider`, an ON
CONFLICT SET's base) make `ExprH`. The `ast()` calls left: `sql_lower`'s on the nodes it
is making, a DDL's stored expression's source (`stored`), ON CONFLICT and CALL (B4),
PL/pgSQL's call arguments, `l3.cpp`'s `with_src` (over the reader's AST, B2c3c moves the
source into the definition). The makers' nodes stay ASTs: an L2 node made in one
document over another's operands keeps that document only while the binder's statement
lives, and a catalog's tree outlives it; B2c3c gives the writer a copy of a foreign
operand. Prepare probes against B2c3a: point 151.73 → 152.05 K, update 69.91 → 70.02 K,
view 276.81 → 277.25 K, join3 647.76 → 647.47 K, insert 42.52 → 42.71 K.

**B2c3a as built (2026-12-23).** `lib/ir/l2_write.hpp` holds `L2Writer`, sql_lower's
writer moved: a document (made at the first item, or a statement's given by `exchange`),
`finish(ast::Expr&&)` (an L2 item over L2 operands, else an AST node), `put` for the writes
into an item not yet an operand, and `node_value` (an `ExprRef`'s node as an `ast::Expr` by
value, its operands the handles they are). `ExprBuilder` makes every node through its own
writer: a literal, a column, a call over L2 operands are L2 items of the builder's
document; an operand may be the statement's item (the statement outlives the binder, the
contract the builder's AST nodes had); a node over an AST operand, a SQL/JSON constructor,
a subquery, a call with clauses stay ASTs. Its copies (`with_args`, `with_type`,
`with_call`, `copy`) start from `node_value`. Prepare probes against B2c2c: point 151.86 →
151.73 K, update 69.83 → 69.91 K, view 277.07 → 276.81 K, join3 648.30 → 647.76 K, insert
42.54 → 42.52 K (the probes' statements make few nodes in the binder).

**B2c2c as built (2026-12-23).** `sql_lower` writes a SELECT's, INSERT's, UPDATE's and
DELETE's expressions as L2 items of the statement's document (one a statement, `L2Scope`),
and B2c2b's second pass (`L2Exprs`, an `l2_of` a root) is gone. A node is made on the stack
(`Lower::Node`, an `ast::Expr` by value); finished, it is an L2 item when L2 holds its form
and its operands are L2 items, else an AST node over them: the tree is written bottom up,
an AST node where a subquery, a window, an aggregate's ORDER BY or SQL/JSON is, its operands
L2 items still. The writer (`Lower::l2_item`) is l3.cpp's Writer's L2 form for the plain
kinds, a law holds the two alike. Three changes after a node is made are writes into its
item (a map's capacity is its schema's fields, puts keep its place): `(x)`'s `parens`, a
folded negative literal's text and place, `?`'s number at the script's end (`ParamRef`'s n,
written 0). ON CONFLICT's and UPDATE's targets stay ASTs (B4). `lower_writes_l2` (parser.hpp)
turns it off for the laws that read ASTs. The law (`sql l2: B2c2c`): each of the corpus's
23487 statements parsed both ways, its 30699 roots read alike accessor by accessor; 56987 of
their 61309 nodes are L2 items.

D6: the L2 writes cost about 900 instructions a node (a `TinyObjectMap` made, a `put` a
field, Logos's); the same step drops `check_nesting`'s allocation of each word (a stack
buffer of the keywords' length) and the niladic names' `strlen`s. Prepare probes against B0
(the budget's base): point 147.6 → 151.86 K (+2.9%), update 69.7 → 69.83 K (+0.2%), view
273.4 → 277.07 K (+1.3%), join3 646.3 → 648.30 K (+0.3%), insert 43.5 → 42.54 K (−2.2%):
within 3%. Against B2c2b: −5.6%, −15.9%, −6.5%, −8.4%, −13.5%.

**B2c2b as built (2026-12-23).** `prepare` and `exec` write a SELECT's, INSERT's,
UPDATE's and DELETE's expressions as L2 once the parse is whole (`session_impl::L2Exprs`):
each root L2 holds, with none of B3's parts in it, its own document (`l3::l2_of`) until
`sql_lower` writes them (B2c2c); a definition's (DDL), CALL's, ON CONFLICT's and UPDATE's
targets (the `\x01` functions) stay the AST's. `ExprH` holds an AST or an L2 node with what
keeps its document; `ast()` and the conversion to `const ExprP&` make the node an AST, once,
and hold it from then on: the node alone (`make_ast`), its operands the L2 nodes they are,
so the binder's record (by identity) still finds them. `ExprH::get()` is gone (`= delete`
with a message): it was the AST's identity and its node at once; the code takes `id()` for
the one and `ExprRef` or `ast()` for the other. `ExprBuilder::held` keeps an L2 node as it
is. Prepare probes against B2c2a, the cost of the second pass and a document per
expression, B2c2c's to take back: point 147.52 → 160.94 K (+9.1%), update 69.54 → 83.05 K
(+19.4%), view 273.77 → 296.48 K (+8.3%), join3 648.03 → 707.85 K (+9.2%), insert 43.40 →
49.15 K (+13.2%).

**B2c2a as built (2026-12-23).** `ast.hpp` includes Logos's `writ/view.hpp` and
`idl/runtime.hpp`, not the generated views (a header every module includes): `l2::code`
holds the items' codes, a test holds them to `l3_ir.hpp`'s. `ExprRef` is an `ast::Expr*`
and a `TinyMapRef` (24 bytes); an accessor reads the AST's field when it has one
(`[[likely]]`), else the item's by its code. `type()`, `arg_names()` and `arg_name_pos()`
return values (an L2 node makes them). The law reads 30212 of the corpus's 30699
expressions alike; 487 hold what L2 does not yet (B3); B1's 209 subqueries among them.

**B2c1 as built (2026-12-23).** `ast.hpp` holds no `ExprP`: every expression field (a
query's, a statement's, `ast::Expr`'s own operands, an ORDER BY's, a window's, a JSON
clause's) is an `ExprH`. `ExprRef` and `ExprH` live in `ast.hpp` (sql-ir), `ExprRef::Args`
reads a `std::vector<ExprH>`. `ExprRef::text()`, `qual()`, `op()` are `TextRef`s: a
`string_view` that concatenates with strings, converts to one and formats, so the code
that kept them as strings reads on. The readers take `ExprRef`: the printers (ruleutils,
`query_sql`, `pg_get_expr`'s `expr_sql`), the L3 writer, the catalog's and the session's
walkers. Three bridges stay for the makers and for what keeps an `ast::ExprP` (the
catalog's definitions, a policy's, a partition key's), until B2c3: `ExprH::ast()`, an
implicit conversion to `const ast::ExprP&`, `ExprH::get()`. An L2-backed `ExprH` (B2c2)
gives them its tree made again as an `ast::Expr` (B1's `l2_to_ast`), once, on demand.

**What does not change in M4.** `BExpr` and `Plan` stay the binder's output (M5 puts L4
between the binder and the row engine); the catalog's format number stays 2 unless a stage
changes what is stored, which none plans to; `sql.peg` stays a `%nodes` grammar until B1
moves its expressions to `%schema` mode (sql-ir-design.md's plan), one family at a time.

### B2's reading interface

B2 at both ends in one commit is a rewrite of the binder's 12 000 lines of expression code
(`expressions.cpp`, `functions.cpp`, `json.cpp`, `arrays.cpp`, `coercion.cpp`, `operators.cpp`,
the expressions of `queries.cpp` and `from.cpp`) with the normaliser at once, green only at
its end. B2a–B2c split it so each commit is green and costs nothing until the switch:

- **`ExprRef`** (`lib/analyze/expr_ref.hpp`) has `ast::Expr`'s fields as accessors of the
  same names: `kind()`, `pos()`, `text()` (a `string_view`), `args()` (a range of
  `ExprRef`s, an absent operand a null one), `else_()`, `query()`, `type()`, `over()`, ...
  The binder's code changes by syntax only (`e.args[0]->kind` is `e.args()[0].kind()`).
  In B2a and B2b it holds a `const ast::Expr*`; in B2c an L2 node, and `args()` reads each
  item's fields in `ast::Expr`'s order (a `Between`'s `arg`, `lo`, `hi`; a `Case`'s operand
  or null, its `whens`, ...), the order B1's law proved the items hold.
- **Identity.** The binder's maps keyed by `const ast::Expr*` key by `ExprRef::id()`: the
  pointer in B2a, the node's offset in its document in B2c.
- **Not owning.** An `ExprRef` borrows: the statement (its document) outlives the bind.
  B2c measures whether an owning view's count would cost (O2).
- **B2c's cost** is the normaliser writing Writ instead of `shared_ptr` nodes and the
  accessors' switch on the item; the prepare probes decide it against D6's budget.
- **Two halves until B2c4** (decided 2026-12-23). The makers of `ast::Expr` are not only
  `sql_lower`: PL/pgSQL, datalog, the stored trees' reader, the session's DML and DDL
  handlers and the builder make them too, and the AST's containers hold them. Moving them
  all with the normaliser is one commit over the engine. So `ExprRef` holds either half
  (a tag and a pointer: a branch on each read, no tree converted) and the makers move one
  at a time; D5's argument against an adapter was the conversion's cost, which this does
  not pay. B2c4 removes the `ast::Expr` half.
- **The borrowed views** are Logos's (asked 2026-12-23, O2): `S::Ref`, `U::Ref`,
  `SeqRef<T>`, `.borrow()`, `.own()`, probe `LOGOS_IDL_BORROWED_VIEWS`; B2c2 waits for
  them.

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
