# One query engine

**Status:** draft 2026-12-31, QC1 and QC2a built 2026-12-31, QC2b and QC2c built 2027-01-01, QC3 (a to d) built 2027-01-01 (section 9). The user's direction: SQL and Datalog are two syntaxes of one engine, batch and incremental are two modes of it. SQL's tables are Datalog's relations, and a program needs no declaration of them. It goes on from [sql-architecture-design.md](sql-architecture-design.md) (L4 as the one logical algebra) and replaces the `Program` node of [sql-datalog-views-design.md](sql-datalog-views-design.md).

## 1. What is one today, and what is two

| | SQL | Datalog |
|---|---|---|
| names of relations | the catalog, the search path | `.table t(a, b)` for each table, in the program |
| columns | by name, those that are needed | by place, those that are declared |
| logical form | L4 | a rule is L4 too (`lib/datalog/dl_l4`), but **a program in a query is one node, `Program`, with its text in it** |
| planner, operators | `row_planner`, `exec` | the same, for each rule by itself |
| a base table in a plan | `Get`, by an index or a scan | a copy of the whole table in memory (`exec/relation.hpp`) |
| recursion | `LetRec` of one binding, `PK::recursive`, with spills | rounds driven by `DatalogEngine`, without `work_mem` |
| values | SQL's types and NULL | five kinds; SQL's others as domains; no NULL |
| the incremental mode | a query's L4 to the rules of the circuit (`lib/views`) | the program's rules to the circuit |

So the operators are shared, and what is around them is not. The `Program` node is where it parts: the planner cannot look into it, and it cannot look out.

What that costs, `t` of 200,000 rows with a primary key `a`, `u` of two (`build/dev`, a memory store, the second of two runs):

| | |
|---|---|
| SQL: `select t.a, t.b from u join t on t.a = u.a` | 0.15 ms, `Bind Join`, `Index Scan t (a)` |
| `r(a, b) :- u(a), t(a, b).` | 159 ms, `Scan t` |
| the same with `where a = 5` from outside | 0.7 ms: magic sets (`asked.cpp`) read the tables by their indexes |

### Who reads what today

- **A program in SQL** (a view, FROM, a module's rules in the batch engine): all rows of each `.table`, into memory.
- **An incremental view**: the storage tells the circuit of each changed row. The circuit keeps the columns it reads.
- **A module's rules in a machine**: all rows are given for the call.
- **An actor**: no tables of the database. It has messages and its state ([reeve-state-design.md](reeve-state-design.md)).
- **Other containers**: `tables::ctr_relation` makes a relation of a Map, a Set, a Multimap or a Vector, `Database::attach` gives it a name in SQL, with a search by key and by range. Only C++ can do that. A `.table` is bound like any FROM, so it should do there too, but no test says so.

## 2. Tables without declarations

```
create view late as datalog $$
    late(o, city) :- orders(id: o, customer: c, due: d), customers(id: c, city: city), d < date '2026-12-31'.
$$;
```

- **A name in a body** is looked for among what the program has: its heads, its parameters, its instances' relations. Then it is a relation of the catalog: a table, a view, a partitioned table, an attached relation, by the search path, or `crm.orders(..)`. A name that is neither is an error that says where it was looked for.
- **What the program has comes first.** A table that is made later cannot change a program by its name: names are bound when the view or the module is defined, to the table's RID, as in SQL.
- **Columns by name**, `orders(customer: c)`, in any order and as many as are wanted. By place too, `t(a, b)`, and then all columns have to be there: a table that gets a column would change the program without a word. A relation that rules derive can be read by names as well.
- **`.decl` is not needed** for what is derived. The types follow from the rules, as they do in a module's rules now. It stays for what says more: `key`, `open`, `least`, `demand`, a type that is to be held.
- **`.output`** is not needed where there is one head that no other rule reads, or one of the view's own name.
- **`.table` stays** as a word, for a name of its own and for programs that have it.
- What is stored names tables and columns by RID and number, so renames are followed and what depends on a table is found, as today for `.table`.

**NULL.** A variable stands for a value. So `orders(customer: c)` is true of the rows that have a customer, which is what `c = c` does in SQL's WHERE. `orders(id: o, customer: null)` asks for those without one, and `_`, or a column that is not named, for either. Today a column that may be NULL is refused until the program says `not null` or `or 0`. The reason was that rows vanish without a word. With columns by name a row is a set of facts about it, and a fact that is not there is no row that vanished. `.table` keeps its rule.

**Types** are SQL's. `number` and `symbol` are names for `bigint` and `text`. What the circuit keeps words of is its own matter, as it is for SQL's views today.

### How it is built

The binder completes the program to the one of today: a `.table` for each name of the catalog, a `.decl` for each relation without one, an `.output`. They stand behind the program's text, and its atoms are changed in place. The planner, what the store keeps, a dump and the circuit see nothing new. `complete_program` does it (`lib/front/datalog_names.cpp`), `Binder::completed` gives it the catalog.

- **The grammar**: an argument of an atom is `column: value`. The column is a word or `"a name in quotes"`; a word of the language, such as `count`, needs the quotes. An atom has all its arguments by name or all by place. In a head names tell which columns of the relation get the values. `fact r(..)` takes them by place only.
- **Which name is meant**: first what the program declares or derives, then the catalog, in small letters as in SQL. A `WITH` around the program counts as the catalog.
- **NULL**: each set of wishes about NULL is a `.table` of its own, `orders`, `orders_2`. A column that is bound is `not null`. `customer: null` is a new word of `.table`, `customer null`: the rows without a value. `_` goes from the atom.
- **Counting**: `count`, `sum`, `mean` and `pick` over a table read its primary key too, so equal values of two rows count twice, as in SQL. Without a key they read all columns. If one of those may be NULL, the program is refused, and the hint says to derive a relation first. QC2 takes this away.
  Until then a view that counts rows by a primary key goes on with its columns when the key is dropped.
- **`DROP NOT NULL`** of a column that a program reads is refused, as with `.table`, and the hint says what to write. A view of SQL would not mind;
  after QC2 a program does not either.
- **Types** of what is derived are inferred by the rules for a module's rules. What cannot be inferred is 42P18. The columns have the names that a head gives them, or else those of the head with the most variables.
- **Output**: `.output`, or the relation of the view's name, or the only head that no other rule reads. If there are several, 42P16 names them.
- **Places of errors** are turned back from the completed text to the written one.
- **`null`** stands in an atom of a table only. Anywhere else it is an error, as it would be a variable of that name.
- **Components** (`.init h = c.C<..>(orders)`) take a relation of the program, so a table goes to them through a rule or a `.table`.
- **A module's rules** look the names of tables and columns up in the catalog when the module is defined (not with `check_function_bodies` off,
  as in a dump, which makes functions before tables), and again at a call. The batch engine gets the program with its names. The machine gets a completed one and reads its tables by queries. `reeve_uses` shows the tables and the columns. Rules of an actor refuse them.

