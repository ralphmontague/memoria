# Working on Memoria

The entry point for anyone, human or agent, about to change Memoria. It says what you must
know before the first command and points at the documents that hold the detail. The idea
the code follows is in [docs/code-idea.md](docs/code-idea.md): knowledge about the code
lives in the machine; ask a tool before reading code.

## Before the first command

**The toolchain is GCC 16.2 with `-std=c++26 -freflection`**, from `MEMORIA_GCC_ROOT`, and
CMake 4 (the system CMake 3.28 does not know C++26). Writ comes from a Logos build
(`-DLogosWrit_DIR=<logos-build>`), any version from the minimum in
[cmake/LogosWrit.cmake](cmake/LogosWrit.cmake) on.
- A newer Logos feature is used behind a probe (a Logos feature macro or a
  requires-expression), not by raising the minimum.
- `scripts/check-logos-minimum.sh <logos-repo> <dir>` builds and tests Memoria against the
  minimum.

Details: [README.md](README.md), "Build and Run".

**In a configured build directory, run `ninja` and nothing else.** It reruns the right CMake
itself, and the test globs pick up new files (`CONFIGURE_DEPENDS`). A `cmake .` with
another CMake rewrites the cache and breaks the directory. If a reconfigure is really
needed, use the CMake recorded in the cache (`CMAKE_COMMAND` in `CMakeCache.txt`) with the
same `MEMORIA_GCC_ROOT`.

| Directory | Use |
|---|---|
| `build/dev` | everyday work and tests: `-O2 -g`, assertions and packed checks on |
| `build/release` | benchmarks and instruction counts: `-O3`, `NDEBUG`, no tests |
| `build/asan`, `build/tsan` | memory and thread checks |

**Never edit sources while a build runs, and never run two builds of one directory.** A
translation unit that started before the edit finishes with a newer mtime and the old
content; ninja then keeps it, and objects disagree on a class's layout (silent ODR
violations; they look like code bugs, e.g. segfaults). If it happened: `touch` the edited
headers and rebuild.

## Tests

**Run what the change needs, by levels**: `scripts/mt` picks the tests from what git sees as
changed, builds only their targets, and runs them by ctest.

```
scripts/mt levels             # what the change touches, and the levels' sizes
scripts/mt run                # L0 and L1, stopping at a red level: while working
scripts/mt run 2              # up to L2: before a commit
scripts/mt run 3              # everything: at a stage's end, before a push
scripts/mt run -k REGEX       # the tests named; run --failed: the last new failures
scripts/mt run 2 --since REV  # a change that is committed already
```

| Level | Tests |
|---|---|
| L0 | the change's own: test files changed, tests named |
| L1 | the areas whose sources changed, and the cheap gates (modules, IRs, kb) |
| L2 | the areas that stand on those |
| L3 | the rest, and those of L1 and L2 longer than 20 s |

The areas, their sources and tests are in [tests/levels.toml](tests/levels.toml); a new test or
directory that no area claims fails `tests.levels`. A source no area claims (a build file of all) puts every area in L2.
[tests/known-failures.txt](tests/known-failures.txt) holds the tests known to fail: a run is red for
the others. A change of a store's format, of the toolchain or of the tests' own machinery goes
through L3 whatever its files.

ctest works as before (`ctest --print-labels`: unit, model, proto, packed, golden, ...).

Tests keep their files in `TMPDIR`, which ctest sets to `MEMORIA_TEST_TMPDIR` (a CMake cache
variable, `/dev/shm` by default: the stores' `fdatasync` and FUA writes cost no disk
flushes there). `MEMORIA_TEST_TMPDIR=<dir> ctest ...` runs them elsewhere, e.g. on a real
disk.

Tests that need a raw partition (`[partition]`) use `MEMORIA_TEST_PARTITION` (a CMake cache
variable; default `/dev/disk/by-partlabel/memoria-raw-1` when it exists) and overwrite it;
they skip without one. Benchmarks take `memoria-raw-2` and `-3`.

**Golden snapshots** ([tests/golden](tests/golden/README.md)) hold type hashes, node
layouts, the factory's `describe` output, the rides' lowering and MBT's outputs. A diff in
them is a change of something on disk or generated: check that it is intended, then
`cmake --build --preset dev --target golden-update` and commit the snapshots with the change.

## Asking the code

