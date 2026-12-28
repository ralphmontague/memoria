# Stored expressions as resolved trees (M2)

Status: built 2026-12-22: S1, S2, S3, S4a, S4b, S4c, S4d, S5, S6a, S6b, S6b2 and S6c (section
4); S4c and S6 approved 2026-12-22; S7 built 2026-12-25: catalog format 3, older stores
refused, the text paths of tables, indexes and domains removed; S8 (names under any
search path) built 2026-12-27; S9 (dependencies by identifier): built 2026-12-27; S10 (fields
named by their types), S11 (a field dropped), S12 (a column dropped), S13
(a column's type changed), S14 (the rows asked again), S15 (what a body names), S16 (a constraint renamed), S17 (a constraint of an index), S18
(a view's column renamed) and S19 (the columns of joins): built 2026-12-27; S20 (what FOR UPDATE
locks): built 2026-12-28; catalog format 9 (M2 of
[sql-architecture-design.md](sql-architecture-design.md); the IRs per
[sql-ir-design.md](sql-ir-design.md)).

A table's DEFAULTs, CHECKs, generated columns and partition key, an index's expressions and
predicate, a domain's CHECKs and a trigger's WHEN are kept in the catalog as SQL text today.
They are parsed again at every load, compared as deparsed text, and rewritten as text when
something they name is renamed. This document makes them Writ trees whose references are
resolved to the objects' identifiers (A2), and says in what order.

## 1. What exists

Facts as of `dev` at `90ce67984`.

**Where each definition lives.**

| Definition | In memory | Stored | Bound |
|---|---|---|---|
| column DEFAULT | `Column::default_`, `ast::ExprP` | in the table's `sql` | per statement (`column_default`) |
| table CHECK | `Table::Check::expr` | in the table's `sql` | per statement (`bind_checks`); a leaf partition's in the cached partition tree |
| generated column | `Column::generated` | in the table's `sql` | per statement (`bind_generated`) |
| partition key | `Table::part_spec` | PARTITION BY in the table's `sql` | in the partition tree, cached per catalog version |
| partition bound | `Table::part_bound` | a generated `CREATE TABLE ... PARTITION OF ... FOR VALUES` | as datums in the partition tree |
| index expressions, predicate | `Index::exprs`, `Index::where` | the index object's `sql` (as written, or deparsed after a rename) | `bound_index`, a thread-local cache |
| domain CHECK | `UserType::Check::expr` | in the domain's `sql` | per statement (`domain_checked`) |
| trigger WHEN | `Trigger::when`, text | the trigger object's `sql`, deparsed | as a PL/pgSQL function, cached |
| RLS policy | `Policy::using_`, `check` (text) and their ASTs | the policy object's `sql` | per statement (`rls_qual`) |

**A table is its history.** `Table::sql` holds the CREATE TABLE as written, followed by every
later ALTER TABLE, separated by `";\n"`. A store's open replays it (`store.cpp`, `load_rel`):
`parse_sql`, `table_of`, then `apply_alter` for each step. A partition's text is generated.
After a rename the text keeps the old names: the object's name comes from the object
document, and `unqualify_checks` strips qualifiers at load.

**One deparser, over the AST.** `expr_sql(const ast::Expr&)` (`lib/analyze/catalog_relations.cpp`)
makes every text the catalog shows: `pg_attrdef.adbin`, `pg_constraint.conbin`,
`pg_get_constraintdef`, `pg_get_indexdef`, `pg_indexes.indexdef`, `pg_get_triggerdef`,
`pg_get_partkeydef`, information_schema. pg_dump reads these relations. `pg_get_expr` returns
its argument, which is already that text. No deparser exists from a bound `BExpr`.

**Comparisons as text.**
- Partial-index implication (`predicate_implied`, `lib/session/dml.cpp`): conjuncts compared
  as `expr_sql_text`.
- ON CONFLICT's arbiter inference (`dml.cpp`): the target's expressions and each index's
  as sorted vectors of `expr_sql_text`.
- `same_index_def` (`lib/session/partitions.cpp`): an index's expressions and predicate
  as `expr_text`.
- The CHECK merge of CREATE PARTITION OF, ATTACH and ADD CHECK on a partitioned table
  (PostgreSQL's MergeWithExistingConstraint): `expr_text`.
- GIN expression indexes match a query's expression by `BExpr::key`, a canonical string built
  from the children's keys (quadratic in depth). That one compares bound expressions, not
  stored ones, and stays until M4.

**Renames.** A column's rename renames the in-memory ASTs (`rename_column`), re-deparses the
indexes and the policies, and appends the ALTER to the table's history. A trigger's WHEN is
not renamed: after `ALTER TABLE t RENAME COLUMN a TO c`, a trigger `WHEN (NEW.a > 0)` fails at
its next firing (`record "new" has no field "a"`), and `pg_get_triggerdef` still shows
`new.a`; PostgreSQL shows `new.c` and fires. (Fixed by S5.) A sequence's rename rebuilds its dependents' defaults (`seq_default_set`).

**No format version.** The catalog has no format number; old stores are read through optional
fields and fallbacks (`pgoid` absent, `partition_legacy_keys`).

**Errors carry no place in the definition.** A DEFAULT dividing by zero, or a failing CHECK,
reports no position: `BExpr` keeps no source offset. Errors at DDL time are stripped of their
position (`placeless`, `unplaced`). The trigger WHEN is the exception: it runs as PL/pgSQL and
reports `p`/`q` against `SELECT <when>`.

## 2. Decisions

### D1. M2 stores tables as definitions

A table's expressions cannot be trees while the table is rebuilt from its DDL text, so the
table itself is stored as a definition: a Writ document of its columns, constraints, keys,
partitioning and options, with its expressions as L3 trees. This moves "tables stored as
definitions, not DDL replay" from M3 to M2. Domains move with them. M3 keeps views,
materialized views, function bodies and policies, which hold queries.

### D2. L3 for stored expressions: resolved references, no node types yet

M2's L3 expression is the parse's expression (L2's shape: the kinds of `ast::EK`) with every
reference to a catalog object replaced by the object's identifier:

| Reference | Stored as |
|---|---|
| a column of the table (or VALUE of a domain) | `ColRef{attnum}` (VALUE: attnum 0) |
| a trigger's `NEW.x`, `OLD.x` | `ColRef{attnum, side}` |
| a type in a cast or a constructor | `TypeRef{oid, mod}`: PostgreSQL's type OID for built-in types, the object's RID for a user type, a domain or a row type |
| a relation named by a `regclass` constant (`nextval('s')`) | `RelConst{rid}` |
| a user function | `FnRef{rid}`, the overload the binder chose |
| a collation | `CollRef{rid}` (built-in: its registry id) |
| a built-in function or operator | its name, as written in lower case |

- Built-in functions, operators and types cannot be renamed or dropped, so their names are
  already stable identifiers; a built-in function has no OID in the engine, and none is
  invented for it.
- **Types of nodes are not stored.** The binder computes them from the referenced objects at
  use, as it does now. M4, where the binder writes L3, adds them. A stored expression's result
  type is its place's (the column's, boolean), so nothing is lost.
- **Subqueries, aggregates and window functions are not L3 expressions in M2**: PostgreSQL
  refuses them in every definition here. A policy may hold a subquery, so policies wait for
  M3's queries.
- **The writer takes the binder's resolutions.** Which overload a call means, and which
  object a qualified name is, are the binder's answers. When a definition is validated (the
  DDL binds it anyway), the binder records them in a side table, keyed by the AST node
  (`Resolutions`, a member pointer that is null outside DDL). The writer reads that table
  and never resolves on its own, so a stored tree cannot disagree with what ran.

### D3. The schemas are Logos items, the C++ is the generated views

`lib/ir/l3.logos` (package `memoria.sql.ir.l3`) holds the expression schemas, a sum `Expr`
over them, the references, the table definition and the source map. `l3_ir.hpp` is generated
as the other IRs are (`MEMORIA_SQL_IRS`, `sql.ir.fresh`). Codes are in their own category,
`CAT_L3 = 0x0003 << 48`, so a tree of one IR is never read as another's.

### D4. Load makes the AST from the tree

Until M4 the binder reads `ast::Expr`. A loaded definition's tree is turned into an
`ast::Expr` with the referenced objects' current names (`ast_of(tree, names)`): a `ColRef`
becomes the column's name, a `TypeRef` the type's name, an `FnRef` the function's qualified
name. Everything after (the binder, the caches) is unchanged.

- The in-memory `Column::default_` and the others stay ASTs in M2. After a rename the
  in-memory ASTs are renamed as today; the stored tree is not touched.
- **The deparser is unchanged**: `pg_get_expr` and the others deparse `ast_of(tree)` with
  `expr_sql`. A deparser over L3 itself comes with M4, when there is no AST.

### D5. Equality is the trees'

The four text comparisons of section 1 compare L3 trees: `writ_equal` and `writ_hash` over
the trees of the two sides, written for the same table. A tree holds no positions (A4), so
equal trees are equal meanings up to the parse's normalisation. The trees of an index's
expressions are kept beside its ASTs, so the comparison writes only the query's side.

### D6. The source and its map

A definition keeps the text it was written as, its **source**, and a map from the tree's
nodes, by their pre-order ordinal, to spans of the source (A2). The map is beside the tree in
the object's document, never read for meaning.
- `ast::Expr` gains the parse's span length (`len`, from `SRC_SPAN`), which `sql_lower` drops
  today, so the writer can cut each expression's source out of its statement.
- **Q7 is decided: the source is regenerated** after a change that makes it say other than
  the tree (a rename of something it names): it becomes the deparse, with a new map. The
  user's formatting is lost then, as PostgreSQL loses it always.
- A source is stored with its definition: a CHECK's, a DEFAULT's, an index's whole
  expression list. A partition bound is datums and has none.

### D7. Errors point into the definition

An error raised while a stored expression is bound or evaluated reports the definition's
source as `q` and the place of the node as `p` (PostgreSQL's internal query and position),
and names the object in CONTEXT. Two steps:
- **At DDL and at bind**: the binder's positions are offsets into the AST it binds. For a
  loaded definition they are offsets into its source (the AST made by `ast_of` carries the
  map's spans), and the error is returned `with_query(source)` in place of `placeless`.
- **At run time**: a bound expression of a stored definition carries an origin (A4's
  `ORIGIN`): its `BExpr` call nodes keep the node's source offset (`uint32_t src`, in the
  struct's padding), and the evaluator's errors are placed by the node that raised them.
  This is the first `ORIGIN`; L4's come with M5.

### D8. A format version, and old stores migrated at open

**Superseded 2026-12-25 (the user: old databases may be dropped).** A store of another catalog
format than the build's is refused at its open, with its number and the way out (pg_dump
from the build that made it); nothing migrates. See S7 in section 4. What follows is what
held until then.

- **Q8 is decided: old stores are migrated.** The catalog gets a format number, `catalog_format`
  in the store's settings document: 1 for today's text, 2 for definitions.
- A writable open of a format-1 store replays each table, domain, index and trigger as today,
  writes its definition, and sets the format to 2, in one transaction. A read-only open
  (datascope, a replica) converts in memory and writes nothing.
- The replay (`table_of`, `apply_alter`) stays as the migration's reader. It is removed with a
  later format, not in M2.
- A format-2 store opened by an older build fails with a message naming the format, not a
  parse error.
- (2026-12-22, S3) The number comes with S4, not S3: S3 and S5 keep `sql` beside the
  definition, so an older build reads their objects as before.

## 3. Laws

The law suite (`tests/sql/l3`) runs over every stored expression of the regression corpus:
each CREATE TABLE, ALTER, CREATE INDEX, CREATE DOMAIN and CREATE TRIGGER of `tests/sql/regress`.

- **L1. Round trip.** `expr_sql(ast_of(l3_of(e))) == expr_sql(e)` with the same names.
- **L2. Equality is meaning.** For expressions over one table, `writ_equal(l3_of(a), l3_of(b))`
  iff `expr_sql_text(a) == expr_sql_text(b)` (the old comparison), with names resolved; and
  `writ_hash` agrees with `writ_equal`.
- **L3. Rename invariance.** Renaming a column, a table, a type, a sequence or a function
  leaves every stored tree byte-equal, and the deparse names the new name.
- **L4. Load is the definition.** A store reopened gives each table the same `Table` (columns,
  constraints, partitioning, the ASTs' deparse) as before closing: the golden `describe` of
  the catalog relations is unchanged by a reopen.
- **L5. Another format is refused** (since S7; before it: a format-1 store is migrated). A
  store of catalog format 1 or 2 does not open: the error names its format and the build's,
  and the file is not changed.
- **L6. Every error is placed.** A stored expression's DDL and run-time errors carry `p` and
  `q` that cut the failing node's text out of the source.

## 4. Steps

Each step leaves the suite green.

1. **S1. The L3 expression IR.** `lib/ir/l3.logos`: the expression schemas, `Expr`;
   `l3::of(ast, scope)` and `l3::to_ast(tree, scope)` in `lib/analyze/l3.cpp`. Laws L1 and
   L2. Built 2026-12-22:
   - 22 schemas and the sum `Expr` (18 kinds: every `ast::EK` a definition may hold;
     a subquery, a parameter, a window function, an aggregate's clauses and a whole-row
     reference are 0A000).
   - **Only columns are resolved in S1**, to attnums. Types, functions and collations keep
     their names as written: S1 and S2 store nothing, so within one catalog version a
     name is as good as an identifier. S3 and S4, which store trees, resolve them (D2).
   - **L1 is checked in every build with assertions**, as PostgreSQL's
     `WRITE_READ_PARSE_PLAN_TREES` does: each table, partition, domain and index made or
     loaded (`table_of`, `apply_alter`, `user_type_of`, CREATE INDEX, a store's open)
     sends each of its expressions through its tree and back, and an error (XX000)
     names the one that does not come back as itself. The whole suite is the corpus.
     A partition's refresh during a rename of its parent's column is not checked: its
     own CHECKs name the old name until `each_partition_own` renames them (the
     staging S4 removes; checked since S7, the tree renamed at once).
   - `tests/unit/sql_l3_test.cpp`: L1 over an expression of each kind, L2's equal and
     unequal pairs (among them what the deparse drops: a named argument, SQL/JSON's
     ON NULL), L3 over attnums with a gap, a domain's VALUE, the refusals.
2. **S2. Comparisons by trees.** The four text comparisons (D5) on `writ_equal`. Built
   2026-12-22:
   - `predicate_implied` and ON CONFLICT's arbiter inference (`lib/session/dml.cpp`):
     the target's expressions and an index's as sets of trees over the table
     (`l3::same_set`), the predicates' conjuncts as trees; an index's trees are made only
     when its columns already match.
   - `same_index_def` and the CHECK merges (CREATE ... PARTITION OF, ATTACH, ADD CHECK
     on a partitioned table): `l3::same`, both sides over the partition's table, so a
     column at another attnum in the partition is still the same column.
   - What changes: a qualified column is its table's (`CHECK (p1.a > 0)` merges with
     the parent's `CHECK (a > 0)`, as PostgreSQL's analyzed trees compare); what the
     deparse dropped is compared (a named argument, SQL/JSON's clauses).
   - The trees are made per comparison, not kept beside the ASTs: the probe shows no
     cost to keep them for (section 5).
3. **S3. Indexes as definitions.** The index object stores its columns by attnum, its
   expressions and predicate as trees, its options. Built 2026-12-22:
   - `IndexDef`, `IndexKey`, `Param` in `lib/ir/l3.logos`; `l3::index_def` and
     `l3::index_from_def`. The catalog object (`ObjDoc`) carries the definition as a
     Writ subtree, `def`, beside `sql`.
   - **`sql` stays, as the source (D6)**: the CREATE INDEX as written, regenerated
     after a change (as before). A store's open reads `def` when there is one and parses
     `sql` only for an object written before S3. A build before S3 ignores `def` and
     reads `sql`, so S3 needs no format number: D8's number comes with the first object
     whose `sql` is no longer enough for an older build.
   - The definition is written wherever the object's SQL was (CREATE INDEX, a table's
     redefinition, its rebuild, SET storage parameters): an ATTACH that maps a table's
     columns to its new root's attnums rewrites it as it rewrote the text.
   - An object written before S3 gets its `def` at its next write; it is not migrated at
     the open (nothing needs it: its `sql` is read as before).
   - `rename_index_columns` stays for the in-memory ASTs until M4: the binder reads
     names.
   - Test: `sql l3: S3`, an index of each kind (DESC NULLS LAST, an expression with a
     predicate, INCLUDE, operator classes, NULLS NOT DISTINCT, WITH, gin, gist) over
     attnums with a gap, its `pg_indexes.indexdef` after a reopen; a renamed column, then
     a reopen: the uniqueness and the names hold.
4. **S4. Tables and domains as definitions.** The table definition schema; the load without
   replay; DETACH and CREATE TABLE LIKE copy definitions instead of regenerating text;
   `seq_default_set` and `unqualify_checks` go. The migration of tables and domains. L3, L4, L5.
   Built in three steps, each green:
   - **S4a, built 2026-12-22: the definition beside the history.**
     - `TableDef`, `ColumnDef`, `ColType`, `CheckDef`, `KeyDef`, `PartSpec`, `PartKey` in
       `lib/ir/l3.logos`; `l3::table_def`, `l3::table_from_def`, `l3::table_def_diff`.
     - A column's type is the engine's `TypeId` (its numbers are on disk already, in
       arrays and records), its modifier; a user type (an enum, a range, a composite,
       an array's element) by its RID, a user collation by its RID, a built-in one by
       its name. A domain's DEFAULT is not the column's: the load takes the domain's,
       as `column_domain` does (ALTER DOMAIN SET DEFAULT changes the tables in memory
       and writes no table object).
     - The table's object keeps the definition (`def`) beside its history, written
       wherever the object is (CREATE, `redefine`, `rebuild`, its keys' links). A
       store's open makes the table from the definition: no replay. A partition's bound
       and own column options still come from its one generated CREATE TABLE ...
       PARTITION OF (S4c).
     - **L4 is checked in every build with assertions, at every write and every
       open.** A write reads its definition back and compares. An open replays the
       history as well and compares the two tables' definitions at the load's end (the
       sequences' defaults are set then): an error (XX000) names the first field that
       differs.
     - The check found a bug from before (P1c2b): `keytree_text` wrote a merged NOT
       NULL as `"\x1f\x1f4"`, whose `\x1f4` is one escape (the byte 0xF4), so a
       partition's NOT NULL merged at ATTACH came back unmerged after a reopen
       (`pg_constraint.conislocal` true). Written as `"\x1f\x1f" "4"` now; the old
       record is read as well.
     - A table no definition holds keeps its history alone (the load replays it). Two
       cases are known: a partition's refresh during a rename of its parent's column
       (its own parts name the old name until the next write, which writes the
       definition) and a DEFAULT with a subquery (refused after the write; rolled
       back). Builds with assertions print each such case to stderr.
     - Domains likewise (built 2026-12-22): `DomainDef` (its base type as `ColType` and
       as written, the domain it is over by RID, NOT NULL, DEFAULT and CHECKs over
       VALUE), written by CREATE DOMAIN and every ALTER DOMAIN, read at the open, checked
       against the replay of its history in builds with assertions. Test: `sql l3:
       S4a, domains` (a domain over a domain, over an enum, with a collation; ALTER
       DOMAIN's ADD CONSTRAINT NOT VALID, SET DEFAULT, SET NOT NULL, RENAME
       CONSTRAINT; pg_type and pg_constraint after a reopen as before).
     - Test: `sql l3: S4a`. A table of every part (identity, serial, an enum, a domain
       and an array of it, a composite, a collation, typmods, generated, keys with
       INCLUDE, a NOT VALID CHECK, RLS, reloptions, a dropped column, a rename), an
       unlogged one, a partitioned one with an expression key, created and attached
       partitions; the catalog after a reopen is the catalog before.
   - **S4b: references resolved, built 2026-12-22.** In the trees, user types, functions, sequences
     (`nextval`'s regclass) and collations become identifiers (D2).
     - Built: a user function's call (`Func.fn_rid`), a `'name'::regclass` literal's
       relation (`Lit.rel`: a table, view, sequence or index), a user type in a cast
       (`TypeRef.user`, `dims`). The name as written stays beside the RID: an object
       gone reads back by it (a store opens; the expression fails where it runs, as
       before). Collations stay by name: ALTER COLLATION RENAME has no dependents to
       follow yet.
     - Resolution is static, at the write, by `Scope::cat`: a qualified name in its
       schema; an unqualified one in public, then the table's schema, unresolved when
       found in both or in a temporary schema. A function: one of the name and number
       of arguments, with no DEFAULTs, VARIADIC or polymorphic ones; an unqualified
       name PostgreSQL has a built-in of stays a name (the binder tries the built-in
       first). M4, where the binder writes L3, makes this the binder's choice.
     - `ALTER FUNCTION ... RENAME` and `SET SCHEMA` (`replace_function`) and a
       relation's rename (`Storage::rename`): the tables', indexes' and domains'
       definitions are made before (`defs_before`), and after it those whose
       expressions read otherwise are made again from them (`reread_dependents`),
       place by place: only an expression whose text from the definition changed is
       taken (a sequence's rename sets its defaults' text itself, `seq_default_set`):
       DEFAULTs, generated columns, CHECKs, partition keys, index keys and
       predicates, domain DEFAULTs and CHECKs. Their objects are written with
       `hstale`: their history names the old name, the open's L4 check does not
       replay it. An index's CREATE INDEX is made again (not stale).
     - Before S4b a function's rename left its old name in every DEFAULT and CHECK:
       the next INSERT failed (42883). PostgreSQL follows it by OID.
     - Not yet: a trigger's WHEN calling a renamed function (its text); ALTER TYPE
       and ALTER DOMAIN ... RENAME stay refused (0A000): the type's description holds
       its name (`describe_type`), and a rename of it is a step of its own.
     - Seen, not S4b's, fixed beside it: a user function in an expression index was
       not computed where a row is written (`index_keys` made a `Ctx` with no session:
       0A000 "function ... is called where no session runs it"), with or without a
       rename. An `EngineSession` now sets itself as its store's `calls_session` while
       it lives (nested ones restore the outer), and `index_keys` calls through it.
       `plain-insert` 378,170,533 → 378,172,813 instructions (+0.0006 %, spread
       0.001 %). Test: `sql functions: in an expression index's keys and predicate`.
     - Test: `sql l3: S4b` (a function in a DEFAULT, a CHECK, a generated column, a
       domain CHECK, an index key and predicate; a qualified one; a ::regclass of a
       table; renamed; the expressions name the new names and run, in memory and
       after a reopen). A rename of one
     re-reads its dependents from their definitions; the history of a table so
     re-read is stale, and its object says so (the open's L4 check does not replay
     it). No format number: an older build reads the history, as stale as it is today
     after such a rename (the dependents break today in memory as well: a function's
     or a type's rename leaves its name in DEFAULTs and CHECKs).
     - (2026-12-22) Order: S4b before S4c. S4c changes what an older build can
       read, and it waited for a review of D8's form (approved by the user
       2026-12-22, as recommended). Old builds check no
       number, so "fails with a message naming the format" needs their refusal by
       another means, e.g. a `sql` an older build does not parse as one statement.
     - Also seen: the open's L4 check compares the table loaded (the sequences'
       defaults set) with the replayed one, not the stored definition: a sequence's
       rename changes its tables in memory and writes no table object.
   - **S4c: no history.** The format number and the migration (D8). The load parses no
     table SQL. A partition's bound and own options go into the definition.
     `unqualify_checks` and the replay at load go; the replay remains as the
     migration's reader. Domains follow the same steps.
     **Built 2026-12-22**, in this form:
     - **The number.** `catfmt` in the database object (RID 1): 0 or none is 1, this
       build writes 2 (`CatalogFormat`). A new store is made in format 2. A format
       above the build's is refused at the open: `the database's SQL catalog is
       format 3: this build of Memoria reads formats 1 to 2`.
     - **No history.** A table object with a definition, not a partition, keeps in
       `sql` a comment in place of its CREATE TABLE and ALTERs: `-- SQL catalog format
       2: table "t" is kept as its definition; a Memoria build before this format
       does not read it` (`table_marker`, written by `encode`). The load reads such a
       table from its definition and parses no SQL of it.
     - **An older build** checks no number. It parses every table's SQL, finds the
       comment is not one statement, and stops with the comment as its message. This
       was checked with msql built from 7d6608108:
       `msql: error: a catalog object's SQL is not one statement: -- SQL catalog
       format 2: table "t" is kept as ...`.
       A store with no table but a domain is still read by an older build, from the
       domain's history.
     - **Migration** (`Storage::Impl::migrate_catalog`) runs at the first write
       transaction, not at the open. An open, a read-only one included, writes
       nothing; a store only read stays readable by the build before.
       - The write may be a statement of rows alone: the end of a writing statement
         asks `migrates()`, with no catalog change needed.
       - In the write's transaction, each table, index and domain without a
         definition gets one (each table is rewritten: its history dropped), then the
         number is written.
       - An object whose definition cannot be made keeps its SQL, and the load
         replays it as before, in either format. A table read from its definition
         whose definition then cannot be made fails the statement: it has no history
         to fall back on (`table_def_of`).
       - A rolled-back write leaves format 1.
     - **What stays.** The replay (`table_of`, `apply_alter`, `unqualify_checks`)
       remains as format 1's reader, for objects without a definition. The open's
       L4 check replays only those.
       - A partition keeps its one CREATE TABLE ... PARTITION OF, regenerated, not a
         history. Its bound and own options are read from it at the load; moving
         them into the definition is S4d.
       - A domain keeps its history beside its definition, unread when the
         definition is there.
       - A trigger keeps its CREATE TRIGGER; its WHEN tree is written as before (S5),
         and the migration adds none.
     - `DROP TEXT SEARCH ...`'s dependents search a table's stored expressions, not
       its SQL.
     - **L5**: tests/unit/data/sql/catalog_format_1.db, made by msql of 7d6608108
       from catalog_format_1.sql. Its catalog queries
       (catalog_format_1_queries.sql) answer as that build answered
       (catalog_format_1.expected) at three points: read, after the migrating
       write, and after a reopen. Its CHECKs, defaults, generated column, domain,
       partitions and trigger run. After the migration a table is altered, a
       function its DEFAULT calls is renamed, and both read back after a reopen.
       Test: `sql l3: S4c`.
     - **Costs** (`build/release`, perf-probe, after S6a → after S4c). A statement
       asks `migrates()` once, which is a load and a compare.
       - `plain-insert`: 378,072,773 → 378,339,699 (+0.07 %).
       - `filter`: 155,849,966 → 155,859,194.
       - `numeric`: 359,393,498 → 359,393,325.
       - `group`: 190,002,028 → 190,021,782.

       Callgrind puts the whole `plain-insert` difference in `Storage::append_rows`,
       +2 instructions a row. It calls nothing S4c changed: its register allocation
       differs (rows.cpp sees only `internal.hpp`'s new declarations). Neither
       moving `Catalog::catalog_format` nor taking `table_marker` out of line
       changed it.

   **S4d, a partition's bound and own options in its definition: design 2026-12-22.**
   - **The bug.** A partition's own column options and CHECKs (`p1 PARTITION OF p (b
     DEFAULT d(), CONSTRAINT k CHECK (...))`) are kept twice: in its table (its
     definition, by RID since S4b) and in `part_stmt`, the parse of its generated SQL.
     Every rebuild of the partition reads them from the second: `refresh_partitions`
     (any ALTER of the parent) parses the partition's SQL, `each_partition_own` and
     `set_partition_keys` splice into it. The text names objects by name and is
     rewritten only for its parent's column renames. So `ALTER FUNCTION d RENAME TO
     d2; ALTER TABLE p ADD COLUMN z int; INSERT INTO p1 (a) VALUES (1)` fails with
     `function d() does not exist`, in the session and after an open alike.
   - **Own options from the table.** `Column` knows which of its options are the
     partition's own: `own_nn` (its NOT NULL), `own_default` (its DEFAULT; one of NULL,
     `default_` empty, overrides the parent's). `partition_table_of` sets them from the
     statement and clears those copied from its parent's columns.
     `partition_own_of(t)` gives the own column options and CHECKs (`local`) as the
     ASTs of the table now. It replaces every read of `part_stmt->columns` and
     `->checks`.
   - **The SQL from the table.** `partition_sql(catalog, t, parent)` writes `CREATE
     [UNLOGGED ]TABLE s.c PARTITION OF s.p [(own) ]FOR VALUES ... [PARTITION BY ...]`
     from the table with the names now: its own options, its bound, its partition key.
     `refresh_partitions`, `set_partition_own` and the rename of a sub-partitioned
     partition's key column parse it in place of the text they had.
   - **The definition.** `ColumnDef.own` (1 NOT NULL, 2 DEFAULT) and `TableDef.bound`, a
     `PartBound`: the strategy's kind (`l`, `r`, `h`, `d`), the values as `PartDatum`s
     (MINVALUE, MAXVALUE, NULL or a literal's text: a bound's values are constants
     and name nothing), the modulus and remainder. The load makes the partition's
     SQL from its definition (`partition_sql`, the names now) and parses that for its
     bound's AST, as CREATE ... PARTITION OF does; it reads no stored text.
   - **The stored SQL stays.** The object keeps `partition_sql`'s text, written at
     each write (not a marker): the builds of format 2 before S4d (origin/dev has
     them) read a partition from it. Its names are those of the last write. So no
     format number: the store is format 2 either way.
   - **Before S4d.** A format-2 partition whose definition has no bound: its SQL is
     parsed at the load as before, and its own options' flags come from that
     statement. Its next write writes them.
   - **L5**: tests/unit/data/sql/catalog_format_2_s4c.db, made by msql of 6eb89c4b2
     from catalog_format_2_s4c.sql (own DEFAULTs, a NOT NULL, a CHECK calling a
     function, a sub-partitioned partition with a MINVALUE bound, a DEFAULT partition).

   **S4d built (2026-12-22)**, as designed, and:
   - A parent's column rename makes its partitions again before `each_partition_own`
     renames their own options. An own option of the column's old name is found by its
     attnum in the partition before (`partition_table_of`'s `old`, as its keys
     already were): the text kept it under the old name before, the table now keeps
     it under the new.
   - An own NOT NULL is written with its name (`c WITH OPTIONS CONSTRAINT p1_c_not_null
     NOT NULL`), the name it has, not one made again from the partition's name.
   - The write's L4 check reads a definition back with its bound taken from the table:
     the load reads the bound as text (`l3::partition_bound_text`), parsed with the
     rest of the partition's SQL.
   - `Table::part_stmt` stays the parse of the partition's SQL (its name for
     `legacy_keys_of`, a format-1 store's, until S7). No reader takes own options from it.
   - Tests: `sql l3: S4d, a partition's bound and own options in its definition`
     (memory and OLTP; the bug's case, a key expression's function renamed under a
     sub-partitioned partition, `DROP DEFAULT` over the parent's, an open) and `sql l3:
     S4d, a store's partitions written before it` (the L5 store above).
   - Costs: DDL and the open only (the open parses a partition's SQL, made now from its
     definition, as it parsed the stored one); not measured.
   - **Fixed 2026-12-23: the bound's codes.** S4d gave `PartBound` and `PartDatum` the
     codes 0x4a and 0x4b, which Q2 had given `ColDefName` and `CteRange` (A4 of
     sql-architecture-design.md: a code is never reused). They are 0x38 and 0x39 now. A
     definition written with the old ones (origin/dev from 8f7eaa1a5 on) is recoded as its
     catalog object is read (`l3::upgrade_def`, `ObjDoc::decode`): read without it, the
     getter's view of the other code is empty and the bound reads as DEFAULT. Found while
     M4's design listed the items' codes. Test: `sql l3: S4d, a bound of the old codes
     recoded`.
5. **S5. Trigger WHEN as a tree**, over `ColRef{attnum, side}`: the rename of a column it
   names works (the bug of section 1). Built 2026-12-22:
   - `ColRef.side` (1 NEW, 2 OLD; attnum 0 the row: `OLD IS DISTINCT FROM NEW`);
     `l3::when_tree` and `l3::when_text`.
   - A table's trigger object keeps its WHEN's tree (`def`) beside its CREATE TRIGGER;
     the open makes the trigger's WHEN text from the tree with the columns' names now.
   - `ALTER TABLE ... RENAME COLUMN` reads each trigger's WHEN as a tree over the table
     before and writes its text over the table after: a trigger whose WHEN names the
     column is replaced (its text, its compiled condition dropped), the others are left.
   - A WHEN of a system column (`NEW.ctid`) is no tree: its text, as before.
   - Test: `sql l3: S5`, the section's case, a reopen, a second rename after it; `OLD.*`
     and whole-row WHENs fire as before.
6. **S6. Sources, maps, placed errors** (D6, D7). L6.

   **Q9 is decided (the user, 2026-12-22): D7 as written, (c).** PostgreSQL places no error
   of a stored expression: a CHECK's, a DEFAULT's, a generated column's, a domain
   CHECK's or an index expression's `division by zero` at an INSERT or a cast is the
   message alone, with no `P`, no `q` and no CONTEXT (PostgreSQL 19, checked 2026-12-22
   with `\set VERBOSITY verbose`). Memoria does not repeat PostgreSQL word for word where
   a better error helps. The errors carry the definition's source as `q`, the node's place
   as `p`, and CONTEXT naming the object. There is no setting. The tests' expectations
   that differ from PostgreSQL's are changed with it. The alternatives weighed were (a)
   places only where PostgreSQL has no behaviour, and (b) run-time places behind a
   setting.

   **S6a, run-time errors placed: built 2026-12-22.**
   - The place is found on the error's path only (`placed_in_source`,
     lib/exec/placed.cpp). The source is the expression's deparse
     (`expr_sql_text`, `pg_get_constraintdef`'s text). It is parsed and bound
     again, with each bound node's AST position recorded (`Binder::origin_pos`),
     and the same error is raised again from that tree. The node that fails
     while its operands do not gives `p`: the first operand that fails, in the
     evaluator's order, and a CASE's branch taken. A node the binder made
     itself (an implicit cast) takes its nearest recorded ancestor's position.
   - The error gets `q` (the source), `p`, and CONTEXT naming the object: `check
     constraint "c" of relation "t"`, `generation expression of column "c" of
     relation "t"`, `expression of index "i"`, `predicate of index "i"`.
   - No BExpr field and no change on the evaluator's path. `plain-insert`:
     378,172,754 → 378,072,773 instructions (−0.03 %; the error paths made cold).
     `filter`, `numeric` and `group` change by under 0.003 %.
   - An expression evaluated again on the error's path calls its functions again
     (a `nextval` in it advances twice); the statement fails anyway.
   - msql prints `q` and `p` as libpq does: `LINE 1:` and a caret under the
     internal query when there is no statement position, a `QUERY:` line when it
     has no position. PL/pgSQL's errors with an internal query show the same.
   - Test: `sql l3: S6a`, before and after a reopen.

   **S6b, a DEFAULT's errors placed: built 2026-12-22.** A column's DEFAULT is bound
   into the statement (`column_default`) and evaluated with its other values, so the
   place is found where the default is evaluated, not in the evaluator. Each place's
   error goes to `default_error`, cold, which places it as S6a does: `q` the
   default's source, `p` the failing node, CONTEXT `default value of column "b" of
   relation "t"`.
   - INSERT's columns not given: `make_row` notes the column and returns the error,
     and its callers place it; the per-row loop is unchanged.
   - A `DEFAULT` item of VALUES: its AST item says so.
   - UPDATE's and ON CONFLICT DO UPDATE's `SET c = DEFAULT`: `set_error` finds the
     SET by its column.
   - COPY FROM's columns not copied and DEFAULT markers: `eval_default`, then
     COPY's line in CONTEXT after the default's.
   - A domain's DEFAULT, taken as the column's, is placed as the column's.
   - **Not placed yet** (S6b2):
     - domain CHECKs. In `check_row` a check is bound over the column, not over
       VALUE, and in a cast (`Fn::domain_check`) it is evaluated in the
       evaluator, below the binder.
     - partition keys of a partitioned table's routing.
   - Costs (`build/release`, perf-probe, after S4c → after S6b):
     - `plain-insert`: 378,340,372 → 378,272,292 (−0.02 %).
     - `copy-from`: 705,160,764 → 705,251,430 (+0.013 %, spread 0.02 %).
     - `update`: 14,291,963,651 → 14,295,597,616 (+0.025 %).
     - `filter`, `numeric`, `group`: within their spreads.

     Each first form cost more and was changed:
     - In `make_row`, a direct call to `default_error` cost +1 instruction a row
       on `plain-insert`. Noting the column instead costs nothing on the row's path.
     - In COPY, the same direct call cost +3 a row on `copy-from`, where the code is
       never run. The check placed inside the `placed` lambda cost +0.11 %:
       it is inlined at every `COPY_TRY`.
     - `update`'s difference stays when UPDATE's SET loop is put back as it was.
       Callgrind counts the other way, 14,456,738,781 → 14,444,684,120, all of it
       in `malloc` and `PackedAllocator::find_element`. So the difference is the
       heap's layout, not this change's code.
   - Test: `sql l3: S6b` (each place; a value of the statement's own unplaced);
     COPY by hand in msql.
   - **Next:** S6b2 (above); S6c, the source as written, kept with its map (D6), in
     place of the deparse.

   **S6b2, a domain CHECK's and a partition key's errors placed: design 2026-12-22.**
   - **Where they fail.** A domain CHECK is evaluated in two places:
     - `Fn::domain_check` (exec), a value's coercion to the domain: a cast, an
       INSERT's value of a domain column, an array of a domain's elements,
       PL/pgSQL's assignment. Its CHECKs are bound over VALUE, a row of one value.
     - `check_row` (session), a column's domain CHECKs bound over the column
       (`domain_check_over`), named `"\x01<domain>\x01<constraint>"`.

     A partition key's expression is evaluated in the routing (`partition_route`,
     `partition_keys`, exec), bound over the root table's row.
   - **exec reaches the binder by `analyze_ops`** (sql-exec was below sql-analyze; since M5 it is above and calls it), on
     the error's path only, from a cold function:
     - `domain_check_error(err, st, call, i, value, ctx)`: the call keeps its
       domain's RID in its `val` (a call's `val` is unused: no new field). The
       constraint is found by its name in the domain's chain.
     - `partition_key_error(err, st, tree, node, k, row, ctx)`.
   - **Placed as S6a places**: `q` the source (`expr_sql_text` of the stored AST),
     `p` the failing node, the same error raised again from the source's tree.
     - A domain CHECK's source is over VALUE, bound over a table of one column
       `value` of the value's type; the row is the value alone. CONTEXT `check
       constraint "c" of domain "d"`, `d` the domain holding the constraint.
     - `check_row`'s entry names its column too (`"\x01<domain>\x01<constraint>\x01<i>"`):
       the value is the row's column `i`, placed the same way.
     - A partition key's source is bound over the root table, as the tree binds
       it. CONTEXT `partition key expression of relation "p"`, `p` the
       partitioned table whose key it is.
   - **A CHECK that is false** is not an error of the expression: its message is as
     before, unplaced (PostgreSQL's).
   - **Costs**: the routing is on a partitioned INSERT's path. `part-range-insert`,
     `part-nested-insert` and `plain-insert` (control) before and after. No probe has
     a domain column; its error path is cold.

   **S6b2 built (2026-12-22)**, as designed, and:
   - The routing's loop is as it was. `partition_route` checks its result once, and on
     an error `route_failed` (cold) routes the row again to find the key expression
     that fails, then places it. `partition_keys` (pruning's) is unplaced.
   - `Fn::domain_check`'s evaluation is out of `eval`'s body (`eval_domain_check`), and
     `check_row`'s domains' loop out of its own (`domain_check_row`, called when the
     first entry is a domain's).
   - A CHECK's source shows VALUE as `value` (`expr_sql_text`'s): S6c, the source as
     written, gives VALUE back.
   - Costs (`build/release`, perf-probe, after S4d → after S6b2), each spread under
     0.01 %:
     - `plain-insert`: 378,074,094 → 378,074,187 (0).
     - `part-range-insert`: 459,584,650 → 460,085,978 (+0.11 %).
     - `part-nested-insert` (an expression key): 509,410,084 → 509,908,853 (+0.10 %).
     - `part-hash-insert`: 483,874,486 → 484,374,522 (+0.10 %).

     Callgrind puts the partitioned probes' difference in `check_row`, +12
     instructions a row, with `partition_route` −2 and `eval` −2. Its domain loop is
     not run there (one test of the first entry's name). Each first form cost more and
     was changed:
     - The placement in the routing's loop: +11 a row on `part-range-insert`, whose
       key is a column and evaluates nothing.
     - The key's evaluation in a function of its own: +56 a row on
       `part-nested-insert` (a call returning `Expected<Value>` a level).
     - The route in a function of its own that GCC did not inline: +46 a row
       (`always_inline` now).
     - `check_row`'s domain loop kept in place with its error placed: `plain-insert`
       +2 a row, the partitioned probes as now.
   - Test: `sql l3: S6b2, a domain CHECK's and a partition key's errors placed` (a cast,
     a domain over a domain, an INSERT's value, an array's element, UPDATE, the
     routing; before and after an open; a CHECK false unplaced); COPY by hand in msql.

   **S6c, the source as written: design 2026-12-22.**
   - **No map.** D6 kept a map from the tree's nodes to spans of the source for D7's
     run-time origins (`BExpr.src`). S6a places an error otherwise: on its path it
     parses a source again, binds it with the nodes' positions recorded, and raises
     the error again from it. Any text that binds to the same expression places
     the error in itself, so the source is kept alone, without a map.
   - **The source.** `ast::Expr.src`, the text of a stored expression's root as
     written (`sql_lower`'s `stored`, the node's span: `100 / (a - 7) > 0`, not the
     deparse `((100 / (a - 7)) > 0)`). It is set for a column's DEFAULT and generated
     expression (CREATE TABLE, ALTER TABLE's ADD COLUMN, SET DEFAULT, SET
     EXPRESSION), a CHECK (a column's, a table's, ADD CONSTRAINT), an index's
     expressions and predicate, a partition key's expression, a domain's DEFAULT and
     CHECKs (CREATE DOMAIN, ALTER DOMAIN). A copy of the AST shares it.
   - **Stored** beside the tree: `CheckDef.src` (a table's and a domain's),
     `ColumnDef.default_src` and `gen_src`, `IndexKey.src`, `IndexDef.predicate_src`,
     `PartKey.src`, `DomainDef.default_src`. The load sets it on the AST the tree
     makes. Never read for meaning.
   - **Checked where it is used** (Q7's regeneration, done lazily): `placed_in_source`
     binds the source and the stored AST and takes the source when their keys
     (`BExpr::key`, equal keys equal expressions) are equal, else the deparse. A
     rename of something the source names (a column, a function) makes the source
     bind otherwise or not at all, and the deparse places the error, with the names
     now. The stale text stays stored until a write of an AST without it; nothing
     reads it but this check.
   - **What shows it**: the errors' `q` and `p` (S6a, S6b, S6b2). The catalog's texts
     (`pg_get_constraintdef`, `pg_get_expr`) stay the deparse, as PostgreSQL's.

   **S6c built (2026-12-22)**, as designed, and:
   - L4's comparisons (the open's replay against the loaded table or domain) write both
     without sources (`table_def`'s and `domain_def`'s `sources` false): a replayed
     history's text gives its expressions sources a definition written before S6c
     has not. The write's read-back compares them (they round-trip).
   - A domain CHECK's source shows VALUE as written.
   - Test: S6a's, S6b's and S6b2's tests expect the text as written; S6a's renames the
     column its CHECK names and finds the deparse with the new name, before and after
     a reopen.
   - Costs (`build/release`, perf-probe, after S6b2 → after S6c): `plain-insert`
     378,074,187 → 378,076,237; `part-range-insert` 460,085,978 → 460,090,414;
     `filter` 155,854,285 (after S4d) → 155,852,503. `ast::Expr` is 16 bytes larger
     (a statement's parse); the rest is DDL, the open and the error's path.

   **Order after S6b (decided 2026-12-22): M3 next; S4d, S6b2 and S6c after it.**
   - **S4d** (a partition's bound and own options in its definition) rewrites
     partitions.cpp's regeneration of a partition's SQL from `part_stmt`. Little
     reads that SQL: a bound's values are constants and name nothing, and the
     definition holds the partition's CHECKs. Old builds are refused by the
     partitioned table's marker already.
   - **S6b2** needs a way from the evaluator (sql-exec) to the binder
     (sql-analyze) for a cast's domain CHECK. It covers a domain CHECK that fails
     at run time, not one that is violated, which is a rare error.
   - **S6c** improves a text that is already placed (L6 holds over the deparse).
   - M3 follows renames into views, policies and SQL-standard function bodies,
     which today splice text, refuse the rename, or miss it.

S1 and S2 change nothing stored. S3 and S5 add a definition beside the object's SQL, which
an older build ignores: no format number, no migration (an object gets its definition at
its next write). S4 is the first step whose objects an older build cannot read (a table
without its history), so S4 introduces the format number and the migration (D8).

7. **S7. Format 3, no other source than the definition. Built 2026-12-25.** The user dropped the
   support of old stores.
   - **The number.** `CatalogFormat` is 3. `check_catalog_format` (storage/store.cpp) runs
     before any other object is read:
     `the database's SQL catalog is format 2, made by an older build of Memoria: this build
     reads format 3 only. To keep its data, dump it with pg_dump from the build that made it
     and restore it into a new database`. A newer format is refused by its number too.
     (4 since V-a for stores with Datalog programs; **5** since 2026-12-26 for all: the keys of
     arrays and records in indexes changed, sql-gin-design.md.)
   - **Gone:** `migrate_catalog`, `migrates()`, the table marker, the replay at the load
     (`table_of`, `partition_table_of` and `apply_alter` are the DDL's alone), CREATE INDEX
     parsed at the load, `legacy_keys_of`, `upgrade_def`, the OIDs made for objects without
     one, `ObjDoc::hstale` and `pkeys`, the open's check of a definition against its
     history. A table's and a domain's objects keep no SQL; `Table::sql` is a partition's
     statement alone, made from its definition at the load.
   - **Every table, index, domain and WHEN has a definition.** What a tree did not hold it
     holds now: a whole row (`t`, `t.*`; `ColRef` with attnum 0, PostgreSQL's) and `tableoid`
     (-6), in a policy's subquery too; `NEW.*` and `OLD.*` in a WHEN. Before, a table with
     `CHECK (row_to_json(t.*) ...)` kept its SQL, and broke when it was renamed. A
     definition that cannot be made is now an error of the statement; an object without one
     is CORRUPT_DATA at the load.
   - A whole row reads back as `t.*`, as PostgreSQL's deparse has it.
   - A sequence's default reads `nextval('s'::regclass)` from its CREATE on; before, only
     after an open (`relink_sequence`).
   - **A column's rename goes down a partition tree at once.** It made the partitions again
     with the old name in their own parts and renamed those after, a definition none could
     make in between (the object kept its SQL alone for that while). `redefine` and
     `refresh_partitions` take the rename (`ColumnRename`), each partition made with the new
     name in its keys, own options and CHECKs; `partition_table_of` has no `old` to find a
     column by, and checks L1 every time.
   - Tests: `sql l3: S4c, a store of an older catalog format is refused` (both formats'
     files), `sql l3: S4c, a store reads after an open as before it` (the old migration
     test's schema and answers), `sql l3: a stored expression's whole row and tableoid`, `sql
     partitions: a renamed column in the whole tree`.

8. **S8. Names that mean the same under any search path.** Decided 2026-12-27.

   **What was wrong.** A stored expression read back named `public`'s objects bare (`pf(a)`,
   `'s1'::regclass`, `mood`), and each statement binds it under its own session's
   `search_path`. A name of a schema that only the creator's path had was not resolved at all:
   the tree's writer looks an unqualified name up in `public` and in the table's own schema.
   So, with `CREATE SCHEMA z`:
   - under `search_path = z`, an INSERT into a table of `public` failed when its DEFAULT, CHECK,
     generated column, index or trigger's WHEN named a function, a sequence or a type of
     `public`: `relation "ser_id_seq" does not exist` for any `serial` column;
   - a table, index, domain, trigger, policy or view made under `search_path = z, public` that
     names something of `z` failed in every session whose path has no `z`, and after a rename of
     the thing; `DROP SEQUENCE` did not see the views and functions that name it;
   - `CHECK (a <> 's1'::regclass::oid::int)` of a sequence of `z` refused the CREATE TABLE.
   PostgreSQL keeps OIDs, and none of this can happen there.

   **The rule.** What the catalog holds names each user object with its schema, `public` too:
   `public.pf(a)`, `'public.s1'::regclass`, `'a'::public.mood`. Such a definition means the
   same in any session, may be bound again, copied (`LIKE`, a partition's from its table's) and
   written again any number of times.
   - **On the way in**, `with_schemas` (`lib/analyze/stored_names.hpp`) gives each bare user
     object of an expression the schema the session's path finds it in, where the object is
     stored (`Storage::create_table`, `redefine`, `rebuild`, `create_index`, `create_type`,
     `redefine_type`; a trigger's WHEN and a function argument's DEFAULT, kept as text, at
     their CREATE). A name that has a schema stays, so the pass is idempotent. A function's
     schema is the only one of the path that has the name; when several have it, or a built-in
     does, the binder says which (`Binder::resolutions`). `nextval('s1')` becomes
     `nextval('z.s1'::regclass)`, as PostgreSQL keeps it.
   - **The tree's writer** looks up a name with a schema in that schema and a bare one nowhere:
     the guess (`public`, then the table's schema) is gone.
   - **A stored query** (a view's, a policy's, an SQL-standard body's) has the binder's record
     for its relations and functions; its types and `regclass` constants are looked up along
     the session's path (`l3::Scope::path`).
   - **On the way back**, the reader names everything with its schema. A trigger's WHEN is made
     again after a rename of what it names, as the other expressions are.
   - **What is compared with a stored expression** gets its schemas first: ON CONFLICT's
     expressions and predicate, a partition's CHECK merged with its table's.
   - **What is shown** (`expr_sql_text`) drops `public` while the session's path has it, as
     `format_type` does here (docs/sql-pg-dump-design.md, 2.1): `pg_get_expr`,
     `pg_get_constraintdef`, `pg_get_indexdef`, `pg_get_triggerdef`, a function's arguments, a
     placed error's source. pg_dump, whose path is empty, gets `public.pf(a)`, which its
     restore needs. Text that is parsed again is `expr_text`'s, every name whole. Another
     schema is always shown, on the path or not (PostgreSQL drops it on the path).

   A name that needs quotes is quoted in both (`"Fn X"(y)`, `'a'::"My T"`): it was not, and
   `CREATE TABLE .. (LIKE ..)` of such a table was a syntax error.

   No format change: a tree already held the RIDs it could resolve.

   **Not covered.** A temporary object's name stays as written. An SQL-standard body with an
   INSERT, UPDATE, DELETE or MERGE is kept as text (S5 of the stored queries) and read by the
   caller's path. A function of several of its name and number of arguments, or called with its
   DEFAULTs, has its schema in the tree and no RID: its rename is not followed.

   The laws of the stored queries (M3 Q2 and Q4: a query's, a policy's tree read back binds to
   its source's L4) compare the relations that `regclass` constants name, not the names
   (`relations_whole`): the query says `'t'`, its tree `'public.t'`.

   Tests: `sql l3: S8, stored names mean the same under any search path` (both stores, renames,
   opens), `sql m3: Q2, a query's regclass constants read back as the relations they name`,
   `tests/pgdiff/inputs/stored_names.sql` (151 units against PostgreSQL 19).

9. **S9. What a stored definition names is a dependency, by identifier.** Decided 2026-12-27;
   S9a, S9b, S9c below.

   **What is wrong** (found by S8's tests; each against PostgreSQL 19).
   - `DROP FUNCTION f(int)` passes under a generated column, an index's expression or predicate,
     a trigger's WHEN, a domain's CHECK or DEFAULT that calls `f`: the table then takes no
     INSERT, or the domain no value. It looks for its callers by binding DEFAULTs, CHECKs,
     partition keys and policies, one kind after another, and these four were not among them.
   - `DROP SEQUENCE s` passes under a view, a CHECK, a policy, an index, a domain, a WHEN that
     says `'s'::regclass` or `nextval('s')`; `DROP TABLE t` under one that says `'t'::regclass`.
   - A rename is followed only where the tree has the function's RID, and the writer gives one
     only to a function alone of its name and number of arguments, without DEFAULTs, VARIADIC,
     polymorphic or named arguments. After `ALTER FUNCTION d(int, int) RENAME TO d2`,
     `CHECK (d(a) > 0)` fails at each INSERT.
   - An overload made later takes a stored call over: with `DEFAULT o(1)` over `o(bigint)`,
     `CREATE FUNCTION o(int)` changes what the DEFAULT gives. PostgreSQL keeps the OID.

   **S9a. A stored call has its function's RID.** L2 and L3 share `Func`, whose key 7 is
   `fn_rid`: an expression keeps it in memory too (`ExprRef::fn_rid()`, `ast::Expr::fn_rid`).
   - `with_schemas` (S8) binds an expression that calls a user function, and gives the call the
     whole name and the RID of the function the binder chose. An expression without a user
     function's name is not bound, as now.
   - The writer keeps that RID; the guess by name and number of arguments (`user_function_rid`)
     goes. The reader gives the RID back with the name the function has now, so a rename and a
     SET SCHEMA are followed for every function.
   - The binder, given a call with a RID, has that function as its one candidate: its DEFAULTs,
     VARIADIC and polymorphic arguments are matched as they are for any call.
   - A trigger keeps its WHEN's tree beside the text (`Trigger::when_def`), and the text is
     printed from it again after a rename, as a view's is.

   **S9b. Dependents from the trees.** What a definition's trees name is written with it, and
   one walk reads it (`lib/session/depends.cpp`).
   - An object's document has `names`: the RIDs its trees name (`l3::named_objects`: a call's
     function, a `regclass` constant's relation, a FROM item's, a type's), those of its view's
     or matview's query and of its arguments' DEFAULTs too. Each write of an object
     (`Storage::Impl::save`) writes the keys of `Depends` that its new names add and drops
     those they lost. `Storage::depending(rid)` is a read of those keys. A CHECK, a DEFAULT, an
     index's expression, a WHEN and a policy are named by their own objects or their table's.
   - `DependencyWalk` goes over them as PostgreSQL's findDependentObjects does: the latest made
     first, each object after all that depends on it, a part of an object that goes whole
     unnamed. The keys say which object to look at; its trees say which of its parts name the
     object (a DEFAULT, a generated column, a CHECK, an index, a trigger, a policy, a domain's
     constraint).
   - DROP of a function, a table, a view, a matview, an index, a sequence, a type, a domain, a
     schema, a column, an extension and a session's temporary objects all go by it: the DETAIL
     of a RESTRICT, the NOTICE of a CASCADE, and what is dropped (`drop_objects`). The separate
     walks they had (one kind of definition after another, some by the text) are removed.
   - CASCADE drops what PostgreSQL's drops: a DEFAULT, a constraint, a trigger, an index, a
     policy, the generated column itself, a domain's constraint or DEFAULT, a view, a function.
   - Catalog OIDs of defaults, checks and keys are given in PostgreSQL's order of creation, since
     the order of the report is theirs. A domain's constraints have OIDs too.
   - **The catalog's format is 6**: an older store is refused, as S7 and S8 did.
   - **Laws** (under `check_resolutions`, at each DROP): the objects a definition's trees name have
     it among their `Depends` keys, and no others do; a definition calls a function as bound
     exactly when its tree names it (M3 Q6's law, for the expressions too).

   **S9c. SQL-standard bodies that write.** An INSERT, UPDATE, DELETE or MERGE of a
   `BEGIN ATOMIC` body, and a data-modifying WITH, get trees, so such a body means the same
   under any path, follows renames and has dependencies. Its design and tests are in
   [sql-stored-queries-design.md](sql-stored-queries-design.md), Q13.

   **Costs.** A RID is one key of a node that is there already. A DDL statement binds each
   expression it stores once more; a statement that reads or writes rows binds a stored call
   with one candidate in place of a search. Measured by `prepare-ddl` and `insert`.

   **Temporary functions and sequences** have RIDs in trees as others do, their names written
   `pg_temp.f`; a permanent table's DEFAULT of a temporary sequence goes with the session, as
   PostgreSQL's does. A temporary object's RID means nothing to another session: there such a
   DEFAULT is read by its name, as before.

   Tests: `sql l3: S9, stored calls follow their functions, and DROP sees what names an
   object` (both stores, renames, opens, under the laws); `tests/pgdiff/inputs/stored_deps.sql`
   (95 units) and `stored_deps_temp.sql` (41) against PostgreSQL 19. Those that differ: the
   order of a temporary object among permanent ones, and how a VARIADIC call is printed.

10. **S10. A field is named by its type.** Decided and built 2026-12-27.

   **What was wrong** (against PostgreSQL 19). `ALTER TYPE ct RENAME ATTRIBUTE f TO ff` reached no
   stored definition: a tree kept `(c).f` as the name `f` alone. After it a view, a CHECK, a
   DEFAULT, a generated column, an index, a partition key, a trigger's WHEN, a policy, an
   argument's DEFAULT and an SQL-standard body that read or set the field failed (42703), an INSERT
   into such a table too. The same with a table's row, `(tr()).a` or a parameter's `p.a`, after
   `ALTER TABLE .. RENAME COLUMN`; `(w).a` in a view refused the rename. A view's `(c).*` showed the
   new name as its own column, and after ADD ATTRIBUTE one column more. And the functions that take
   or give the type kept its old description until the store was opened again: after any ALTER TYPE
   a call with a value of the type found no function.

   **The rule.** Where a tree names a field, it names the type it is a field of, by its RID (`of`):
   a composite type's, or the table's whose row it is.
   - **Where**: `Field` and `ArgRef` (a parameter's field), `Func` (`SET c.f`, its name
     `\x01field_set`), and `Name` in an INSERT's `t(c.f.g)`: each name of the path its own. L2 has
     it too, so that an expression kept in memory keeps it (`ExprRef::of()`, as `fn_rid()`).
   - **Who says it**: the binder, whose record has the type of each expression
     (`Resolutions::types`). A stored query is written with that record; a stored expression gets
     it on the way in, from `with_schemas` (S8), which binds one that reads a field.
   - **A field of an unnamed row** (`(ROW(1, 2)).f1`, a subquery's row) has none: nothing renames it.
   - **A field of a FROM item's whole row is its column**: `(w).a` in a query, `(t).a` in the table's
     own CHECK, WHEN's `(NEW).a` are bound and kept as the column, by its number (PostgreSQL's
     ParseComplexProjection). `Binder::names_row` tells a row from a column or a variable of the name.
   - **A function in FROM has all its columns named in the tree** (`FROM mk(7) AS mk(f, g)`), as
     PostgreSQL prints it: what names them, the type's fields or the function, may be renamed, the
     query's columns stay.
   - **A rename writes the trees again**: `Storage::rename_field_uses(rid, from, to)` takes the
     objects whose `Depends` keys have the type (S9b), changes the name in each node that has it
     with that `of`, and reads the definitions back. Why not the attribute's number, as columns have:
     a composite's attributes are a list here, and DROP ATTRIBUTE would renumber them in every tree;
     a name with its type is as exact, and a rename is rare.
   - **The functions' signatures** in memory are given the type's new description with the tables'
     columns (`storage_impl::retype_functions`), a table's row type its columns' after any change of them.
   - **`(x).*`** stays one item, x bound once, while its fields are the type's, by their names; else
     it is read back field by field, `(c).ff AS f, (c).g AS g`, as PostgreSQL's always is. So a
     view's columns stay what they were.
   - **Dependencies**: the type is among the objects the tree names, so DROP TYPE sees them; a
     table's field is a reference to its column, so DROP COLUMN and ALTER COLUMN TYPE do.
   - **The catalog's format is 7**: trees of format 6 do not say whose field it is. An older store is
     refused, as S7, S8 and S9 did.

   **Law.** After a rename of an attribute or a column, every stored tree is the tree that the same
   definition, written with the new name, gets.

   **Not done.** A cast of a row written out, `ROW(1, 'a')::ct`, in a view fails after
   ADD ATTRIBUTE (PostgreSQL's tree has the row's NULL added).

   **Tests**: `sql l3: S10, ...` (both stores, renames of an attribute and a column, undone by a
   ROLLBACK, an open, under the laws); `tests/pgdiff/inputs/stored_fields.sql` (106 units against
   PostgreSQL 19, four printed with other parentheses); `stored_bodies.sql` has the rename.

11. **S11. A field dropped, and what reads it.** Decided and built 2026-12-27.

   **What was wrong** (against PostgreSQL 19). `ALTER TYPE ct DROP ATTRIBUTE f` did not look for what
   names the field: it failed with the words of the first definition it broke, or went through and
   left a view that could not be read. `CASCADE` was parsed and forgotten. And S10 made one thing
   worse: the columns of a function in FROM were kept by their numbers, so that after a field dropped
   and another added `SELECT h FROM mk(7)` in a view read the next one, silently.

   **The rule.** A field is a part of its type that others depend on, as a column of its table.
   - **A function's columns in FROM**: `FuncRange.cols` says what the function gives, each column the
     field's name with its type (`of`, as an INSERT's path has), `col_aliases` the query's names for
     them. A `Var` is a place in these lists. Read back, the fields the type has now, in its order,
     get the query's names; one the type has got since gets a name of its own that the query does
     not have. A rename writes `cols` again, the query's names stay.
   - **References**: the reader notes a type's field as it notes a table's column, `Ref{the type's
     RID, the field's place from 1}`, for `refs_of(.., types)`: `(x).f`, `p.f`, each of a `(x).*`,
     `SET c.f`, `INSERT t(c.f)`, a `Var` of a function in FROM, JOIN USING of such a column. A
     function's column in FROM that no `Var` names is no reference (PostgreSQL's: the same).
   - **The walk** (S9b, `lib/session/depends.cpp`): `named_by` asks of each part of an object, a
     DEFAULT, a CHECK, an index, whether it names the object, or this column or field of it. A type's
     attribute has its dependents by it, and a table's column those that read it as a field of the
     table's row.
   - **`ALTER TYPE .. DROP ATTRIBUTE`** is refused with what depends on it (2BP01, a line each), or with
     CASCADE takes those too and says so; a command after a command, as PostgreSQL's.
   - **The catalog's format is 8**: a tree of format 7 does not say whose field a function's column
     is, and would read another one silently.
   - **A table's columns changed** (ADD, DROP, ALTER TYPE): what names its row type is read again by
     them (`Storage::reread_row`); what cannot be read, a column of it gone, is the DROP's to refuse
     or to take.

   **Law.** After DROP ATTRIBUTE and DROP COLUMN each stored definition that is left binds, and gives
   what it gave.

   **Tests**: `sql l3: S11, ...` (both stores, opens, a ROLLBACK); `tests/pgdiff/inputs/stored_fields_drop.sql`
   (157 units, all as PostgreSQL 19's).

12. **S12. A column dropped, by the same walk.** Decided and built 2026-12-27.

   **What was wrong.** `ALTER TABLE .. DROP COLUMN` had four searches of its own, each for its kind:
   the table's triggers, foreign keys, bodies, the table's policies and generated columns, and last
   the views that no longer bind. What none of them looked for was left broken: a policy of another
   table whose subquery reads the column (every read of that table failed then), another table's
   CHECK, DEFAULT or trigger and an argument's DEFAULT that read it as a field of the row
   (`(tr()).c`), a view of a partition. And of several kinds only the first was told.

   **The rule.** What depends on a column is what the walk finds from it (S9b, S11), its
   partitions' columns of the name with it (PostgreSQL's recursion: they are dropped together).
   - `direct()` of a column has, beside what names it elsewhere (`named_by`): the table's own
     generated columns, policies, triggers (UPDATE OF it, NEW's or OLD's in WHEN), the DEFAULTs and
     CHECKs that read it through a function; the foreign keys that reference it; and what goes with it
     unnamed: its sequence, its keys, the table's own foreign keys of it.
   - RESTRICT refuses with all of it in one DETAIL, CASCADE drops it, told in one NOTICE, before the
     column goes.
   - The comparison of the views before and after stays, as a check of the walk.

   **Law.** After DROP COLUMN each stored definition that is left binds.

   **Tests**: `sql l3: S12, ...` (both stores, opens, a ROLLBACK, the policy that is left asked by a
   role); `tests/pgdiff/inputs/stored_column_drop.sql`. Two differences are kept: the order of
   generated columns after SET EXPRESSION, and which of a key's partitions a foreign key is said to
   depend on.

13. **S13. A column's type changed, and what reads it.** Decided and built 2026-12-27.

   **What was wrong.** `ALTER COLUMN .. TYPE` looked for views, SQL-standard bodies and its table's
   generated columns. Under a policy, its table's or another's, it went through; when the policy's
   expression had no operator for the new type (int to text), every read of the policy's table failed
   from then on. The same of a trigger's WHEN, an argument's DEFAULT, another table's CHECK and
   DEFAULT over a function's row, a trigger of a partition; and of `ALTER TYPE .. ALTER ATTRIBUTE ..
   TYPE`, which looked for nothing but the tables that hold the type.

   **The rule** (PostgreSQL's RememberAllDependentForRebuilding). What names the column, or a
   partition's of the name, or the attribute, is asked of the walk, one step and no further
   (`retyped`, `lib/session/depends.cpp`).
   - Refused, 0A000, with the object and the column named: a policy, a trigger (UPDATE OF too), a
     function or procedure, a generated column, a DEFAULT, an index, a domain, a partition key.
   - Another object's CHECK is bound again after the change, whose error is the statement's: it stays
     when it still binds.
   - Made again as before: the table's own CHECKs, DEFAULTs, indexes, keys and foreign keys.
   - A view of the table is refused when the change breaks it or changes its columns (Q-R7), not
     always as in PostgreSQL. One that names an attribute is refused always.

   **Law.** After ALTER COLUMN TYPE and ALTER ATTRIBUTE TYPE each stored definition binds.

   **Tests**: `sql l3: S13, ...` (both stores, opens); `tests/pgdiff/inputs/stored_column_type.sql`,
   whose differences are the views that stay (above) and two messages (a DEFAULT is called one, a
   domain is named).

14. **S14. A table written anew, and which rows are asked again.** Decided and built 2026-12-27.

   **What was wrong.** ALTER COLUMN TYPE, ADD COLUMN and SET EXPRESSION write a table's rows anew,
   each asking its own set of constraints, too few or too many.
   - Two TYPE actions of a statement ran one after the other, the second's USING over the first's
     rows: `ALTER a TYPE int USING b, ALTER b TYPE int USING a` lost a's values instead of
     exchanging them, and a CHECK or a key over both was asked between them.
   - A foreign key was compared by its types only: `ALTER id TYPE int USING id + 100` left the
     referencing rows without their parents, in silence. Another table's CHECK was bound again, its
     rows not asked. A partition's own CHECK was not asked either, nor one that comes with ADD
     COLUMN of a partitioned table.
   - A unique key was not asked after SET EXPRESSION, nor a partition's own one: two rows of one
     key stayed in it.
   - A CHECK that is NOT VALID was asked, so no column of such a table could change its type and
     none with a default could be added.

   **The rule.**
   - A statement's TYPE actions are one change: every USING reads the old row, the table is written
     once, a column named twice is refused (0A000).
   - What a row is made with is asked while it is written: its generated values, the domain's
     constraints and NOT NULL, of the columns that change and no others.
   - What the rows have to meet is asked once the table is written, of the valid constraints that
     read a changed column, the table's, its partitions' and other tables', one scan a table: CHECKs
     (`checks_hold`), then the foreign keys of both directions (`fkeys_hold`). With ADD COLUMN: the
     CHECKs that come with it. Unique keys of a changed column before them, a partitioned table's
     by its leaves.
   - The error names the constraint and the relation its row is in, a partition's its own name
     (23514 `... is violated by some row`, 23502 `... contains null values`).

   **Kept apart from PostgreSQL.** A CHECK that reads the table through a STABLE function sees the
   new rows. PostgreSQL's sees none of them (its snapshot is the statement's), so a violation can
   pass there; the same of a table's own CHECK that reads the table by a function, asked there
   while the rows are written.

   **Law.** After an ALTER TABLE that writes rows anew each valid CHECK, unique key and foreign key
   that reads a changed column holds.

   **Tests**: `sql l3: S14, ...` (both stores, opens); `tests/pgdiff/inputs/stored_rows_asked.sql`,
   whose differences are the CHECKs over functions (above), an index's error without its place and
   ADD COLUMN .. UNIQUE, not supported.

15. **S15. What a body names, looked up when it is made.** Decided and built 2026-12-27.

   **What was wrong.** The target of ON CONFLICT was looked at when the rows were written. A
   function whose body named a constraint, a column or an expression that is not there was made and
   failed at each call; a stored tree kept the name of a constraint that never was. And a WITH
   query that nothing reads was not bound at all: its errors passed unseen, and a view, a
   materialized view or a standard body with one could not be made (the binder's record had
   nothing of it, XX000).

   **The rule.**
   - ON CONFLICT's target is bound with the statement (`conflict_target_binds`; PostgreSQL's
     transformOnConflictClause), so by CREATE FUNCTION too: the constraint is one of the table's of
     any kind (42704), a column is the table's (42703), an expression and the predicate bind,
     DO UPDATE has a target (42601). What needs the indexes stays with the run, as in PostgreSQL: a
     constraint without one (42809), a target no unique index fits (42P10).
   - A WITH query that nothing reads is bound after the query it belongs to (`Binder::cte_unread`)
     and its plan dropped: it is not run and needs no privilege. Within a view that is read it is
     not bound again.
   - An error of a quoted body that has no place names the function (CONTEXT).

   **Not done.** PREPARE of a statement that writes binds nothing before its first EXECUTE; an
   unread WITH query of an INSERT, UPDATE, DELETE or MERGE that is no stored body is not bound.
   ON CONFLICT ON CONSTRAINT of an updatable view takes its table's constraints, which PostgreSQL
   refuses.

   **Tests**: `sql l3: S15, ...`; `tests/pgdiff/inputs/stored_bound_names.sql`.

16. **S16. A constraint and its index are one name, and its rename keeps what is its.** Decided and
   built 2026-12-27.

   **What was wrong.** A key's index is no object of its own, so ALTER INDEX .. RENAME (and ALTER
   TABLE .. RENAME, which takes an index too) did not find it (42P01). RENAME CONSTRAINT took a
   CREATE UNIQUE INDEX's name, and the index became a constraint. A constraint renamed by either
   way lost its comment, and got new OIDs: a CHECK's and a key's are kept by their names, a foreign
   key was dropped and made again.

   **The rule.**
   - The name of a key's index, where a statement renames a relation, is the key's: its table is
     found on the search path or in the schema given, its owner is the table's (42501, "must be
     owner of index"), its new name is a relation's (42P07) and a constraint's of the table (42710).
     ALTER VIEW, ALTER SEQUENCE and ALTER MATERIALIZED VIEW say what it is not (42809).
   - One function renames a key (`rename_key`), for ALTER INDEX and RENAME CONSTRAINT, in a table, a
     partitioned table and a partition, a key attached to its parent's too (RENAME CONSTRAINT
     refused it, PostgreSQL does not). The links of the partitions' keys, and the bodies whose ON
     CONFLICT names the key, follow (S9c).
   - RENAME CONSTRAINT does not see a CREATE UNIQUE INDEX (42704).
   - A renamed constraint keeps its comment and its OIDs, in the partitions that inherit it and in a
     domain too (`Storage::constraint_renamed`); a foreign key renamed, validated or altered is
     the same object (`Storage::replace_fkey`).
   - COMMENT ON takes a key's index and a NOT NULL constraint; a domain's constraint's comment is
     seen in pg_description.

   **Not done.** Storage parameters of a key's index (0A000). The comment on a dropped constraint
   stays, and the next constraint of that name has it.

   **Tests**: `sql l3: S16, ...`; `tests/pgdiff/inputs/stored_renames.sql`.

17. **S17. ADD CONSTRAINT .. USING INDEX.** Decided and built 2026-12-27.

   `ALTER TABLE t ADD [CONSTRAINT k] {UNIQUE | PRIMARY KEY} USING INDEX i` was a syntax error, so a
   key could not be added to a large table without reading it.

   **The rule** (PostgreSQL's transformIndexConstraint and ATExecAddIndexConstraint).
   - The index is one of the table's schema (42704), of this table and of no constraint (55000),
     valid, unique, of plain columns in the default order, without a predicate (42809).
   - It becomes the key and takes the constraint's name, with a NOTICE when that changes it. Its
     container, its OID and its comment stay; its catalog object goes (`Storage::index_to_key`). No
     row is read, but for a primary key's columns that may hold NULL (23502).
   - A primary key of one integer column clusters a table (T1): the table is written anew then, as by
     ADD PRIMARY KEY, and only the name, the OID and the comment are the index's.
   - CREATE TABLE refuses the form (0A000); so does a partitioned table.

   **Not done.** A NULLS NOT DISTINCT index and an index attached to a partitioned table's (0A000):
   a key of either kind does not exist here. DEFERRABLE keys.

   **Tests**: `sql l3: S17, ...`; `tests/pgdiff/inputs/stored_using_index.sql`.

18. **S18. ALTER VIEW .. RENAME COLUMN.** Decided and built 2026-12-27.

   A materialized view's column could be renamed, a view's could not (a syntax error; ALTER TABLE
   said that the view is not a table). CREATE OR REPLACE VIEW does not rename either, so a view had
   to be dropped with all that reads it.

   **The rule** (PostgreSQL's renameatt).
   - `ALTER VIEW v RENAME [COLUMN] a TO b`, and ALTER TABLE of a view with the same action. ALTER
     VIEW of a table is refused (42809), as ALTER MATERIALIZED VIEW is, where PostgreSQL takes it.
   - The view keeps the name in its column list (`View::cols`, all its columns' then); its query's
     tree does not change.
   - What reads the view names its columns by number, with the names they had in the range
     (`RelRange::cols`). The rename changes those names in every tree that depends on the view
     (`Storage::rename_field_uses`), and the texts are printed again. The reader's own columns keep
     their names: `SELECT s FROM v` is `SELECT sum AS s FROM v` then.
   - A view that names the column in JOIN .. USING did not bind after the rename and refused it
     (0A000), as for a table's column; until S19.
   - Text bodies are not followed (S15), as in PostgreSQL.

   **Found on the way.** `pg_get_viewdef` of a view of plain VALUES left out its columns' names, so
   a dump restored it with `column1`. Printed now as PostgreSQL prints it, a SELECT of the VALUES.

   **Found.**
   - A tree kept NATURAL as such, and its columns were found again at every bind. A column added to
     a table, or renamed, could change which columns a stored NATURAL JOIN compares, and the view's
     rows with it, without an error. Fixed by S19.
   - JOIN .. USING in an SQL-standard body did not bind after a rename of its column; a view was
     refused then, a body was not. Fixed by S19.
   - A privilege on one column of a view (`GRANT SELECT (a) ON v`) opened all its columns to the
     role, and was not shown. Fixed since (G7b2, [sql-pg-gaps-design.md](sql-pg-gaps-design.md)).

   **Tests**: `sql l3: S18, ...`; `tests/pgdiff/inputs/stored_view_columns.sql`.

19. **S19. The columns of USING and NATURAL.** Decided and built 2026-12-27.

   A stored join named its columns by their names, and a NATURAL one by nothing: which columns it
   compares was found at every bind. ADD COLUMN and RENAME COLUMN of a table changed a view's rows
   without an error, or were refused, or broke a body at its call (S18, found).

   **The tree.** `JoinRange::merged`: for each column that USING or NATURAL makes, its name and the
   two columns it is made of, each a `Var` of its side (a table's by attnum). NATURAL is not kept:
   it is the USING of the columns found when the query was made. With none in common an inner join
   is a CROSS JOIN and an outer one is ON true.

   **The reader.** A column of a join keeps in the query the name USING gives it. Where the
   relation has it under another name now, the range gets column aliases, all its columns' names in
   order: `p JOIN q q(k, v) USING (k)` after `q.k` is renamed to `kk` (PostgreSQL's
   set_relation_column_names). Any other column of a range under the join that has a USING name now
   gets one apart, `k_1`, as does a column that has one of the query's own aliases for the range now
   (`p AS a (k, y)` after ADD COLUMN y). What binds, prints and is dumped is that query, so views,
   materialized views, policies and SQL-standard bodies follow alike.

   A full join's column has no range to qualify it, and a column added elsewhere could take its bare
   name. Where a query reads one, no other range from that query up to the join's may have a column
   of the name: such a column gets one apart too.

   A range that gets column aliases gets an alias as well, its relation's name, or `q_1` where
   another range of the query has that name. SQL-standard bodies run from their printed text, so the
   text must bind to the same columns.

   **Laws.**
   - ADD COLUMN and RENAME COLUMN of a relation change no row of a query that is stored, and are
     not refused for its joins.
   - A query made with NATURAL has the tree of the same query made with USING.

   **On the way**, needed by the aliases the reader gives:
   - The whole row of a relation with column aliases has the relation's own row type:
     `row_to_json(a)` of `q AS a (x, y)` has q's names, and a function of q takes `a`.
     `(a).*` is `a.*`.
   - A USING column that a side has twice is refused (42702), and one named twice (42701); the first
     was taken before.

   **The catalog's format is 9**: a build of format 8 does not see `merged` and would read the join
   as one of no condition, silently; a tree of format 8 does not say which columns it compares. An
   older store is refused, as S7 to S11 did.

   **Not done.** The target of an UPDATE, a DELETE or a MERGE in a body can have no column aliases.
   Where it gets a column of the name of a full join's column that the statement reads by itself, the
   body fails at its call (42702).

   **Tests**: `sql l3: S19, ...` (random ADD, DROP and RENAME COLUMN, the laws after each);
   `tests/pgdiff/inputs/stored_joins.sql`, `stored_joins_read.sql`.

20. **S20. What FOR UPDATE and FOR SHARE lock.** Decided and built 2026-12-28.

   A query kept of its locking clauses that it had one. `FOR SHARE OF a NOWAIT` was printed as
   `FOR UPDATE OF a, b`, and dumped so. The binder took every table of the query for locked: UPDATE
   was asked of the role for all of them, and the UPDATE policies of all of them hid rows without an
   error. A name after OF that is no range of the query was taken, and a subquery's tables were not
   locked at all.

   **The tree.** `Query::locks`: a `RowLock` for each range that is locked: its number, the strength
   (KEY SHARE, SHARE, NO KEY UPDATE, UPDATE) and the wait (SKIP LOCKED, NOWAIT). Two clauses of one
   range are one lock, the stronger of each (PostgreSQL's applyLockingClause). A set operation's lock
   has no range: it is of both sides.

   **The binder.** A clause with no OF locks the tables, views and subqueries of its level; functions
   and WITH queries are passed over. A locked view or subquery locks what it reads in the same way. The
   right to UPDATE, the UPDATE policies and the transaction's writer
   ([msqld-concurrency-design.md](msqld-concurrency-design.md), CC4) follow the ranges that are locked.
   After OF, a name of no range is refused (42P01), and so is a function or a WITH query (0A000).

   **Wider than PostgreSQL**, as the lock here is the writer and not a row's: DISTINCT, GROUP BY,
   aggregates, window functions, set operations and the nullable side of an outer join may be
   locked. After OF a relation may be named with its schema where FROM names it so
   (`FROM p.a, s.a FOR UPDATE OF s.a`): a body's printed text tells the two apart by it.

   **The catalog's format stays 9.** A tree made before has the mark `locking` and no `locks`: it is
   read as FOR UPDATE of every range, what it was bound as. The mark is still written, so the build
   before reads a new tree in that same way.

   **Laws.** A stored query's text has the clauses it was made with, by range. A role needs UPDATE of
   the ranges that are locked, and of no others.

   **Tests**: `sql l3: S20, ...` (random queries, clauses and rights); `tests/pgdiff/inputs/row_locks.sql`,
   `row_locks_names.sql`.

## 5. Costs

| Probe (S2) | Before | After | Change |
|---|---|---|---|
| upsert-expr-insert | 8,799,999,218 | 8,799,356,284 | −0.007 % (spread 0.04 %) |
| plain-insert (control) | 378,441,363 | 378,440,506 | 0 |

`upsert-expr-insert` (`sql_bench`): 100k rows by `ON CONFLICT ((lower(s))) WHERE id > 0`
against a unique index of that expression and predicate; the median of 5 runs on
`build/release`. The inference is a statement's, not a row's, and its trees cost nothing
seen.

| Probe (S8) | Before | After | Change |
|---|---|---|---|
| upsert-expr-insert | 1,173,565,421 | 1,173,456,775 | −0.009 % (spread 0.03 %) |
| insert (control) | 200,978,107 | 200,805,136 | −0.09 % (spread 0.17 %) |
| prepare-ddl | 646,249,408 | 646,165,899 | −0.013 % |

(20k rows, the median of 3 runs, `scripts/perf-probe.sh`.) The schemas are given to a
statement's ON CONFLICT once, and to a definition where it is stored.

| Probe (S9a, S9b; 100k rows, 3 runs) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,234,145 | 646,298,531 | +0.01 % |
| prepare-insert | 36,550,125 | 36,522,820 | −0.07 % |
| prepare-view | 266,885,849 | 264,086,542 | −1.0 % |
| upsert-expr-insert | 6,409,279,421 | 6,412,018,776 | +0.04 % |
| insert (control) | 1,057,247,031 | 1,057,524,486 | +0.03 % (spread 0.09 %) |

| Probe (S10; 100k rows, 3 runs) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,852,866 | 646,690,659 | −0.03 % |
| prepare-insert | 36,486,078 | 36,544,132 | +0.16 % |
| prepare-view | 264,483,337 | 265,210,982 | +0.28 % (spread 0.04 %) |
| upsert-expr-insert | 6,411,409,681 | 6,409,676,580 | −0.03 % |
| insert (control) | 1,057,183,590 | 1,057,793,344 | +0.06 % (spread 0.07 %) |

| Probe (S11; 100k rows, 3 runs) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,703,258 | 646,634,794 | −0.01 % |
| prepare-insert | 36,544,131 | 36,534,774 | −0.03 % |
| prepare-view | 265,288,905 | 265,082,691 | −0.08 % (spread 0.04 %) |
| upsert-expr-insert | 6,409,745,466 | 6,410,271,643 | +0.01 % |
| insert (control) | 1,057,095,645 | 1,056,813,227 | −0.03 % (spread 0.12 %) |

| Probe (S12; 100k rows, 3 runs) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,619,834 | 646,616,670 | −0.00 % |
| prepare-insert | 36,535,630 | 36,533,011 | −0.01 % |
| prepare-view | 265,115,412 | 265,083,633 | −0.01 % |
| upsert-expr-insert | 6,412,407,334 | 6,410,366,706 | −0.03 % |
| insert (control) | 1,056,978,234 | 1,056,853,031 | −0.01 % (spread 0.05 %) |

| Probe (S13; 100k rows, 3 runs) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,613,091 | 646,613,268 | +0.00 % |
| prepare-insert | 36,532,509 | 36,532,816 | +0.00 % |
| prepare-view | 265,081,357 | 265,118,454 | +0.01 % |
| upsert-expr-insert | 6,411,595,963 | 6,410,303,707 | −0.02 % |
| insert (control) | 1,056,868,911 | 1,057,113,397 | +0.02 % |

| Probe (S14 to S18 together; 100k rows, 3 runs, `insert` 5) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,611,163 | 646,613,744 | +0.00 % |
| prepare-insert | 36,532,733 | 36,541,098 | +0.02 % |
| prepare-view | 265,152,177 | 264,643,287 | −0.19 % (spread 0.06 %) |
| upsert-expr-insert | 6,410,315,235 | 6,409,683,722 | −0.01 % |
| insert (control) | 1,056,977,615 | 1,057,435,176 | +0.04 % (spread 0.10 %) |

| Probe (S19 and G7b2 together; 100k rows, 3 runs, `insert` 5) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,612,107 | 646,565,411 | −0.01 % |
| prepare-insert | 36,540,517 | 36,540,686 | +0.00 % |
| prepare-view | 264,717,807 | 265,522,495 | +0.30 % (spread 0.07 %) |
| upsert-expr-insert | 6,409,894,438 | 6,409,808,687 | −0.00 % |
| insert (control) | 1,057,295,589 | 1,057,205,060 | −0.01 % (spread 0.15 %) |

| Probe (S20 and G7b2's GROUP BY together; 100k rows, 3 runs) | Before | After | Change |
|---|---|---|---|
| prepare-ddl | 646,572,473 | 646,707,912 | +0.02 % |
| prepare-insert | 36,543,214 | 36,608,884 | +0.18 % |
| prepare-view | 265,483,031 | 265,605,249 | +0.05 % (spread 0.05 %) |
| upsert-expr-insert | 6,409,229,599 | 6,410,427,655 | +0.02 % |
| group | 189,271,488 | 189,277,029 | +0.00 % |
| insert (control) | 1,057,173,606 | 1,056,987,453 | −0.02 % (spread 0.04 %) |

The last three were measured before the grammar's last change, which is of the parse alone. The
clauses' parts of a query are null in its parse where it has none: as three empty lists they cost
`prepare-insert` 2.0 %.

The binder does what it does today: a stored expression is bound per statement from an AST.
What changes cost is the load (no replay: faster), the comparisons (tree equality in place of
two deparses: cheaper), and the AST a load makes from a tree. S2 states instruction counts on
`sql_bench`'s `part-fk-insert`, `plain-insert` and an ON CONFLICT probe; S4 states the time of
a store's open on the regression corpus's largest catalog.
