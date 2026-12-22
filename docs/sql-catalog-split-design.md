# The catalog apart from the store

Status: decided 2026-12-21, built 2026-12-22 (C1–C5; M1 of [sql-architecture-design.md](sql-architecture-design.md)).

## 1. The problem

`Storage` is one class for two things. It is a session's **catalog**: the objects, their names,
OIDs, owners, the search path. It is also the **store**: rows, indexes, sequences, branches,
spills and transactions. The row engine (`sql-exec`) and the binder (`sql-analyze`) call
about 70 of its methods:

- about 45 read the catalog: `resolve`, `table`, `schema_name`, `pg_oid`, `functions`,
  `has_roles`, ...;
- the rest read rows (`stream`, `fetch`, `lookup`, `gin_lookup`, `row_count`), move sequences
  (`nextval`, `setval`), and manage branches and spills.

`Storage` is defined in `sql-storage`, above both modules (A5). Moving its declaration lower
would make the graph pass the include check, but not the symbol check. The engines would still
be tied to one store, which A5 forbids: "an engine depends on `sql-core`, `sql-types` and the
adapters' interface, and nothing else".

The cut follows what already exists. The catalog is a value: `Catalog`, a version published
at a commit, copied on write into a transaction's draft. Around it, a session keeps its
reading context:
- the draft;
- the temporary part (SS-2);
- the cluster's catalog for roles (CL);
- the foreign tables (`externals`);
- the search path;
- the current user.

## 2. The parts

### 2.1 `Catalog` and the object model (`sql-catalog`)

`Catalog` and the objects it holds move from `storage/internal.hpp` and `engine.hpp` to
`sql-catalog`. The objects are `Table`, `Index`, `View`, `Sequence`, `Function`, `UserType`,
`Role`, the ACLs, `Extension`, `UserCollation` and the definitions of partitions.

A `Catalog` is immutable once published. Its meaning does not change.

### 2.2 `SessionCatalog` (`sql-catalog`)

A session's view of the catalog, and every read of it.

- **State.** The published version taken, the transaction's draft, the temporary part, the
  cluster's catalog, the foreign tables, the search path, the user and the temporary schema.
- **Reads.** The lookups `Storage` has today, moved without change of meaning:
  - names: `resolve`, `schema_oid`, `schema_name`, `search_path`, `function_schema_oids`;
  - objects: `table`, `view`, `sequence` (its definition), `functions`, the user types,
    `extension`, `indexes_of`;
  - OIDs: `pg_oid`, `rid_of_pg_oid`, `key_pg_oid`;
  - roles and owners: `has_roles`, `role_of_oid`, `owner_of`.

  The free functions over the catalog move with them: partition trees, relation refs, the
  definition texts, view targets, `trigger_def`, the foreign keys' targets.
- **What binding is given.** The function body being bound (`param_scope`) and the running
  statement's notices (`bind_notices`): the session sets them around a statement.
- **What is made of a version.** `version`, bumped by every change of the catalog (plans bound
  before it are bound again), and the caches of one version: the partition trees
  (`part_trees`) and the catalog relations' lookups (`relations_cache`).
- **Writes** are the store's. `sql-storage` gets the draft (`draft()`) to change it. It
  publishes a version at a commit and installs the session's state: the path, the user and the
  temporary schema.
- **Law (C-1).** A read through `SessionCatalog` gives what `Storage`'s method of the same name
  gave on the same state. The suite checks it: the methods are moved, not rewritten.
- **Law (C-2).** A read sees its transaction's draft. Another session sees it only once it is
  published, as today.

### 2.3 `StoreAccess` (`sql-catalog`; the adapters' interface)

An abstract class: what an engine asks of a store. It gives the session's catalog and has
four groups of operations.

| Group | Operations |
|---|---|
| catalog | `catalog()`, `version()`: not virtual, the `SessionCatalog` the implementation set |
| rows | `stream`, `fetch`, `lookup` (two), `gin_indexes_of`, `gin_lookup`, `row_count`, `relation_size`, `object_named` |
| sequences | `nextval`, `currval`, `setval`, `lastval`, `sequence_value` |
| branches | `branch`, `current_point`, `path`, `name`, `create_branch`, `delete_branch`, `reset_branch`, `branches`, `points` |
| work space | `create_spill` |