## 3. A program is L4

The binder takes a program as it takes a query, and gives L4. There is no `Program` node, and no text at the run.

| Datalog | L4 |
|---|---|
| an atom over a table | `Get` with its columns, in the rule's conjunctive block |
| a rule | the block, `Map` for computed values; `Reduce` and an anti `Apply` as `dl_l4` makes them now |
| a relation with several rules | `Union`, then a set |
| one that is not recursive and is read once | its plan in the place where it is read |
| one that is read more than once | a binding that is computed once, as a `WITH` |
| a recursive stratum | **a `LetRec` with a binding for each of its relations**, merge `set` |

What follows from that, with what SQL has already:

- Indexes, hash joins, statistics and conditions passed down work across the border, since there is none.
- `EXPLAIN` shows one plan.
- Rights, row level security, snapshots and partitions come with `Get`.
- The same table in the query and in the program is one table.

**The executor** has to learn a `LetRec` of many bindings with the rounds of Datalog: in each round a rule runs once for each of its recursive atoms, over what is new in that one. This is what `DatalogEngine` drives now, and it becomes an operator. `Relation`, a set with indexes that are made on first use, is the memory of a binding. It gets `work_mem` and the spills that `PK::recursive` has. SQL's `WITH RECURSIVE` runs by the same operator then, and can have several bindings.

**A condition from outside** is passed into a recursion by magic sets. That is a rewrite of Datalog's trees today, and becomes one of L4. Until then a program that is asked keeps its way by `asked.cpp`.

**`DatalogEngine`** stays as an interface for `deem` and the corpus: it parses, makes the L4, runs it. Facts and input files are the rows of bindings.

## 4. The incremental mode

- **One way into the circuit**: L4 to its rules, for both languages. Datalog's rules go in by their trees now.
- **Deem's words** (`key` with `.over`, `least`, `open`, `may`, `gap`) are turned into plain rules by `circuit::Machine`. That belongs in front of the circuit, as a rewrite of the program. Then views and modules have them, and a module's rules need no machine of their own for them (RD5 makes one for each call).
- **The machine** keeps what makes an actor: events, states, timers, phases, actions, going back. Its states are tables of SQL that it keeps.
- **Tables that the circuit keeps a copy of.** A join of an incremental view keeps its columns of both tables. Where a table has an index by the join's key, the circuit could search the table as it was before the statement.

## 5. Laws

- **Q1. One answer**: a program in today's way and by section 3 gives the same rows, over the corpus (`tests/datalog/as_views.py`) and random programs.
- **Q2. Two syntaxes**: a query written in SQL and as rules gives the same rows, for random conjunctive queries with negation and aggregates; and for joins over base tables the same plan, which `EXPLAIN` shows.
- **Q3. Two modes**: V1 of the views, as now, for programs without declarations.
- **Q4. Names**: tables made, renamed and dropped after the definition, and a search path that changes, do what they do to a view in SQL.
- **Costs**: the first two lines of the table in section 1 are to be about the same. What the corpus costs is not to grow. The queries of SQL cost what they do.

