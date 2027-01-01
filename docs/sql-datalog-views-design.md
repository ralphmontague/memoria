# Datalog programs as views

**Status:** draft 2026-12-25, approved for building 2026-12-26 (the user). **V-a is built** (2026-12-26; section 11 says how, and
where it differs from section 10), **V-b too** (2026-12-26; section 12, and where it differs from section 5). The questions of
section 9 are decided. Section 10 is the first step in the detail it was given with. **V-c is built** (2026-12-26; section 13), **V-d** (2026-12-26; sections 14, SQL, and 15, Datalog's types), **V-f** (2026-12-26; section 16), **V-e** (2026-12-26; section 17), and with it all steps of section 8. What the user decided is marked
**(user)**; the rest is proposed. It is the first use of the incremental mode **(user)**, before the machine of
[datalog-operation-design.md](datalog-operation-design.md), and takes the place of what
[sql-incremental-design.md](sql-incremental-design.md) left open for SQL's views.

## 1. What is decided

- SQL's dialect is extended for Datalog by **a special kind of view: a Datalog program, with a syntax of its own (user)**.
- Such a view can be materialized, as an SQL one can **(user)**.
- **DBSP runs the materialization of both kinds (user).**
- From before **(user)**: the option `WITH (incremental = true)`, and the view following at the end of each statement that
  changed a table it reads, inside the transaction.
- **One view gives one relation (user).** Programs with several outputs are the machine's.
- **Without the option a materialized view is PostgreSQL's**, filled by REFRESH, in both languages **(user)**.
- **A column that may be NULL needs a word in the program** that says what is meant, else it is an error at CREATE **(user)**.
- **Types come from the tables there are (user)**: a program names an SQL table by `.table` and does not declare it again.
- **The circuit is in memory at first**; keeping it in the store, K8, comes later **(user)**.
- **Its state is kept in special tables (user)**: section 5, "The state's tables".

This also answers who says whether a relation is kept or computed (operation design, Q5): the author, by the kind of the view.

| | SQL | Datalog |
|---|---|---|
| `CREATE VIEW` | computed in the query, as now | computed by the batch engine |
| `CREATE MATERIALIZED VIEW` | rows as of the last REFRESH, as now | the same |
| `... WITH (incremental = true)` | kept up to date by the circuit | the same |

## 2. The syntax

```sql
CREATE MATERIALIZED VIEW reach WITH (incremental = true) AS DATALOG $$
    .table roads(a, b)                          // an SQL table's columns, by name
    .decl reach(a: number, b: number)
    .output reach

    reach(a, b) :- roads(a, b).
    reach(a, c) :- reach(a, b), roads(b, c).
$$;

SELECT b FROM reach WHERE a = 1;
```

- **`AS DATALOG <string>`** stands where a query does. A query begins with other words, so the grammar has no conflict.
- **The program is a string.** Its `;`, `//` and `"..."` mean other things in SQL, and clients such as psql cut statements at a
  `;` outside quotes. An error in it has its place in the statement's text.
- **pg_dump needs no change.** It writes `CREATE VIEW name AS` and what `pg_get_viewdef` gives, less the last `;`. So
  `pg_get_viewdef` gives `DATALOG $$...$$;`.
- **The view's rows are those of the one `.output` relation**, its columns the relation's, or as named after the view's name. The other relations are
  the program's own and are not seen outside. A program that is to be shared is cut into views that read each other.

**`.table`** is new in the dialect. It names a table, a view or a materialized view, and the columns wanted, in the order wanted:

```
.table crm.orders as orders(id, customer as who, amount or 0, "Closed At" not null)
```

- The types are the table's **(user)**.
- An atom's arguments go by position, and a table may have thirty columns and get one more tomorrow. With the list the rules
  do not depend on either.
- Only the columns named are read and kept, so a table's wide columns cost nothing.
- Every name of an SQL object is in these lines. A rename is written into the line, and `DROP` finds its dependents.

- `customer null` (QC1) is for the rows that have no value there. The column is then `true` in the program.
- `customer as none is null` (QC2c) is for all rows, and says of each whether it has no value there.

**A program without `.table`** (QC1, [query-core-design.md](query-core-design.md), 2): `late(o) :- orders(id: o, customer: c).` names the table and its
columns in the rule. The binder writes the `.table`, the `.decl` and the `.output` that are not there, so what follows is true of it too, and
`pg_get_viewdef` shows them.

**It is a query.** The line above means `SELECT id, customer, coalesce(amount, 0), "Closed At" FROM crm.orders WHERE "Closed At" IS NOT NULL`, and
is made into one before the binder. So rights, row security, views of views, snapshots, renames and dependencies are those that
queries have, and nothing of it is written a second time.

**Refused in a view**, each with a message that says why: `event`, `state`, `timer`, `action`, `.phase`, `+r`, `-r`, `now` (a
machine's); `.input`, `.printsize` and an `.output` with parameters (files). An incremental view may not have choice-domains and
`autoinc()` either: the circuit does not take them.

## 3. Between SQL's values and Datalog's

**Sets and bags.** A Datalog relation is a set. A table without a key may have equal rows, and the columns named may be
equal where the rows are not. They are counted, and a row is there while its count is above 0. The circuit counts given facts like this
already.

**Types.** The program's types are `number`, `unsigned`, `float`, `symbol` and records. A cell of the circuit is a word of 64 bits.

| SQL | In a program |
|---|---|
| `smallint`, `integer`, `bigint` | `number` |
| `real`, `double precision` | `float` |
| `text`, `varchar` | `symbol` |
| `boolean`, `date`, `time`, `timestamp`, `timestamptz` | a type by SQL's name, a word, equal and ordered as in SQL (V-d, section 15) |
| `numeric`, `uuid` | by SQL's name, a symbol of the value; equal values have one (`1.0` and `1.00`) (V-d, section 15) |

A column of another type is refused at `.table`, with a cast in an SQL view as the way round.

The view's own columns are `bigint`, `double precision` and `text`. Records and `unsigned` may be used inside and not be put out: SQL has no type
for them.

**NULL.** Datalog has none, and in the engine a NULL drops the tuple wherever it appears
([sql-engine-design.md](sql-engine-design.md), 5.5). Rows that vanish without a word are a trap. So `.table` over a column that may be NULL has to
say what is meant: `amount or 0`, or `amount not null`, which leaves such rows out. Without a word it is an error at CREATE. A view's column may
always be NULL, as nothing says otherwise. `ALTER COLUMN ... DROP NOT NULL` of a column that a program counts on is refused.

**Rights.** Tables are read by the rights of the view's owner, as with SQL's views. Under an incremental view tables with row level security are
refused at first.

## 4. A computed view

The binder makes the view a relation of the query. When the query runs, the batch engine runs the program over the
transaction's snapshot, and its output is that relation.

The first version (V-a) computed the whole program each time, `WHERE a = 1` or not, and copied the columns it reads into the engine. This was right and
slow. Since V-f the condition is passed into the program (magic sets, K6d), and the tables are read by their indexes (section 16). A program
as a part of the query's own L4 is a direction: the row engine's `LetRec` has one binding today, and
Datalog's strata have many.

## 5. A view kept by the circuit

**One circuit a database.** Each incremental view is rules in it, so views share what they have in common, and one that reads another is
later in the order. `CREATE` and `DROP` are rules in and out (K3). The circuit belongs to who holds the writer; there is one writer, so there is
nothing to lock. It follows one branch.

**In a statement:**
1. `insert`, `update`, `remove` and `append_rows` of `Storage` append (row, +1 or -1) to the statement's changes, if some incremental view reads the
   table. The columns not named are left out, and a change that touches only those cancels.
2. At the statement's end, after the foreign keys' checks, the circuit makes a step.
3. The changes of the outputs are written into the views' tables, through `Storage` as well, so indexes on them follow.

Others see a view's new rows at COMMIT together with the change, from their snapshots. The step may be put off
until somebody in the transaction reads the view, or COMMIT. The rows seen are the same, and many
small INSERTs become one step. What does move is an error of the step, a limit reached: it comes at the read or the COMMIT and not at the
statement that caused it.

**Why not the machine.** The operation design puts a step after the client's commit, in a transaction of its own. A
view has no events and no actions, and its reader expects it to agree with its tables. So it is kept in the writer's transaction,
and the writer pays. It needs no queues, timers or delivery, which makes it the smaller thing to build first.

### Rolling back

The circuit is in memory, outside the store's transaction. What the transaction gave it is kept, and at a ROLLBACK, a
ROLLBACK TO, a statement's error or a failed commit it gets the same with the opposite weight, in one step. Law C2 says that this gives the same
tables back. It costs about as much as the steps did. A transaction that put its step off and rolled back pays nothing.

A step that is stopped halfway, by an error or `statement_timeout`, leaves a circuit of no use. It is dropped, the statement fails, and
the circuit is filled again. K6c would undo it instead.

### After a restart

(As V-b has it; since V-e the circuit's state is in the store, section 17, and the first write reads it.)

The views' rows are in the store, so reading them needs no circuit. The first write to a table that one reads does: the circuit is filled from the
tables. In K4's closures this cost some 10,000 instructions a derived row, so ten million rows are 10^11, half a minute with the writer held.
Better is to begin it at the open, over a snapshot, and give it the changes made meanwhile.

The way out of this is the state's tables, below.

### Memory

The circuit keeps the columns named of each table read, the partial matches, and the outputs a second time. For tables larger than memory
this does not work, so there is a limit, `incremental_work_mem`, with an error that names the view; the state in the store (section 17) did not change that. Reading a
table's own index in place of a copy of its columns is a later saving.

### The state's tables

(What was built is in section 17: runs as values and a journal, not a container a table, and not to be read as relations yet.)

**Decided (user): the circuit's state is kept in special tables.** It is the rule for a database's state already: what
changes with the database lives in its snapshot ([session-store-design.md](session-store-design.md)). They are written in the transaction that made the
change. When they are built is V-e, after the circuit in memory.

What there is to keep, from `Circuit::Impl`; all but descriptions, texts and fields is rows of 64-bit words:

| Table | Rows | |
|---|---|---|
| patterns | number, description | |
| edges | pattern, b, constants, b' | the net by constants and the kids follow from it |
| tokens | b, values | |
| waiting | relation, key, pattern, b, the other values | follows from tokens and edges |
| facts | relation, row; levels in a recursion | other orders of the columns are indexes |
| counts | relation, row, number of derivations | |
| given | relation, row, count | of relations that have rules too |
| aggregates | aggregate, group, part or row found, weight | |
| symbols, records | number, text or fields | |
| counters | the next b, rule, pattern, symbol, record | |

Nothing of a step in the middle is among them: a step is done before the COMMIT, and views have no budgets.

- **What follows from another table is a choice**: kept, it costs each step; not kept, it is made again at the start.
- **They are not the user's tables.** They cannot be written and are not in `pg_class`; pg_dump leaves them out, as a restore fills the circuit from
  the definitions. They can be read, as `msql_circuit.tokens` and so on: that everything can be looked at is R4.
- **They have the views' lifetime**: the last view that needs a row takes it along, by the same step that takes the rules out.

Two ways to lay them out:

| | Rows in an ordered container | Sealed runs as values (D4) |
|---|---|---|
| a step writes | a descent a changed row | its small batch, merges now and then |
| a step reads | containers, through the block cache | runs in memory, as now |
| state larger than memory | yes | no, unless runs are read by parts |
| ROLLBACK, a restart | nothing to do | the list of runs is read again |
| ROLLBACK TO on the OLTP store | its undo log has to have these rows too | the list as it was at the savepoint |
| the circuit's nodes | need batches made of a leaf's rows | as they are |

*Recommended: rows in containers*, as this alone takes away the limit of memory. It costs the most a step, so both are measured on
`machine_bench` and `recursion_bench` before one is built.

**What V-b has to respect**, so that it need not be made again: the nodes reach a table through `Arrangement`'s interface only; a number once given to a
b, a rule or a symbol does not depend on the process; the counters are in one place.

### The view's table

A change says which row goes, by value, and `Storage::remove` wants its RID. So such a view has a hidden index over all its columns, a hash of
them where they are wide.

### What fills it again

`TRUNCATE`, a column's change of type, `ATTACH` and `DETACH` of a partition, `REFRESH`. `DROP COLUMN` of a column named is refused, or drops the view with
`CASCADE`.

## 6. SQL's views in the same circuit

SQL's queries are L4, the circuit takes rules from Datalog's trees. What is to be written is L4 to the circuit:

| L4 | In the circuit |
|---|---|
| `Get` | a relation, the RID one of its columns: rows are then a set |
| `Filter`, `Map`, `Join` | a rule: conditions, computed values, matches |
| `Union` (ALL) | several rules with one head |
| `Reduce` | the aggregates of K2d; without aggregates, a set |
| an anti `Apply` | an absence |
| `OuterJoin` | the inner join, and a rule with an absence |

- **A bag is the count.** SQL keeps equal rows, and the circuit counts a row's derivations already: with RIDs among the matches the count is
  the number of times the row is in the result. Datalog reads whether it is above 0, SQL reads the number.
  (Section 13 does it otherwise: the RIDs are columns of the result, and rows stay a set.)
- **Scalars are SQL's.** The circuit's own functions are Soufflé's. SQL's expressions, with NULL and three-valued logic, have to be evaluated by the
  row engine's evaluator, called for a row, as the circuit does for what needs texts today.
- **What is not taken is refused at CREATE** (0A000), the construct named at its place, as decided before: LIMIT, windows, volatile functions and so on; `now()` too, but in a condition on the time ([sql-views-time-design.md](sql-views-time-design.md)).

This makes L4 the way into the circuit for both languages, in place of a planner that reads Datalog's trees.

## 7. Laws

- **V1. One answer.** A Datalog view gives the same rows computed, refreshed and incremental, and the same for SQL's.
- **V2. A view agrees with its tables** at the end of each statement, for random programs, queries and changes.
- **V3. What is undone leaves nothing**: after ROLLBACK, ROLLBACK TO or an error, the view and the circuit's tables are as before.
- **V4. A restart does not show**: with a crash at any commit, the views after it go on as without it.
- **V5. dump, restore, dump** gives equal dumps, renames of tables and columns before it included.
- **V6. A table that no incremental view reads costs what it does now**, within 0.1 % (`sql_bench`).

## 8. Steps

1. **V-a. The syntax and the computed view**: `AS DATALOG`, `.table`, the store, dependencies, renames, pg_dump; REFRESH. V1, V5.
2. **V-b. The circuit under the writer**: changes of tables, the step, the view's table, rollback, filling. V2 to V4, V6. **Built**, section 12.
3. **V-c. SQL's views**: L4 to the circuit; filters, joins, UNION ALL.
4. **V-d. SQL's aggregates, DISTINCT, absences, outer joins; the other types** in both languages.
5. **V-e. The state's tables** (K8): V4 without filling. **Built**, section 17; of the two layouts one, by what a step touches.
6. **V-f.** The condition passed into a computed view. In detail in section 16; built before V-e, as it needs nothing of it.

V-a is useful alone and touches nothing of the circuit. Section 10 has it in detail.

## 9. Questions

- **Q1. One output a view?** **Yes (user).** Several (`prog.reach`, `prog.stuck`) would make a view something like a schema, and SQL has no such
  thing. The machine will have several relations to show, and that is the place for it.
- **Q2. Does a materialized view without the option stay as PostgreSQL's**, filled by REFRESH? **Yes (user)**, for both languages:
  programs written for PostgreSQL count on it.
- **Q3. NULL in a column that a program reads:** an error unless the program says what is meant? **Yes (user).**
- **Q4. The circuit in memory at first**, with its limit and the filling after a restart? **Yes (user).** It shows what the state costs before it
  goes into the store.
- **Q5. `.table`, or `.decl` with a qualifier** that says each type twice? **`.table` (user)**: the types are the tables'.

## 10. V-a in detail

The syntax, a computed view, a materialized one with REFRESH. `WITH (incremental = true)` is refused until V-b (0A000).

### Grammar

- **`sql.peg`**: in `create_view` and `matview_stmt`, `KW_AS` is followed by a query or by `DATALOG` and a string constant (`'...'` or `$$...$$`).
  `DATALOG` is a word that is not reserved: a table or a column may still have the name.
- **`datalog.peg`**:

      table    := '.table' name ('.' name)? ('as' IDENT)? '(' tcolumn (',' tcolumn)* ')'
      tcolumn  := name ('as' IDENT)? ('or' constant | 'not' 'null')?
      name     := IDENT | STRING                     -- a STRING is SQL's quoted name

  `as`, `or`, `not`, `null` are words only here, so programs that use them as names go on working. A name without quotes is
  folded to lower case, as SQL's are.
- **The lexer has to be corrected first.** A name after a dot that begins like a directive is not read today. `deem` takes `crm.edge(x)` and refuses `crm.company(x)` and
  `crm.types(x)` with a syntax error, as `.comp` and `.type` are taken off the front (tried 2026-12-25). With `.table`
  `crm.tables(x)` would join them. A directive's word ends where an identifier would, and does not follow a name.
- `.table` in a program that `deem` runs is refused: there are no tables.

### Checks at CREATE

Each message says the place in the statement's text. Of a program with `#define` the place is that of the text before it was expanded.

| | SQLSTATE |
|---|---|
| a syntax error; what the analysis refuses (a relation not declared, a variable not grounded, a circle through a negation) | 42601, 42P01, 42P10, 42P19 as they fit, the analysis's message kept |
| no such table, no such column | 42P01, 42703, as a query's |
| a column's type that has no kind yet; `event`, `.phase` and the rest of section 2; `.input`, `.printsize`; an `.output` with parameters | 0A000, a hint with the way round |
| none or several `.output`; one of records or `unsigned` | 42P16 |
| a column that may be NULL and has no word | 42P16, a hint with both words |
| `WITH CHECK OPTION` | 0A000, as for a view that cannot be updated |

`CREATE OR REPLACE`, temporary views, `security_invoker`, the owner's rights, and the name lists of columns are as for a view with a query.

### What is stored

- The object is a view or a materialized view, as now. Its `def` is a new L3 document: the program's text, and for each `.table` its place in the
  text and its query as an L3 tree. The relations and columns are in the trees by RID and attnum, so M3's machinery for renames and
  dependencies applies.
- The text is printed with each `.table` line made from its tree, and the rest as written, comments too. A renamed column keeps the
  program's own name for it: `customer` becomes `client as customer`.
- An older build would take the text for a query, so the catalog's format gets a new number. Stores of the format before are read as they are.

### How it runs

- **In L4** a new relation node: the program, its inputs (the `.table`s' queries, relations like any others), the output's types. The verifier, the
  printer and `EXPLAIN` know it.
- **In the row engine** an operator reads its inputs to the end, gives them to the Datalog engine, runs it and gives out the output's rows. `sql-exec`
  stands below `engine-datalog` in the module graph, so it has an interface that `engine-datalog` fills in.
- **Once a statement.** The program does not depend on an outer row, so a nested loop reads the rows again and does not run it again.
- **It can be interrupted**: a cancel and `statement_timeout` are looked at in each round and in long rules. A recursion without an end is quite usual while
  a program is being written.
- **No limit of memory at first.** The engine keeps its relations in memory, beside `work_mem`. This is a gap, and stated.

### Tests

- `tests/sql/slt/datalog_views.test`: the forms, views over views in both directions, joins with tables, REFRESH, each error of the table above by its code.
- **The corpus as views.** Soufflé's programs that section 2 does not refuse, their facts in tables: a view gives what `deem` gives (V1).
- NULLs: both words, and `DROP NOT NULL`. Equal rows in a table without a key.
- Renames of tables, columns and schemas' objects, then the text and the rows; DROP with RESTRICT and CASCADE.
- pg_dump 17: dump, restore, dump, for both kinds of view (V5).
- A recursion without an end under `statement_timeout`.
- Names after a dot that begin with each directive's word, in `deem`'s tests.
- `sql.modules`, `sql.ir.fresh`, and `tests.levels` for the new files. An entry in `kb/`.

### Costs to state

`sql_bench` point and insert before and after: no change is expected. A view over a table of 100,000 rows against the same program in `deem`: what
reading the tables adds.

### Done when

V1 and V5 hold, `scripts/mt run 3` is green, and this document says what was built and what it cost.

## 11. V-a as built

**A program is an item of FROM.** `DATALOG '...'` becomes `SELECT * FROM <program>`, a query tree like any other (L3's `ProgramRange`: the
text, a query for each `.table`, the output's columns). So views, materialized views, REFRESH, rights, renames, dependencies and
the catalog needed nothing new but this one item. It may stand wherever a query does:

```sql
DATALOG $$ .table roads(a, b) .. $$ ORDER BY a;                    -- a statement
WITH r AS (DATALOG $$ .. $$) SELECT count(*) FROM r;               -- a part of one
DATALOG $$ .. $$ AS (person, head)                                 -- the columns' names; pg_get_viewdef writes them where the
                                                                   -- view's differ from the output's
```

This was needed anyway: the store keeps a materialized view's text as a query, and it has to be read back as one.

| | Where |
|---|---|
| the grammar, `.table` as a query | `sql.peg` (`datalog_query`), `sql_lower.cpp` (`datalog`, `datalog_table`) |
| reading a view's program, its errors, its text with the names of now | `front/datalog.cpp` (`parse_datalog_view`, `datalog_error`, `rename_tables`) |
| types, NULLs, the rules checked at CREATE | `analyze/program.cpp` |
| L3 and L4 | `ProgramRange`, `Program` in `ir/l3.logos`, `ir/l4.logos` |
| running | `PK::program` in `exec.cpp`, `DatalogEngine::run_program`, which the session gives to the row engine |
| what takes a NOT NULL away | `programs_bind` in `session/ddl.cpp` |

**The text is changed, not printed.** A table or a column that has another name now is replaced in the text at its place; all else stays as it
was written. The text in the catalog is the original one, and the trees say the names.

**What differs from section 10:**

- The word `42804` (a variable of two types) is a code of its own.
- A column of another Datalog view is never NULL and needs no word. So such a view may not be replaced by an SQL query while a program reads it
  without one (2BP01), as `DROP NOT NULL` may not be done.
- The catalog's format is 4 from the first such view on, and 3 before it: a store without Datalog views is still read by an older build.
- The tests are in `tests/unit/sql_datalog_views_test.cpp` and not among the `.test` files, whose answers PostgreSQL writes. The corpus is
  `tests/datalog/as_views.py`: 111 of 144 programs, each output a view, computed and materialized. The others have no output that a view may
  have (no attributes, `unsigned`, records), or are of the script's own limits; `as_views.txt` says which.

**Found on the way, and mended:** a view whose query has a string `$tag$..$tag$` could not be made; `pg_get_viewdef` left out `public.` also where
the search path has no `public`, as under pg_dump; `pg_depend` and `pg_rewrite` said nothing of views, so pg_dump could write a view before the
one it reads.

**Costs** (instructions, `build/release`; `sql_bench` with 100,000 rows, medians of 3):

| | before | after |
|---|---|---|
| `point` | 116 242 | 114 177 |
| `insert` | 1 100 M | 1 100 M |
| `prepare-point` | 131.7 M | 130.1 M |
| `prepare-view` | 248.5 M | 248.7 M |

The closure of 100,000 roads in circles of ten, 1,000,000 rows: `SELECT count(*)` over the view takes 2 175 M, `deem` without writing its
output 1 710 M. Reading the 100,000 rows of the table takes 212 M (2 100 a row), reading them from a file 289 M; the rest is the view's
million rows given to the query.

**Not there yet:** its relations are in memory whatever `work_mem` says. (A condition was not passed into the program either, until V-f: section 16.)

## 12. V-b as built

**What there is.** `CREATE MATERIALIZED VIEW .. WITH (incremental = true) AS DATALOG $$..$$`. The view's rows follow its tables at the end of
each statement that changed them, inside the transaction. It reads tables, partitioned ones too, materialized views, Datalog views of all
three kinds. SQL's queries, and SQL's views under `.table`, are V-c.

| | Where |
|---|---|
| the keeper: the circuit, what is given to it, what is written from it | `lib/views/keeper.cpp`, the module `sql-views` between `sql-storage` and `sql-session` |
| what the store calls: `before`, `changed`, `settle`, `mark`, `back`, `finish` | `lib/storage/keeper.hpp` (`ViewKeeper`) |
| who calls | `put`, `remove`, `append_rows`, `truncate`, `drop_table`; `savepoint`, `rollback_to`, `end_statement`, `release_writer` |
| the option, CREATE, REFRESH | `create_table_as`, `refresh_matview` in `session/partitions.cpp` |
| what a program reads, from its tree | `l3::program_query` |

**One keeper a branch, called by who holds the branch's writer.** So there is nothing to lock. The store knows an interface only, and the
session's module gives it the one there is, as V-a does with the engine of Datalog.

### What is in the circuit

It is `circuit::Circuit` itself and not `Program`: each view's program is analysed alone, as at its CREATE, and its rules go in with their
relations' numbers changed for the circuit's. Programs do not see each other's names, so nothing has to be renamed.

- **A base** is the columns of a table that some program reads, with the same words for NULL. Programs that read the same share it. A
  partitioned table is one base with several tables of rows, whose columns may stand in another order.
- **A view that reads another incremental one** reads the relation the other is computed into, not its table.
- **A computed Datalog view under an incremental one** is a program in the circuit too, once for all that read it.
- **A plain materialized view** is a table: REFRESH empties and fills it, and those are changes like any others.

What the circuit has is compared with what the catalog says each time the catalog is another one, at the first change of a row or at the
statement's end. So CREATE, DROP, CREATE OR REPLACE, ATTACH and DETACH need no code of their own: rules go in and out, a partition's rows come
or go. DDL that alters what a view has without changing a row is found with an empty circuit as well, by the catalog committed before.

### A statement

1. A row changes: `changed(old, new)` makes both into words, only the columns named. Equal ones cancel, others are given to the circuit.
2. The statement ends: the circuit makes a step, and what the step did to the outputs is written to the views' tables, through `Storage`, so
   indexes on them follow. A statement that a function runs ends in the same way, so the function's next one reads the views as they are.
3. The transaction ends as it ends for any table. Others see a view and its tables change together.

**Section 5 left open** to put the step off until somebody reads. It is not done: an error of the step belongs to the statement that caused it.
An AFTER trigger therefore reads the views as before its statement.

### Going back

Not by the opposite weights, as section 5 has it: K7's history was built meanwhile. Steps are kept as long as the transaction lasts. A savepoint
notes how many there are; ROLLBACK TO goes back to that many, ROLLBACK to none, COMMIT forgets them. A step that fails or is cancelled is undone by
the circuit.

What does not go back is rules, and what the tables had when the circuit was filled. Those raise a number, the epoch. Going back over it
throws the circuit away, and the next write fills it. So `BEGIN; CREATE MATERIALIZED VIEW ..; ROLLBACK` costs a fill.

### The view's table

A change says which row goes by its value, and the store wants its RID. Section 5 has a hidden index for this. Instead the keeper has a
table in memory, row to RID (`RowIds`), as it has the output's rows in memory anyway. (V-e made sorted runs of it, which the store keeps too: section 17.)

A row that goes and one that comes in the same step are one update in place: a group whose count is another costs an update and not a DELETE and
an INSERT. The view's unique indexes are looked at once all rows of the step are written, so two keys may change places; a key in two rows is the
statement's error (23505), and names the view.

### Filled when, and with what

- **Nothing at the open.** The views' rows are in the store. The first write to a table that one reads fills the circuit with all bases, makes
  one step, and compares each view with its table. They are equal, unless the store was written by a build that did not know of views; what
  differs is written.
- **REFRESH** does the same at once. `WITH NO DATA`, at CREATE or REFRESH, takes the view out of the circuit until the next REFRESH; it is refused
  while another incremental view reads it (55000).

### Limits and refusals

- `incremental_work_mem`, a setting, 1 GB when not set: what the circuit and the RIDs of one branch may take in memory. A statement that would take
  more fails (53400), and its hint names the setting.
- A cancel and `statement_timeout` are looked at every 65,536 rows that the circuit's nodes put out, and as tables take rows, every 16,384. The thread's other sessions run then too, also while a step is taken back.
- Refused at CREATE with the place (0A000): a query that is not a program; a program with `autoinc()`, `ord()` or a choice-domain, none of
  which has a value that a step could find again; an SQL view under `.table`.
- Refused later: row security on a table that is read (0A000), as which rows a view had would depend on who writes.

### Tests

`tests/unit/sql_incremental_views_test.cpp`. V2 and V3 at random: nine programs, one over another, over plain and partitioned tables;
statements, functions with EXCEPTION blocks, savepoints, rollbacks, views made and dropped, partitions attached and detached, columns dropped,
the store opened again. After each statement every view is compared with the same program computed, on each of the three kinds of store.
`MEMORIA_TEST_SEEDS=100:400` runs others; 560 more on each kind of store were run before the commit. The corpus: `as_views.py` makes each view incremental too,
when half of its facts are there: 106 of the 111 programs. pg_dump and its restores have two such views.

**Found on the way, and mended**; none of the three has to do with incremental views:
- On OLTP and SWMR stores a ROLLBACK TO after another one could leave rows behind, or fail with "no row to update": a row deleted and brought back has
  another RID, and the undo log's older entries still named the old one.
- On the same stores the first transaction after an open could not ROLLBACK TO a savepoint, as if it had changed the catalog.
- REFRESH MATERIALIZED VIEW did not look at the view's unique indexes, and left duplicates under them.

### What it costs

Instructions by `benchmarks/views_bench`, a memory store, 100,000 rows of `orders` or `roads`. A step is a statement of its own that changes one row, by turns
an INSERT, an UPDATE and a DELETE, its parse and commit included; `bulk` is one INSERT of 10,000 rows. "Without" is the same with no view.

| View | rows | computed in a query | filled at CREATE | a step | without | bulk | without | bytes a row of the table |
|---|---|---|---|---|---|---|---|---|
| `absent`: customers without an order | 100 | 240 M | 137 M | 364 K | 385 K | 167 M | 163 M | 155 |
| `join`: orders over 90 with their cities | 9,000 | 413 M | 324 M | 523 K | 385 K | 188 M | 163 M | 733 |
| `count`: each customer's orders and their sum | 10,000 | 2,685 M | 496 M | 737 K | 385 K | 609 M | 163 M | 862 |
| `reach`: the closure of circles of ten | 1,000,000 | 2,238 M | 12,261 M | 1,711 K | 450 K | 1,333 M | 63 M | 6,031 |

- **A step costs what it changes**: some 150,000 to 350,000 instructions over the statement's own for one to three rows of the view, half of it the view's
  table. In `reach` it is ten to twenty rows a step. (`absent` is within what the statement itself varies by.)
- **In a large statement** a row costs 400 instructions in `absent`, 2,500 in `join`, 45,000 in `count`, where each of the 10,000 rows changes a group of its
  own and so a row of the view; a derived row of `reach` costs 12,700.
- **The first write after an open** costs the fill: 10,876 M for `reach`.
- **Memory** is the circuit's: 155 to 862 bytes a row of the table, 600 a row of the closure.
- On an OLTP store the steps cost the same within 5 %.

**V6**, `sql_bench` against the build before V-b, 100,000 rows; no incremental view in the database:

| | before | after |
|---|---|---|
| `insert` | 1,099.64 M | 1,099.87 M |
| `insert-select` | 501.26 M | 500.97 M |
| `point` | 116,271 | 114,458 |
| `prepare-point` | 131.68 M | 130.46 M |
| `prepare-view` | 248.49 M | 248.72 M |


## 13. V-c in detail

**What it gives.** `CREATE MATERIALIZED VIEW .. WITH (incremental = true) AS SELECT ..` for queries of filters, computed columns, inner joins and `UNION ALL`,
over tables, materialized views, and computed views of both languages. And `.table` over an SQL view, in an incremental Datalog view. Section 6 is
the idea; this is how.

### From the binder's L4

The keeper binds the view's query as REFRESH does, by the owner's rights, and gets L4 with its joins not planned. SQL views in FROM are expanded there already.
L4 is brought to a normal form, a union of conjunctive queries:

| L4 | becomes |
|---|---|
| `Get` of a table | one branch with one atom |
| `Get` of an incremental view | the same, over the relation that the view is computed into |
| `Values` | a branch a row, without atoms |
| `Filter` | a condition more in each branch, its columns replaced by what they are |
| `Map` | the branches' columns are other expressions |
| `Join`, inner and cross | the inputs' atoms and conditions together; an input of several branches is made a relation first |
| `SetOp`, UNION ALL | the inputs' branches, one after another |
| `Program` (a computed Datalog view) | its rules, and a branch with one atom over its output; its inputs are made relations |
| ORDER BY without LIMIT | nothing: a view's rows have no order |

**A branch is one rule**, so the circuit does what it does for Datalog: orders the matches, shares what rules have in common, finds constants by its net.

- `a.x = b.y` of two columns that are equal when their words are is one variable in both atoms. A condition on NULLs is added if one may be NULL.
- `a.x = 5` puts the constant into the atom.
- Any other equality of one input's expression and another's, `lower(a.x) = b.y` or two `numeric`s, has to be looked up too. The input whose side it is
  is made a relation of its own, with the expression's key as a column more.
- Everything else is a call of the row engine.

### SQL's expressions in the circuit

**`Circuit` gets functions from outside**: a function has a number and is called with a row's words, and gives a word, nothing, or an error. An error stops the step, and
is the statement's: a division by zero in a view refuses the INSERT that made it, as with a generated column. The keeper compiles an L4
scalar as the row engine does, and evaluates it over the words made values. Equal expressions have one number, so rules share them.

- Conditions run before computed columns, which are in the rule's head: `SELECT 1 / x .. WHERE x <> 0` divides nothing by 0.
- **Only immutable functions**, as in a generated column: `now()`, `random()` or a text of a `timestamptz` would need another row though no table changed.
  (A condition that compares `now()` with a time of the row is taken since: [sql-views-time-design.md](sql-views-time-design.md).)
  User functions are refused at first, immutable or not: the circuit's step is no place to run statements in.

### Rows

- **A value is a word**: integers, dates and times and booleans as numbers, `float8` as its bits, all other types as a symbol of the bytes the row engine holds
  (`numeric`, `interval`, `jsonb`, `uuid`, arrays). So V-c has all types, and V-d's "the other types" remain for Datalog.
- **NULL is a bit**: a relation with columns that may be NULL has a cell more, a mask of them, and the column itself is 0 there. Sixty-two columns a cell.
- **Equal rows are told apart by where they come from.** A table's atom has the row's RID (and the partition's OID) as cells, and a rule's head has the RIDs of its
  atoms, and the branch's number where there are several. So a relation stays a set, and the view's table has a row for each. A relation of a Datalog program is a set: its columns are its
  identity. It costs a word or two a row and a table; the counts that section 6 speaks of would be another circuit.

What this asks of RIDs: **a row's RID changes only when the circuit hears of it.** It does not for an UPDATE. It does

- when a table is written again (ALTER TABLE ... TYPE, ADD COLUMN with a default that is computed): the circuit is thrown away, and the next write fills it;
- on OLTP and SWMR, at ROLLBACK TO: a deleted row comes back under another. The store tells the keeper which, and the circuit gets both in the next step. The view's rows have the
  same values then, and only `RowIds` changes.

### The view's table

`RowIds` is by the output's whole row, the RIDs included. What goes and what comes with the same values is only another key for the same row, and nothing is written.
At the first fill the table's rows and the circuit's are paired by their values, as bags.

### Refused at CREATE (0A000), with the place and the word

GROUP BY and aggregates, DISTINCT, UNION, INTERSECT, EXCEPT, outer joins, subqueries in expressions, LATERAL (V-d); LIMIT, window functions, set-returning functions, WITH RECURSIVE
(write it in Datalog), system relations and columns, volatile and stable functions, user functions, row security. Without the option all of these work as they do.

### Laws and tests

V1 and V2 as in V-b: random queries of these forms over tables with NULLs, equal rows, `numeric`, `float8` and text, over views of both languages, on three stores, with
ROLLBACK TO and partitions; a view after each statement is the query computed, as bags. Views over views in every order of languages. Each refusal has a test
of its words. `views_bench` gets the SQL twins of its programs.

### As built

| | Where, in `lib/views` |
|---|---|
| SQL's values as cells, NULLs in masks, rows and back | `cells.cpp` |
| SQL's expressions as the circuit's functions | `scalars.cpp` |
| L4 to a union of conjunctive queries, the refusals | `parts.cpp` |
| those to rules: variables, constants, links, orders, identities | `rules.cpp` |
| tables as SQL reads them, equal rows in the view's table, RIDs after ROLLBACK TO | `keeper.cpp` |

**What differs from the above:**

- **An equality that is looked up** (`lower(c.name) = o.who`) takes a relation of its own only where neither side is a plain column whose cells say
  equality. Else the other side is computed first and is a key of the column's own relation. The planner here tries each input as the first and takes the order with
  the fewest relations made; without such equalities the circuit orders the atoms as Datalog's.
- **A float in SQL has -0**, which it shows and Datalog does not have: to SQL's rules -0 has a word of its own, and is made 0 where a program reads it. The
  engine that computes a Datalog view does the same now, so V1 holds for it.
- **An error names its view**: `CONTEXT: incremental materialized view "q"`. Views that share the expression are all named, as the circuit does not say for
  which of them it ran.
- **Functions refused beside the volatile and stable ones**: what is said to be immutable here but reads the catalog or a setting: a text of a `timestamptz`, or of a date by `concat()`,
  an enum's text (`RENAME VALUE` would change it), the catalog's own functions.
- **An expression over another query's columns is put together with it** up to 1,024 nodes; past that the inner query is a relation of its own.
- **RIDs after ROLLBACK TO** (OLTP, SWMR): the circuit goes back first, then gets the rows under the RIDs they have now, in a step at once. No row of the view is written for it.

**Tests.** The law V2 at random: queries of one to three inputs with `UNION ALL`, subqueries in FROM, conditions with NULLs, OR and CASE, over plain, clustered and partitioned
tables, SQL and Datalog views, computed and kept, up to six views over one another; rows are compared as bags by their texts. 60 statements a seed, 12 seeds on each kind of store in the suite, 330 more were run
before the commit. A failure's statements are written to `MEMORIA_TEST_KEEP`.

**Found on the way, and mended:**
- DROP COLUMN .. CASCADE that took one of several incremental views with it wrote outside a buffer (V-b).
- In the circuit a condition that is false did not stop the calls after it, only their row. It does now, also for Datalog's functions.
- `array_append(l, 'z')` took `'z'` for an array.

**What it costs**, by `benchmarks/views_bench` as in section 12 (a memory store, 100,000 orders). `sql-join` is `join` written in SQL, `sql-filter` is
`SELECT id, amount * 2 + 1 AS twice, note FROM orders WHERE amount > 90`, 9,000 rows each.

| View | computed in a query | filled at CREATE | a step | without | bulk | without | bytes a row of the table |
|---|---|---|---|---|---|---|---|
| `join`, Datalog | 414 M | 328 M | 524 K | 385 K | 189 M | 163 M | 733 |
| `sql-join` | 105 M | 419 M | 526 K | 386 K | 197 M | 163 M | 686 |
| `sql-filter` | 90 M | 487 M | 437 K | 386 K | 202 M | 163 M | 788 |

- **A step costs what the same view costs in Datalog.** Programs of section 12 cost what they did.
- **The fill is dearer**, 4,200 to 4,900 instructions a row of the table: the table's rows go in with their RIDs and all the columns that the query reads, and each text becomes a
  symbol, of the rows that the condition then leaves out too.
- On an OLTP store a step costs 3 to 8 % more.

## 14. V-d in detail

**What it gives.** Incremental SQL views with GROUP BY, aggregates, HAVING, DISTINCT, UNION, INTERSECT, EXCEPT, outer joins, and subqueries: EXISTS, IN, scalar ones, LATERAL. All of it over
what V-c has, in any nesting.

Two things are added, one to the circuit and one to the normal form. The rest is rewriting.

### Groups from outside

The circuit's own aggregates are Datalog's: one value of one kind, asked for by a rule group by group, over rows it finds by an index. SQL's need several values at once, of types that the circuit
does not know, for all the groups there are.

**`Circuit::add_grouping(of, grouping)`** makes a relation of another's rows by groups. The first columns of a row are its group. The keeper gives two functions:

- `parts(row)` says what a row adds to its group: numbers of times for pairs of words, and words of which the least or the greatest counts;
- `rows(group, parts, extremes)` says what rows the group has then. Mostly it is one; none is no group; INTERSECT ALL has several.

The rows of `of` are kept nowhere. The circuit keeps for each group the sums of the parts, a sorted table; a part whose sum is 0 is gone. A change of a row is a change of a few sums, and only the groups that
it touches are asked for their rows again. So **a sum over 100 M rows in 1,000 groups keeps 1,000 groups**, and what a step costs has nothing to do with a group's size where the parts are few.

| SQL's aggregate | its parts | a touched group costs |
|---|---|---|
| `count`, `sum`, `avg` of integers, `bool_and`, `bool_or` | counts and digits of the sum | a constant |
| `sum`, `avg` of `numeric` | decimal digits by place, how often each scale is there | by the digits |
| `sum`, `avg` of floats | binary digits, as Datalog's: the exact sum, rounded once | by the exponents that differ |
| `min`, `max` of integers, floats, dates, times | the values, sorted; only the end is read | a search |
| `min`, `max` of other types | the values and how often they are there | by the group's different values |
| all others, and those with ORDER BY in the call | the rows of their arguments | by the group's rows: the row engine computes them again |
| `count(DISTINCT x)`, `sum(DISTINCT x)`, `avg(DISTINCT x)` | a grouping by the keys and `x` first, then one over that | a constant |

**Where it differs from the query computed at once**, and is said in the documentation:
- A sum of floats is the exact sum rounded, not what adding in the table's order gives: the last digit may differ.
- Of values that are equal and look different (`1.0` and `1.00`) a group shows the least by its bytes, not the first met.
- An aggregate that depends on the order, `string_agg(x, ',')` without ORDER BY, takes the values in the order of their bytes. PostgreSQL promises none.

**Keys.** A key whose cells say equality is its own cells and the bits of a mask: NULLs are one group. Any other (`numeric`, floats, `interval`, `char(n)`, `jsonb`, a nondeterministic collation) is grouped by
its canonical key, a symbol, and its value is one of the group's.

**A query without GROUP BY** has a row though there is nothing. Its grouping gets a row more that has no value and only says that the group is there.

### DISTINCT and the set operations

- DISTINCT is a grouping by all columns, UNION the same over UNION ALL.
- INTERSECT and EXCEPT are one grouping over both sides' rows, by all columns, with a part for each side. A group has a row if both sides have it, or only the left; the ALL forms have as many
  as the least of the two counts, or the difference, and number them.

### Matches

**A relation of matches** has the identities of a branch's inputs, for which another branch gave something. A branch may ask for its rows' identities to be there, or not to be.

- `L LEFT JOIN R ON c`: matches are L's identities from `L, R, c`. The result is two branches: `L, R, c`, and L without a match, R's columns NULL. RIGHT and FULL are the same from the other side.
- `WHERE EXISTS (SELECT .. FROM s WHERE c)`: matches are the identities of the outer row from `outer, s, c`; the branch asks for one. NOT EXISTS asks for none. So the correlation may be any condition, and the
  circuit's planner orders it as a join.
- `x IN (SELECT y ..)` is EXISTS with `y = x`. `NOT IN` is that none is equal, there is no NULL among the `y`, and `x` is not NULL or there are no `y`. Where columns are NOT NULL the last two take nothing.
- **In an expression**, `a > 5 OR EXISTS (..)`, the branch becomes two: one with a match, where it is `true`, and one without. With several subqueries they multiply, up to 64 branches; past that the query is refused.

### Subqueries that have a value

A scalar subquery, a LATERAL one with a GROUP BY, or an EXISTS over one, has to be computed for each value of what it takes from the outer row. **What is asked** is a relation of these values, a set, made from the
outer branch. The subquery's rules join it, its groupings have its columns as keys, and the outer row finds the result by them. This is the DBSP way of a nested query, and Datalog's magic sets.

- `(SELECT count(*) FROM o WHERE o.c = c.id)`: groups are the asked values, so a customer without orders has 0.
- `(SELECT name FROM c WHERE c.id = o.c)`: a grouping by the asked values that gives the value, NULL if there is none, and the statement's error if there are two.
- `ARRAY(SELECT ..)` is `array_agg` so.
- A subquery that takes nothing from outside is computed once, as a group without keys.

### Still refused

LIMIT, window functions, set-returning functions, WITH RECURSIVE, user functions, `x < ANY (SELECT ..)` with a subquery in an operand, and what section 13 refuses for its values.

### Datalog's types

`.table` and `.decl` take the other types of SQL, see section 15.

### Tests

V2 at random with all the forms above added to V-c's generator; groups that come, go and come again; a group of a million rows whose step costs what one of ten does (counted in instructions);
`why` of a row of a grouping says which group it is. The circuit's own tests: random groupings against a model, with steps taken back.

### As built

| | Where |
|---|---|
| groups from outside in the circuit, `why` of their rows | `circuit/lib/circuit.cpp`, `memoria/circuit/outside.hpp` |
| exact sums of floats, shared with Datalog's `sum` | `memoria/circuit/exact.hpp` |
| L4 to parts: rows, sets, differences, matches, groups; what is asked of a subquery | `lib/views/parts.cpp` |
| what a group's rows add and what the group shows, for each aggregate | `lib/views/totals.cpp` |
| parts to rules: masks of NULLs, identities, matches as literals | `lib/views/rules.cpp` |
| relations of groups as they come, idle and go with the views | `lib/views/keeper.cpp` |

**What differs from the above:**

- **Columns that nobody reads have no cells.** An outer join or a subquery put into a part carried all of its table's columns, so a `DROP COLUMN` of one that the query does not name broke the view. They are now
  cut once the whole query is known.
- **A table is one relation for a query**, with the columns that any of its places read, though it is read in several.
- **`avg` of floats does not overflow.** PostgreSQL's keeps a sum of squares beside the sum, which is out of range from values of 1e154 on, and the row engine here does as it does. The groups keep the exact sum only.
- **NULL and -0.** The sum of nothing but `-0` is `-0`, and their mean is `0`, as the row engine says.
- **Also refused:** `DISTINCT ON`, and a condition or an expression whose subqueries make more than 64 cases. The place of an error in HAVING is told now, as elsewhere.

**Found on the way, and mended:**
- The row engine kept a correlated subquery's results by equal arguments, and showed for `1.00` what was computed for `1.0`: `(SELECT t.n)` gave another scale than `t.n`. A result is now kept for each look.
- The circuit took a rule whose head or atom had a wrong number of arguments, and wrote rows of a wrong width. It refuses such a rule.

**Tests.** V-c's generator has all the forms: set operations, groups with FILTER, DISTINCT and HAVING, outer joins, LATERAL, subqueries of all kinds, correlated ones too. 256 seeds of 60 statements were run
before the commit, over the kinds of store by turns, without a difference; the 498 before them had found what is mended above. The circuit has random groupings against a model with steps taken back, and a test that a step in a group of many rows costs what one
in a group of few does.

**What it costs**, by `benchmarks/views_bench` (a memory store, 100,000 orders of 10,000 customers), in instructions:

| View | computed in a query | filled at CREATE | a step | without | bulk | without | bytes a row of the table |
|---|---|---|---|---|---|---|---|
| `count`, Datalog | 2,685 M | 500 M | 739 K | 385 K | 612 M | 163 M | 861 |
| `sql-count`: `count(*)`, `sum` by customer | 243 M | 542 M | 579 K | 385 K | 495 M | 163 M | 933 |
| `sql-whole`: `count(*)`, `sum`, `max` of all | 145 M | 417 M | 432 K | 385 K | 201 M | 163 M | 949 |
| `sql-left`: a LEFT JOIN | 385 M | 610 M | 827 K | 384 K | 223 M | 163 M | 1,297 |
| `absent`, Datalog | 235 M | 138 M | 364 K | 385 K | 166 M | 163 M | 155 |
| `sql-absent`: NOT EXISTS | 67,327 M | 253 M | 404 K | 385 K | 194 M | 163 M | 507 |
| `sql-each`: a correlated `count(*)` | 1,130,803 M | 676 M | 593 K | 385 K | 476 M | 163 M | 1,196 |

- **A group's size does not matter.** The view adds to a step of `sql-whole` 82 K instructions with 10,000 rows in its one group, 47 K with 100,000 and 105 K with 1,000,000.
- **A correlated subquery is computed at once here.** The row engine runs it for each row of the outer query, over the whole table where there is no index, so REFRESH of `sql-each` takes 1,600 times what the
  incremental view's fill does. That is the row engine's to mend.
- SQL's `count` costs a step less than Datalog's: the grouping needs no index of the rows and no relation of what is asked.

## 15. V-d: SQL's types in a program

**Built 2026-12-26.** `.table` reads columns of `boolean`, `date`, `time`, `timestamp`, `timestamptz`, `numeric` and `uuid`, and `.decl` declares attributes of them by these names:

```
.table orders(id, day, paid, sum or "0")
.decl late(id: number, day: date, sum: numeric)
.output late
late(o, d + 14, s) :- orders(o, d, "false", s), d < "2026-12-01".
```

**A domain and a kind.** The engines, the batch one and the circuit, know numbers, floats and symbols, and are not changed. An attribute of such a type has it as its *domain* (`ee::Attr::domain`): a name that belongs
to whoever holds the program. Dates, times and booleans are numbers to the engines, `numeric` and `uuid` are symbols. What a program may do with them is looked at before it is analysed, in one place for both modes
(`set_table_types`, `lib/front/datalog_types.cpp`).

- **A type does not mix with another.** A variable that is a `date` in one atom and a `number` in another is an error (`42804`), and so is a comparison of a date with a timestamp: nothing is converted silently.
- **A constant is written in double quotes, as SQL has it**: `"2026-12-31"`, `"true"`, `"12.50"`. It has to say the same in every session and at any time. So a date is `YYYY-MM-DD` whatever `DateStyle` is, a
  `timestamptz` has its zone as an offset, and `"now"` is refused.
- **Numbers and dates compare and are ordered.** The difference of two dates is a number of days and a date plus a number of days is a date. With `timestamp` and `timestamptz` it is microseconds. Two `time`s can be subtracted.
  `min` and `max` work, in aggregates and as functions. `infinity` is only a very large number to `+` and `-`.
- **`numeric` and `uuid` are only equal or not.** Their order and arithmetic are SQL's: a view computes them, and the program reads the view. The same goes for a type's text and for a type's number.
- **A `numeric` loses its trailing zeros** on the way in, as `1.0` and `1.00` have to be one value: the view shows `1.5` for `1.50`. `round(x, 2)` in an SQL view over it gives them back.
- **`.type day <: date`** names a type, and `.type date <: number` takes the name for the program itself. A record cannot have such fields: its fields are numbers of the engine's, and the domain would be lost there.

**Not taken**, though section 3 had them:
- `jsonb` and `interval`: equal values look different (`1 mon` and `30 days`), and there is no form of them that one would want to be shown for both. An SQL view gives the text or the fields.
- Enums: their names are the catalog's, and a program's `.decl` would have to look them up there and be written again at a RENAME. An incremental view cannot show their text either, so today there is no way round for them in that mode.

**Tests.** The law of section 12 has a table of these types, with NULLs, equal numerics of different scales and `NaN`, and four more programs, one of them over another view of such types.

## 16. V-f: a condition passed into a computed view

**Built 2026-12-26**, decided under the standing instruction.

Before it, `SELECT * FROM reach WHERE a = 1` computed the whole closure and then dropped nearly all of it. The same went for a view of SQL's: `Filter` stood over the view's plan, and the
table under it was scanned though it had an index. Both are one problem with one way through the plan, so both are solved here.

**What is passed.** A conjunct `column = value` whose value reads no column of the query's own row: a constant, a parameter, a value of the query around it (a correlated subquery, a
LATERAL). The value has to be the same however often it is computed: `random()` and `nextval()` stay where they are, and so does a subquery. The filter above stays and tests again, so a
conjunct that gets stuck on its way costs nothing but time.

**The way down** is in the lowering of L4 (`exec/l4_row.cpp`), where the row planner sees the plan for the first time:

| Node | A condition on its column |
|---|---|
| a projection | goes on if the column is a column of its input, one cast to a wider integer, a `varchar` cast to `text`, or `trim_scale` of one (section 15) |
| a filter, a sort without LIMIT | goes on |
| DISTINCT, UNION, INTERSECT, EXCEPT | goes on, to both sides, but not on a column of a nondeterministic collation: there one of several equal texts is shown, and the condition may tell them apart |
| GROUP BY | the same, if it is on a key that is a column |
| a join's block | becomes one of its conjuncts: the planner chooses indexes and the order with it, and passes it on to the view it is of |
| LEFT, RIGHT JOIN | goes to the side that keeps its rows; what `ON` says of the other side goes there |
| a table outside of a join's block | is read by an index, if there is one |
| a Datalog program | is asked of it |
| DISTINCT ON | goes on for its own columns (2027-01-01; it went on for the others too, and gave wrong rows) |
| LIMIT, window functions, WITH RECURSIVE, functions that give rows | stops |

**A join asks too.** `FROM t JOIN reach r ON r.a = t.x` with few rows of `t` reads the view for each of them by its key, as an index nested loop reads a table, if the view can be read by the key all the way
down. The rule of choice is the one for tables: the rows on the left, eight times, are fewer than those that the view's tables have.

**What a program does with a question.** Its rules are rewritten for the columns that are asked (magic sets): each relation gets *forms*, by which of its columns are known, each form has a relation of
what is asked, and each rule derives only what somebody asked. The rewriting of one rule is there since K6d (`circuit::on_demand`); here a whole program is rewritten at once, from its output on.

- **A question is a row, not a constant.** The rules are written for `a = ?`. So one rewritten program serves a prepared statement with any parameter.
- **A program remembers what it was asked.** The run of a correlated subquery asks for each row of the outer query. The program's relations stay for the statement's time; a new question adds one row to the asked relation and the
  semi-naive rounds go on from there, an old one is only looked up. So all the questions together cost about what the whole program does, at most.
- **Tables are asked as well.** If a table can be read by the columns that are known, its rows are fetched when the rules ask for them: `reach WHERE a = 1` reads the roads of the towns it gets to, and no others.
  Once the fetches have cost about as much as the whole table, the rest of it is read at once. So the worst case is about twice the time without a question.

**When not.** The answer must be the same, so a program stays whole if it has `choice-domain`, `autoinc()`, `ord()` or an aggregate with a witness (`x = min y : { p(x, y) }` read outside): there the order in which rows come
says which one wins. Then:

- **Strata.** The rewriting can make a stratified program one that is not: what is asked of a negated relation depends on the rules that read it. Then the tables under negations and aggregates are read whole, and if
  that is not enough the derived relations under them are computed whole. That is always stratified.
- **Termination.** `p(x) :- p(x + 1), r(x)` ends when it is run from the facts, and asks for 2, 3, 4 .. without end when it is asked for 1. So a computed value is never asked of a relation of the same recursion: that
  column counts as unknown. Any other value that is asked is a constant or comes from a row, and of those there are finitely many.
- **Errors.** A division by zero in a row that nobody asks for is not met. SQL says the same of its own conditions.
- **Sums of floats** are added in another order and may differ in the last bit, as with an index scan.

**Laws.** V1 with a condition: `WHERE column = value` gives the rows that the same condition gives when it is hidden from the planner (`coalesce(column) = value`), by constants, from a correlated subquery and from a
join. It is tried on all views of Soufflé's corpus (`tests/datalog/as_views.py`: each set of columns, up to three; `as_views.txt` says of how many the program could be asked) and on the random programs of section 12.

**Where.**

| | |
|---|---|
| `Want`, `wants_of`, `found_by_frame`, a join by values | `exec/row_planner.cpp` |
| the way down | `Lowerer` in `exec/l4_row.cpp` |
| the rewriting of a program | `ask_program` in `datalog/asked.cpp`, over `circuit::on_demand` |
| the run: `Impl::more`, `Answers` | `datalog/datalog_engine.cpp` |
| the border: `ProgramQuestion`, `ProgramAnswers`, `ProgramEngine` | `exec/exec.hpp` |

The rewriting is done when the query is planned, so a prepared statement does it once. `EXPLAIN` says `Datalog Program (1 table) asked by (a)` and shows how each table is read.

**Costs** (instructions; `views_bench memory 100000 ask`; the tables have indexes on `roads(a)` and `orders(customer)`). `one` is a query with a constant, planned and run. `again` is a prepared one. `hundred` is a join with 100 values.
`each` asks for every value (for `reach`, the first tenth of them) by a correlated subquery.

| View | all rows | one | again | hundred | each |
|---|---|---|---|---|---|
| `reach`, Datalog | 2,242 M | 1,377 K | 779 K | 47 M | 1,285 M |
| `count`, Datalog | 2,686 M | 1,403 K | 610 K | 49 M | 4,694 M |
| `join`, Datalog | 417 M | 1,138 K | 378 K | 7,671 K | 547 M |
| `absent`, Datalog | 245 M | 1,021 K | 427 K | 18 M | 1,234 M |
| `sql-count` | 243 M | 411 K | 196 K | 14 M | 1,375 M |
| `sql-join` | 105 M | 328 K | 89 K | 3,865 K | 267 M |
| `sql-filter` | 90 M | 307 K | 89 K | 3,648 K | 256 M |
| `sql-left` | 1,115 M | 498 K | 200 K | 15 M | 1,389 M |

- **Asked for everything, a dear program costs less than twice what it does whole** (`count`: 1.75 times), a cheap one up to five times (`absent`). A question costs 120 K to 470 K instructions then, and SQL's own
  views are no better there (`sql-count`: 5.7 times, 137 K a question): it is a run of the subquery for each outer row.
- **A query without such a condition pays 0.9 %** when it is prepared (`prepare-point` 130.1 M to 131.3 M, `prepare-view` 248.7 M to 250.0 M for 1,000), and `point` 114.2 K to 115.7 K.

**Not there yet.**
- `column IN (..)` and `column = ANY (..)` are not passed: a join with `VALUES` says the same and is. Nor are ranges.
- A condition stops at WITH RECURSIVE, though a Datalog program with the same recursion takes it.
- The relations of a program are in memory whatever `work_mem` says, as before.

## 17. V-e in detail: the circuit's state in the store

**Built 2026-12-26**, decided under the standing instruction.

**What it gives.** Before it the first write after an open, to a table that an incremental view reads, filled the circuit from all tables. Now it reads what
the circuit had, and goes on. Law V4 without filling.

### What a step changes, measured

`views_bench`, 100,000 rows; words in the circuit's tables as the fill leaves them:

| View | words | of them orders, which follow from the counts |
|---|---|---|
| `join`, Datalog | 1.07 M | 0.46 M |
| `count`, Datalog | 2.01 M | 0.96 M |
| `sql-left` | 1.79 M | 0.73 M |
| `reach`, Datalog | 32.4 M | 7.3 M |

A step of `join` (one row of a table changes) adds 7 batches to them: 9.4 rows, 41 words. The other views' steps touch up to fifteen tables, with a row or two in each. That decides
between the two layouts of section 6, and only one was built:

- **Rows in ordered containers**, a container a table. Each of a step's rows is an insertion at a place of its own. The stores copy a block when they change it, so a commit writes for each table a leaf and
  the way to it: some 20 to 40 blocks for 40 words.
- **Runs as values.** The tables are in memory as they are now, sorted runs that never change and one small frame for the newest rows (`flow::Arrangement`). The store has a copy of the runs, and a journal: a commit
  appends one value with what its steps added. A run is written once, when it is there at a checkpoint.

**Decision: runs and a journal.** What it does not give is a state larger than memory: `incremental_work_mem` stays. Runs that never change are also what could be read piece by piece later, or be on a device.

### In the store

One container of the branch, `Multimap<BigInt, UTinyInt>`: a number, a value. It is no table's: `pg_class` does not have it, and pg_dump leaves it out. It is made with the first commit that has something to keep, and dropped when no
incremental view is left. The first byte of a number is a kind:

| Kind | Values |
|---|---|
| directory | what wrote it (the format's number and ICU's version, as collation keys are in the rows); the tables with rows of each relation from outside, and their marks; each table's name, columns and runs |
| numbers | those of patterns and edges, by name |
| texts | of symbols and records by number, 256 a value |
| rows | a run's, 1,024 a value, each column packed: the least word, and the others' difference from it in as few bits as they need |
| journal | rows that were added, texts that came or went, marks that are others |

The directory, the numbers and the journal are strings of bytes, in values of up to 32 KB.

**Damage** (series 14, R1). Each value has a seal, a sum of its number and its bytes (`circuit::SealedShelf`), and what is in many values has its count in the directory, so that a value that is gone is missed: without the texts' count, symbols that were lost
were empty texts, and the view differed from its query. A journal without its last values is that of an older commit, and the tables' marks are then others. A state that is damaged is one that is not there: `memoria_view_circuit.unused` says so, and the circuit
is filled from the tables.

**A commit** that changed something appends to the journal. **A checkpoint** goes with the commit that brings the journal over 1 MB and over a quarter of the runs' bytes, and with one that changed rules or filled the circuit.
It writes the runs that the store does not have, the pieces of texts that changed, the numbers and the directory, deletes the runs merged away, and begins a journal, whose first records are the tables' newest rows, those that are in no run yet. A row is so written
once to the journal and then once each time its run was merged between two checkpoints.

It all happens in the transaction, at its last statement's end, so a crash and ROLLBACK need nothing of their own, and a branch has the state of its own tables. A store in memory without a file keeps no state.

### Whether it is still true

The state is of use only if the tables are what they were when it was written. A build that does not know of it may have written to them, DDL may have come when no circuit was there, a view may have been out by
`WITH NO DATA`. Rules for each such case would be forgotten one by one. Instead the state has a **mark** for each table with rows that it is computed from, and for each view's own: the hash of its container's root block's UID and of the
snapshot that wrote that block (`CtrBlock::version_mark`). A container that changed has another root. When a mark is another, the state is not used, and the circuit is filled.

### Numbers

The cells have numbers of edges (`b`) and of patterns, given in the order the rules came. After an open the rules come in the order of the views, without those dropped since, so numbers could differ. So each thing has a **name**: 128 bits
of what it is, without numbers.

- A relation from outside: the keeper's word for it (the table and its columns; the view and which of its relations it is). A cut: its relation's name and its columns. An aggregate's: its text.
- A pattern: its text, with names in place of relations and of functions from outside.
- An edge: the names of its pattern and of where it begins, and its constants.

The structure is made from the catalog's rules, without rows, and each edge and pattern gets the number that its name had. If the state does not know a name, it is not used. So a build that makes other rules of the same
views fills once, and nobody has to remember to raise a number. What the names do not show is raised by hand: the format.

The other way round the state may have tables that the rules do not: a view was dropped, and its rules went out of the circuit without the circuit being made anew. Their rows cancelled out when the rules went, and they are left out. If they do not
cancel out, the state is not used.

### After an open

The first write: the directory, the texts, the rules without rows, the numbers compared, one step; then the tables are replaced by the saved ones, the journal is added, and the orders are made from the counts. A view's rows
with their RIDs are a table of the state as well (`RowPlaces`, sorted runs in place of the hash table of section 12), so nothing of the view has to be read.

That write may be of a transaction that goes back, or that changes the catalog. It reads the state with the rules of its own catalog: a view made by the same transaction has relations that the state does not know, and the
circuit is filled.

### Looking at it

`memoria_view_circuit` in `pg_catalog` has a row when the session's branch has a circuit in memory:

| Column | |
|---|---|
| `from_tables`, `from_state` | how often since the open it was filled from the tables, and taken from the store |
| `unused` | why the state in the store was not taken, the last time that was so: `the table "t" has other rows` |
| `bytes` | that it takes in memory |
| `stored`, `journal` | bytes of the runs and of the journal, as the last commit left them |
| `time`, `next_due`, `error` | with `now()` in some view: the time of the last step, when the next row comes or goes, why the last step by the clock failed ([sql-views-time-design.md](sql-views-time-design.md)) |

### Laws

- **V4**: at random, a store closed and opened, or its file copied after a commit and the copy opened, gives after each statement what the computed view gives, **and it did not fill**: `memoria_view_circuit` says so. The random programs
  and queries of sections 12 to 15 run so, and four views of thousands of rows, with checkpoints. (`tests/unit/sql_incremental_views_test.cpp`)
- A state that is of other rows is not used, and the answer is right.
- Of the circuit alone: the state of one put into another, with rules gone and in another order, and both go on alike. (`tests/circuit`, `[state]`)

**What they found.** A table that lost its last view and got one again in the same transaction kept the rows it had at the DROP, as nobody told the circuit of its changes in between. An error of V-b: the DROP
now takes the table out of the circuit at once.

### What it costs

Instructions by `benchmarks/views_bench`, a memory store, 100,000 rows, as in section 12. "Before" is V-b's table there, so the difference has what V-c and V-d added in it too; the first write after an open then cost the fill.

| View | fill | a step, before | a step | the first write after an open | the runs' bytes a row of the table |
|---|---|---|---|---|---|
| `absent` | 140 M | 364 K | 435 K | 16 M | 0 |
| `join` | 352 M | 523 K | 628 K | 112 M | 5 |
| `count` | 538 M | 737 K | 852 K | 154 M | 11 |
| `reach` | 13,602 M | 1,711 K | 1,908 K | 1,102 M | 218 |
| `sql-count` | 581 M | | 693 K | 93 M | 14 |
| `sql-left` | 652 M | | 943 K | 272 M | 19 |
| `sql-each` | 733 M | | 699 K | 233 M | 13 |

- **The first write after an open** costs a twelfth of the fill in `reach`, a ninth to two fifths in the others: 1,100 instructions a derived row in place of 13,600. By perf, 40 % of it in `reach` reads the values and unpacks them, and 60 % makes the orders.
  The table has journals that are short. A long one costs more, as its rows are merged in: with 4.4 MB, near its limit there, `reach` takes 1,973 M.
- **A step** costs 70,000 to 200,000 instructions more, some 100,000 in most. By perf, in `join`, 77,000 of it writes the journal, most of that one insertion into the container. A step of `join` adds 260 bytes to it. The checkpoints
  add 15,000 a step (30,000 steps, `join` and `count`).
- **Bytes**: 6,534 a row of `roads` in memory, 218 in the store.
- On the OLTP and the SWMR store the differences are the same: `join` 636 K and 991 K a step, of them 380 K and 671 K without a view.

### What was not done

- **A state larger than memory**, and an open that reads runs when they are needed. The first write reads all.
- **A view made in the transaction that opens the circuit**: the state could be read with the old rules, and the new view's added, in place of a fill.
- **Cheaper appending.** Most of what a commit adds is one insertion into the container; a value that grows in place would cost less.
