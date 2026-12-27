# Stored queries as resolved trees (M3)

Status: built 2026-12-25 (approved 2026-12-22, the user: Q10, Q11 and Q12 as recommended): Q1 to Q8; Q8b dropped with the support of older stores; Q13 (bodies that write) built 2026-12-27. M3 of
[sql-architecture-design.md](sql-architecture-design.md). It follows M2
([sql-stored-expressions-design.md](sql-stored-expressions-design.md)), whose L3 trees,
laws and steps it extends from expressions to queries.

The objects: views, materialized views, SQL-standard function bodies (`RETURN`, `BEGIN
ATOMIC`) and RLS policies (`USING`, `WITH CHECK`). M3 is done when `rewrite_view_refs`
and `view_text_rewritten` are gone and a pg_dump round trip is what it is today.

## 1. What exists

All four are SQL text. The store parses the text again when it opens, and a statement
binds the result again each time it is bound. None of them has an L3 tree, and none of
them is followed by `reread_dependents` (S4b): that covers tables, indexes and domains only.

| Object | Held as | Stored as | At open | At use |
|---|---|---|---|---|
| view | `View::sql`, `query` (catalog.hpp:470) | `o.sql`: the user's text, with its relations spliced in as `"schema"."name"` (`rewrite_view_refs`, databases.cpp:1912) | parsed (store.cpp:1006) | bound inline into each statement (from.cpp:869) |
| materialized view | `Table::mv_sql`, `mv_query` (catalog.hpp:275) | `o.mvquery`, spliced the same way (databases.cpp:505) | parsed (store.cpp:1097) | bound at REFRESH only |
| SQL function | `Function::body` (the text), `body_kind`, `refs` (catalog.hpp:531) | `o.sql`: a generated CREATE header, then the body as written (`function_sql`, exec/functions.cpp:563) | parsed (`function_of_sql`) | parsed again and prepared, cached in `Engine::fn_bodies` by RID and catalog version (session/functions.cpp:121) |
| policy | `Policy::using_`, `check` (the text), their ASTs, `refs` (catalog.hpp:229) | `o.sql`: a generated CREATE POLICY with the expression texts (`policy_sql`, collations.cpp:111) | parsed (`attach_policy`) | bound into each statement (row_security.cpp:73) |

**What follows a rename:**
- **A relation's rename:** views and materialized views follow it, because
  `rewrite_view_refs` splices the new name in. Policies follow it the same way since
  2026-12-22. Function bodies do not.
- **A column's rename:** views follow it by binding again (`ViewText.col_refs`) and
  splicing (`view_text_rewritten`); a view whose shape would change is refused (0A000).
  - The table's own policies follow it at their top level, through `rename_column` over
    the AST and `expr_sql_text`.
  - Neither reaches into a subquery. `expr_sql` has no queries: it prints `(...)`
    (catalog_relations.cpp:767).
  - Since 2026-12-22 a rename of a column that a policy holding a subquery names is
    refused (0A000), as a view's is. Before, the policy kept the old name, and every
    read of the table failed with 42703.
- **A function's rename:** only the L3 trees follow it (S4b). Views, policies and function
  bodies keep the old name.
- **A type's or a schema's rename:** refused, or not in the grammar.

**Dependencies:**
- Views and materialized views depend on relations through the Depends container.
- Policies and functions depend on relations through a scan of their `refs`.
- A SQL-standard body's relations are found from the AST. Its sequences and the
  functions it calls are found by text scans (`body_refs`, triggers.cpp:1030).
- `DROP FUNCTION` finds dependents by binding every view, DEFAULT, CHECK, argument
  default and partition key again (triggers.cpp:1600). It sees policies too since
  2026-12-22.

**Text read back:**
- `pg_get_viewdef` returns the stored text after its first `AS`
  (catalog_relations.cpp:526).
- `pg_get_functiondef` and `pg_get_function_sqlbody` return the body as written.
- `pg_policies` returns the expression texts as stored.
- There is no SELECT deparser. `expr_sql` covers expressions without queries.

## 2. Decisions

### Q-D1. The binder records what it resolves; the L3 writer reads that record