## 6. Steps

1. **QC1. Names and columns.** Relations of the catalog in rules, `t(col: x)`, NULL, inferred types and output; in views, FROM and a module's rules. The program becomes the one of today with a `.table` for each name that was found, so this step is the front end's and the binder's alone. Q4.
2. **QC2. Rules read tables.** `Program` goes for programs without recursion: they are L4 through and through. Q1, Q2, the costs of section 1.
3. **QC3. Recursion.** `LetRec` of many bindings and its operator, `work_mem`; the `Program` node and its interface go. Magic sets over L4.
4. **KT1 to KT3**, an actor's state once ([reeve-state-design.md](reeve-state-design.md)). It does not wait for QC3. The state is then a table for both syntaxes.
5. **QC4. The circuit from L4** for both languages, Deem's words as a rewrite.
6. **QC5. The circuit over the tables' indexes.**

An actor's rules read no tables of the database at any of these steps: a replay would see others.

## 7. To be settled on the way

- **Equal rows.** A table without a key can have a row twice. What a rule derives is a set, so it does not matter there. Inside `count` and `sum` it does, and Datalog says that a relation is a set: the atom is made distinct, unless a key of the table is among its columns.
- **Floats and numerics**: a program knows no -0 and no zeros behind a numeric. Comparisons are by value in SQL as well, so an index gives the same rows; what comes out has to be looked at.
- **Which containers of a store** SQL should be able to name, beside tables. A question for the user, after QC2.

## 8. QC2 in detail

What was looked at first (2026-12-31): SQL's planner passes a condition from outside through `DISTINCT`, `UNION`, a cast and a `WITH`, and finds the
index below them. A `WITH` is always put in the place where it is read, `MATERIALIZED` too, so one that is read twice runs twice.

**The way.** The binder writes the L4 of a program without recursion itself, by the makers that SQL's own queries go through (`make::block`,
`make::aggregate`, `make::distinct`). Rights, snapshots, partitions, row security and indexes come with the tables' plans, and nothing of the planner
is written a second time. (A text of SQL in between was the first idea. It would need names for what has none there: Datalog's functions, comparisons
of texts by their bytes, witnesses of an aggregate.)

| Datalog | L4 |
|---|---|
| a relation | `UNION ALL` of its rules, `Distinct` over it; its constant facts one `Values` |
| a rule | a block of its atoms, as the FROM and the WHERE of a SELECT; a projection to the head |
| an atom over a table | the table itself: what `.table` reads is opened into the rule's block |
| a variable in two places | `=` of the columns, in their own types, so that an index serves |
| `!r(x, _)` | `NOT EXISTS` |
| `x < y` of one kind | SQL's, a text by its bytes |
| arithmetic and the functors | Datalog's own functions, `BK::dl`: an integer wraps, a functor that has no value drops the row |
| `n = count : { .. }` and the others | a lateral unit with Datalog's aggregate; a table without its key is made distinct first |
| `x = range(a, b)` | a lateral unit, a `FlatMap` of a range |

**Values.** A variable has the type of its column. It becomes the program's (an integer a `bigint`, a date a word) where a functor takes it or a head
gives it out. What comes out is as before: no -0, a numeric without zeros behind it.

**A relation that is read more than once** is computed once, unless a reader asks it for some of its rows by a condition that an index finds. Then
this reader has the relation's plan for itself, by the condition, as `WITH` has now. L4 says it by a `LetRec` whose bindings have no step, with a body.
The executor keeps the rows, in `work_mem` and then in a spill.

**A relation in a frame.** An aggregate over `q(a, _)` is run for each `a` outside. Where `q`'s rule finds `a` by an index of a table it reads that.
Where it does not, `q` would be computed again for each `a`. The statement keeps its rows then, with an index of its own, as it does for a table (P3
of [sql-plan-conditions-design.md](sql-plan-conditions-design.md)). This holds for SQL's subqueries over views as well.

**What stayed with the `Program` node** until QC3: recursion, `choice-domain`, `autoinc()`, `ord()`, which count in the order of the run, and records.

**Laws.** Q1 with a switch that takes the old way: the corpus, and random programs of atoms, negations, constraints, aggregates and several rules over
tables with indexes, equal rows, NULLs and each type. Q2 for the joins: the rule and the query give one plan.

**Steps**: QC2a the rules, QC2b the relation read more than once, QC2c the costs, and the document of what came out.

### QC2a, how it is built

`ProgramQuery`, `lib/analyze/program_query.cpp`. `Binder::program` reads and checks the rules as before, asks `ProgramQuery::reads`, and binds the
program as a query or leaves the `Program` node.

- **No `Distinct` where a key says so.** A rule's rows need none when all that its body binds follows from the head: an atom over a table whose key is
  known has one row at most, a relation has one when all its columns are known, `x = e` gives one value. So `r(a, b) :- u(a), t(a: a, b: b)` over keys
  has the plan of the join. Keys are seen through a view that is a SELECT of a table's columns. A UNIQUE key is enough, NULLs or not, since a column that is read as a value has none in the rows that are read.
