# The sql-ir module: IR schemas and their generated views (M0)

Status: decided 2026-12-22, being built: R1, R2, R3 and R4 (without its sums, M4's) built; R5 is M2's (M0 of [sql-architecture-design.md](sql-architecture-design.md)).

The SQL engine's trees are Writ documents (A1). Their shapes are declared once, as Logos
`pub schema` items, and C++ reads them through views that `logos-idl --cxx` generates from
those items (A4). This document says how M0 gets there from today's parsers, in what order,
and what it costs.

## 1. What exists

**The parsers.** `peg_gen_cpp` generates the three parsers (`sql.peg`, `datalog.peg`,
`jsonpath.peg`) in `%nodes`/`%fields` mode. A node is a `TinyObjectMap`:

- its node code `N` is stamped as the map's schema type code, `CAT_AST | N`
  (`logos::writ::schema::ast(N)`), and also written at key 0 (`CODE`);
- its fields are at the grammar's global `%fields` keys (0–51; `sql.peg` has used all 52);
- `SRC_LINE` (50) and `SRC_SPAN` (51, the first byte's offset << 23 | the length) are
  written on every node;
- a token is an interned string of its text, a repetition an array (written even when empty),
  an absent optional capture null.

The readers (`lib/ir/tom_read.hpp`) take the code from the type code and the fields by key:
`lib/front/sql_lower.cpp`, `lib/front/datalog.cpp`, `lib/types/jsonpath.cpp`. Nothing
reads key 0 or `SRC_LINE`.

**Logos (0.197.0, 2026-12-21).**

- `pub schema S : code(C) { f: T = K, ... }` items: per-schema keys, any of 0–51, sparse.
- `pub schema enum E : category(...) { V(S), ... }`: a sum over schemas, dispatched by each
  variant's full code. One schema may be a variant of several sums; the category is not
  checked against the codes.
- `logosc --emit-idl --cxx` (logos-idl, ADR 0064 I4) generates, per schema, a view class over
  the tiny map (`view(Object)` checked by code and required keys, a getter and a setter per
  field, `make`), and per sum a class with `kind()`, `get_if<T>()` and an exhaustive
  `visit(f)`: a handler missing for a variant is a compile error naming it. `Option<T>` is
  `std::optional`, `&str` a `string_view`, `WRef<S>` the schema's or sum's view,
  `WSeq<T>` a `logos::idl::Seq<T>` over an array.
- `peg_gen_cpp`'s `%schema` mode builds typed nodes from a grammar's `%schema` block and
  `--check-schema` checks the block against the items. Its image is not today's: no key 0, no
  `SRC_LINE`, no `SRC_SPAN` (only an opt-in offset `soff`), tokens of some names decoded in a
  `WAny` field, an empty repetition not written, no map spreads, and the mode is per grammar
  (Logos session, 2026-12-22).

## 2. Decisions

- **I1. Views first, the grammars' mode later.** The items describe the tree the `%nodes`
  parsers build today: a schema per node, its code `CAT_AST | N`, each field at the
  grammar's `%fields` key and typed by what the grammar writes there (`&str` a token, `WRef`
  a node, `WSeq` a repetition, `Option` what an alternative may leave out). The views
  generated from them read today's trees as they are. A reader moves to the views without
  any change of the parser or of the image.

  The grammars move to `%schema` mode later, each when its reader is rewritten anyway
  (`sql.peg` with M4, when `sql_lower` becomes the normaliser). They need from
  `peg_gen_cpp` the `SRC_SPAN` encoding, an undecoded token type and a repetition always
  written (asked of Logos, 2026-12-22); until then `%schema` mode would change every reader
  twice. Logos dev has them since 2026-12-22 (merge 368e6e5a9: `span`, `tok`, `$...` to
  `WAny`; `peg_gen_cpp` only, not `peg_gen_logos`), under 0.198.0: a grammar moved to
  `%schema` mode will need a Logos version after it, asked for then.
- **I2. The items are checked against the grammars.** M0's exit "the grammars checked against
  the items" is a `--check-schema` for a `%nodes` grammar: for each alternative's `CODE: X`,
  the item of code `CAT_AST | X` exists and holds every field the alternative writes at its
  `%fields` key (Logos dev, 2026-12-22; the ctest `sql.ir.grammars`, R2). The views also
  check at run time: `view` refuses a node of another code or without a required field,
  and the reader reports it (`XX000`).
- **I3. The generated views are kept in the tree.** `lib/ir/<name>.logos` holds an IR's
  items; `lib/ir/<name>_ir.hpp` is what `logosc --emit-idl --cxx` makes of it, committed, so
  that a build needs no `logosc` (the Logos package exports `peg_gen_cpp`, not `logosc`).
  The `sql-ir-update` target regenerates them; `sql.ir.fresh` (ctest, when `logosc` is found)
  fails when one is stale. The module `sql-ir` is `lib/ir`; its C++ namespace is
  `memoria::sql::ir::<name>` (the items' package).
- **I4. Dispatch is the sums' `visit`.** A reader switches over a node's kind with the
  generated sum's `visit` and a handler per variant, not over raw codes, so a node type
  added to an IR fails to compile in every reader that does not handle it (A4, Q5).
- **I5. Owning views (Q1).** The views are owning: each copy of one adds to its document's
  holder count. The cost is measured on the first reader (section 4); borrowed views are
  asked for only if a profile shows the counts.
- **I6. Logos's minimum.** The generated views need `logos/idl/runtime.hpp` with the sums
  (Logos f369b4ade, 2026-12-21), after the last version bump. Memoria's minimum moves to the
  first Logos version that has them when the first reader uses them (asked of Logos: a bump,
  or a feature macro to probe). Done 2026-12-22: Logos 0.198.0 is the first with the sums
  (and `LOGOS_IDL_SUMS`), and Memoria's minimum became 0.198.0 (0.199.0 since 2026-12-25, for the views' `set_field`; `cmake/LogosWrit.cmake`); a probe
  would not help, since the readers cannot do without the sums.

## 3. Steps

1. **R1. jsonpath.** `lib/ir/jsonpath.logos`: 26 schemas, the sums `Expr` (a predicate or
   an expression, 17 variants) and `Accessor` (a chain's step, 7). `lib/types/jsonpath.cpp`'s
   reader reads the parse through `jsonpath_ir.hpp`: `Path::view` of the root, `visit` over
   `Expr` and `Accessor`. `sql.ir.fresh` in ctest. The probe `jsonpath-in` (sql_bench).
2. **R2. The check of the items against the grammars** (I2). Built 2026-12-22: the ctest
   `sql.ir.grammars` runs `peg_gen_cpp GRAMMAR --check-schema ITEMS` for jsonpath.peg and
   datalog.peg (`cmake/SqlIrCheckGrammars.cmake`): an action's node with no item at its
   code, or a field the action writes that its item lacks, fails it with the rule and the
   field named. Logos added `--check-schema` without a new version number (dev, merge
   368e6e5a9; still 0.198.0), so the probe is `peg_gen_cpp --help`: a `peg_gen_cpp`
   without it skips the test (exit 77), and the minimum stays. sql.peg joins it with R4.
3. **R3. datalog.peg's IR** and `lib/front/datalog.cpp` on its views. Built 2026-12-22:
   `lib/ir/datalog.logos`, 43 schemas and eight sums (`Item`, `Expr`, `Literal`, `Term`,
   `Qual`, `TypeBody`, `TypeParts`, `AggBody`).
   - The grammar's `LIST` is one node type whose elements are of the kind its place says
     (the names of a `.decl`, its attributes, an atom's arguments): its schema holds
     `WSeq<WAny>`, and the reader views each element as the schema its place says. The
     schemas reached only that way (`Attr`, `IoParam`) are exported by name, or
     `logos-idl` would not generate them.
   - The reader's generic helpers over raw trees (`list`, `name`, `qname` of any shape)
     are gone: each place reads the type it holds, and a node type added to `Item`,
     `Expr` or `Literal` fails to compile until the reader handles it.
   - A view's `&str` getter is a `string_view` into the parse: what keeps one (a
     qualifier's name) keeps it, not a copy.
   - Not measured: a program's parse is not on a statement's path.
4. **R4. sql.peg's IR**: the items of its ~300 nodes, generated from the grammar by a script
   once and kept by hand after, checked by R2; sums by role (statements, expressions, table
   references, ...). Its reader moves to the views in M4. Built 2026-12-22, without the
   sums:
   - `lib/ir/sql.logos`: 238 schemas, one a node some action builds (every `%nodes` entry
     is). Made by `scripts/sql-ir-items.py` (a reader of the grammar's rules: what each
     action writes at a field is typed by what the grammar captures there, a fixed point
     over the rules), kept by hand from now on.
   - A field is `&str` (a token, a string constant), `WRef<S>` (a rule whose alternatives
     build one node), `WSeq<T>` (a repetition, `$...`), and `Option` when an alternative
     of the node leaves it out or captures it with `?`. A field of more kinds is `WAny`
     (141 of 994): the sums by role that type them are made with the reader, in M4, where
     each place says what it reads.
   - Checked two ways: statically by `sql.ir.grammars` (R2), and by a law on what the
     parser builds, the unit test `sql ir: the parse's items describe every tree of the
     regression inputs`: the 23,476 statements of `tests/pgdiff/inputs` that the engine
     parses, each node of its item's code, its required fields there, no key its item
     lacks, every value of its field's type. It reads the items from `sql.logos` itself
     (not the views), in 0.4 s; 230 of the 238 items and 924 of the 994 fields occur.
   - The views (`sql_ir.hpp`, about 1 MB; they compile) are not kept in the tree yet,
     against I3: no reader includes them before M4, and the items will change with the
     sums. `sql` joins `MEMORIA_SQL_IRS` with the first reader.
5. **R5. L3 and the stored trees' schemas** (M2's), with `ORIGIN` and the source map.

## 4. Costs

The probe `jsonpath-in` (`scripts/perf-probe.sh build/release/benchmarks/sql_bench
jsonpath-in 100000 5`): a path cast to `jsonpath` a row, so the parse and the read of its
tree a row. Before R1 the reader took fields with `tom::get`; after it, through the views.

| Probe | Before (`tom::get`) | After (views) | Change |
|---|---|---|---|
| jsonpath-in | 18,604,733,433 | 18,272,353,545 | −332,379,888 (−1.8 %) |

The median of 5 runs, spread 0.29 % and 0.25 %; about 186k instructions a row before, 183k
after. The views cost no more than the raw reads: the holder counts they add are fewer than
the instructions they save, `tom::elements`'s vector of a chain's accessors among them. Q1
stays closed.