| Question | Tool |
|---|---|
| why an instance or header exists | `build/<preset>/mbt-explicit/mbt --explain <file>` |
| what a container is made of | `tests/golden/describe.txt`, `rides.txt`, `layouts.txt` |
| what is in a store | `tools/datascope` (SQL; also an MCP server, docs/datascope-design.md) |
| what a read costs | `scripts/perf-probe.sh` on a `build/release` benchmark (`benchmarks/`; perf's instruction counter around the query), `valgrind --tool=callgrind` for where they go; count instructions, not wall time |

## The solutions knowledge base

`kb/` holds entries by problem: how to use Memoria for it, and when not to
([docs/solutions-kb-design.md](docs/solutions-kb-design.md)). An entry names the code it
relies on by anchors, `// kb-anchor: area.component.thing` before a declaration. The tool is
`build/dev/tools/kb/kb`:

```
kb check                 # also ctest -L kb
kb who FILE:LINE         # which entries describe the code here
kb diff ID; kb stamp ID  # an entry made stale by a change: see what changed, review, stamp
kb new ID                # a new entry's skeleton
```

A change that makes an entry stale (K4) reviews and stamps it in the same commit.

## Rules of the code

- **Errors**: recoverable failures are `Expected<T>`; programming errors terminate. No new
  exceptions. [docs/error-model.md](docs/error-model.md).
- **Design first.** A new concept or a change of a contract starts as a document in `docs/`
  with a status and a date. The bar is Boost.Hana: a minimal complete definition, laws,
  derived operations, a law suite on every model ([docs/ctr-api-design.md](docs/ctr-api-design.md)).
- **Diagnostics are part of the API**: a misuse fails with a message in the user's terms
  (`static_assert` with a computed message, `= delete("...")`, a named concept), and the
  message has a test.
- **Costs are stated**: a change on a hot path gives instruction counts before and after,
  from a named probe ([docs/packed-performance.md](docs/packed-performance.md)).
- **C++26 zeroes partly uninitialized locals** (erroneous behaviour, P2795): a local with
  deliberately unwritten members costs a `memset`. Use `[[indeterminate]]` or construct in
  place (docs/packed-performance.md 5.14).
- Stage files by name; do not commit files you did not create or change.

## Documents

| Area | Document |
|---|---|
| the idea of the code | [docs/code-idea.md](docs/code-idea.md) |
| the solutions knowledge base | [docs/solutions-kb-design.md](docs/solutions-kb-design.md) |
| container API | [docs/ctr-api-design.md](docs/ctr-api-design.md) |
| profiles, factories, MBT | [docs/metaprogramming-design.md](docs/metaprogramming-design.md) |
| walks over trees | [docs/btfl-rides-design.md](docs/btfl-rides-design.md) |
| packed structures, read path | [docs/packed-performance.md](docs/packed-performance.md), [docs/performance-round.md](docs/performance-round.md) |
| errors | [docs/error-model.md](docs/error-model.md) |
| walks as deep as their data | [docs/heap-stack-design.md](docs/heap-stack-design.md) (HS1 built: `HeapStack`, a stack in the heap with a limit in bytes, `HeapFrames<F>`, a loop's frames in it, `Deep<T>`, functions with their frames in it, `memoria/core/stack/stack.hpp`; HS3 built: JSON's parser and Reeve's values on it; HS4 built: documents of Writ and `jsonb`, limits in bytes, a `jsonb` a tree, `lib/types/image_walk.hpp`; no `co_await` after `?`, `&&`, `\|\|`, `scripts/check-deep.py`; `benchmarks/heap_stack_bench`, `benchmarks/json_bench`) |
| stores | [docs/raw-device-design.md](docs/raw-device-design.md) (raw partitions, TRIM), [docs/oltp-single-flush-design.md](docs/oltp-single-flush-design.md) (a consistency point with one flush; built, the default of OLTP stores: the header lists the new blocks, format 14, 13 opens; an open that left the last commit is told by `dropped_point()`, msqld's log and `Shard::loss()`; two flushes by `SWMRParams::single_flush(false)`, `msqld --commit-flushes 2`, `MEMORIA_SWMR_SINGLE_FLUSH=0`; `ctest -R msqld.flushes`), [docs/shared-device-design.md](docs/shared-device-design.md) (built: one file for many stores, `store::SharedDevice`, one flush for all that wait), [docs/swmr-file-growth-design.md](docs/swmr-file-growth-design.md), [docs/allocation-pool.md](docs/allocation-pool.md), [docs/oltp-eviction-queue-design.md](docs/oltp-eviction-queue-design.md) (the OLTP store's eviction queue on disk), [docs/hot-roots.md](docs/hot-roots.md) (the roots of an OLTP store's changing containers in its superblocks), [docs/datascope-design.md](docs/datascope-design.md), [docs/memory-store-image.md](docs/memory-store-image.md) (the memory store's file, its checksum), [docs/descriptorless-descent.md](docs/descriptorless-descent.md) (draft, deferred), [docs/writer-block-state.md](docs/writer-block-state.md) (a writer's per-block state by position), [docs/swmr-commit-costs-design.md](docs/swmr-commit-costs-design.md) (draft: an SWMR commit's costs, block counters; W1 built), [docs/confirmed-points-design.md](docs/confirmed-points-design.md) (built: an OLTP store whose commits are confirmed later, `SWMRParams::confirmed_apart()`, `confirm`, `go_back`; `benchmarks/confirmed_bench`; [docs/confirmed-points-review.md](docs/confirmed-points-review.md), what was tried to break it) |
| memory, reactor, fibers | [docs/memory-design.md](docs/memory-design.md), [docs/reactor-queues.md](docs/reactor-queues.md), [docs/fibers-design.md](docs/fibers-design.md) |
| the SQL engine's modules | [docs/sql-architecture-design.md](docs/sql-architecture-design.md) (draft: IRs in Writ, layers L1–L5, the module graph, `scripts/sql-modules.py`, checked by `ctest -R sql.modules`), [docs/sql-catalog-split-design.md](docs/sql-catalog-split-design.md) (built: the catalog apart from the store; a module a directory `lib/<module>/` and an OBJECT library), [docs/sql-ir-design.md](docs/sql-ir-design.md) (M0: the IRs as Logos `pub schema` items in `lib/ir`, C++ views from `logosc --emit-idl --cxx` kept in the tree; `sql-ir-update`, `sql.ir.fresh`), [docs/sql-stored-expressions-design.md](docs/sql-stored-expressions-design.md) (built, M2: DEFAULT, CHECK, indexes, partitions, trigger WHEN as L3 trees; tables as definitions; catalog format 9 now, an older store refused; errors placed in the sources as written; S8: names kept with their schemas, the same under any search path; S9: calls by their functions' RIDs, what depends on an object found by the `Depends` keys and one walk, `lib/session/depends.cpp`; S10: a field named with its type's RID, renames of attributes followed, `Storage::rename_field_uses`; S11-S13: DROP ATTRIBUTE, DROP COLUMN and ALTER COLUMN TYPE by the same walk; S14: the rows an ALTER TABLE writes anew asked of the constraints that read them; S15: what a body names looked up when it is made; S16: a constraint and its index renamed as one; S17: ADD CONSTRAINT .. USING INDEX, `Storage::index_to_key`; S18: ALTER VIEW .. RENAME COLUMN; S19: the columns of JOIN .. USING and NATURAL by number, `JoinRange::merged`; S20: what FOR UPDATE and FOR SHARE lock, by range, `Query::locks`, `Binder::locked_ranges`), [docs/sql-stored-queries-design.md](docs/sql-stored-queries-design.md) (built, M3: views, policies, SQL-standard function bodies as L3 query trees, those that write too (Q13: a query with a `modify`, `lib/analyze/modify.cpp`); the binder's record of what it resolves), [docs/sql-binder-writ-design.md](docs/sql-binder-writ-design.md) (built, M4: the binder reads L2 and fills L3; `ast.hpp` removed, the AST the writer's input in `lib/ir/ast.hpp`, B0–B6), [docs/sql-l4-design.md](docs/sql-l4-design.md) (built, M5: L4, the logical algebra between the binder and the engines, `lib/ir/l4.logos`, its verifier and printer in `lib/core` (sql-core), the row planner in `lib/exec/row_planner`, `lower` in `lib/exec/l4_row`; Datalog's rules as L4 in `lib/datalog/dl_l4`; the laws L3 (`Binder::check_l4`) and L5 (`dl_check_l4`), `ctest -R "sql m5"`; P4 and P5 went as S1-S4, built: the binder returns L4, handles of its document (`lib/analyze/bound.hpp`, `relation.hpp`'s makers), and includes nothing of `lib/exec`; `lib/exec/compile.hpp` is the boundary; two builds' plans compared by `scripts/sql-plans-diff.py`; P0–P7) |
| Datalog for models' reasoning (M6, first) | [docs/datalog-reasoning-design.md](docs/datalog-reasoning-design.md) (draft: millions of rules, RETE's network as a DBSP circuit, rules as data, everything visible as relations, a dataflow of nodes over Writ batches that can move to accelerators) |
| Deem, the dialect of Datalog as a whole (M6) | [docs/deem-language-design.md](docs/deem-language-design.md) (draft, its first step begun: the logic and the language: two sides, `must` and `may`, gaps, exceptions, where a trace ends, budgets, what the Observer needs), [docs/deem-sides-design.md](docs/deem-sides-design.md) (DL1: two sides made precise; DL1a built: what a budget cut is a state of a relation, rules that act wait for it, `may r(..)` and `gap r(..)` in a body, `ctest -L circuit`, `[sides]`; DL1b built: `.decl r(..) state open`, bounds `may r(..) :- ..`, `+!r(..)`, a second side for what rests on it, `Machine::gap`, `[open]`), [docs/deem-exceptions-design.md](docs/deem-exceptions-design.md) (DL2 built: `.decl r(..) key a`, rules with labels, `.over a b` and `sys_over`, rivals in `why` and `why not`, `[key]`, `benchmarks/exceptions_bench`), [docs/deem-components-design.md](docs/deem-components-design.md) (LB1 built: `.comp C<T>(on(x: T))`, `.init h = time.Held<symbol>(hot)`, `.use time`, definitions that a machine keeps; the library's texts `dsl-engine/deem-lib/*.dl`: `time`, `tree`, `precedent`, `cases`; `deem --library`, `--lib DIR`, `[components]`, `[library]`, `benchmarks/library_bench`), [docs/deem-traces-design.md](docs/deem-traces-design.md) (DL3; DL3a built: `fact r(x)` as a value, the type `fact`, `[facts]`; DL3b built: `+sys_trace(fact r(x), work)`, the reasons as rows of `sys_step` and `sys_end`, `event said`, `[traces]`, `benchmarks/reasons_bench`; DL3c built: `+sys_suppose(id, fact r(x), work)`, what if, asked by a rule, answered by `sys_would` and `sys_supposed`, `[supposed]`; DL3d built: `.decl s(..) state dated`, `dated s(x, t, by)`, since when a row is there and who wrote it, `[dated]`), [docs/deem-library-design.md](docs/deem-library-design.md) (draft: general concepts as components of rules, the first agent), [docs/deem-decisions-design.md](docs/deem-decisions-design.md) (LB2 built: `need`, `question`, `commit`, which act, what to ask, what binds; the first agent `tests/circuit/steps/courier`), [docs/deem-observer-design.md](docs/deem-observer-design.md) (LB3 built: `forecast`, `observer`, what I would do with less work, where the trace of a decision ends and whether that part is mine; a trace's end `open`; the first agent whole), [docs/deem-values-design.md](docs/deem-values-design.md) (DL4 built: `bits(w, s)`, a code's length, `lot(w, seed, y)`, draws by weights, `memoria/ee/chance.hpp`; `path`, places in a tree, `memoria/ee/path.hpp`; intervals, `time.Spans`, `time.Allen`; `[values]`), [docs/deem-measure-design.md](docs/deem-measure-design.md) (LB4 built: `measure`, `code`, `learn`, how often and how many bits, by places with backing off, what is alike, which proposed rule is worth having; `[measure]`), [docs/deem-structures-design.md](docs/deem-structures-design.md) (draft: the exact and probabilistic structures it asks for, and how they meet the rules), [docs/deem-pick-design.md](docs/deem-pick-design.md) (ST1a, ST1b built: `_ = pick w by seed : {..}`, a row by its weight by one search, `circuit/lib/sums.hpp`; `[pick]`), [docs/deem-program-design.md](docs/deem-program-design.md) (DL5a built: `+sys_program(name, text)`, rules in and out by rules, `sys_refused`, `sys_noted`, `Machine::set_reader`, `deem::reader`; DL5b built: `+sys_budget(relation, levels)`, whose a rule is, by every text that has it, the text in `sys_rule` and in traces; `[program]`, `[budget]`) |
| the circuit of rules (M6, K2) | [docs/datalog-circuit-design.md](docs/datalog-circuit-design.md) (RETE's network kept as rows, patterns as the only code; `dsl-engine/circuit`, K2 built: matches, absences, tests, computed values, aggregates, rules in and out; `ctest -L circuit`, `tests/circuit/corpus.txt` what of the corpus it takes) |
| a program that changes (M6, K3) | [docs/datalog-program-design.md](docs/datalog-program-design.md) (built: `circuit::Program`, rules and relations in and out while it runs, a refused rule changes nothing, notes to a rule's writer) |
| recursion in the circuit (M6, K4) | [docs/datalog-recursion-design.md](docs/datalog-recursion-design.md) (built: a round is a column of the rows, groups of relations come and part with rules; `benchmarks/recursion_bench`; `DatalogEngine::step` runs on the circuit) |
| events, actions, time, phases (M6, K5) | [docs/datalog-events-design.md](docs/datalog-events-design.md) (K5a built: `circuit::Machine`, a loop around the circuit: events, states that rules wish changed, timers, actions, phases; `deem --steps script`, `tests/circuit/steps`; K5b built: what the phases did as `sys_*` relations; K5c built: `.budget`, a recursion cut between levels goes on with the next step) |
| why, why not, questions (M6, K6) | [docs/datalog-why-design.md](docs/datalog-why-design.md) (K6a, K6b built: `Circuit::why` and `why_not`, `Machine::why` and `why_not`, `? why r(..)` and `? why not r(..)` in `deem --steps`, a search in a rule's body with the head bound; K6c built: `set_limits`, a step past one refused whole with a `diagnosis`, `Machine::take_back`; K6d built: `.decl .. demand`, rows derived when asked for, `Machine::ask`, `? r(1, _)`, `benchmarks/demand_bench`; K6e built: `deem --mcp`, a machine for a model, on `tools/mcp`) |
| what if, and once more (M6, K7) | [docs/datalog-overlays-design.md](docs/datalog-overlays-design.md) (built: one state that goes back, not layers; `Machine::set_history`, `back`, `forward`; `suppose`, `drop`, `keep`, `differs`; `? what if` and `! back` in `deem --steps`, `what_if` and the rest in `--mcp`) |
| the machine in a store (M6, K8) | [docs/datalog-state-design.md](docs/datalog-state-design.md) (built: an image and the record of what was done since; `circuit/machine_state.hpp` over a `Shelf`, `dsl-engine/machine` an OLTP store of its own, `deem --steps`/`--mcp` `--store FILE`; `benchmarks/machine_store_bench`; tests `circuit.reopened.*`, `circuit.mcp_killed`) |
| the memory of machines (M6) | [docs/datalog-memory-design.md](docs/datalog-memory-design.md) (stage 1 built: buffers are the thread's, `memoria/flow/spare.hpp`, tables take the memory of their rows; stage 2 built: `MachineType`, machines of one type stand on one frozen machine, `memoria/ee/over.hpp`, their images have what is their own and the type's name, `deem --steps .. --typed [--store FILE]`, `ctest -L circuit -R typed`; stage 3 built: packed containers `memoria/ee/packed.hpp`, `circuit/lib/edges.hpp`, rules' texts read from the shelf when asked for, `MachineState::Between`; `benchmarks/machine_memory_bench`) |
| Datalog programs as views (M6) | [docs/sql-datalog-views-design.md](docs/sql-datalog-views-design.md) (V-a built: `CREATE [MATERIALIZED] VIEW .. AS DATALOG $$..$$`, `.table`, a program an item of FROM, `tests/datalog/as_views.py`; V-b built: `WITH (incremental = true)`, the circuit under the writer keeps such views, `lib/views`, `ViewKeeper` in `lib/storage/keeper.hpp`, `benchmarks/views_bench`; V-c built: SQL queries as such views, filters, joins, `UNION ALL`, views of both languages over one another; V-d built for SQL: aggregates, DISTINCT, set operations, outer joins, subqueries, groupings from outside in the circuit, and for Datalog: SQL's types in a program; V-f built: `column = value` passed into computed views of both languages, a program asked by magic sets, `lib/datalog/asked.cpp`; V-e built: the incremental views' circuit kept in the store, `lib/views/state.cpp`, `memoria_view_circuit`) |
| Reeve, the scripting language (M6) | [docs/reeve-design.md](docs/reeve-design.md), [docs/reeve-brief.md](docs/reeve-brief.md), [docs/reeve-trial.md](docs/reeve-trial.md) (a dynamic language of modules with the full SQL and the full Datalog, Writ values, relations as values; `dsl-engine/sql/lib/reeve`; built ML1-ML3: CREATE MODULE, functions, tasks, sets of rules, `m.test()`; ML4a: `reeve_try`, `DO .. LANGUAGE reeve`, `reeve_report`, `reeve_steps`, `msql --mcp` with `define`, `run`, `ask`, `explain`; ML4b: the program as relations, `reeve_modules`, `reeve_functions`, `reeve_calls`, `reeve_uses` (what a statement reads and writes, by the binder, `lib/session/uses.cpp`); ML4c: `reeve_why`, why a row of rules is there, `lib/reeve/why.cpp`; ML5: actors, in tests and in msqld; programs in `examples/reeve`; to come, ML6: services over HRPC) |
| a shard of actors (M6) | [docs/actors-shard-design.md](docs/actors-shard-design.md) (built: `dsl-engine/actors`, `actors::Shard`, queues and states of many actors in one OLTP store, the queue as the record between two states; `actors::Shards`, a directory of them in one file with a common flush, a thread for each CPU; `MachineBody`, a rule machine as an actor; `ctest -L actors`, `benchmarks/actors_bench`) |
| the actors' queues as a list | [docs/actor-queues-design.md](docs/actor-queues-design.md) (AQ-a built: the entries of all actors of a shard in order of arrival, in an `EntryLog`, `Shard::Settings::queue_bytes`; who holds its beginning writes a state or is put aside; `Shard::check()`, `[list]`; AQ-b built: the actors' rows in it too in a shard without a log, format 6) |
| actors of Reeve (M6, ML5) | [docs/reeve-actors-design.md](docs/reeve-actors-design.md) (RA1-RA5 built: an `actor` of a module as an `actors::Body`, its state a rule machine, its handlers' SQL on a bench in memory, a ledger of its actions; actors in a module's tests, `stub`, `pass`; `lib/reeve/actor_*`, `lib/session/bench.cpp`, `benchmarks/reeve_actor_bench`; in msqld shards beside the database, `NAME.actors`, `memoria/sql/actors.hpp`, `lib/reeve/actor_server.cpp`, functions `m.x_new`, `m.x_event`, views `m.x_state`, `--actor-shards`, `--actor-actions`, `ctest -R msqld.actors`; `actor_send`, messages that go with the transaction by an outbox in the database, tries of actions that outlive the server, `reeve_refused`; new versions of a module for actors that live, `on upgrade`, `upgraded`, `ctest -R msqld.actors`; a step's bounds, `--actor-step-limit`, `--actor-memory`; [docs/actors-review.md](docs/actors-review.md), what was tried to break them) |
| services for Reeve (M6, ML6) | [docs/reeve-services-design.md](docs/reeve-services-design.md) (approved: a service as a foreign server of the wrapper `hrpc`, interfaces described by Logos's ADR 0064 and asked of the peer, calls from actions and tasks, streams, a module served over HRPC; SV1 built: CREATE SERVER, USER MAPPING, their rights and relations, `lib/catalog/services.cpp`, `lib/session/servers.cpp`; SV2 built: descriptions read and kept, checks at a definition and before a call, values both ways, `reeve_methods`, `reeve_service`, calls to a service in the same process by `Database::set_service_peers`, `lib/catalog/interface.cpp`, `lib/reeve/wire.cpp`, `services.cpp`, `service_text.cpp`, the tests' services made of `tests/unit/data/services/acme.logos` by `services-update`; SV3 built: calls over HRPC, `dsl-engine/msqld/services.cpp`, `--service-keys`, `--actor-waiting`, Logos's interfaces over HRPC `memoria/hrpc/interface.hpp`, `ctest -R msqld.services`; SV4 built: streams both ways, `lib/reeve/streams.cpp`, `s.result()`, `stream()` in stubs; SV5 built: a module as a service, `memoria/sql/module_service.hpp`, `lib/reeve/served.cpp`, `writes.cpp` (which functions only read), `lib/session/served.cpp`, `dsl-engine/msqld/served.cpp`, `--hrpc-listen`, `--tls-ca`, `--hrpc-calls`, `cert` in pg_hba.conf, `reeve_interface`, `ctest -R msqld.modules`; [docs/services-review.md](docs/services-review.md), what was tried to break them; SV6 built: a `Ref` of a service is an object with methods, `lib/reeve/objects.cpp`, held with its session and released with the run) |
| the replication log's list | [docs/log-list-design.md](docs/log-list-design.md) (built: `EntryLog`, a container of an OLTP store that is a list of blocks, its table, `drop_before`, `drop_from`, transactions in pieces; the datascope's `log_entries`; `[entry-log]`) |
| the core of a replicated group | [docs/raft-core-design.md](docs/raft-core-design.md) (built: `dsl-engine/replication`, `replication::Core`, Raft as a function without I/O: elections, confirming, members, servers that lost entries; `replication::Log`, its log on the disk; `ctest -L replication`) |
| a shard's log | [docs/shard-log-design.md](docs/shard-log-design.md) (draft, SL-a built: a turn of a shard of actors is a function of what it was given, format 3; SL-b built: `replication::Group`, a core and its log for a group of one server; SL-c, SL-d built: `Shard::Settings::log`, off by default, each turn in the log before it runs, rare points, `shards.log`, a shard opened again after a turn that failed; measured, section 10) |
| shards on several servers | [docs/shard-copies-design.md](docs/shard-copies-design.md) (draft, RP4; SC-a built: `Shard::Settings::others`, a turn in two halves, followers that run the leader's turns and compare, a new leader, `tests/actors/shard_copies_test.cpp`; SC-b built: `Shards::Settings::others`, `actors::Links`, `HrpcLinks` in the library `MemoriaActorsLinks`, `tests/actors/shards_copies_test.cpp`, `links_test.cpp`, `benchmarks/copies_bench`; SC-c built: any server takes a call and passes it on, `Shards::ask`, `Body::answer`, a table of callers in the shard, notes between servers `lib/notes.hpp`; SC-d built: the leader's state for a server that lacks entries or whose own is wrong, `replication::States`, `lib/group_states.cpp`, `Shards::Stats::replaced`, `useless`; SC-e1 built: the lead is handed over, `Core::hand_over`, at a stop and to the server whose turn it is, `Shards::Others::settled`, `Stats::handed`; SC-e2 built: servers come and go, `Shards::set_servers`, `Others::joins`, `HrpcLinks::set_servers`, `Stats::waits`) |
| certificates between a group's servers | [docs/group-links-design.md](docs/group-links-design.md) (approved; GL-a built: `HrpcLinks` over QUIC, `Settings::certificate`, `key`, `authority`, an authority of the group's own, `Address::name`, a server's name in its certificate, a server that is killed and comes back, `[certificates]`, `tests/actors/certificates.hpp`; GL-b built: msqld's `--copies-cert`, `--copies-key`, `--copies-ca`, `NAME@HOST:PORT` in `--copies`, other files at SIGHUP and `pg_reload_conf()`, `HrpcLinks::new_certificates()`, `QuicServer::set_tls()`, `certificate_until` in `msql_group`, `ctest -R msqld.copies`; GL-c built: names of hosts in `--copies`, asked for at each new connection, `--copies-listen`, `HrpcLinks::Settings::listen`, `lookup`, `reactor::lookup_ipv4()`, `UdpSocketOptions::local_address`) |
| copies on other servers | [docs/replication-review.md](docs/replication-review.md) (what was tried to break one flush, the log and copies; who uses which), [docs/msqld-disk-review.md](docs/msqld-disk-review.md) (msqld on a disk that fails and loses its power, large calls to copies), [docs/replication-design.md](docs/replication-design.md) (draft, the log's list and the probe `benchmarks/log_bench` built: Raft, a group a shard and one for msqld; the log a list of blocks in an OLTP store of its own; shards' entries are what came in, msqld's the changed rows; a store goes back to its last confirmed commit; steps RP1-RP7) |
| msqld's DDL on other servers | [docs/replication-ddl-design.md](docs/replication-ddl-design.md) (approved, RP6; RD-a built: `Names` and `Depends` written in one place, `put_derived`, checked in builds with assertions; RD-b built: a transaction as commands, `lib/storage/commands.hpp`, `Storage::tell`, applied by `follower.hpp`, an index's computed keys from the leader; `MEMORIA_SQL_MIRROR=1` or `swap`, each OLTP database with a follower that is compared, `ctest -L mirror`; what each statement writes in the store, the commands that carry it, statements on databases confirmed first, laws RD1-RD6; RD-e built: changed rows by their changed columns, tables written anew by where the columns come from, a number of the rows as they were, `check`; RD-f built: a follower reads again only the changed objects of the catalog, `load(only)`; `benchmarks/commands_bench`) |
| how Datalog runs in a DBMS (M6) | [docs/datalog-operation-design.md](docs/datalog-operation-design.md) (draft: a machine as an actor with durable queues, a step in a transaction of its own, crashes; relations kept or computed, the circuit and the batch engine under one model) |
| the dataflow under both | [docs/flow-design.md](docs/flow-design.md) (`dsl-engine/flow`, K1 of M6 built: batches as Writ images of 64-bit cells, nodes described by Writ documents, their contract, sorted runs, symbols; `ctest -L flow`) |
| queues, channels, streaming SQL (M6, second) | [docs/sql-queues-design.md](docs/sql-queues-design.md) (draft; QS0 built; QS5a built: [docs/sql-changes-design.md](docs/sql-changes-design.md) ([docs/changes-review.md](docs/changes-review.md), what was tried to break it and QS6a), `changes_of('table or view')`, a SELECT that goes on with each commit's changes, `lib/storage/changes.hpp`, `lib/session/changes.cpp`, `changes_work_mem`, `ctest -R msqld.changes`, `benchmarks/changes_bench`; QS6a built: [docs/sql-views-time-design.md](docs/sql-views-time-design.md), `now()` in the conditions of incremental views and the clock that brings their rows in and out, `Database::tick`, `ctest -R msqld.clock`, `views_bench STORE ROWS time`; queues put off, since actors have theirs: one asynchronous contract and two places, the database or a store apart (the user); a queue is a table with an option, a reader a view of it, holds for work outside, `changes_of`, consumers in Reeve); [docs/sql-incremental-design.md](docs/sql-incremental-design.md) (superseded) |
| msqld on many cores | [docs/msqld-parallelism-design.md](docs/msqld-parallelism-design.md) (draft: workers, the writer's queue, the balancer) |
| msqld's databases | [docs/msqld-databases-design.md](docs/msqld-databases-design.md) (`--data DIR`, CREATE / DROP / ALTER DATABASE) |
| msqld's concurrent transactions | [docs/msqld-concurrency-design.md](docs/msqld-concurrency-design.md) (draft: CC1 built, a COMMIT never waits for another session's transaction; CC2 built, the waits-for graph; CC4 built, a locking SELECT and pg_advisory_xact_lock take the writer, no row locks; CC8 built, the memory store's readers do not wait; CC3, isolation levels, cancelled) |
| reading in a replicated group | [docs/replica-reads-review.md](docs/replica-reads-review.md) (what was tried to break it), [docs/replica-reads-design.md](docs/replica-reads-design.md) (RP7, built; RR-a to RR-e built: the leader's lease, `replication::Proof`, `Core::clock()`, `LeadProof` in the storage, 40001 for a statement whose server lost the lead, `Shard::leads_surely()`, places in the log, `pg_lsn`, `pg_current_wal_lsn()`, `WAIT FOR LSN`, `Copy::place()`, `SET follower_reads = fresh`, `Copies::fresh()`, `lib/copies/fresh.cpp`; RR-g built: a follower shows no more than the leader has shown, `lib/copies/bounds.cpp`; RR-f measured: what a COMMIT waits for; RR-h: [docs/shown-commits-design.md](docs/shown-commits-design.md), commits that are shown before they are on the disk, a point once a second; SC-a built, `SWMRParams::shown_apart()`, `IOLTPStore::show()`; SC-b built, msqld in a group shows so, `Storage::make_point()`, `Copies::Settings::disk_every`, `[shown]`; SC-c not built, by the numbers) |
| msqld on several servers | [docs/msqld-copies-design.md](docs/msqld-copies-design.md) (draft; MC-a built: a commit's place `SWMRPlace` in the superblock, a COMMIT that waits for the group, going back, a start in doubt, `DatabaseAccess::open_copied`, `Storage::lead`, `agreed`, `go_back`, `[copied]`; MC-b built: the group of a server's databases, `memoria/sql/copies.hpp`, `lib/copies`, `[copies]`; MC-c built: msqld itself, `--make-group`, `--copies`, `--copy`, `dsl-engine/msqld/group.hpp`, `msql_group`, `msql_copies`, `Copy::usable`, `ctest -R msqld.copies`; MC-d built: transactions with roles, CREATE / DROP / ALTER DATABASE by the group, `Copies::confirm`, `lib/copies/states.cpp`, databases given to a server that lacks them, `--copies-log`), [docs/replication-ddl-design.md](docs/replication-ddl-design.md) (RD-a, RD-b built: a transaction as commands, `Storage::tell`, `CommandSink`, `Follower`, `ctest -L mirror`, `[follower]`) |
| msqld that heals itself | [docs/self-healing-design.md](docs/self-healing-design.md) (approved; SH-a built: a database whose disk failed is opened again when the disk works, alone and in a group, without a copy from another server, `dsl-engine/msqld/healing.cpp`, `Copies::attach_again`, `opened_again`, `msql_health`, `MEMORIA_SWMR_RING=0`, `tests/msqld/disk_shim.cpp`, `ctest -R msqld.healing`; SH-b built: copies from another server with pauses, none while the disk is bad or has no room, files that find no places tried again, `lib/copies/asking.hpp`, `store::probe_disk()`; SH-c built: `damaged()` of a store, `store/device/block_damage.hpp`, a leader with a damaged block gives up the lead and gets the database anew, `Copies::Impl::mind_damage()`, `ctest -R msqld.healing.damage`; to come: starts with damaged files; steps SH-d and SH-e) |
| msqld's cluster | [docs/msqld-cluster-design.md](docs/msqld-cluster-design.md) (built CL1–CL8: the system database, roles across databases, two-phase commit, pg_hba.conf, predefined roles, a directory made before migrated) |
| a statement's memory | [docs/sql-work-mem.md](docs/sql-work-mem.md) (work_mem: strings released per row, spills) |
| a session's store | [docs/session-store-design.md](docs/session-store-design.md) (approved: temporary relations and, SS6, spills in a per-session OLTP store; cursors as fibers) |
| extensions, pg_trgm, full text search, partitions | [docs/sql-fts-extensions-design.md](docs/sql-fts-extensions-design.md) (draft: CREATE EXTENSION turns a built-in on; pg_trgm and FTS ported from PostgreSQL 19; PARTITION BY a no-op) |
| pg-boss on msqld | [docs/sql-pgboss-design.md](docs/sql-pgboss-design.md) (draft: column definition lists, json_to_record, sha224, bit types, INCLUDE, REINDEX, pg_stat views; pg-boss end to end) |
| pg_dump on msqld | [docs/sql-pg-dump-design.md](docs/sql-pg-dump-design.md) (built: pg_dump 17+, pg_restore, pg_dumpall; int2vector and oidvector; a public type qualified off the search path) |
| the cost of a prepare | [docs/sql-plan-cache-design.md](docs/sql-plan-cache-design.md) (built: C1 one parse a Query, C2 a session's plans kept by text and lent, K the binder's keys numbers, M msqld's `--plan-cache-budget` over all its sessions' plans) |
| a sort under a LIMIT | [docs/sql-top-n.md](docs/sql-top-n.md) (top-N: LIMIT + OFFSET rows kept; rows read in an index's order, `order_read`) |
| where a plan computes its conditions | [docs/sql-plan-conditions-design.md](docs/sql-plan-conditions-design.md) (built: P1 below outer joins, P2 One-Time Filter, P3 a statement's own index for a correlated subquery, P4 a change's target read by its key, P5 a hash table kept over runs) |
| foreign keys | [docs/sql-foreign-keys-design.md](docs/sql-foreign-keys-design.md) (FK1 built: checks at the statement's end, objects by RID and attnum) |
| user functions | [docs/sql-functions-design.md](docs/sql-functions-design.md) (F1 built: SQL functions and procedures, CALL; F2: PL/pgSQL and DO; F3: C++ functions linked into msqld, `MEMORIA_SQL_FUNCTION`; F4: EXCEPTION blocks, savepoints on OLTP by an undo log; F5: triggers, INSTEAD OF on views; F6: PL/pgSQL cursors, COMMIT/ROLLBACK in procedures; F7: polymorphic types, VARIADIC) |
| a query's rows streamed | [docs/sql-streaming-results.md](docs/sql-streaming-results.md) (`Statement::stream`, msqld's Query and Execute) |
| msqld's cache budget | [docs/msqld-cache-budget-design.md](docs/msqld-cache-budget-design.md) (B1: one `--cache-budget` divided among the stores by their device reads) |
| network | [docs/hrpc-transport.md](docs/hrpc-transport.md), [docs/hrpc-quic.md](docs/hrpc-quic.md), [docs/http-design.md](docs/http-design.md) |