- **Equal rows of a table** without a key are made one before they are counted by an aggregate, and where they would multiply the rows of another atom.
- **A value is written where it is used**, up to eight nodes of an expression. A larger one is computed once, in a lateral unit, so that a chain
  `b = a + a, c = b + b, ..` stays as long as it is written.
- **A constant narrows to its column's type** where it is a value of it, as in SQL: `t(a: 7)` over an `int` asks the index of `int`.
- **What stays with the engine of its own** besides the list above: a `range` that stands elsewhere than beside
  `=`, a nest of more than 64 relations.
- **The keeper of incremental views** sees programs whole (`Binder::programs_whole`): the circuit takes rules, until QC4.
- **The switch** of law Q1: `Binder::programs_by_engine`, or `MEMORIA_SQL_PROGRAMS=engine` in the environment.

Law Q1 is `tests/unit/sql_program_query_test.cpp` (one of each construct over every type, 1200 random programs) and `tests/datalog/as_views.py`, which
compares Soufflé's corpus as views with what `deem` gives, and says for each view how many of the questions to it found a query. Law Q2 is in the first
of them.

Found on the way, both wrong before: `x = range(..)` with an `x` that is bound already, by another atom or by a condition from outside, was an error of
the program's engine ("gives several values") and is now a condition on `x`. An aggregate in a rule's head over an undeclared table was an internal
error (QC1) and has the message that it had over a declared one.

### QC2b, how it is built

- **In L4** a program is a `LetRec` with a body when a relation of it has several readers: one binding for each such relation, without a step, seen by
  the bindings after it and by the body. A reader is a `Get` of the binding's number. So the tree is as long as the program, however many ways lead to
  a table: forty relations, each of which reads the one before twice, are forty bindings.
- **A reader with a condition of its own** (`Want`) gets the relation's plan for itself when an index finds its rows, for sixteen readers of a relation
  at most. The others read one plan, `PK::kept`. EXPLAIN shows it as `Relation q (kept)`, and `as above` at the next place.
- **The rows kept** (`lib/exec/kept.hpp`, `KeptRows`) are in memory and go to a spill past `work_mem`. `WITH RECURSIVE` keeps its rows by the same class.
- **In a frame** an input that is no table, gives the same rows each run and has an equality with the frame is kept with an index, pairs of a hash and a
  place, 16 bytes a row, within `work_mem`. The first run passes by without keeping anything, for it may be the only one. EXPLAIN: `Kept Rows
  (statement's index: a)`.
- **Without an equality** the rows are kept too, and each run reads all of them, when they are dearer than a scan. An inequality with the frame,
  `q(b, m), b < a`, goes down into tables and their joins, and not into what has a group or a subquery in it: the rows would be others for each `a`.
- **An equality comes before a range** whose bounds are the frame's: `count : { t(a: c, b: b), c < a }` makes an index by `b` of its own and does not
  read half of the table by the key `a`.
- SQL's subqueries over views have all of this, since it is the planner's. What a `WITH .. AS MATERIALIZED` asks for is not done: L2 does not keep the word.

Milliseconds on `build/dev`, 4000 rows of `t` and 12 000 of `e`, for each row of `t`:

| | QC2a | QC2b | the programs' engine |
|---|---|---|---|
| `!q(a)`, `q` a computed column | 1304 | 6 | 7 |
| `count : { q(a, _) }` | 7708 | 13 | 8 |
| `count : { t(a: c, b: b), c < a }` | 2570 | 12 | 4 |
| `count : { q(b, m), b < a }`, `q` with a sum (2000 and 6000 rows) | 1812 | 65 | 43 |

**Found on the way**, by random programs that read relations several times and by the corpus:

- A name that is the aggregate's result and a variable within it, `y = max z + y : { .. }`, had the variable's value (QC2a).
- A program asked by a value of such a name passed the value into the aggregate and lost rows: `r(x, n) :- t(x), n = count : { n = range(x, 2) }` with
  `WHERE n = 3`. The same in the circuit, for relations on demand (`lib/demand.cpp`, `chosen_in`).
- SQL's own: the hash table that a correlated subquery's join keeps over its runs (P5) was kept also when the key of its side reads the outer row,
  `(SELECT .. FROM c JOIN b ON b.y + a.x = c.z) FROM a`. Wrong rows from the third outer row on.

### QC2c: the costs, and what QC1 left

1. **A range from outside.** `WHERE x < 7` over a program, `x` an `int` column given out as a `bigint`, reads all rows today; `x = 7` is found by the
   index. Two ways down are there already, and both learn of `<`, `<=`, `>`, `>=` and `IN`:
   - a condition that moves into a view's block is written over what the column is there, a wider integer of a column as well, and a `varchar` as a `text`;
   - a wish (`Want`) goes through `DISTINCT`, `UNION` and the keys of a group. The condition stays where it is too: a wish only says which rows are
     needed. One whose value is the frame's does not go as a wish, for rows that are kept over the runs of a frame must not depend on it.
   A relation that several rules read is not planned anew for a range. A range may be most of the rows, and they are computed for the others anyway.
   All of it is the planner's, so SQL's views gain the same.
