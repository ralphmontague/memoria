# Datalog programs as views

**Status:** draft 2026-12-25, approved for building 2026-12-26 (the user). **V-a is built** (2026-12-26; section 11 says how, and
where it differs from section 10). The questions of section 9 are decided. Section 10 is the first step in the detail it was given with. What the user decided is marked **(user)**; the rest is proposed. It is the first use of the incremental mode **(user)**, before the machine of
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
| `boolean`, `date`, `timestamp`, `timestamptz` | a type by SQL's name, a word, equal and ordered as in SQL; second stage |
| `numeric`, `uuid`, `jsonb`, enums and the rest | by SQL's name, a number of the value as a symbol is one of its text; equal values have one number (`1.0` and `1.00`); second stage |

Until then a column of such a type is refused at `.table`, with a cast in an SQL view as the way round.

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

The first version computes the whole program each time, `WHERE a = 1` or not, and copies the columns it reads into the engine. This is right and
slow. Then come the condition passed into the program (magic sets, K6d) and reading the tables by their indexes. A program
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

The views' rows are in the store, so reading them needs no circuit. The first write to a table that one reads does: the circuit is filled from the
tables. In K4's closures this cost some 10,000 instructions a derived row, so ten million rows are 10^11, half a minute with the writer held.
Better is to begin it at the open, over a snapshot, and give it the changes made meanwhile.

The way out of this is the state's tables, below.

### Memory

The circuit keeps the columns named of each table read, the partial matches, and the outputs a second time. For tables larger than memory
this does not work, and until the state has its tables there is a limit, `incremental_work_mem`, with an error that names the view. Reading a
table's own index in place of a copy of its columns is a later saving.

### The state's tables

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
- **Scalars are SQL's.** The circuit's own functions are Soufflé's. SQL's expressions, with NULL and three-valued logic, have to be evaluated by the
  row engine's evaluator, called for a row, as the circuit does for what needs texts today.
- **What is not taken is refused at CREATE** (0A000), the construct named at its place, as decided before: LIMIT, windows, `now()`, volatile functions and so on.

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
2. **V-b. The circuit under the writer**: changes of tables, the step, the view's table, rollback, filling. V2 to V4, V6.
3. **V-c. SQL's views**: L4 to the circuit; filters, joins, UNION ALL.
4. **V-d. SQL's aggregates, DISTINCT, absences, outer joins; the other types** in both languages.
5. **V-e. The state's tables** (K8): the two layouts measured, one built. V4 without filling.
6. **V-f.** The condition passed into a computed view.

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
- **The lexer has to be corrected first.** A name after a dot that begins like a directive is not read today. `mdatalog` takes `crm.edge(x)` and refuses `crm.company(x)` and
  `crm.types(x)` with a syntax error, as `.comp` and `.type` are taken off the front (tried 2026-12-25). With `.table`
  `crm.tables(x)` would join them. A directive's word ends where an identifier would, and does not follow a name.
- `.table` in a program that `mdatalog` runs is refused: there are no tables.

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
- **The corpus as views.** Soufflé's programs that section 2 does not refuse, their facts in tables: a view gives what `mdatalog` gives (V1).
- NULLs: both words, and `DROP NOT NULL`. Equal rows in a table without a key.
- Renames of tables, columns and schemas' objects, then the text and the rows; DROP with RESTRICT and CASCADE.
- pg_dump 17: dump, restore, dump, for both kinds of view (V5).
- A recursion without an end under `statement_timeout`.
- Names after a dot that begin with each directive's word, in `mdatalog`'s tests.
- `sql.modules`, `sql.ir.fresh`, and `tests.levels` for the new files. An entry in `kb/`.

### Costs to state

`sql_bench` point and insert before and after: no change is expected. A view over a table of 100,000 rows against the same program in `mdatalog`: what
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

The closure of 100,000 roads in circles of ten, 1,000,000 rows: `SELECT count(*)` over the view takes 2 175 M, `mdatalog` without writing its
output 1 710 M. Reading the 100,000 rows of the table takes 212 M (2 100 a row), reading them from a file 289 M; the rest is the view's
million rows given to the query.

**Not there yet:** a condition is not passed into the program (V-f); its relations are in memory whatever `work_mem` says.
