# The catalog apart from the store

Status: decided 2026-12-21, being built (M1 of [sql-architecture-design.md](sql-architecture-design.md)).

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
- **Writes** are the store's. `sql-storage` gets the draft (`draft()`) to change it. It
  publishes a version at a commit and installs the session's state: the path, the user and the
  temporary schema.
- **Law (C-1).** A read through `SessionCatalog` gives what `Storage`'s method of the same name
  gave on the same state. The suite checks it: the methods are moved, not rewritten.
- **Law (C-2).** A read sees its transaction's draft. Another session sees it only once it is
  published, as today.

### 2.3 `StoreAccess` (`sql-catalog`; the adapters' interface)

An abstract class: what an engine asks of a store. It has four groups.

| Group | Operations |
|---|---|
| rows | `stream`, `fetch`, `lookup`, `gin_lookup`, `row_count`, `relation_size` |
| sequences | `nextval`, `currval`, `setval`, `lastval`, `sequence_value` |
| branches | `branch`, `create_branch`, `delete_branch`, `reset_branch`, `current_point`, `contents`, `path` |
| work space | `create_spill`, `export_snapshot` |

- `Storage` implements it, and the session store later can too.
- An engine reaches a store only through it. `Ctx` holds a `const SessionCatalog*` and a
  `StoreAccess*` in place of `Storage*`. The binder holds the same pair.
- **Cost.** A virtual call per operation. `stream` opens a cursor once per scan, and its rows
  are read by the cursor, as today. `fetch` and `lookup` are a call per probe. The probes of
  `sql_bench` are measured before and after, and the numbers go in section 4.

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
| `relation_updatable_events_of` | `sql-exec` | `sql-analyze` | a view's updatability binds its query; it goes when a view's catalog entry carries it (M3) |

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
3. **C3.** `StoreAccess`: `Ctx` and the binder take the pair. `Storage` implements the
   interface.
4. **C4.** `engine.hpp` split into the modules' headers. Every file includes what it uses.
5. **C5.** Directories by module, OBJECT libraries, and `sql.modules` in ctest.

## 4. Costs

The `sql_bench` probes (`scripts/perf-probe.sh`), with the instruction counts before C3 and
after it, are recorded here when C3 is done.