2. **Counting a table without a key.** Rows are told apart by all columns, and one that may be NULL has no value to give. Such a column is read as two:
   its value or a constant, and whether it has none. `.table t(a, b or 0, b as x is null)` says it, a word that programs may use themselves. The engine, the
   circuit and the planner then see columns without NULL, and equal rows are made one as before.
3. **`DROP NOT NULL`** stays refused for a column that a program reads. The view could say `not null` of each column from the start. But atoms that read
   other columns of a table would then be relations of their own, and the circuit would keep the table's rows once for each. QC4 can take it up, when the
   circuit has L4.
4. **An index that a statement makes for itself goes to a spill** past `work_mem` (`lib/exec/places.hpp`), sorted runs merged to one, and the hash of
   each 128th pair stays in memory. It was given up there, and each run read the whole input: 262,144 rows fit in 4 MB, and with 300,000 rows
   `n = count : { k(g: x) }` for 100,000 values of `x` did not end in a minute. The programs' engine, which has no `work_mem`, takes 0.3 s.
5. **An aggregate for all rows outside at once.** One run for each row outside costs a search and the reading of its rows by their numbers, 10 µs
   for three rows of a table, where the programs' engine takes 3. Where the aggregate's own atoms give the values that it is asked for, it is also one
   aggregate with a group for each of them, joined to the rows outside by these values:

   | | |
   |---|---|
   | for each row | `Apply`, as now |
   | at once | rows outside `LEFT JOIN` (the body `GROUP BY` the values), and for no group 0 (`count`, `sum`) or no value |

   A program's `Apply` in L4 has both (`groups`, `vals`, `none`), and the planner takes the second when the rows outside times eight are more than the rows
   of the aggregate's tables, as it does where it chooses between an index and a hash join. An aggregate before it is one row for each of those outside and does not change their
   number. A few rows outside keep the index. What is compared other
   than by `=`, `c < a`, stays with the first way. A relation that an aggregate reads is a binding then, since it is written in both.
   SQL's own correlated subqueries have one way still: the binder would have to find the equalities in a query that is bound already.

**How it is built.** `Want` (`lib/exec/row_planner.hpp`) is a condition on a column with or without one value. `Places` (`lib/exec/places.hpp`) is the
index, for a table's scan and for rows kept. `ProgramQuery::groups` writes the second form of an aggregate, no deeper than three aggregates within one
another: each level would double the text. The plan that is not taken reads nothing, so a relation that only it reads is not kept (`readings_` in
`lib/exec/l4_row.cpp`). A `pick` keeps the first way, for it draws by a number that is made outside. EXPLAIN shows the second as `Hash Left Join` over
`Aggregate (1 keys ..)`.

Millions of instructions, `build/release`, `scripts/perf-probe.sh build/release/benchmarks/sql_bench PROBE`, 100,000 rows of `a`, 30,000 of `k` without
an index, 10,000 values asked for:

| probe | | a query | the programs' engine |
|---|---|---|---|
| `rule-join` | `r(x, s) :- c(k: x), a(id: x, s: s)` | 19 | 478 |
| `rule-count` | `n = count : { k(g: x) }` | 284 | 518 |
| `rule-count-kept` | the same over a relation | 243 | 459 |
| `rule-sum` | `n = sum y : { q(x, y) }` | 244 | 473 |
| `rule-max` | `n = max y : { k(g: x, id: y) }` | 233 | 429 |
| `rule-not` | `!q(x)` | 224 | 314 |
| `rule-range` | `WHERE x < 1000` from outside | 12 | 403 |
| `sql-count` | SQL's `(SELECT count(*) FROM k WHERE k.g = a.id)` | 640 | |

**Found on the way:**

- SQL's own: a condition above `DISTINCT ON` went below it, `SELECT * FROM (SELECT DISTINCT ON (b) b, a FROM t ORDER BY b, a DESC) q WHERE a = 300`, and
  gave a row that is not the first of its class. It goes down for the columns of ON only.
- Texts of columns with a collation were compared by it in a program that is a query, and by their bytes in the engine and in the circuit. They are
  compared by their bytes everywhere (`by_bytes`): a program's text is what it is made of. An index of a collation that tells all texts apart serves
  an equality still.
- The kinds of what rules derive were found in time that tripled with each aggregate within another (`Infer`): ten of them took 0.7 s, fourteen about a minute.

**Left.** `!q(x)` over an input whose index is in a spill is four times slower than the engine: it could be a join. A hash table that is larger than
`work_mem` is made anew in each run of a frame. `c < a` in an aggregate has one way.

## 9. QC3 in detail

