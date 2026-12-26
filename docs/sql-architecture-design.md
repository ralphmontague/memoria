# Memoria SQL: modules, and Writ as the basis of the internal structures

Status: draft, 2026-12-21. Extends docs/sql-engine-design.md (sections 2, 5, 6.7, 8). M4 built
2026-12-24 (docs/sql-binder-writ-design.md: `ast::` is left only as the writer's input,
`lib/ir/ast.hpp`, as its B2c4e decided); the other stages' state is in their documents.

The SQL engine has the functionality it set out to have (PostgreSQL's SQL, msqld, extensions,
branches, the cluster). It is now one library of 109k lines, built as one engine. Several engines
are coming over the same front end and catalog:

- a **columnar** engine;
- a **SQL federator** in two modes, columnar and row;
- a **streaming** mode on DBSP;
- **Datalog** over the same core, batch and incremental.

This document fixes two things that these engines need first:

1. **Modules** with one-way dependencies, so that an engine is added beside the row engine
   rather than inside it.
2. **Writ as the data of the boundaries** between the modules: every tree and IR that one
   module hands to another is a Writ document with a declared shape. This is the same choice
   Logos made, and for the same reason: interoperability with metaprograms. Uniformity is what
   structures the code. A subsystem that reads and writes Writ can later be an engine extension
   in WASM, or move to Logos, without a change of the data it takes. That is kept possible here,
   not built (A6).

Queries are stored in the catalog parsed, as Writ TOM trees with names resolved to the objects
they mean (decision A2), not as SQL text parsed again at load.

## 1. What exists

Numbers as of `dev` at `7a08f2c03`.

| Part | Lines | Notes |
|---|---|---|
| `dsl-engine/sql/lib` | 109,102 | 98 files; 34 of them include `engine.hpp` (3,716 lines) |
| `database.cpp` | 25,436 | DDL and DML executed over `ast::Stmt`; 259 `case SK::`; grouped by stage (G7, P1b, F5, ...), not by subsystem |
| `binder.cpp` | 12,289 | names, types, and the planning: join order, access patterns, index reads (sql-engine-design.md 6.2) |
| `storage.cpp` | 11,840 | the catalog's objects and their storage |
| `sql_lower.cpp` | 4,444 | the parser's Writ tree → `ast::` |
| `ast.hpp` | 861 | `Expr` (24 kinds) and `Stmt` (≈75 kinds, ≈150 fields) on `shared_ptr` |
| `dsl-engine/ee` | 2,192 | the Datalog IR (`ee::Program`) |

What this means:

- **The parser already emits Writ.** `sql.peg` is generated in peg_gen's AST mode (6.7): a Writ
  document of TOM nodes, 238 node codes and 52 field keys. `sql_lower` converts it into the C++
  AST and the Writ tree is discarded. Every parse builds two trees.
- **The layers of sql-engine-design.md section 2 are not what runs.** That section puts a core IR
  (Datalog over Z-sets) between the binder and the planner. In fact SQL goes from `ast::`
  straight to the `Plan` tree inside the binder; Datalog text goes `DatalogState` → `ee::Program`
  → the same `Plan`. The meeting point is the physical `Plan`, and planning is inside the binder.
  A second engine has no IR to start from.
- **The catalog keeps SQL text.** Tables keep their `CREATE TABLE` text and every later `ALTER`,
  replayed at load. Views, policies, triggers and function bodies are parsed again, at load or
  on use; there are 50 call sites of `parse_sql` in `lib`.
- **Trees are compared and edited as text.**
  - View renames and `*` expansion splice names into the text by position (`rewrite_view_refs`,
    `view_text_rewritten`).
  - Partial-index implication, ON CONFLICT inference, `same_index_def` and partition keys compare
    deparsed text.
  - `BExpr::key` is a string concatenated from the children's keys, quadratic in depth.
- **The AST is part of other modules' interfaces**: msqld and msql use `sql::ast::SK` and
  `StmtP`.
- **Copying and walking are written again in each place.** About 49 free functions walk `ast::`
  in six files; `clone_expr` copies some fields and shares the rest.

## 2. Decisions

### A1. Writ is the data at every module boundary

- A tree or an IR that crosses a module boundary is a Writ document: the parse, the normalised and
  resolved trees, the core IR, the physical plans, the catalog's objects. A boundary is a function
  from Writ to Writ (plus the catalog and the session it reads).
- Inside a module, C++ is free: an engine's hash tables, a binder's scopes, a JIT's buffers.
  An engine may also turn a plan into its own C++ structures before running it, as long as the
  plan it receives and the plan EXPLAIN shows are Writ.
- Runtime data is already Writ: row batches (sql-engine-design.md 5.3), rows, index keys, jsonb.
  Columnar batches are frames (ctr-api-design.md 11); their description (schema, types) is Writ.

### A2. The catalog stores resolved trees

- Every stored definition is a Writ tree in the catalog's object document. This covers:
  - views and materialized views;
  - DEFAULT, CHECK, generated columns;
  - partition keys and bounds;
  - index expressions and predicates;
  - RLS policies, trigger WHEN;
  - SQL function bodies; for PL/pgSQL, the SQL statements inside it.
- **Names are resolved.** A reference to a relation, column, function, operator or type is stored
  as the object's identifier, the way PostgreSQL stores a view:
  - `REL_REF{rid}`;
  - `COL_REF{rid, attnum}`;
  - `FN_REF{oid}`, `OP_REF{oid}`;
  - `TYPE_REF{oid, typmod}`.

  A rename changes nothing stored, and `rewrite_view_refs` and `view_text_rewritten` go away.
  Foreign keys already refer to objects by RID and attnum (sql-foreign-keys-design.md FK1).