- `Storage` implements it (`final`), and the session store later can too.
- An engine reaches a store only through it. `Ctx::st` and the binder hold a `StoreAccess*`
  (`&`) in place of `Storage*`. The doc first had them hold a pair, a `SessionCatalog*` and a
  `StoreAccess*`; one handle is enough. Every function that takes the store also reads the
  catalog, and `catalog()` is a load of a pointer, so a read of the catalog costs no virtual
  call.
- The layers above the engines, `sql-storage` and `sql-session`, made the statement and know its
  store: `storage_of(StoreAccess&)` gives the `Storage` back for a write (DML, DDL).
- **Cost.** A virtual call per operation. `stream` opens a cursor once per scan, and its rows
  are read by the cursor, as today. `fetch` and `lookup` are a call per probe. The probes of
  `sql_bench` are measured before and after, and the numbers are in section 4.

### 2.4 What stays in `sql-storage`

Transactions, the writer, commits, catalog persistence (loading a `Catalog` from the object
documents, writing the draft's changes), DDL's application to the draft, rows' writes,
indexes, GIN, TOAST, partitions' routing of writes, and the cluster.

### 2.5 Operations a module above provides

Code below a module sometimes needs an operation that only the module above
has. Then the lower module declares a pointer to the function or a table of
them, and the upper module sets it when the library starts. A lower module
never names a symbol defined above it, so `scripts/sql-modules.py` passes.

| Pointer | Declared in | Set by | Why the code is above |
|---|---|---|---|
| `poll_statement_interrupt` | `sql-types` (regex) | `sql-exec` (`exec.cpp`) | a regex's long match polls the statement (`Ctx`) |
| `tsearch::type_ops`, `varbit::type_ops` | `sql-types` | `sql-exec` (`pg_tsearch.cpp`, `pg_varbit.cpp`) | the ports of tsvector, tsquery and bit strings are one translation unit each with their SQL functions, which take the statement |
| `analyze_ops` (`AnalyzeOps`) | `sql-exec` | `sql-analyze` (`catalog_relations.cpp`) | the catalog functions the row engine calls whose texts and trees bind expressions: `pg_get_indexdef`'s, `pg_get_viewdef`'s, `pg_get_triggerdef`'s, `pg_get_constraintdef`'s, a comment's, a relation's reference by OID or key, a partition tree and its texts, `pg_partition_tree`, the signature of a function, a view's updatability. They go when the catalog keeps the trees resolved (M3) or the engine is above the binder (M5) |

Each one is an indirect call where there was a direct one. None of them is on
a row's path, except the ported types' compare and hash.

## 3. Steps

Each step leaves the suite green.

1. **C1.** Definitions moved to their modules, as `scripts/sql-modules.py` reports them:
   - the errors (`sql_error` and the rest) to `sql-types`;
   - the settings' readers to `sql-types`;
   - partitions' model, a table from its DDL, and the definition texts to `sql-catalog`;
   - `Relation`, the in-memory relation, to `sql-exec`.
2. **C2.** `SessionCatalog`: the state moves from `Storage::Impl` into it, with the reads.
   `Storage::catalog()` gives it. The callers below `sql-storage` use it, and `Storage`'s
   read methods go.
3. **C3.** `StoreAccess`: `Ctx` and the binder take it. `Storage` implements the interface.
   Built 2026-12-21. The free functions over the catalog went where what they call is:
   - `catalog_relations.cpp`, `partition.cpp`, a table from its DDL (`storage/table_def.*`, now `lib/analyze/table_def.*`)
     and `sequence.cpp` bind expressions, so they are `sql-analyze`'s until M3;
   - a row's partition and the leaves a read takes (`partition_rows.cpp`) are `sql-exec`'s;
   - `database_name`, the predefined roles and `Index::gin_key_suffix` are `sql-catalog`'s;
   - `attach_catalog_relations` takes the store's attach as a function.

   After C3 `scripts/sql-modules.py` found no use of a symbol against the graph. What was
   left were includes: `engine.hpp` and `database.hpp` from the modules below (C4).
4. **C4.** `engine.hpp` split into the modules' headers. Every file includes what it uses.
   Built 2026-12-22. `engine.hpp` (3.9k lines) is gone; a script split it into one header a
   module, each including the one below:
   `lib/types/sql_types.hpp`, `lib/front/front.hpp`, `lib/catalog/catalog.hpp`,
   `lib/exec/exec.hpp`, `lib/analyze/analyze.hpp`, `lib/storage/storage.hpp`,
   `lib/session/session.hpp`.
   - Where a declaration went: a function's with its definition's module; a type, a constant
     or an inline function to the lowest module that uses it, and what it uses with it. A
     name used only through a pointer or a reference is declared ahead (`struct X;`).
   - A file includes the header of the highest module it uses. The granularity is the
     module's: a header a module, not a header an object.
   - What the modules below the session took from `database.hpp` (notices, notifications,
     columns' sources, a COPY's streams, the interrupt, the store kinds, a server's rows) is
     `<memoria/sql/statement_types.hpp>`, a `sql-types` header; `Database` keeps its names
     for the rows as aliases.
   - `pg_regex.hpp` is split: the regex core (`lib/types/pg_regex_core.hpp`) and regexp.c's
     SQL functions (`sql-exec`). `predefined_roles_map` is `sql-catalog`'s; `inspect.hpp`,
     the store's inspection, is `sql-storage`'s.

   After C4 `scripts/sql-modules.py` finds nothing against the graph: no include, no symbol.
5. **C5.** Directories by module, OBJECT libraries, and `sql.modules` in ctest.
   Built 2026-12-22.
   - A module is a directory: `lib/ir` (headers only), `lib/types`, `lib/front`,
     `lib/catalog`, `lib/exec`, `lib/analyze` (the binder's files with the rest of
     `sql-analyze`), `lib/datalog`, `lib/storage`, `lib/session`. A file's module is its
     directory's; `scripts/sql-modules.py` keeps only the public headers by name.
     PostgreSQL's ports and their stand-ins went with their modules (`lib/types/pg_port`,
     `lib/types/pg_regex`; `pg_trgm.cpp`, `pg_tsearch.cpp`, `pg_varbit.cpp` and
     `pg_regex.cpp` to `lib/exec`).
   - Each module is an OBJECT library, `MemoriaSql<Module>` (`MemoriaSqlTypes` ...
     `MemoriaSqlSession`), linked to the one below for its usage requirements;
     `MemoriaSql` is their objects. The generated parsers are a target of their own
     (`MemoriaSqlParsers`) every module waits for.
   - `sql.modules` (labels `unit`, `sql`) runs the script on the modules' objects
     (`$<TARGET_OBJECTS>`): includes and symbols. `sql.modules.message` runs it on a
     fixture (`tests/sql/modules`) with an include and a call against the graph and
     matches both lines of its output.
   - The script reads an object's source from its path after `<target>.dir/`, so it takes
     the objects of any target, the fixture's too.

   The modules do not compile apart yet: each module's header includes the one below, and a
   module links to all below it. What a module may use is the script's to say; CMake gives
   the order of the build, not the check.

## 4. Costs

The `sql_bench` probes (`scripts/perf-probe.sh` on `build/release`, the median of 5 runs of
100k rows), before C3 (d74543d60) and after it:

| Probe | Before | After | Change |
|---|---|---|---|
| point | 120,600 | 121,009 | +409 (+0.34 %) |
| part-point | 98,811 | 99,436 | +625 (+0.63 %) |
| scan | 100,069 | 100,130 | +61 (+0.06 %) |
| ixjoin | 18,187,819 | 18,190,922 | +3,103 (+0.017 %) |
| ixrange | 113,165,893 | 113,169,944 | +4,051 (+0.004 %) |
| part-join | 27,158,827 | 27,168,554 | +9,727 (+0.036 %) |
| rows | 204,079,530 | 204,084,257 | +4,727 (+0.002 %) |
| join | 285,984,111 | 286,009,657 | +25,546 (+0.009 %) |

A probe of an index (`ixjoin`: 1,000 lookups) costs about 3 instructions more, the virtual
call. A point query costs a few hundred more, its plan's calls (`gin_indexes_of`,
`row_count`, `lookup`) made through the interface. A scan's rows cost nothing more: the
cursor reads them.