What is there. `DatalogEngine` runs a stratum in rounds over `Relation`, a set of rows numbered as they came, with indexes that catch up. It copies the
tables first. `asked.cpp` makes of the program another one, which derives what a question asks for (magic sets), and that one is run by the same engine.
SQL's `WITH RECURSIVE` has an operator of its own (`PK::recursive`): one binding, which its step reads once, and only the rows of the round before.

### The recursion in L4

A stratum is as many bindings of the program's `LetRec` as it has relations. Each has the rules that read nothing of the stratum as its first rows, and the
others as its step. `group` is a number that the bindings of one recursion share. A `Get` of a binding within the steps of its group reads the relation
as it is, all of its rows. That is what the rules say, and L4 says no more: what is new in a round is the planner's matter.

### The operator

- **Variants.** A rule of a step is a block with some atoms of its group. For each of these atoms it has one plan, in which this atom reads the rows of the last
  round, the atoms before it all rows, and those after it the rows that were there before the last round. So a pair of rows meets once. (The programs' engine lets the
  others read all rows, and a pair of new rows meets twice.) A variant whose atom has nothing new does not run.
- **The order of a variant** is the block planner's. It begins with the new rows, as it does for a step of SQL's. A table with an index is then read by
  it, and for another one the hash table is made once and kept over the rounds (P5).
- **Another atom of the group** is found by the relation's own index, `PK::lookup`, which Datalog's rules use today.
- **The relations** are in the statement (`Ctx`), and the plan has numbers for them, so a plan that is kept for the next run has nothing of the last one.
- **Readers outside** (`PK::relation`) start the recursion when the first of them runs, and find rows by the relation's index too. Such rows are not copied into a
  `Kept Rows`.
- **EXPLAIN** shows `Relation path (recursive)` and below it the first rows and the steps, at the first place where the relation is read.

### A question to a recursion

`WHERE x = 5` above `path(x, y)`, or a join by `x` with few rows. Everything outside the recursion is a plan, and a condition goes down there by itself (`Want`). So
magic sets are needed for the group alone, and are made by the planner as it makes the variants:

- **A form** is a relation of the group with the columns that are known, `path[x]`. It has a relation for its rows and one for its questions.
- **A rule for a form** has the questions as one more atom, equal to the head's known columns. Each atom of the group in it is a form too: known are the
  columns that are equal to constants, to the question, or to columns of the atoms before it in the order that begins with the question.
- **What it asks**: for each such atom a rule that gives its form's questions, the block without this atom and without those after it.
- An atom that would be asked by nothing needs the whole relation. Then the question is not put, and the recursion is computed as a whole.
- **Questions add up.** The values of a frame are a new row of the questions' relation. If it is there already, the answer is there. If not, the rounds go on from
  where they stopped. So a join by many values computes nothing twice, as in `asked.cpp`.

`asked.cpp`, which has the whole program to rewrite, is not needed then: aggregates and negations that read what is not of the group are units of the
block.

### What counts in the order of the run

`choice-domain`, `autoinc()`, `ord()` and records keep the `Program` node until the last step. A choice is a condition on a row that goes into a relation, so it is a
property of the binding. The others are functions with a state, which the statement has (`Ctx::dl_state`). A relation that they make is a binding always, so that it is
computed once, and no question is passed into it.

### Rows that are a set

`r(x) :- n(x), e(x, _), d(_)` has as many rows as the product of what `e` and `d` have, and keeps one for each `x`. The programs' engine stops at the first match
of an atom that gives nothing to the rest of the rule. The planner does so for all: a plan's reader says that it takes the rows as a set (`as_a_set`), and the
plan goes down by what is read of each side.

- A join whose right side nobody above reads takes the first match of each left row, conditions included: `(first match)` in EXPLAIN.
- A left side that nothing is read of is one row: a `Limit` above it.
- The readers are the rules of a recursion, `DISTINCT` and the set operations without `ALL`, those of SQL's queries too.
- It changes nothing where an expression may differ from one time to another (`random()`), nor below an aggregate, a sort or a right join.
  Nor does it pass by an input that has such an expression in it, though nobody reads what it gives: a function that writes is called for each row.

- Where such a join reads a table by an index, and the index's columns are all of the condition (integers, texts, dates), the entry is the answer: the
  table's row is not read, `Index Only Scan` in EXPLAIN.

Found by the corpus: `existential` ran for more than three minutes as a product of 1.7 billion rows.

### Memory

The rows of a recursion are in memory, as are those that SQL's `UNION` has seen and the rows of the programs' engine. To bound them the set has to
be on disk, with an index that grows by each round.

Measured with 2 million rows of two integers, `work_mem` 4 MB: the rows take 125 MB, about 62 bytes each, in SQL's `UNION` and in a program alike. `UNION ALL`, whose rounds go to a
spill, takes 1 MB. PostgreSQL does not spill the hash table of its `UNION` either. A set on disk is not built: a question makes the sets small, and nobody has asked for a closure
that memory does not hold.

### Steps