A query's names are scoped: FROM items, aliases, CTEs, LATERAL, correlated subqueries.
M2 resolved an expression's references statically, at the write (`Scope::cat`), because a
stored expression sees one table. Resolving a query in the same way would duplicate the
binder's scoping, which is about 12k lines. Instead:
- **While binding,** the binder records each reference it resolves in a side table,
  `Binder::Resolutions`, keyed by the AST node:
  - a relation reference: its RID;
  - a column reference: its range (levels up, the FROM item's ordinal) and attnum, or
    the output ordinal of a subquery, CTE or function range;
  - a user function's call: its RID;
  - an operator, where it is a user operator: its RID;
  - a user type: its RID;
  - a `*`: the columns it expanded to.
- **The L3 writer** reads the AST together with that record. A node the record does not
  resolve is written as M2 writes it (a built-in by name).
- **In M4** the binder writes L3 itself, and the record is deleted. Until then the record
  adds only an append per resolved name, and only while a stored definition is bound
  (CREATE or ALTER of the object, or a rename that re-reads it), not on a statement's
  path.

### Q-D2. L3 grows queries

New items in `lib/ir/l3.logos`, after PostgreSQL's `Query`, `RangeTblEntry`, `Var` and
`SubLink`:
- `Query`:
  - `with`: CTEs, each with its name and recursive flag;
  - `body`: a `Select`, a `SetOp` or `Values`;
  - `order`, `limit`, `offset`, `locking`.
- `Select`:
  - `targets`: each an expression and its output name; `*` is already expanded;
  - `from`, `where`, `group` (grouping sets included), `having`, `windows`, `distinct`.
- A range, one of:
  - `RelRange{rid, alias}`;
  - `QueryRange{query, alias, cols}`;
  - `JoinRange{kind, lhs, rhs, on | using}`;
  - `FuncRange{call, ordinality, cols}`;
  - `CteRange{index}`.
- `Var{up, range, attno}`: a column of a range. It replaces `ColRef` inside a query.
  `ColRef` stays for a stored expression over its table.
- `SubLink{kind, test, op, query}`: `EXISTS`, `IN` / `ANY` / `ALL`, a scalar subquery,
  `ARRAY(...)`.
- What M2 refuses with `not_held` comes in here:
  - window functions (`over`, `filter`), an aggregate's `ORDER BY`;
  - `Param{n}`: a function body's argument, by position.

A view keeps its output column names, frozen at CREATE as PostgreSQL's are, so a `*`
becomes its columns at the write. That removes `view_text_rewritten`.

### Q-D3. The AST is made from the tree; the binder is unchanged

As M2's D4: `ast_of(Query, Catalog)` gives an `ast::Query` that names each object by its
current name, qualified where the search path would not find it. The binder binds it as
today. At open, the store makes each view's AST from its tree, once: a bind per use costs
what it costs now. In M4 the binder reads L3 itself.

### Q-D4. The text is the deparse of the tree, in ruleutils' layout

`pg_get_viewdef`, `pg_get_functiondef`'s body, `pg_get_function_sqlbody`, `pg_policies`
and pg_dump print the tree. The printer works over `ast_of`'s AST, as M2's `when_text`
does. It is new: a SELECT printer in PostgreSQL's ruleutils layout (`get_query_def`), each
clause on its own line, with ruleutils' parentheses and qualification. pgdiff and
pg_dump's round trip measure it. The user's text is kept as the source (M2's D6), for
errors only.

### Q-D5. Function bodies: the SQL-standard ones are trees, quoted ones stay text

As in PostgreSQL:
- A SQL-standard body (`RETURN e`, `BEGIN ATOMIC ... END`) is parsed and bound at CREATE,
  and stored as trees (`prosqlbody`).
- A quoted body (`AS '...'`) is text (`prosrc`): checked at CREATE, bound at the call,
  with no dependencies.

So a SQL-standard body follows renames and holds dependencies, and a quoted one does
neither, as in PostgreSQL. Arguments are `Param{n}`.

### Q-D6. Policies are expression trees over their table

`USING` and `WITH CHECK` are L3 expressions:
- the table's columns are `ColRef` by attnum (side 0);
- a subquery is a `SubLink` holding a `Query`.

Q-D1 records the names, binding the policy over its table as `bind_policy_expr` does
now. The rename refusal of 2026-12-22 goes away.

### Q-D7. Dependencies are the trees' references

The RIDs an object's trees hold become its dependencies, as `pg_depend` does it, one key
each in the Depends container:
- a relation, a column (as RID and attnum), a function, an operator, a type, a sequence
  (a `regclass` literal).

They replace:
- the text scans of `body_refs` (`called_names`, the `nextval` scan);
- the binding of every definition again in `DROP FUNCTION`.

`DROP FUNCTION` then sees views, policies and bodies: `RESTRICT` refuses and `CASCADE`
drops, as PostgreSQL does. A column's dependencies give `ALTER COLUMN TYPE` and `DROP
COLUMN` their dependents without binding again.

### Q-D8. Stored beside the text first

As M2's S3 and S5: the tree is stored beside the object's SQL, in `def`. An older build
ignores it, so no format number is needed until the text is dropped, which happens with
M2's S4c (format number, migration). An object whose definition the writer cannot hold
keeps its text and no `def`, as `index_def_or_none` does. A JSON_TABLE range is the first
expected case, until its items come. (They came with Q8c; a view, a materialized view and a
policy have a tree always, and one that cannot be made is the statement's error.)

## 3. Laws

Each runs on every CREATE VIEW, CREATE POLICY and SQL-standard CREATE FUNCTION in the
unit tests, in the slt files and in `tests/pgdiff/inputs`. That corpus is the one the R4
law reads.

- **Q-L1, the round trip.** `ast_of(write(q))` binds to the plan `q` binds to (EXPLAIN
  VERBOSE's text equal).
- **Q-L2, renames change no tree.** Rename every object a stored tree names: the tree
  is `writ_equal` to what it was, and its deparse names the new names.
- **Q-L3, the deparse is a fixed point.** `write(bind(parse(deparse(t))))` is
  `writ_equal` to `t`.
- **Q-L4, the open is the definition.** As M2's L4: the object made from `def` at open
  equals the one made from the text (debug builds).
- **Q-L5, dependencies are exact.** For each object, the set of RIDs its tree holds
  equals its Depends keys. A `DROP ... RESTRICT` of each is refused exactly when that set
  names it.
- **Q-L6, pg_dump round trips.** dump, restore, dump: the two dumps are equal.

## 4. Steps

1. **Q1. The record.** `Binder::Resolutions`, filled when a flag asks for it, and a law
   suite that runs it on the corpus: every name the binder resolved is in the record.
   Nothing is stored yet.

   **Built 2026-12-22.** `Binder::resolutions`, a pointer, set while a definition is
   bound; `Binder::Resolution` an entry, keyed by the AST node it resolves
   (`lib/analyze/analyze.hpp`, `resolutions.cpp`):
   - **Levels and ranges are AST nodes, not counts.** A column's entry holds the
     `ast::Query` whose scope found it (`level`) and its FROM item, an `ast::TableRef`
     (`range`), with the column's ordinal in that item. The binder's scopes are not
     PostgreSQL's levels: a FROM function's arguments get a scope of their own under
     their query's, and a FROM subquery that is not LATERAL binds with the scope above
     its query's. The L3 writer walks the AST and counts levelsup and range ordinals in
     its own levels (Q-D2's), so neither quirk reaches the tree. A whole-row reference is
     column −1, tableoid −2.
   - **A USING column of a join** (the merged one, `coalesce` of both sides for a FULL
     JOIN): range the join's `TableRef`, column the USING column's ordinal.
   - **Kinds:** column; param (a function body's parameter; a composite's field by
     number); output (ORDER BY's or GROUP BY's name of an output column, set operations'
     too); relation (table, view, materialized view, sequence: its RID); system (a
     catalog relation, by its name); cte (a WITH query: its body's `ast::Query`); function
     (a call of a name a user function has: its RID, 0 when the built-in of the name
     won: the binder tries the built-in first unless the search path puts the user's
     schema before pg_catalog). A `*` records its columns in `stars`, by the select
     item.
   - **Types are not recorded.** A type's name has no overloads and resolves by the
     search path alone, which the writer has as the binder had it: M2's `user_type_rid`
     resolves it. The design's "a user type: its RID" is that. There are no user
     operators (no CREATE OPERATOR), so none are recorded.
   - **A named window no OVER uses** is now bound, as PostgreSQL's
     `transformWindowDefinitions` binds every one: an unknown column in it is 42703, as
     in PostgreSQL, where it was ignored. The law found it: a stored view would have
     held a name nothing resolved.
   - **The law** (`Binder::check_resolutions`, tests only): every query `bind_query`
     binds is bound again with a record, and a walk of its AST requires each column
     (with its level and range), each table reference, each `*`, each output name, and
     each call whose name a user function has, to be in the record; a miss is XX000
     "M3 Q1: the binder's record misses ...". `sql m3: Q1, the binder's record holds each
     name it resolved` runs the corpus (`tests/pgdiff/inputs`: 182 files, 23,484
     statements, 18,595 without an error of their own): no miss. `sql m3: Q1, the
     record's entries` checks the entries of a correlated subquery, a user function's
     call, an output column, a FULL JOIN's `*` and a whole row.
   - **Costs** (`build/release`, perf-probe, after S6b → after Q1): point 119,053 →
     119,064 (spread 0.1 %), join 285,973,922 → 285,977,019, window-rows 689,228,634 →
     689,232,544: noise. The statement's path loads one flag in `bind_query` and tests
     a null pointer per resolved name.
2. **Q2. L3's query items, the writer and `ast_of`.** Q-L1 and Q-L3, still in memory
   only.

   **Q2's design (2026-12-22), Q-D2 made exact:**
   - **`Query` follows `ast::Query`**, one item for a SELECT, a VALUES and a set
     operation (its `lhs` and `rhs` Queries), as the AST and the binder have them; Q-D2's
     `Select` / `SetOp` / `Values` split is the printer's (Q7), not the store's. Its
     WITH is `Cte{name, cols, query}`; a data-modifying CTE is not held (0A000).
   - **A target is `Target{expr, name}`, the name always the binder's** (its alias, else
     what the binder named it: FigureColname's). `ast_of` writes every target with its
     name as its alias, so a range's columns keep their names in the AST, and a `*` is
     its columns, each a `Var` named as the binder named it.
   - **The binder's record gains each level's output names and each FROM item's
     column names** (`Resolutions::outputs`, `columns`): the writer has the AST, not the
     plan.
   - **Ranges:** `RelRange{rid, alias, cols, only}` (a table, a view, a materialized view,
     a sequence), `SysRange{name, alias, cols}` (a catalog relation, by its name),
     `QueryRange{query, alias, cols, lateral}`, `JoinRange{kind, lhs, rhs, on, using,
     natural, alias, cols}`, `FuncRange{call, alias, cols, col_defs, ordinality,
     lateral}`, `CteRange{name, alias, cols}`. A level's ranges are numbered in the
     preorder of its FROM tree, a join before its sides (PostgreSQL's rtable has the join
     after them; the order is the tree's, a convention of L3 alone). JSON_TABLE is
     held since Q8c.
   - **`Var{up, range, attno}`:** `up` the L3 levels (each `Query` item one, a set
     operation's sides included), `range` the level's range number, `attno` a table's
     attnum (not its position: dropped columns keep their numbers), a view's or another
     range's column's number from 1, 0 the whole row, −6 tableoid (PostgreSQL's). A USING
     column of a join is the join's column by its number in USING.
   - **`OutputRef{n}`:** ORDER BY's or GROUP BY's name of an output column, its number
     from 0. **`ArgRef{n, field}`:** a function body's parameter by number (a composite's
     field by its name). **`SubLink{kind, lhs, op, all, negated, query}`:** EXISTS, IN /
     ANY / ALL, a scalar subquery, ARRAY(subquery). `Func` gains `over`, `filter`,
     `agg_order`; a window is `WindowDef`, a sort key `SortKey`.
   - **`ast_of` names each Var by its range:** its alias, else its relation's name (a
     table's column by attnum now); a join's USING column unqualified. A name an inner
     level could capture after a rename is Q3's (ruleutils' unique aliases), not Q2's: Q2
     reads back what it wrote, in one catalog.
   - **Q-L1 is checked by the law of Q1** (`Binder::check_resolutions`): every query
     `bind_query` binds is written, read back by `ast_of`, and bound by a second binder;
     the two plans' fingerprints (each node's kind, types, names and EXPLAIN line, each
     expression's structure, subplans by their fingerprints) are equal, else XX000. A
     query the writer does not hold is counted, not failed.
   - **Q-L3 needs a deparse of queries**, which is Q7's printer; it moves to Q7.

   **Built 2026-12-22.** `l3::query_of(q, scope)` and `l3::query_ast(doc, scope)`
   (`lib/analyze/l3.cpp`, the M2 writer and reader grown by a query mode); the items in
   `lib/ir/l3.logos` as above, with these found while building:
   - **Every range keeps its columns' names** (`cols`), the binder's at the write; a
     table's are its columns' by attnum instead, so its renames are followed.
   - **`ast_of` qualifies what it names by RID:** a relation by its schema (`pg_temp` a
     temporary one's), a user function by its schema. Unqualified, a temporary table
     took the place of `public.t`, and the built-in `abs` that of `public.abs`. A
     `::regclass` literal keeps its text while that names the relation still (the
     constant is the plan's), else is its name qualified.
   - **Columns of one name in a range** (`unnest(a, b)`'s two `unnest`) are named apart by
     column aliases (`unnest`, `unnest_1`), as ruleutils names them: a `*` read back is
     its Vars, and each must name its own.
   - **`(x).*` in a select list** is its fields' targets, the first marked with their
     number (`Field.star`), and reads back as `(x).*` again: x is bound once, as the
     binder binds it, where separate `(x).f` targets would call x once a field.
   - **M2's reader gave a SQL/JSON function no formats** when none was written; the
     binder reads one an argument. It gives them now (the law found it: a crash).
   - **Not held:** JSON_TABLE (0A000; until Q8c). The law skips, as no stored query's, a query
     bound under a statement's WITH (an INSERT's, a data-modifying CTE's) and a PL/pgSQL
     statement (its variables are not a body's parameters).
   - **The law** runs with Q1's over the corpus: 21,270 queries read back and bind to
     the same plan; 9 JSON_TABLE queries not held; 528 under a statement's WITH and
     25,485 PL/pgSQL statements skipped; none broken. `sql m3: Q2, a query's tree`
     checks a tree's Vars (a level up, an attnum past a dropped column), its names and
     a user function's RID; `sql m3: Q2, queries read back as themselves` runs joins
     USING, FILTER, windows, a recursive CTE, sublinks, LATERAL, ORDINALITY, set
     operations, ROLLUP, a whole row and tableoid.
   - **Costs:** `query_of` runs only under the law. The binder's record gains an append
     of a query's output names and a FROM item's columns, while it records. Measured
     (`build/release`, perf-probe, after Q1 → after Q2): point 119,059 → 121,351, join
     285,975,661 → 286,002,402. Callgrind puts point's difference (1,814 of it) in glibc:
     `malloc_consolidate` +1,276 and `unlink_chunk` +456, the heap's state, not the code
     (the statement's own functions: +80).
   - `sql-ir-update` passed `NAMES` to its script unquoted (a list's `;` split the
     command): it is `VERBATIM` now.

   **Q2b. The query printer (decided 2026-12-22).** Q3 needs a view's text after a
   rename to come from its tree: splicing names into the text (`rewrite_view_refs`,
   `view_text_rewritten`) is what Q3 ends. Q7's ruleutils layout is a presentation of
   the same printer, so the printer comes first, as its own step: `query_sql(ast)`, a
   SELECT's text that parses back to the AST it was printed from (no ruleutils rewrites:
   `expr_sql`'s `'-5'::integer` for `-5` would make another tree). Law Q-L3 comes with
   it, from Q7: `write(bind(parse(query_sql(query_ast(t)))))` is `writ_equal` to `t`,
   over the corpus. Q7 then lays the same printer out as ruleutils does.

   **Built 2026-12-22.** `query_sql` (`lib/analyze/query_sql.cpp`): each operator in
   parentheses, a cast as `CAST(x AS t)`, a name quoted when it is not a plain
   lower-case identifier or is a keyword other than an unreserved one, a set
   operation's sides in parentheses, ROLLUP and CUBE as the GROUPING SETS they are. Q-L3
   runs in the Q1 and Q2 law: the tree read back is printed, parsed, bound with a record
   and written; the two trees are `writ_equal`. What it found, and how each is one tree
   now:
   - **A range's columns of one name** were named apart by the reader; the printed text
     names them so with column aliases, a tree with aliases. The writer names them apart
     (cols and col_aliases both), and a FROM function's alias equal to its name is none.
   - **A user function's call** written `f` or `public.f`: with its RID written, its
     name is written without the schema (in calls and FROM functions).
   - **`r.f` and `($1).f`**, a parameter's field: one ArgRef with its field.
   - **ROLLUP (a, b) and GROUPING SETS ((a, b), (a), ())** listed GROUP BY's
     expressions differently. With grouping sets the writer lists each expression once
     (by tree equality), and so does the binder (PostgreSQL's `transformGroupClause`):
     its grouped rows' layout no longer depends on how often an expression is written.
   - **`x[i].f`**: a subscript's parentheses are printed only where written (they end a
     chain `a[i][j]`); `OPERATOR(schema.op)` for an operator written with its schema; a
     whole row as `(t.*)` (the binder takes no schema before a whole row).
   - **Not printed (0A000):** JSON_TABLE (until Q8c), a data-modifying WITH query. SQL/JSON
     constructors and predicates (47 queries of the corpus) were, until Q3's first part.
   - **The law:** 21,270 queries of the corpus read back, bind to the same plan and
     print to the same tree; none broken. `sql m3: Q2, queries read back as
     themselves` has 33 queries of the printer's cases.
   - **Costs:** none on a statement's path; a grouping sets query's binding compares its
     GROUP BY expressions' keys once, before, where it compared them once, after.
     Measured (`build/release`, perf-probe, Q2 → Q2b): point 121,392 → 121,363, join
     286,015,239 → 285,999,481, window-rows 689,210,628 → 689,189,684.
3. **Q3. Views and materialized views stored as trees.** Their renames re-read the
   dependents; `rewrite_view_refs` and `view_text_rewritten` are used only for objects
   without a `def`. Q-L2 and Q-L4.

   **Q3's design (2026-12-22).**
   - **Q3a, views.** CREATE [OR REPLACE] VIEW binds its query with a record and writes
     its tree (`View::def`, the object's `def`); one the tree does not hold (0A000) has
     none and is kept as today. At open a view with a `def` has its AST made from it,
     after every relation and function is loaded (a view names others by RID).
   - **A rename** of a relation, a column or a function re-reads every view with a
     `def` (`reread_views`): its AST from the tree, its query's text printed
     (`query_sql`) in place of the old one in its CREATE VIEW (the rest, its name,
     columns and options, kept). The tree is not written: Q-L2 holds by construction.
     A column's rename is no longer refused for such a view (its columns' names are
     the tree's targets', frozen at CREATE as PostgreSQL's are). Until Q6 gives the
     dependencies, every view with a `def` is re-read; a view's text that comes out
     the same is not written.
   - **Q3b, materialized views,** the same over `mv_query` once Q3a is built.

   **Q3a built 2026-12-22.** `View::def` (catalog.hpp), the object's `def`; CREATE
   [OR REPLACE] VIEW writes it (session/ddl.cpp), the store's load makes the view's
   query from it after the functions are loaded (store.cpp), `reread_views`
   (storage/databases.cpp) runs at the end of `reread_dependents` (a relation's or a
   function's rename) and after a column's rename (`Storage::reread_views`). A view
   with a tree is skipped by the column rename's splice (`view_text_rewritten`); the
   relation rename's splice still runs before it and is overwritten. Until Q7 the text
   after a rename is the printer's (`SELECT public.t.aa AS a ... WHERE (public.t.b <>
   'z')`), not ruleutils'. Test: `sql m3: Q3, a view follows renames by its tree,
   across an open` (memory and OLTP stores: a table's, a column's, a function's and a
   view's renames, a view over the view, the store opened again). No statement's path
   changes: a view's query binds to the plan its text's did (Q-L1).

   **Q3b built 2026-12-22.** A materialized view's tree is `Table::mv_def`, the
   object's `mvdef` (its `def` is the table's, M2's); CREATE MATERIALIZED VIEW writes
   it (not AS EXECUTE's), the load makes `mv_query` from it, `reread_views` prints its
   `mv_sql`'s query from it, and a column's rename no longer splices its text. The
   same test covers it (REFRESH after the renames, after the open; `pg_matviews`).
   - SQL/JSON's printing comes first: a view holding it has a tree it could not print
     after a rename. **Built 2026-12-22:** every constructor, JSON_QUERY, JSON_VALUE,
     JSON_EXISTS and IS JSON printed as the grammar has them; L3's Json holds, in a
     query, JSON_ARRAY(query) and the SQL/JSON aggregates' ORDER BY, FILTER and OVER
     (M2's expressions refuse them still). The law: the corpus's 47 such queries print
     to their trees; `SIMILAR TO` was printed as LIKE (no corpus query has it; the
     unit test does now).
4. **Q4. Policies as trees.** The 2026-12-22 refusal goes away. A relation's rename
   reaches policies.

   **Q4's design (2026-12-22).**
   - A policy's tree is one `PolicyDef {qual, check}` (USING's, WITH CHECK's), in the
     object's `def` and `Policy::def`. Its table's columns are `ColRef` by attnum (M2's
     expressions over a table); a subquery is a `SubLink` with its `Query` (Q2's),
     written with the binder's record of CREATE / ALTER POLICY's binding.
   - **A column of the policy's table inside a subquery** (the binder records it with
     no level and no range: the base relation's) is a `ColRef` too. The reader names it
     qualified by the table's name, which the binder finds whatever alias a statement
     gives the table. A subquery's range of that name would take it: such a policy is
     not held (0A000), checked by reading the tree back at its CREATE, and kept as its
     text.
   - The load makes the policy's expressions from its tree after the functions are
     loaded. `reread_views` re-reads the policies too: their texts printed from the
     trees (`query_sql`'s expression printer), their SQL (`policy_sql`, moved to the
     catalog module) written where a text changed. A column's rename skips the policies
     with trees (no splice, no refusal); a relation's rename skips their splice.
   - **The law (Q-L1 for policies):** under `check_resolutions` CREATE / ALTER POLICY
     binds its expressions read back from the tree, and their bound keys equal the
     expressions' own (XX000 "M3 Q4: ..." if not); the corpus law runs it.

   **Built 2026-12-22.** `l3::policy_of`, `policy_ast` (lib/analyze/l3.cpp; the writer
   takes a subquery wherever a record is given, not only inside a query); the schema
   `PolicyDef` (0x4C); `Policy::def`, written by CREATE / ALTER POLICY
   (session/collations.cpp), read at the load after the functions, re-read by
   `reread_views` (texts by `query_expr_sql`, SQL by `policy_sql`, now in
   lib/catalog/tables.cpp). What building it found:
   - **A bound expression's `key` names a subquery's plan by its address**, so two
     bindings of one policy never have equal keys. The law compares
     `expr_fingerprint` (resolutions.cpp: subplans by their fingerprints).
   - **A whole row by the table's name** (`USING (rls_tbl >= ROW(1, 1, 1))`) is a
     column M2's writer did not find (42703): it is not held now (0A000), and any
     error but XX000 leaves a policy its text.
   - **The law missed queries bound with a caller's record** (CREATE VIEW's, since
     Q3a): `bind_query_checked` now records into the caller's. The corpus: 21,240
     queries read back (30 fewer than at Q2b: a column's rename no longer binds the
     views with trees again), every policy of it read back as itself, none broken; its
     statements' errors are those of a build without Q4's trees (compared by
     `MEMORIA_M3_ERRORS=<file>`, the corpus test's list of them).
   - Tests: `sql m3: Q4, a policy follows renames by its tree, across an open` (a
     column of the table and one of the subquery's relation renamed, that relation
     renamed, a function renamed; read as a role, with an alias; the store opened
     again), `sql m3: Q4, policies read back as themselves`.
   - The column rename's refusal (2026-12-22) and the relation rename's splice remain
     for a policy without a tree.
5. **Q5. SQL-standard function bodies as trees.** `fn_statements` makes the body's ASTs
   from them.

   **Q5's design (2026-12-22).**
   - **What is held.** A body of `RETURN e` or `BEGIN ATOMIC ... END` whose statements
     are all queries (a SELECT, VALUES; no data-modifying WITH), of a function that is not
     polymorphic (its statements' types are a call's). `RETURN e` is the query
     `SELECT e`, as `fn_statements` parses it. A body with an INSERT, UPDATE, DELETE or
     MERGE keeps its text: L3 holds no writes until M4's binder writes them.
   - **The tree.** `FuncBody { stmts: Seq<Query> }`, the ObjDoc's `def`. A parameter is
     an `ArgRef` (its position); its text is `$n` until Q7 prints names.
   - **When.** After CREATE or REPLACE stored the function (ProcedureCreate's order: a
     recursive call finds it) and checked its body. The statements are bound with a
     record (`Prepared::resolutions`, the Binder's) and the function's parameters in
     scope, even with `check_function_bodies` off (PostgreSQL analyses an SQL-standard
     body always); a binding error then leaves the body its text, as now.
   - **A rename.** `reread_views` prints the body from its tree (each statement by
     `query_sql`; RETURN's by `query_expr_sql`) and makes the function's SQL again
     (`function_sql`); a call parses the new text (`fn_body`'s cache compares the SQL).
   - **The text only where a name changed.** Since Q3 a reread rewrote every view's
     text with the printer's, its names changed or not. Each definition with a tree now
     keeps the text its tree printed when last read (in memory: made at CREATE and at the
     open); a reread rewrites the SQL only where the printed text is another. A view no
     rename touched keeps its user's text (views, materialized views, policies, bodies).
   - **Law (Q-L5's part).** Under `check_resolutions`: the body printed from the tree
     parses to as many statements, each a query whose tree is the stored one (each
     statement's Q-L1 and Q-L3 run already as it is bound).
   - **A column dropped.** A body's tree names the column by attnum, which a drop
     leaves to nothing: the next reread could not read the body back (and a rename of
     anything would fail). DROP COLUMN is refused for a body that reads the column
     (2BP01, "function f(integer) depends on column a of table t"), and drops the
     function with CASCADE, PostgreSQL's prosqlbody dependency. Found before Q6, which
     makes every dependency from the trees.

   **Built 2026-12-22.** `l3::func_body_of`, `func_body_ast`; `body_sql`
   (query_sql.cpp); `body_tree` (session/triggers.cpp) after CREATE FUNCTION,
   `Storage::set_function_def`; `Function::def`, `def_text`; the reread of bodies in
   `reread_views`; `printed_query`, `printed_policy`, `printed_body` (storage) for the
   texts of views, materialized views, policies and bodies when last read.
   - The law found that `p.x` and `(p).y` over a parameter `p` wrote two trees (an
     ArgRef with its field, a Field over an ArgRef) and their texts one; a field over
     a whole parameter is now an ArgRef with its field.
   - The corpus: 21,250 queries read back, none broken; its statements' errors those
     of Q4's build.
   - Tests: `sql m3: Q5, a function body follows renames by its tree, across an open`,
     `sql m3: Q5, bodies read back as themselves`, `sql m3: Q5, a column a body reads
     is not dropped under it`.
   - Not yet: ALTER COLUMN TYPE of a column a body reads (PostgreSQL refuses it; here
     the body binds the new type at its next call), Q6's.
6. **Q6. Dependencies from the trees** (Q-D7, Q-L5). `DROP FUNCTION` sees policies and
   bodies.

   **Q6's design (2026-12-22).**
   - **A tree's references.** The reader, given a sink (`Scope::refs`), records each
     object it reads by RID: a relation (`RelRange`), a column of a table (a `Var` of a
     table's range, a `ColRef` of the policy's table: RID and attnum), a function
     (`Func`, `FuncRange`), a relation of a regclass constant (`Lit`). `l3::refs_of`
     reads a query, a policy or a body for them. Types are not among them yet (as
     `body_refs`'s kinds; a type's dependents are found as now).
   - **nextval('s').** Its argument is a regclass constant in PostgreSQL (a dependency,
     followed by a rename); the writer gives the literal argument of nextval, currval
     and setval its relation's RID as it gives `'s'::regclass`'s.
   - **A body's dependencies** (`Function::refs`, its Depends keys) are its tree's
     relations and functions, and its argument defaults' sequences (scanned as now), in
     place of `body_refs`' scans of the body; `set_function_def` writes them.
   - **DROP FUNCTION** finds a view, a materialized view or a policy with a tree by the
     tree's references, binding only those without one. A body is found by its
     Depends keys, as now.
   - **A column's dependents.** DROP COLUMN refuses (2BP01) or with CASCADE drops a
     function whose tree reads the column; ALTER COLUMN TYPE refuses it (0A000,
     PostgreSQL's "cannot alter type of a column used by a function or procedure").
   - **Law (Q-L5).** Under `check_resolutions`, DROP FUNCTION finds the dependents with
     trees both ways, by their trees and by binding them, and they are one set (XX000
     "M3 Q6" if not).
   - **Not here.** A rename rereads every definition with a tree, comparing the text it
     prints with the one it printed (Q5): exact, at one print each. A reread of only the
     dependents needs every kind's references in Depends; it waits for a store with
     many definitions to measure.

   **Built 2026-12-22.** `l3::Ref`, `Scope::refs`, `refs_of` (lib/analyze/l3.cpp);
   `sequence_call` and `sequence_args` in the writer; the body's references in
   `create_function` (session/triggers.cpp), `set_function_def(rid, def, refs)` through
   `replace_function`; DROP FUNCTION's views, materialized views and policies; the
   column's bodies in `run_alter_column` (session/ddl.cpp).
   - **The law and views over views.** Binding a definition binds the views it reads,
     so a view over a view calling f "calls" f, while its tree names the view it reads
     (vimm2 over vimm, functions_sql_hostile.sql). PostgreSQL's dependency is the
     tree's: DROP FUNCTION lists the view that calls f, and CASCADE drops the view over
     it with that view. The law compares the binding with the trees' references closed
     over the views they name.
   - **An overload.** `body_refs`' scan of a body made it depend on every function of a
     name it calls; the tree names the one the binder chose: `DROP FUNCTION h(text)`
     passes when the body calls `h(int)`.
   - **Order of DETAIL.** The dependents are listed by their RIDs; a policy's is its
     table's, so it comes first (PostgreSQL's order is the policy's OID).
   - Test: `sql m3: Q6, dependencies are the trees' objects` (under check_resolutions).
7. **Q7. The SELECT printer in ruleutils' layout** (Q-D4). `pg_get_viewdef` and the rest
   print the tree; pgdiff's view outputs are compared.

   **Q7's design (2026-12-22).**
   - **What ruleutils prints is the analysed query.** Its constants carry their types
     (`'z'::text`, `(2)::numeric` for an integer coerced to numeric), an argument coerced
     implicitly shows its cast (`(a)::numeric > 1.5`), `*` is its columns, `ORDER BY 1`
     its expression, BETWEEN two comparisons, LIKE `~~`. The L3 tree has names, not
     types; the AST read back from it, bound, has both.
   - **The record gains types** (Q-D1's record, `Resolutions`): for each expression node
     of the AST, the type the binder gave it (`types`) and the type it was coerced to
     where it is an argument (`coerced`): `Binder::expr` maps the BExpr it makes to its
     node, `Binder::coerce` follows the map to the coerced BExpr. Nothing when no record
     is given (a statement's binding).
   - **The printer** (lib/analyze/ruleutils.cpp, `ruleutils_query`) prints the AST with
     the record in `get_query_def`'s layout at PRETTYFLAG_INDENT, as `pg_get_viewdef(oid)`,
     `pg_views` and pg_dump print a view: `appendContextKeyword`'s indentation (8 a
     level, 4 a join's and a target's), a target a line, the non-pretty parentheses (each
     operator's, a join's), a column qualified when the query has more than one range
     or is under another (`varprefix`), AS where the name is not the expression's own.
     `pg_get_viewdef(oid, true)` (psql's `\d+`) adds PRETTYFLAG_PAREN.
   - **Where.** A view, a materialized view, an SQL-standard body (`pg_get_functiondef`,
     `pg_get_function_sqlbody`), a policy's expressions (`pg_policies`): the object's
     tree read, bound with a record, printed, at the read (no cache until a store with
     many views measures it). An object without a tree prints its text as now.
   - **Measure.** pgdiff needs msqld, which this machine's OpenSSL (3.0; runtimes/http
     needs 3.5) does not build. `tests/viewdiff` runs a corpus of definitions through
     msql and a PostgreSQL cluster (initdb from /usr/lib/postgresql, as pgdiff) and
     compares their printed texts, a unit each; a `.diffs` list as pgdiff's.
   - **Steps.** Q7a the record's types and the harness; Q7b the layout of a query and of
     its expressions; Q7c the objects' texts printed (views, materialized views, bodies,
     policies); Q7d what the corpus finds.
   **Q7 built (2026-12-22).** `ruleutils_query` and `ruleutils_expr` (lib/analyze/ruleutils.cpp)
   print a tree read back and bound with a record; `ruled_view_definition`,
   `ruled_matview_definition`, `ruled_function_sqlbody` and `ruled_policy` serve
   `pg_views`, `pg_matviews`, `pg_get_viewdef`, `pg_get_functiondef`,
   `pg_get_function_sqlbody` and `pg_policies`. `prosqlbody` keeps the stored text (until
   Q8). What matching PostgreSQL 19 took, beyond the layout:
   - **Constants' own types.** A number literal is make_const's (integer, bigint, numeric)
     and printed by its type's output (`1e3` is `'1000'::numeric`); an integer coerced
     to numeric shows `(2)::numeric`. A string literal takes the type it is coerced to.
   - **Cross-type operators.** No cast where PostgreSQL has an operator of the operand's
     type and the type the other operand ends as (int2/int4/int8, float4/float8, date and
     timestamps): `d = 3` for a bigint `d`, `r < (1.5)::double precision` for a real `r`.
     varchar's operators are text's: `(h)::text = 'abc'::text`.
   - **Rows.** `(a, b) = (1, 'x')` is the pairs' AND (make_row_comparison_op); `<>` their
     OR; another operator `(ROW(..) < ROW(..))`. The tree keeps `(a, b)` against
     `ROW(a, b)` (`Row.bare`, AST `parens` on a row).
   - **SQL's syntax.** EXTRACT, SUBSTRING ... FROM, POSITION ... IN, OVERLAY, TRIM, AT TIME
     ZONE, COLLATION FOR are printed so when written so (`Func.sql_syntax`, AST
     `sql_syntax`; query_sql prints them too, for Q-L3); called by name, as calls.
   - **Names.** quote_identifier quotes PostgreSQL's col_name, type_func_name and reserved
     keywords (`AS "coalesce"`); a function in FROM always has its column list and is
     LATERAL where its arguments read a range before it; NATURAL is JOIN ... USING its
     common columns; FOR UPDATE names its relations; ROLLUP and CUBE are recognized in the
     sets the lowering made.
   - **Bodies.** RETURN's expression on one line (print_function_sqlbody's prettyFlags 0),
     BEGIN ATOMIC's statements at indentation 1; columns qualified (the function's
     namespace is above), parameters by name, qualified by the function's name where a
     range is in scope; `nextval('s2'::regclass)`.
   - **Policies.** pg_get_expr's: indented, the table's own columns unqualified.
   - **Left.** Nothing of Q7's list.
   - **Closed after (2026-12-23).**
     - `pg_get_viewdef(oid, true)` and `(oid, wrap)`: PRETTYFLAG_PAREN. A node prints no
       parentheses of its own, and an operand where get_rule_expr_paren prints one gets
       them unless isSimpleNode finds it needs none (`RulePrinter::is_simple`, over the
       node an expression prints as: an OpExpr, a BoolExpr, a test, a cast...). The wrap
       column is not followed (its targets a line each, as wrap 0). viewdiff has the
       units "pretty" (each view and materialized view through `pg_get_viewdef(oid,
       true)`): all equal but the ones its non-pretty units list.
     - `LIMIT ALL` is a null limit, gram.y's makeNullAConst, printed `LIMIT ALL`.
     - `POSITION((a) IN (s))`: the lowering takes position's one argument read as an IN
       list of one item (or an IN query: a scalar subquery) as SQL's form; no function
       position takes one argument.
     - `WITHIN GROUP`: ordered-set and hypothetical-set aggregates
       (docs/sql-pg-gaps-design.md, G18), kept in L3's `Func.within_group` and printed
       `f(direct) WITHIN GROUP (ORDER BY ...)`. Along with it: an aggregate's ORDER BY and
       a window's keys printed as get_rule_sortgroupclause prints them.
   - **Measured.** `ctest -R viewdiff` (label `viewdiff`, PostgreSQL's newest initdb):
     inputs basic, queries, hostile, hostile2, bodies, policies: 171 units, 168 equal,
     the 3 others listed (`.diffs`). pgdiff's inputs that leave definitions: 34 units, 33
     equal (one view PostgreSQL refuses). Not on a statement's path: a catalog read binds
     the definitions it prints (not measured).
8. **Q8. The text dropped.** Together with M2's S4c: the format number, the migration,
   and the end of `rewrite_view_refs` and `view_text_rewritten`.

   **Q8's design (2026-12-22).**
   - **What is dropped is the user's text as a source.** An object with a tree keeps in
     its `sql` the text its tree prints (`query_sql`, the CREATE around it), written at
     CREATE and at each reread (Q5's `def_text` already rewrites it after a rename). The
     load reads the tree (Q3); `sql` is parsed only for what the CREATE has and the
     query does not (a view's column list and options). `prosqlbody` shows that text.
   - **No format number.** An older build reads each object's `sql`, and the text a tree
     prints is SQL it parses (qualified names, Q-L3). A number is needed where `sql`
     stops being SQL an older build reads, as S4c's tables did; Q8 changes nothing an
     older build checks, so `CatalogFormat` stays 2. (The plan's line above expected a
     number; this is why there is none.)
   - **No splicing for an object with a tree.** A relation's rename, a column's rename
     and CREATE VIEW's `*` reach such an object through its tree (reread); its
     dependencies (`ObjDoc::refs`) are its tree's relations (`refs_of`), not a scan of
     its text.
   - **What stays.** An object the tree does not hold (a JSON_TABLE range today) keeps
     the user's text, and `rewrite_view_refs` and `view_text_rewritten` stay as its
     reader; they end when the tree holds it (M4's binder writing L3).
   - **Objects from before Q3–Q5.** An object without a tree that a tree could hold gets
     one at the load, in memory (its text bound with a record after the catalog is
     loaded): it prints, follows renames and gives dependencies as one made now, and is
     written with its tree at its next write. The open writes nothing (S4c's rule).
   - **Steps.** Q8a: the stored text, the refs, no splicing for an object with a tree.
     Q8b: trees at the load for objects without one.

   **Q8a built (2026-12-22).**
   - `create_view`, `replace_view`, a materialized view's create, `create_policy`,
     `replace_policy` and `set_function_def` write, for an object with a tree, the text
     its tree prints (`with_query_text` splices it into the CREATE; a policy's
     expressions by `reprint_policy`; a body by `printed_body`, the function's SQL made
     again), and depend on its tree's relations (`tree_relations`, from `refs_of`).
   - A relation's rename no longer splices a reader with a tree (`reread_views` writes
     its tree's text); CREATE VIEW's `*` is not spliced into the text of a view with a
     tree (the read-back query has its columns).
   - An older build of format 2 reads such an object: its load parses `sql` as this
     build's does, and the text is query_sql's (Q-L3). A build before S4c refuses the
     store anyway (its tables).
   - Test: `sql m3: Q8, a definition's stored text is its tree's` (memory and OLTP,
     across an open); Q5's test now finds the tree's text in `prosqlbody`.
   - `information_schema.views.view_definition` prints the tree too (PostgreSQL's is
     `pg_get_viewdef`'s; Q7 missed it); msql's `\d+` shows it.

   **Q8b deferred (2026-12-22).** A tree for an object made before Q3–Q5 needs the
   binder over a loaded catalog: at the load (the storage has no binder there and the
   open writes nothing) or at a write's end (a hook from the session into the
   storage's commit). Such an object works as before: its text, its splicing, its
   dependencies by the text's scan; it gets a tree at its next CREATE OR REPLACE. The
   only such store in use is the L5 fixture (`catalog_format_1.db`: a view and a
   materialized view). Q8b comes with M4, whose binder writes L3 at any bind.

   **Q8b dropped, Q8c built (2026-12-25).** The user decided that older stores are not
   read any more (format 3, sql-stored-expressions-design.md, S7), so no object is
   without a tree for its age. What was left were the queries the tree did not hold:
   - **JSON_TABLE** is held and printed: `JsonTableRange` and `JsonTableCol`, the items
     L2 has, their expressions L3's; its context item and PASSING's values read the
     ranges before it (lateral). Its columns are numbered in the binder's order: a
     level's own, then its nested levels'.
   - **A policy's subquery with a range of the policy's table's name** (a relation of
     that name in another schema, or one renamed to it). The table's column in it had no
     name to be written by; the range now reads back with an alias (`d_1`, as ruleutils
     names one), given only where such a column is under it.
   - `rewrite_view_refs`, `view_text_rewritten`, `expr_relation_renamed`, the binder's
     `ViewText` and `Storage::set_matview_sql` are gone. A view, a materialized view or a
     policy without a tree is an internal error at its write and CORRUPT_DATA at a load.
   - **What stays text:** a function's quoted body (Q12) and a polymorphic function's; a
     rename does not follow into either.
   - Tests: `sql m3: Q8c, a view over JSON_TABLE follows renames, across an open`; `sql
     m3: Q4, a policy's subquery over a range of its table's name`; JSON_TABLE's queries
     in `sql m3: Q2, queries read back as themselves`.

## 5. Costs

- **Queries:** none on a statement's path. A view's AST is made once, at open. A bind
  costs what it costs now, and a function body's cache is unchanged.
- **DDL:** the record (Q-D1) appends while a definition is bound. A rename re-reads the
  trees that name the object.
- **Open:** making each view's AST from its tree in place of parsing its text. This is
  measured at Q3 on a store of 10k views (the probe to be written then).

| Probe (Q13, S9c; 100k rows, the median of 3 runs) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,301,436 | 646,846,094 | +0.08 % |
| prepare-insert | 36,522,508 | 36,484,297 | −0.10 % |
| prepare-view | 264,024,128 | 264,532,996 | +0.19 % |
| upsert-expr-insert | 6,412,840,668 | 6,411,197,014 | −0.03 % |
| insert (control) | 1,056,957,071 | 1,056,805,326 | −0.01 % (spread 0.03 %) |

(`scripts/perf-probe.sh`.) A body that writes costs its `CREATE FUNCTION` one more binding of
each statement, as a body that reads does; its call runs the printed text as before.

## 6. Questions (decided 2026-12-22 as recommended)

- **Q10. The record now, or M3 after M4?** Without the record, M3 waits for M4's binder
  to write L3. Until then, renames are followed by splicing text (views and policies) or
  refused (a column a policy's subquery reads), and function bodies do not follow them. **Recommended: the record.** It is
  about one append per resolved name in the binder, and M4 deletes it.
- **Q11. `pg_get_viewdef`'s layout.** Today it returns the user's text. ruleutils' layout
  is PostgreSQL's, and pg_dump and the pgdiff outputs show it. **Recommended:**
  ruleutils', at Q7, with the user's text as the source until then.
- **Q12. Quoted function bodies.** PostgreSQL keeps them as text with no dependencies.
  Following them (parse at CREATE, a tree when every statement binds) would go beyond
  PostgreSQL. **Recommended:** not; a quoted body stays text.

- **Q13. Bodies that write** (S9c of
  [sql-stored-expressions-design.md](sql-stored-expressions-design.md); built 2026-12-27).
  An INSERT, UPDATE, DELETE or MERGE of a `BEGIN ATOMIC` body, and a data-modifying `WITH`
  query, had no tree: the body stayed the text the user wrote, read under the caller's
  `search_path`, following no rename and with no dependencies.

  **Decided: a statement that writes is a query with a command**, as PostgreSQL's `Query` has
  its `commandType`, `resultRelation`, `onConflict` and `mergeActionList`. L3's `Query` gets
  one key, `modify`, a `Modify`:

  | | its level's ranges | `cond` | `targets` | `Modify` |
  |---|---|---|---|---|
  | INSERT | the target; `excluded` with ON CONFLICT DO UPDATE | | RETURNING | the columns (attnums), the source (a query of its own), OVERRIDING, the conflict's arbiter, SET, WHERE |
  | UPDATE | the target, FROM's items | WHERE | RETURNING | SET (attnum, value) |
  | DELETE | the target, USING's items | WHERE | RETURNING | |
  | MERGE | the target, the source | ON | RETURNING | the WHEN clauses: condition, SET or the columns and values |

  A data-modifying `WITH` query is a `Cte` whose query has a `modify`; its columns are its
  targets. So what is there works on them as it is: the levels and `Var`s, the record, the
  references, the Depends keys, the renumbering after a rename.

  - **Why not trees of L2's four schemas** (`Insert`, `Update`, `Delete`, `Merge`, with RIDs in
    place of names): each of the writer, the reader, the record, the printers and the
    references would have a second form of a level, its ranges and its targets.
  - **The making.** `modify_query` makes that query from a DML statement, its target and its
    columns resolved (an INSERT without a column list gets the columns its source gives, as
    PostgreSQL's does: a column added later is not one of them). The binder binds it for the
    record alone, each expression seeing the ranges it sees in the statement (a MERGE's NOT
    MATCHED the source only, an arbiter and an INSERT's RETURNING the target only). The
    statement itself is bound first as it always is, so an error is the statement's.
  - **What runs is still the text**, printed from the tree with whole names, as for bodies
    that only read. The path of a statement does not change.
  - **Dependencies**: the target, the columns it assigns, and all that its expressions name.
    PostgreSQL has the columns of an INSERT's and an UPDATE's lists only; here ON CONFLICT's
    and MERGE's SET and lists too, for a body that names a dropped column fails at its call.
  - **A constraint** of `ON CONFLICT ON CONSTRAINT` is kept by its name, a constraint having
    no RID here: its rename writes the trees that name it again
    (`Storage::rename_constraint_uses`), and `DROP CONSTRAINT` asks them (`DepObject::K::key`).
  - **A view** is a target as a table is, its columns by their places.
  - **`pg_get_function_sqlbody`** prints them in ruleutils' layout.
  - **Law.** Q-L3 for these too: the printed body, made a tree again, is the same tree. And
    what binds as a statement binds as its query.
  - **An older store** opens as it did: a body written before stays text until the function
    is replaced.
  - **Found by it.** A stored query with a WITH query of `SELECT *` named twice in FROM was
    refused ("a query's targets outnumber the binder's output names"), a view too: the record
    had the `*`'s columns once for each binding. A MERGE's target or source written with its
    schema (`MERGE INTO public.t USING public.s ON public.t.a = ..`) was not found in ON.
  - **A field's name** (`(c).f` in a view, `SET c.f` in a body) follows `ALTER TYPE .. RENAME
    ATTRIBUTE` since S10 ([sql-stored-expressions-design.md](sql-stored-expressions-design.md)).
  - Tests: `sql l3: S9c, SQL-standard bodies that write` (both stores, another search path,
    renames, opens, DROPs, under the laws); `tests/pgdiff/inputs/stored_bodies.sql` (115 units
    against PostgreSQL 19, three of them another way: the columns a MERGE assigns, twice, and
    an error's words).

## 7. Seen while surveying (2026-12-22)

- A column a policy's subquery reads was renamed under it, and every read of the table
  failed (42703). Fixed by a refusal (0A000), as for views; Q4 follows the rename instead.
- A relation's rename was not followed into other tables' policies: reads failed with
  42P01. Fixed on 2026-12-22 by splicing the new name into the policy's text, as for
  views (`expr_relation_renamed`, in `run_rename`). Q4 replaces the splice.
- `DROP FUNCTION` dropped a function a policy calls. Fixed on 2026-12-22: the policies
  join the dependents found by binding again. RESTRICT refuses and CASCADE drops the
  policy, with PostgreSQL 19's messages. Q6 replaces this with the trees' references.
- msql splits `CREATE FUNCTION ... BEGIN ATOMIC ...; END` at its first `;`, which psql
  does not (msql's input splitter). Not fixed.