- **The text is made from the tree.** `pg_get_viewdef`, `pg_get_expr`, `\d+` and pg_dump deparse
  the stored tree, as PostgreSQL's ruleutils does.
- **The source is kept for diagnostics, with a map from nodes to it.** A stored definition keeps
  the text it was made from, and a source map: for each node, its span (offset and length) in
  that text. The map is a separate part of the object's document, beside the tree, and is never
  read for meaning. This keeps the tree's equality structural (A4) and lets a tool go from an
  error to its place:
  - **A location is (source, offset, length).** The source is a statement's text, or a catalog
    object's source (its RID and the definition's part: a view's query, a column's DEFAULT, a
    CHECK, a function body, a policy).
  - **A node is named in the map by its ordinal in a pre-order walk** of the stored tree. A stored
    tree is immutable, so the ordinal is stable. A migration of the format rebuilds the map with
    the tree.
  - **The errors of a stored definition point into its source**, not into the statement that ran
    it. On the wire this is PostgreSQL's ErrorResponse: `P` (position) for the statement's own
    text; `p` (internal position) and `q` (internal query) for a definition's source. These are
    the fields PostgreSQL sends for an error inside a function body or a view, and psql and the
    drivers already show them. msql and datascope show the source object too.
  - **After an ALTER or a rename the source is regenerated.** The deparsed text replaces it, with
    a new map, so a location never points into text that no longer says what the tree says.
  - pg_dump and `pg_get_*` deparse the tree, not the source. The source is for errors and for
    tools.
- **Equality is Writ's.** Stored trees have no positions (A4), so `writ_equal` and `writ_hash` are
  the equality and hash of definitions. They replace the deparsed-text comparisons of section 1.
- A table is stored as its definition, not as a replay of its DDL history.

### A3. One IR per layer, each with a declared shape

| Layer | IR | Made by | Read by |
|---|---|---|---|
| L1 surface | the parse (SQL, Datalog, jsonpath) | parsers | the normaliser |
| L2 normalised | names spelled, parameters numbered, special forms rewritten | the normaliser (today's `sql_lower`, now Writ → Writ) | the binder, the deparser |
| L3 resolved | L2 with object references and types | the binder | the catalog (stored), the lowering to L4 |
| L4 core | logical algebra over Z-sets: an operator DAG with `LetRec`, its n-ary join a conjunctive block (A7) | lowering from L3; the Datalog front end | the optimiser, the DBSP rewrite, every engine |
| L5 physical | an engine's plan | the engine's planner | the engine, EXPLAIN |

- **L4 is the meeting point** of the front ends (SQL, Datalog) and the engines (row, columnar,
  federator, DBSP). This restores sql-engine-design.md section 2: planning leaves the binder.
- **DBSP is a rewrite of L4** (sql-engine-design.md 8: `Q^Δ = D ∘ Q ∘ I` operator by operator),
  so it is shared by every engine that runs L4. Incremental Datalog is the same rewrite over a
  program from the Datalog front end.
- **The federator's planner** splits an L4 program between sources: it pushes down the parts a
  source can run and keeps the rest. The pushed part goes to the source as L4, or as SQL text
  deparsed from it for a foreign database.

### A4. Conventions of the Writ trees

- **Codes are explicit and stable.** `%nodes` and `%fields` already give every code a number.
  A number is never reused with another meaning. Each stored IR has a format version in the
  catalog, and a change of meaning is a migration.
- **Typed nodes, not the shared 52-key space.** `sql.peg` has used all 52 keys; `FETCH ... WITH
  TIES` had to become a node code. Logos had a bug from slots shared between fields (`NAME_VAR`
  read as `WHERE`). The trees use typed schemas instead (Logos ADR 0011):
  - **Keys are per schema.** Each node type has its own fields and keys, up to 52 (a
    `TinyObjectMap`'s bitmap). `CREATE TABLE` and `SELECT` no longer share one key space; Logos's
    `el.peg` reuses keys 0, 1, 2 in every node.
- **The authority is a Logos `pub schema` item per node type.** Memoria's IR schemas (L1 to L4,
  the source map, locations, errors) are Logos `pub schema` items, kept in Memoria's tree:
  - **The grammars mirror them.** `sql.peg`, `datalog.peg` and `jsonpath.peg` move to `%schema`
    mode. Their `%schema` blocks mirror the items one for one (code, cap, key per field), checked
    by peg_gen_cpp's `--check-schema` as a ctest (as Logos's `peg_schema_mirror_*`).
  - **The C++ API is generated by `logos-idl --cxx`** (Logos ADR 0064 I4, `src/compiler/idl_cxx.cpp`):
    per schema, a view class over the tiny map with `make(doc)`, a checked `view(obj)`, a getter
    and a setter per field, and defaults. Memoria writes no second generator.
  - **Exhaustive dispatch over the typed wrappers.** A consumer does not switch on raw codes. It
    dispatches over the generated wrappers: a generated `visit` over an IR's node types, which
    fails to compile when a node type has no case, or a `switch` over a generated `enum class`
    of the codes with `-Wswitch-enum`. If `logos-idl --cxx` does not generate this, it is added
    there (a request to Logos, M0).
  - A WASM module or a Logos program reads the same items, which A6 needs.
- **Positions are not inside stored trees, but they are not lost.**
  - L1 and L2 carry `SRC_SPAN` in their nodes.
  - Before a tree is stored or compared, the spans move out of the nodes into the source map of
    A2. `writ_equal` and `writ_hash` then see only meaning.
  - When a stored tree is loaded into a statement, the map goes with it.