1. **QC3a** (built). The recursion in L4, the operator, readers by index. Off by a switch until QC3b: a question to a recursion would have read more than before.
2. **QC3b** (built). Questions. The switch goes, and law Q1 covers recursive programs: the corpus and random ones.
3. **QC3c** (built). Choice, counters, records. The `Program` node is then only what an incremental view is given by (until QC4). `asked.cpp` and the running of
   programs in `lib/datalog` go from SQL. `DatalogEngine` stays for `deem`.
4. **QC3d** (built). Questions to SQL's `WITH RECURSIVE`. Memory, measured.

**Costs** to be met: for the corpus and the probes (transitive closure of a chain, of a random graph, same generation), instructions no more than the
programs' engine takes. It compiles the plans of a long recursion, so the operator does too.

### QC3a, how it is built

`lib/exec/recursion.hpp` and `.cpp` have the operator; `Lowerer::recursion` and `relation` (`lib/exec/l4_row.cpp`) make the variants and the readers;
`ProgramQuery::recursion` (`lib/analyze/program_query.cpp`) writes the group; `as_a_set` is in `lib/exec/row_planner.cpp`.

- **A join's side larger than work_mem** was read anew in each round. In a join that is run again (`keep_build`) it is now written once, and its rows are found by
  an index of places (`run_join_apart`), as `Kept Rows` are. It holds for SQL's correlated subqueries too.
- **Compiled code** takes a recursion's relation from the statement: the address of one that lives in a `Ctx` cannot be in a plan that is kept.

`benchmarks/sql_bench 100000`, millions of instructions, the query and the programs' engine:

| probe | query | engine |
|---|---|---|
| `rule-closure`: 400 nodes, 900 edges, by a relation | 555 | 671 |
| `rule-closure-twice`: the same by itself twice, 90 nodes | 948 | 1126 |
| `rule-generation`: a tree of 511 nodes | 289 | 483 |
| `rule-chain`: 100 000 rounds of one row, a table by its key | 928 | 761 |

The chain is the worst case: what a round costs to begin (about 9000 instructions, a third of them memory for its rows), and a table that is read whole by its index,
which the engine copies first.

### QC3b, how it is built

`Lowerer::asked`, `derive` and `add_rule` (`lib/exec/l4_row.cpp`) make the recursion for a question, one for each relation and set of known columns that the
statement asks by. EXPLAIN shows `Relation path[a] (recursive; asked by a)`, and `?path[a]` is the relation of its questions.

- **The order** in which a rule's values become known: the question's, then a table's with a column among them, and only then an atom of the group. So an
  atom is asked by as much as can be known.
- **Questions end.** A value that a rule computes from the group's rows is not asked (`p(x) :- p(x + 1), r(x)` would ask for 2, 3, 4 ..): a question has
  values of tables and of other questions. Where nothing else is known, all rows are computed, as without a question.
- **An aggregate of the rule** (a LATERAL of its block) is in the rule that asks where a condition on a table there reads it: `size(c: c, y: y),
  c = count : { .. }, p(y, v)` asks for the `y` of this count alone.
- **An atom that is asked what the rule was asked** (the left-linear `path(x, z) :- path(x, y), edge(y, z)` by `x`) has the rows of questions alone that were
  asked. The rule does not look at the question again.
- **A round of a question is taken for few rows** (16), so tables are read by their indexes. Of a recursion without a question nothing is known, 1000 rows, as
  elsewhere.
- **All rows that are there** answer by their index: an atom beside another one that reads the whole relation is not asked.
- A condition above a relation of the program goes to it as it does to a subquery. It went to the planner as one on a table did, which took the index of all rows.

- **A condition that is computed once** (`!g(_)`, a One-Time Filter) stopped the set from going down (`as_a_set`), since a subquery is not taken for the
  same each time. It is asked once whatever the rows are, so the set goes past it. The corpus's `existential` took two minutes, and takes 0.3 s.

Millions of instructions of the same probes:

| probe | query | engine |
|---|---|---|
| `rule-asked`: what is above one of 100 000 nodes of a tree | 0.29 | 1.26 |
| `rule-asked-by-row`: the same for each of 1000 rows outside | 222 | 325 |

The corpus gives the same rows as before: 111 programs of 144 are equal as views. The programs' engine is left with those that have records, `autoinc`, `ord`,
choices or subsumption, which QC3c takes.

### QC3c: what counts in the order of the run

Five things keep a program from being a query, and each has a place in one:

- **Records.** A record is a number that the run gives to its fields (`DlFn::pack`, `rec_field`). The statement has the table of them, so a record that is made
  in one plan is equal to the same one made in another. A field of `nil`, or of a record of another arity, is no value, and the row goes. A record never leaves
  the program: an output with one is refused, as before.
- **`ord(s)`** numbers a text when it is first asked for. The engine gave numbers to a program's facts first. What a program may count on is the same: one number
  for a text, another one for each, as long as the statement runs.
- **`autoinc()`** counts for each program of a statement from 0, so it has the program's number as a constant argument. Its other arguments are a column of each input that
  the rule has read before it. They are not looked at: they say that it is computed for each row of these inputs, after they are joined. A value made of it that is used more than once is
  computed once, by a LATERAL. The relation whose rule has it is a binding that is computed once, by whoever reads it, and is not asked.
- **`choice-domain`.** A tuple goes in when no tuple has its values of a key. It is a property of the relation, so such a relation is a group of its own in
  L4 (`Binding.choice`, the columns of each key) even if it does not read itself, and the operator of recursions asks before it adds a row. A question
  would change which tuple comes first, so its group is computed whole.
- **Nesting.** A program of more than 64 relations, each over the one before, would be a plan as deep. It stays with the engine, without questions, until QC4.

`lib/datalog/asked.cpp` and `ProgramQuestion`, `ProgramAnswers` in `lib/exec/exec.hpp` go: what they did is `Lowerer::asked`.

**Laws.** Q1 for records, and for `ord` and `autoinc` where the rows do not depend on the numbers. For a choice, whose rows depend on the order: each key has one
tuple, each tuple is one that the rules give without the choice, and none is missing that no key forbids.

**How it is built.** `ProgramQuery::whole` and `by_itself` (`lib/analyze/program_query.cpp`) say which relations are computed once; `Recursion::take`
(`lib/exec/recursion.cpp`) asks a choice's keys. EXPLAIN shows `Relation q (computed once)` and `Rows once (q by choice)`. The corpus has no program left that the programs'
engine runs, and 111 of 144 are equal, as before.

Millions of instructions, 100,000 rows:

| probe | query | engine |
|---|---|---|
| `rule-records`: a relation of records, read by their fields | 616 | 710 |
| `rule-choice`: `q(x, x / 4)` with `choice-domain y` | 257 | 340 |

Both were dearer at first (911 and 383): a value that may be missing was computed in the condition that asks whether it is there, and again where it is used. It is
not asked now where a constant other than 0 and -1 divides, nor where a comparison of the same value is among the conditions.

### QC3d: questions to SQL's WITH RECURSIVE

`WITH RECURSIVE .. UNION` is a recursion of one relation, and `WITH RECURSIVE .. UNION ALL` is one of a bag. Both run by `PK::recursive` today: a condition from
outside is asked of the finished rows. A view with the closure of a tree, asked for one node, computes the closure.

**What does not change.** Without a question `PK::recursive` stays. It gives each row on as it comes, and its rounds go to a spill. A query such as
`SELECT .. LIMIT 10` over an endless recursion ends by this, in PostgreSQL too, and it must go on ending.

**UNION with a question.** The binding is a group of one relation for the planner, and `Lowerer::asked` makes its forms, as for a program.

- It is taken where the step reads the relation as an atom of its own block. An outer join, a window or a subquery around it keeps the old way.
- The query must read no frame and have nothing volatile: the answers stay for the next question.
- **Rows go on as they come.** A reader that asks gives each new row of the relation at once; one that answers another question is refused by the reader's own condition. If nobody wants more, the rounds stop in the middle, and what the recursion has is
  dropped. The next question begins it anew. That costs no more than each question by itself.
- NULL is a value of a row here. It answers no question, and no join by an index finds it.

**A column that the step passes on.** In `SELECT boss, id FROM emp UNION ALL SELECT s.boss, e.id FROM emp e JOIN s ON e.boss = s.id` each row has the `boss` of the first row it
came from. So a condition on that column is asked of the first rows, and of nothing else: `s` with `boss = 5` is the recursion that begins with the rows that have it. It holds for equal rows
too, so for `UNION ALL`, and for ranges. The plan is `PK::recursive` as before, with the question in its first rows. A question by another column of a `UNION ALL` is not passed: the
number of equal rows would change.

**Laws.** The rows of a query over `WITH RECURSIVE` with a condition are those that the same condition gives when it is hidden from the planner, for constants, joins and correlated subqueries. A query with a
`LIMIT` ends whenever it did.

**How it is built.** `Lowerer::asked_union` and `passed_on` (`lib/exec/l4_row.cpp`); `RecursionSpec::streams` and `ask` (`lib/exec/recursion.cpp`), where the reader of a question is given the
rows as they are inserted; `same_each_run` says whether the answers may stay. EXPLAIN shows `Relation p[x] (recursive; asked by x)` for a `UNION`, and for a passed column the
index in the first rows of `Recursive Union All`. Where the same recursion is planned for all rows too, its step has two plans: the one for few rows is lowered apart. The tests are `tests/unit/sql_recursive_test.cpp`: each condition against the same one hidden by `coalesce(x, x)`, random queries too.

Millions of instructions, a tree of 100,000 nodes, what is above one of them (`sql_bench 100000`):

| probe | now | the condition hidden, as it was |
|---|---|---|
| `recursive-asked`: a `UNION` | 0.46 | 26,566 |
| `recursive-passed`: a `UNION ALL` | 0.54 | 25,256 |
| `recursive-by-row`: the `UNION` for each of 1000 rows outside | 212 | |

A CTE that a statement names twice is still two: each name has its own plan, and its own questions.