- **Every node after L2 knows where it came from.** A node made by a pass (the binder, the
  lowering to L4, an engine's planner, the DBSP rewrite) carries an `ORIGIN`: the location (A2)
  of the node it was made from, as Logos's HIR lowering does.
  - An error raised in L4, in L5 or at run time reports that location. A division by zero in a
    view's expression points at the expression in the view's source.
  - EXPLAIN can show the location of each operator.
  - A location is a small Writ value, `{source, offset, length}`. A node shares it with the node
    it came from rather than copying it.
- **Ownership:**
  - a statement's trees live in the statement's arena;
  - the catalog's trees live in immutable documents of a catalog version, shared across threads
    as today's `shared_ptr` versions are (msqld-parallelism-design.md P2).
- **A node's capacity is its schema's field count**, fixed when the node is made. Fields the
  grammar does not write stay free for a later pass (as Logos's `SBin cap(5)`). A field not in the
  schema cannot be added.
- **Rewrites copy and share; annotations fill in place.**
  - A pass that changes a node's shape builds the new node in its own document and shares every
    untouched subtree, as Logos's HIR lowering does. L3's resolved references (`REL_REF`,
    `COL_REF`, ...) are new nodes of their own schemas.
  - A pass may fill a declared, still empty field of a node in place, such as a type, an `ORIGIN`
    or a resolved reference beside a name. It may do so only while the tree is private to the
    statement.
  - A tree that another holder can see is never changed: the catalog's trees, or a tree handed
    across a boundary.
- **References between documents are IDs.** A Ref never points into another document. A link to
  an object in another document is an `ExternalRef` (Logos `include/logos/writ/external_ref.hpp`).
  - It is an inline Pod of `AnyVal` with type code 110, so it costs no allocation.
  - Its 56 bits are a document ID (24 bits, `arena_id`) and an object ID (32 bits, `obj_id`).
    That allows 16M documents in one map's space. An object ID names an entry in the document's
    directory of objects that can be referenced from outside, not every object, so a document has
    up to 4G objects others can refer to and any number of its own.
  - It carries only those two IDs, never a pointer.
  - **The receiving side resolves the ID through its own `map<ID, Object>`.** The map holds the
    objects, so it is a root for the garbage collector: an object stays alive while the map holds
    its ID, and compacting or collecting a document never invalidates a resolution. Copying and
    compactifying keep an `ExternalRef` as it is.
  - **Each place that receives references has its map:**
    - a statement maps to its parse and its passes' documents;
    - a catalog version maps to the objects' trees;
    - a WASM host maps to the documents it has handed out.

    L3's `REL_REF{rid}` and `COL_REF{rid, attnum}` are the same idea with the catalog as the map.
  - **The two kinds of ID live in different places:**
    - **Document IDs** are given out by a map for its own lifetime, so an `ExternalRef` is valid
      only within the map that resolves it: a statement, a catalog version, a WASM host.
    - **Stored trees use the catalog's own IDs** (RID, attnum, OID), which survive a restart.
      They never use an `ExternalRef`. A stored tree that is loaded gets its documents
      registered in the catalog version's map.
  - **Copy-and-share across documents goes through the map.** A pass's new node refers to an
    untouched subtree of the parse by its ID.
  - **Every document is closed by construction.** It holds its own nodes and IDs only, so it
    can be stored, compactified or handed across a boundary as it is.

### A5. Modules and their dependencies

Each module is a CMake library. A module depends only on the modules below it in this table.

| # | Module | Contents | Today |
|---|---|---|---|
| 1 | `sql-ir` | the IRs' schemas, the generated enums, views and builders; strip, equality, hash; the deparser framework | `tom_read.hpp`, `ast.hpp` |
| 2 | `sql-types` | values, SQL types as Writ datatypes, the function and operator registry, built-in functions (numeric, datetime, json/jsonb/jsonpath, regex, arrays, ranges, text search) | `value`, `numeric`, `datetime`, `json*`, `array`, `range`, `pg_*`, `functions`, ... |
| 3 | `sql-front` | the SQL, Datalog and jsonpath parsers; the normaliser (L1 → L2); the deparser of L2 and L3 | `sql_lower`, `plpgsql` (parser), `datalog` |
| 4 | `sql-catalog` | the object model; storage of objects with their L3 trees; versions; resolution of a name to an object | `storage` (objects part), `catalog_relations` |
| 5 | `sql-analyze` | the binder: L2 → L3 with PostgreSQL's semantics (types, operators, implicit casts); decorrelation; L3 → L4 | `binder` (without its planning) |
| 6 | `sql-core` | L4, its laws, the logical optimiser (rewrites, join order on access patterns and estimates), the DBSP rewrite | new; `ee` (Datalog IR) joins it |
| 7 | engines | `engine-row` (`exec`, `eval`, `jit`, batches, spills), `engine-datalog` (semi-naive and incremental runtime), and later `engine-columnar` and `engine-federated`; each one is L4 → its L5 → execution | `exec`, `eval`, `jit`, `rows`, `datalog_engine`, `dl_eval` |
| 8 | `sql-storage` | the default table model: heap, indexes, GIN, partitions, sequences, TOAST; the adapters of section 3.5 | `storage` (data part), `tables/`, `gin`, `partition` |
| 8a | `sql-views` | the incremental views: the circuit under the writer ([sql-datalog-views-design.md](sql-datalog-views-design.md), 12); `sql-storage` knows its interface | `lib/views` |
| 9 | `sql-session` | statements, by family: DDL (tables, types, functions, roles and ACLs, policies, triggers), DML, transactions and locks, cursors, settings; PL/pgSQL execution | `database`, `plpgsql_exec`, `settings` |
| 10 | servers | `pgwire`, `msqld`, `msql`, `capi`, bindings | as today |

- **The servers see only the session API**: a statement's kind, its parameters and its rows, not
  `ast::`. msqld's question "can this run on a reader thread" becomes a property the session
  reports for a prepared statement. That also removes msqld's second parse of every statement.
- **`database.cpp` is split by statement family**, behind one handler interface per family. The
  `case SK::` dispatch becomes a table of handlers keyed by the node code.
- **The engines do not depend on each other** or on `sql-session`. An engine depends on
  `sql-core`, `sql-types` and the adapters' interface, and nothing else.

**Until M5, `sql-exec` sits below `sql-analyze`** (decided 2026-12-21). The binder still
plans: it makes the row engine's `Plan`, and it folds constants with `eval`. `eval` and `exec`
call each other, because a subquery is a plan that an expression runs. So until L4 exists, the
row engine's expressions and plans form one module below the binder:

`sql-ir` < `sql-types` < `sql-front` < `sql-catalog` < `sql-exec` < `sql-analyze` <
`engine-datalog` < `sql-storage` < `sql-session` < servers

In M5 the binder makes L4, `sql-core` comes between `sql-analyze` and the engines, and
`sql-exec` becomes `engine-row` above it. Folding constants then needs an evaluator that does
not depend on an engine.

**The catalog apart from the store** (decided 2026-12-21,
[sql-catalog-split-design.md](sql-catalog-split-design.md)). `Storage` is both a session's
catalog and the store. It is split into three:
- `SessionCatalog` in `sql-catalog`: the catalog's version, the draft and the session's reading
  context, with every read;
- `StoreAccess` in `sql-catalog`: an abstract interface of rows, sequences, branches and spills,
  which is the adapters' interface;
- `Storage` in `sql-storage`, which implements `StoreAccess` and writes the catalog.

The engines and the binder see only the first two.

**The graph is checked by a script**, a ctest (`sql.modules`). It does two checks:
- **Includes**: an `#include` from one module's file to another module's header must follow
  an edge of the graph.
- **Symbols**: a module's objects may leave undefined only symbols that the module itself or
  the modules below it define. A declaration in a low header whose definition lives in a
  higher module fails here, which the includes alone do not show.

The public headers (`include/memoria/sql`) stay where they are, each assigned to a module, so
the users' include paths do not change.

### A6. Room for WASM and Logos, not built now

Nothing in this document builds a WASM host or moves a module to Logos. What it does is keep that
possible: the first users will be **engine extensions in WASM**. A WASM module reads and writes
Writ, so it is enough that the modules talk to each other in Writ (A1) and that nothing at a
boundary depends on being in one C++ process. The rules below are what that takes. They apply
from M0 on and are cheap if kept from the start.

- **An extension point's interface is Writ in, Writ out.** No C++ type crosses it: no
  `shared_ptr`, `std::string`, callback or engine object. The points are:
  - functions and aggregates in the registry;
  - table adapters;
  - rewrites over L4;
  - and later operators of an engine.

  A native implementation and a WASM one get the same documents and return the same documents.
- **A document at a boundary is already closed** (A4: links to other documents are IDs). It is
  compactified into one relocatable image: it crosses WASM's linear memory as bytes and loads
  with `over_bytes`, without a copy.
- **IDs are resolved by the side that owns the map.** An extension that meets an `ExternalRef`
  either receives the referenced documents with the call, or asks the host to resolve the ID.
  The host's map keeps the objects alive for as long as the extension may ask.
- **The shapes are declared** as Logos `pub schema` items (A4), so a WASM module has a schema to
  read against, and a Logos implementation reads the same items.
- **Granularity.** An extension is called per statement or per batch, never per row through the
  boundary. Batches are already Writ (sql-engine-design.md 5.3). What runs per row stays native
  or JIT.
- **Errors and locations cross as Writ too.** An error from an extension is a Writ value with
  its SQLSTATE, message and location (A2, A4), not a C++ exception or a `memoria::Error`
  object.

What is left for when it is built: the WASM runtime and its sandbox (memory and time limits),
the ABI that calls an extension and hands it its arena, the registration of extensions in the
catalog (`CREATE EXTENSION` with a module), and the Logos-side candidates (rewrites over L4; the
DBSP rewrite, which Logos's Deem has as ADR 0033).

### A7. Principles shared with Deem, structures not

The C++ SQL and Datalog engine goes into production as it is built here. Later Memoria is
rewritten in Logos as a convergent DBMS (SQL, Datalog, JIT), and this code is ported to it. That
DBMS is not Deem. Deem is Logos's Datalog: a component of the language, sized for small tasks
and for algorithms implemented in hardware (HLS). It runs over Memoria among other things.
The two share abstractions and principles. Their implementations differ, because their scales
differ. So:

- **The port C++ → Logos-Memoria is syntactic.** This is the requirement on the code written
  here. Writ covers the data and the IRs (A1, A4). The rest is a style of C++ that maps to Logos:
  - IR nodes are Writ schemas read by exhaustive dispatch, not class hierarchies;
  - errors are `Expected`, never exceptions;
  - ownership is explicit;
  - template metaprogramming stays in the containers, out of the engine's logic.

  The full list is the rules of the C++ code at the end of this decision.
- **Deem is aligned by principle, not node for node.** No IR here has to mirror Deem's Core or
  DPlan.

**Shared principles** (Logos ADR 0031, ADR 0033):

1. **Z-sets are the semantics.** Deem's sets and SQL's bags are one model, normalised
   differently. Aggregates and incrementality are defined over it.
2. **Layers, each checked.** Surface, then a checked logical core, then an operator plan, then
   an executor. A verifier runs between passes; a violation is an internal compiler error,
   not a user error.
3. **Strategies are translators of a plan, not separate engines.** One-shot, semi-naive and
   incremental evaluation rewrite one program.
4. **Incrementality is DBSP.**
   - `Q^Δ = D ∘ Q ∘ I`.
   - Recursion runs in nested time.
   - No DRed and no counting-based maintenance.
   - A Memoria snapshot is `z⁻¹`: deltas come from a snapshot diff (ADR 0033 D6).
5. **The envelope** is a result's mode (all, first, find, order, limit), a concept apart from
   the algebra.
6. **Every node carries its source location** (A2, A4).
7. **The data layer is one:** Writ values, containers and snapshots, ported 1:1.
8. **Extensions take Writ in and give Writ out** (A6).

**Free to differ by scale:**

| | Deem | Memoria DBMS |
|---|---|---|
| catalog | static, at compile time | dynamic: stored trees, ALTER |
| optimiser | join order by rules | cost-based, statistics, adaptive |
| execution | emitted code, HLS | JIT, vectors, columns, distributed (the federator) |
| memory | small tasks | spills, work_mem, parallelism |
| types and expressions | Logos's, EL | PostgreSQL's: NULL and three-valued logic, collations, casts |
| node set | minimal | windows, LATERAL, FULL JOIN, top-N inside a query, volatile functions |

**L4's form (Q4 closed).** L4 is a **logical algebra over Z-sets**: an operator DAG with
`LetRec` for recursion, the shape that Materialize's MIR has proven for SQL with incremental
maintenance. Its **n-ary join is a conjunctive block**: atoms, conditions and a projection, the
shape of one Datalog rule. This node is the bridge to Deem:
- Datalog programs lower into L4 rule by rule.
- Semi-naive evaluation and Deem's strategies apply to the blocks without translation.

**DBSP is a rewrite L4 → L4** that runs before L5. An incremental plan therefore goes through
the optimiser like any other. **L5** is the physical plan: join order, indexes, columns or rows,
exchanges.

**Kept aligned by tests, not by review:**
- **A shared law suite:**
  - `batch(D ⊕ Δ) = incremental(batch(D), Δ)`;
  - `+Δ` then `−Δ` restores the state;
  - Soufflé as Datalog's oracle.
- **A shared corpus of Datalog programs.** On their common subset, Deem and Memoria give one
  result. That catches a drift of semantics early and cheaply.
- **A finding in one implementation is checked in the other.** This covers an incremental
  operator's algorithm, a rewrite rule and a semantic bug. A short shared document holds the
  principles; where it lives is agreed with Logos.

**Consequence for today's code.** Memoria's incremental Datalog (sql-engine-design.md 8.2, I3:
derivation counts, semi-naive continuation, re-evaluation of a stratum) contradicts principle 4.
It is moved to the DBSP rewrite in M6, not developed further.

**Rules of the C++ code.** These apply to new and rewritten code of the engine's logic from M4
on. Code outside the engine's logic is exempt: containers, codecs, the store.
- **Basis.** The list comes from Logos (2026-12-21). Logos is Rust 1.100 plus the divergences
  in Logos `docs/DIVERGENCES.md` (rows A1–A20). What ports to Rust ports to Logos, except
  where that file says otherwise.
- **Still open.** Logos ADR 0035 (effects, proposed) may make globals and I/O part of a
  function's inferred effects.

| C++ | Logos | Rule |
|---|---|---|
| classes, inheritance, `virtual` | traits, `dyn Trait`; `enum` + `match` | an interface is a pure abstract class without data. A hierarchy with data is a sum type or a Writ schema. No virtual inheritance, `protected` or `friend` |
| `shared_ptr`, back pointers, aliasing | `Rc`/`Arc` + `Weak`; the borrow checker | an object graph is a document with ids (Writ ids, `ExternalRef`). A parent is an id. One owner (`unique_ptr` → `Box`). No pointer into a vector across a `push_back` |
| globals, singletons | `static mut` only in `unsafe` | an explicit `Ctx&` |
| RAII | `Drop`; a panic is an abort, and `Drop` does not run (A7) | a destructor releases only in-process resources. Files, locks and shm are released explicitly; recovery after a crash belongs to a supervisor |
| copy and move | destructive move; explicit `Clone`; structural `Copy` (A16) | no use after `std::move`; no non-trivial copy constructors, an explicit `clone()` |
| exceptions | `Result` + `?`; an ignored `Result` is a compile error (A19) | `[[nodiscard]] Expected<T>`, `E` a typed enum or struct, an early-return macro; no `try`/`catch` in the logic |
| templates, concepts | generics with trait bounds; specialization (A14, A20), variadics (A6), `const N` | template parameters are types and integers only, their requirements a named concept; no SFINAE, template template parameters or expression templates |
| `constexpr`, reflection, macros | an ordinary fn under `metacall` (A1, A2); `metaprog` + `quote_*!` (A3) | tables computed by plain functions; no X-macros or logic in `#define` |
| overloading, default arguments, implicit conversions | none; implicit only value-preserving integer widening (A18) | distinct function names; `explicit` on every constructor; no `operator T()`; explicit casts, narrowing ones above all; no mixed signed and unsigned arithmetic; operators only for arithmetic types |
| lambdas | closures, captures checked | capture by reference only for an immediate call (algorithms, visitors); a stored lambda captures by value; `std::function` → `Box<dyn Fn>` |
| coroutines | none; green fibers, any call may suspend (A4) | straight blocking code on fibers; no `co_await`, generators or callback continuations |
| `union`, `reinterpret_cast`, placement new | in `unsafe`; `#[pinned]` (A8) | only in containers and codecs; in the logic, sum types and Writ |
| iterators | `Iterator::next() -> Option<T>`, adapters | range-for or a cursor with `next()`; no begin/end pairs in interfaces; no change of a container while it is walked |
| containers, strings | Vec, HashMap, BTreeMap, String (UTF-8); `Vec::get` by value (A17) | `std::string` for text only, bytes as `vector<uint8_t>`; `span` and `string_view` as slices; no node handles or allocator tricks |
| integer overflow | `+ - *` always trap (A13) | wrapping only through explicit helpers (hashes, generators); all other arithmetic must not overflow |
| null, out-parameters, fallthrough, `goto`, namespaces | `Option`; tuples; none; none; packages (A9) | `optional` or a nullable owner; return a struct; no fallthrough or `goto` |

What maps cleanly is preferred:
- sum types with an exhaustive `switch` (`-Wswitch-enum`), and Writ for IR;
- `Expected` with an early return;
- `unique_ptr` and an explicit `clone()`;
- a document with ids instead of a pointer graph;
- slices;
- blocking code on fibers;
- explicit casts and explicit wrapping;
- at most one mutable alias of an object at a time.

What today's code breaks first:
- `ast::` on `shared_ptr` (gone in M4);
- `Plan`: a tagged struct (`PK kind`), not a hierarchy, but it holds `shared_ptr`s (`table`,
  `ext`, `gin`, ...);
- `virtual` in `binder.cpp`, `database.cpp`, `engine.hpp`, `spill.hpp`, `ts_objects.hpp` and
  `catalog_relations.cpp`;
- `catch` and rethrow in `storage.cpp`;
- arithmetic that relies on unsigned wraparound.

### A8. A recursive binding's merge

Decided 2026-12-21. It is in the schema of L4 from its first version; only `set` and `bag`
are built.

**Every binding of a `LetRec` names how a new tuple merges into its relation.** In A4 a
node's capacity is its schema's field count, so a field cannot be added later. The merge also
changes what the recursion means to the optimiser, to DBSP and to every engine. The merges
are a closed `schema enum`:

- **`set`**: a tuple already there is not added again. This is Datalog's merge, and SQL's
  `WITH RECURSIVE ... UNION`. In Z-sets (A7, principle 1) it is `distinct` after the
  integration.
- **`bag`**: every tuple is added, even when it is already there. This is SQL's `WITH
  RECURSIVE ... UNION ALL`, which keeps duplicates and so is not `set`. In Z-sets it is the
  plain sum.
- **`lattice(key, ops)`**: one value per key in each non-key attribute. A new value is joined
  with the old by the attribute's operation. The operations come from a closed list:
  - `min` and `max` first;
  - `bool_or` and `bool_and`, which are `max` and `min` over booleans;
  - the union of sets (arrays or bits) later.

  This expresses shortest paths, data-flow analyses and type inference.
  - Today such a program is refused: an aggregate in a recursion. For example, `d(b, m) :-
    e(_, b, _), m = min x+w : { d(a, x), e(a, b, w) }`.
  - Until `lattice` is built, the verifier refuses it with its own error.

**The rules for `lattice`, for when it is built.** They follow what Deem has built (Logos's
`docs/spec/deem.md`, `deem.datalog.rel-columns`; ADR 0031). Deem's key is all the columns but
the last, its value any `Ord`.

- **Monotone bodies.**
  - One answer exists only if the rules' bodies are monotone in the lattice's order.
  - Deem does not check the bodies against a list. Its lattice is an aggregate in the head
    over positive Datalog. Memoria's surface is wider (SQL's expressions, functors), so it
    checks.
  - The verifier allows a lattice value only through a closed list of functions. `x + w` is
    allowed for `min` and `max`.
  - A condition on a lattice value, such as `x > 5`, is refused.
- **No `sum` or `count`.** Deriving the same tuple again changes their result, so they are not
  lattices.
- **One direction in a recursive component.** In a strongly connected component with a
  lattice binding, every binding is a lattice of the same direction. A `set` binding there is
  refused: it would keep tuples derived from values since improved. Then the answer is the
  least fixed point of the lattices' product, whatever the order of the rounds.
- **Termination is not guaranteed by the lattice.** `min` over a cycle of negative weight
  keeps decreasing. The stratum class analysis (below) reports such strata. Deem bounds a
  lattice's rounds at 2·keys + 16; past that it is an error, not a hang.
- **Storage.**
  - Today's `Relation` only appends. A relation's version is a prefix of its rows
    (sql-engine-design.md 5.5).
  - An improved value would make the old row dead, which breaks that.
  - So a lattice binding is a keyed map, the key to its current values. The semi-naive delta
    of a round is the keys improved in it.
- **Incrementality is DBSP's too** (A7, principle 4), as Deem does it (Logos ADR 0033, D4,
  I7).
  - The Z-set's weights are on the candidates, the pairs (key, value) the rules derive, not on
    the best values.
  - A key's value in a round is its best candidate present in that round.
  - Deleting the best candidate falls back to the next one present. A cycle that only
    supports itself loses its rows with their support.
  - Evaluating the stratum again on a delete would keep the law
    `batch(D ⊕ Δ) = incremental(batch(D), Δ)` too, but it breaks principle 4.

**Surface.** Soufflé is the oracle, so its forms are taken. Soufflé 2.5 has both, checked on
this machine:

- **Subsumption**: `d(b, w1) <= d(b, w2) :- w2 <= w1.` keeps a key's least value. Soufflé
  runs it as it is.
  - Memoria accepts the subsumptions of that pattern, where the head's key is the same and the
    comparison is one attribute's `<=` or `>=`, and lowers them to `lattice(key, min | max)`.
  - Other subsumptions, where domination is a partial order (a Pareto front), are refused
    for now. Deem has them (`subsume a by b where P`): it rejects a dominated new row and
    deletes a dominated old one in each round, as Soufflé does. Its incremental mode evaluates
    such a relation again on a change.
- **`.lattice T<> { Bottom -> c, Lub -> @f(_, _), Glb -> @g(_, _) }`**: here Soufflé requires
  `Lub` and `Glb` to be user-defined functors. Comparing with the oracle then needs a library of
  functors, so this form comes after subsumption.

**Related, not in the stages** (they add features; M0–M6 do not):

- **The stratum class.** `analyse()` marks a recursive stratum *finite* or *unbounded*.
  - It works on a graph over the stratum's attributes. An edge is special when the value went
    through a functor that makes values: arithmetic, `cat`, `substr`, `to_string`, `range`,
    `autoinc`, `@pack`.
  - A cycle through a special edge makes the stratum unbounded.
  - Today the dialect makes values in a recursion, `n(cat(s, "a")) :- n(s).`, and nothing says
    the program will not stop.
  - The analysis is conservative: `z(i+1) :- z(i), i < 50.` is marked too. So it is a
    report or a warning, not an error.
  - It lives in `ee/lib/analysis.cpp` and in `Stratum`. It moves to `LetRec` after M5.
- **Ticks** (Dedalus, Statelog), after M6. An outer loop feeds a program's outputs to its next
  step's inputs. The incremental mode keeps the interface of `DatalogEngine::step`: input
  changes in, output changes out, whatever implements it (DBSP, A7).
- **Not yet:** external functions with a contract (purity, monotonicity, required arguments),
  and backtracking search. Both wait for a real task.

## 3. Stages

Each stage leaves the suite green and adds no feature. A stage that changes stored data bumps
the catalog's format version and migrates on load.

| Stage | What | Done when |
|---|---|---|
| M0 | **Measures and tools.** Measure what the second tree, `shared_ptr` and owning views cost in prepare (6.7 deferred this to measures; Q1). Write the IRs' Logos `pub schema` items; move the grammars to `%schema` mode with `--check-schema` in ctest; generate the C++ API with `logos-idl --cxx`. Ask Logos for exhaustive dispatch over the wrappers in `idl_cxx` if it is missing. Create the `sql-ir` library. | numbers in this document; the grammars checked against the items; the generated views used by one reader |
| M1 | **Split `database.cpp`** by statement family into `sql-session` files with a handler table. No change of behaviour; `engine.hpp` split by module. | no file in `lib` over ~5k lines; the module DAG enforced by CMake |
| M2 | **Stored expressions as resolved trees**: DEFAULT, CHECK, generated columns, partition keys and bounds, index expressions and predicates, domain CHECKs, trigger WHEN; tables and domains stored as definitions, not DDL replay (planned in [sql-stored-expressions-design.md](sql-stored-expressions-design.md), D1). `writ_equal` replaces the text comparisons. Source maps, and errors of stored expressions with `p`/`q` locations. A catalog format number, old stores migrated at open. | the four text comparisons of section 1 gone; no replay at load; a CHECK's or a DEFAULT's error points into its source |
| M3 | **Views, materialized views, SQL function bodies and RLS policies** as resolved trees (they hold queries); the query deparser for `pg_get_viewdef` and pg_dump. | `rewrite_view_refs` and `view_text_rewritten` gone; pg_dump round trip as today |
| M4 | **The binder reads Writ.** `sql_lower` becomes the normaliser (Writ → Writ); the binder reads L2 and writes L3; `ast.hpp` is removed, expressions first, statements by family. The session API replaces `ast::` in msqld and msql. | no `ast::` left; one tree per parse |
| M5 | **L4 between the binder and the row engine.** Planning moves out of the binder into `sql-core`; the row engine plans L4 into its `Plan`. Datalog's front end lowers to the same L4. | SQL and Datalog meet at L4; the binder has no access-path choice |
| M6 | **Engines on L4.** DBSP as the rewrite of L4 (the incremental mode for SQL, and incremental Datalog, which replaces the counting-based I3 of sql-engine-design.md 8.2; A7); then the columnar engine and the federator, each its own module. | each engine is a module depending only on `sql-core`, `sql-types` and adapters |

**Progress.** M1: `database.cpp` is split (2026-12-21) into `lib/session/`: 15 files by
statement family over one internal header, `internal.hpp`. The split is mechanical, by a
script over the file's top-level entities: a type, template or inline function used by
another file moved into the header, and a function so used left a declaration there.
A statement's handlers are one table by its kind (`lib/session/handlers.cpp`): what runs
before the statement's start (transaction control, the session's statements), its run, and
whether it is DDL's. `execute_statement` and `run_ddl` dispatch through it, in place of
their switches. A kind added to `SK` without an entry fails to compile, by its name.

`binder.cpp` (12,289 lines) is split the same way into `lib/analyze/`: 11 files, by the file's
own sections; the largest, `functions.cpp`, is 2.6k lines.
`storage.cpp` (11,840 lines) is split into `lib/storage/`: 8 files. The store's state,
`Storage::Impl`, is a class whose members are defined in its body, about 3,100 lines. It
moved whole into `lib/storage/internal.hpp` (4.1k lines), so its members stay inline where the
rows are read.

The split's cost (`database.cpp`; scripts/perf-probe.sh on `build/release` sql_bench, the median
of 5 runs of 100k rows, before the split and after). It is within ±0.25 % but for foreign keys and
partitions:
- part-fk-insert +0.81 %, part-range-insert +0.57 %, plain-fk-insert +0.53 %;
- view-insert +0.14 %, insert +0.08 %, update −0.05 %, part-trig-insert −0.16 %,
  plain-insert −0.19 %, plain-trig-insert −0.24 %;
- join and point (controls) unchanged.

The checks of a row now live in another file from the INSERT that calls them, so they are no
longer inlined across the two. If it matters, the hot helpers move into the header as inline
functions, or the library builds with LTO.

**The rest of M1: `engine.hpp` and the modules.**
- **E1.** `engine.hpp` (3.7k lines) is split into the modules' headers by what its symbols
  are, not by its section labels. Its "binder" section holds partitions and table
  definitions; its "storage" section holds the catalog's definition texts. `engine.hpp` stays
  for a while as an umbrella over them.
- **E2.** Every file includes only the headers it uses. `engine.hpp` is removed.
  E1 and E2 built 2026-12-22 (sql-catalog-split-design.md, C4): a header a module, by what
  its symbols are; `scripts/sql-modules.py` finds nothing against the graph.
- **E3.** `Storage` split as in sql-catalog-split-design.md (C1–C3). The cycles that
  `sql.modules` reports are broken, one commit each, by moving code to
  the module of what it depends on. Built 2026-12-21 (C1–C3):
  - partitions' trees, a table built from its DDL, and the definition texts bind
    expressions: they are `sql-analyze`'s until the catalog keeps them resolved (M3), and the
    row engine calls them through `AnalyzeOps` (gone 2026-12-25, M5: sql-exec is above);
  - `partition.cpp` is split into routing and hashing (`partition_rows.cpp`, `sql-exec`) and
    the trees and bounds (`sql-analyze`);
  - no use of a symbol against the graph is left; the includes are E1 and E2's.
- **E4.** The files go into their modules' directories, each module an OBJECT library, and
  `sql.modules` runs in ctest.
  Built 2026-12-22 (sql-catalog-split-design.md, C5): `lib/<module>/`, `MemoriaSql<Module>`
  OBJECT libraries, `sql.modules` and `sql.modules.message` in ctest. With E1–E4 the
  rest of M1 is done: no file in `lib` is over 5k lines (the largest, `lib/exec/eval.cpp`,
  4.6k), and the DAG is enforced by `sql.modules`. CMake's targets give the order of the
  build, not the check: the headers are reached by relative paths, which an include
  directory a module would not stop.

**M0** is planned in [sql-ir-design.md](sql-ir-design.md): the items describe the trees the
`%nodes` parsers build today, the readers move to the generated views first, and the grammars
move to `%schema` mode each with its reader's rewrite (`sql.peg` with M4). R1, jsonpath's IR
and its reader on the views, built 2026-12-22: no cost (−1.8 % instructions on `jsonpath-in`).
R2 (the items checked against the grammars by `peg_gen_cpp --check-schema`, `sql.ir.grammars`),
R3 (Datalog's IR and reader) and R4 (sql.peg's 238 items, without the sums by role, which come
with M4's reader; a law over the regression inputs' trees) built the same day: M0's exit is
met. R5, L3's items, is M2's.

M1 can run in parallel with M0: it moves code and changes nothing in it. M2 and M3 need M0's views.
M4 is the largest: the binder is 12k lines and `database.cpp` 25k over `ast::`.

## 4. Open questions

- **Q1. Cost of owning views.** Every copy of a Writ view adds to its holder's count, an atomic
  `fetch_add`; the release is a `fetch_sub` with acq_rel (Logos `mem_holder.hpp:110-132`). This
  is by design: without a borrow checker, C++ cannot prove that the holder outlives a view
  (`mem_holder.hpp:21-23`).
  - No borrowed node view exists. The parsers use raw `TinyObjectMap*`. Logos plans refcount
    elision (zoned-types-design.md), but has not started it.
  - **Decided (2026-12-21): owning views, no borrowed view for now.** The binder uses the
    generated owning wrappers. M0's measure stays, and the question opens again only if a
    profile shows the reference counts.
- **Q2. Answered (Logos, 2026-12-21):** the C++ API comes from `logos-idl --cxx` over Logos
  `pub schema` items, not from peg_gen_cpp (A4). Open: exhaustive dispatch over the wrappers (A4).
- **Q3. Answered:** a node's capacity is its schema's field count, so later passes fill declared
  fields in place; new shapes are new nodes (A4).
- **Q4. Decided (2026-12-21):** L4 is a logical algebra over Z-sets, an operator DAG with
  `LetRec`. Its n-ary join is a conjunctive block, which carries Datalog's rules and is the
  bridge to Deem (A7). DBSP rewrites L4 → L4.
- **Q5. Answered:** exhaustiveness comes from dispatch over the generated typed wrappers (A4).
  Q6–Q8 are decided as the stages reach them.
- **Q6. Columnar data.** The columnar engine and the federator's columnar mode take frames. Do
  they also accept Arrow's layout at a federator's boundary, and is that a Writ datatype or an
  external format?
- **Q7. Sources after an ALTER.** A2 replaces a definition's source with deparsed text after an
  ALTER or a rename, which loses the user's formatting and comments. The other way is to keep the
  original text and patch the renamed identifiers in it by their spans, shifting the map. Is
  that worth it? **Decided (2026-12-22, sql-stored-expressions-design.md D6):** regenerated.
- **Q8. Old catalogs.** A catalog of today keeps SQL text. Its load parses the text once and
  stores trees (a format migration), or the text stays readable alongside the trees.
  **Decided (2026-12-22, sql-stored-expressions-design.md D8):** a format number; a writable
  open migrates, a read-only open converts in memory.
  **Changed 2026-12-25 (the user):** old databases are not supported; a store of another
  format is refused by its number (S7 there), and the trees are the only source.
