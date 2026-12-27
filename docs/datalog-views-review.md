# Series 14: adversarial testing of the Datalog engine and what SQL has of it

Status: done 2026-12-27, all ten rounds; started 2026-12-26 (the user: «начинаем 10 раундов состязательного тестирования нового функционала», «Всего SQL/datalog движка»).

What is new since series 13: the IRs L2, L3, L4 and the binder over them (M2–M5), the circuit of rules, the machine, its state in a store (M6, K1–K8), programs and queries as views, computed and incremental (V-a–V-f), and the
hot path of a small transaction. Each round tries to break what its part promises: hostile input, failures at the worst place, a second way to the same answer. It fixes what breaks, with a test, and logs what held. A commit a round.

## Plan

| round | focus |
|---|---|
| R1 | the machine's file: damaged bytes, values at the ends of their types, texts with anything in them, failures of the disk in a commit, two processes |
| R2 | incremental views against their queries: random DML of every kind (ON CONFLICT, MERGE, FROM / USING, COPY, TRUNCATE, cascades, triggers), transactions, savepoints, statements that fail in the middle, reopens |
| R3 | DDL under views: ALTER, DROP, RENAME, types, schemas, privileges, row security, views over views, REPLACE, two databases; dump and restore |
| R4 | values: NULL, NaN, -0, infinities, numerics of any scale, char(n), collations, dates at their ends, arrays, JSON, in views of both languages; UBSan |
| R5 | the parsers and the binder of Datalog: mutated and generated programs, depth, sizes, names; ASan |
| R6 | programs against another evaluation: random ones of larger shapes, circuit against batch engine against SQL; magic sets |
| R7 | the machine as a model uses it: random sessions over MCP, wrong arguments, limits, demand, why and why not checked by a checker of their own |
| R8 | msqld: views under many sessions, cancels, statement timeouts, two-phase commits, kill -9 while the circuit is written; TSan |
| R9 | SQL queries over the new IRs: the same query by other plans (TLP, NoREC, prepared and not, as a view, as a function, incremental), against PostgreSQL |
| R10 | sizes and time: many views, wide rows, deep recursion, long transactions, memory given back, no step that is quadratic |

## R1. The machine's file, and values at their ends

**Broken and fixed**

- **Damaged bytes crashed the process**: 120 of 120 runs with bytes changed in a machine's state. What was read was trusted: a packed rule, a pattern's number. Each value has a seal now, and the directory counts what is spread over many values
  (datalog-state-design.md, 6; law S5).
- **A state whose directory was gone was opened as a new machine**, and written over. Refused.
- **An incremental view with a lost value of symbols took them for empty texts** and differed from its query from then on. The count of the texts is in the directory; the rest of the damage is told by the seals, and by the marks of the tables. The circuit is then
  filled from the tables, and `memoria_view_circuit.unused` says why.
- **A text given after the program did not know its types**: constructors were refused, names of types not declared; and what was worse, `p([1, 2, 3])` was taken for a type of two fields, `[2, nil]` with a field that is a float was another record than `[2.0, nil]`, which no rule
  met, `p(7)` was a record. A text is read with what was declared before it, and the analysis looks at records' types (datalog-program-design.md).
- **A type declared again, otherwise, was taken without a word**, and the old one stayed. Refused; the same one again is no error.
- **Telling a value recursed**: a list of 100,000 that a rule made overflowed the stack in `mdatalog` and in the MCP server. And a record that has another twice, that one another twice, eighty deep, has a text that does not end. A loop, and a value is cut past 64 KB.
- **`why` of a row 30,000 steps deep** gave a text of gigabytes, each line set in by its depth. Cut by depth and size, and it says that it was.
- **After an image a rule had no place**: `why not` and the refusals that name another rule said `by  ` with nothing. The laws' test compares all that `rule(n)` tells now.

**Held**: numbers, unsigned, floats and time at the ends of their types; symbols of a megabyte, with quotes, line ends and zero bytes; a disk that is full in the middle of a commit (the script stops, a model is told with each answer, the file is that of the last commit and goes on
when there is room); two processes with one file; a file that is no store, a directory, an empty file, one that may not be written; a container's version mark, which is another after each commit that changed it (`version_mark_test.cpp`: it was suspected first of what the
lost symbols did).

**Costs** of the seals: a machine's commit 103,611 instructions, before 102,023, and 4 bytes more; an open 2 % more; a step of an incremental view as before, to 0.2 % (643 K, 659 K, 828 K of `views_bench oltp 20000 1000 join sql-count sql-left`). A value of its own with the journal's end, tried for the views, was 100,000 a step, and was not needed.

## R2. Incremental views under DML of every kind

`sql_incremental_views_test.cpp` has three laws more. Each compares every view with its query after every statement, in the three stores.
- **DML of every kind**: random queries over tables with cascades, row and statement triggers, computed columns, partitions, a view written through INSTEAD OF; ON CONFLICT, MERGE, FROM / USING, data in WITH, COPY, functions, procedures that commit, blocks with EXCEPTION,
  statements that fail in the middle.
- **Few rows, and many ways back to savepoints**: nested ones, gone back to again and again, over tables of some five rows.
- **A statement stopped anywhere**: a cancel at a random microsecond, or no memory for the views.

`MEMORIA_TEST_SCRIPT` runs a script that `MEMORIA_TEST_KEEP` left, with any store.

**Broken and fixed**

- **ROLLBACK TO SAVEPOINT in a store in a file, and views' rows that had moved.** A row that comes back is at another RID. If a view's row had left its RID twice since the savepoint, it was moved twice; if the RID had been another row's in between, 1 → 5 and 5 → 7 were taken for one way, 1 → 7.
  After it a statement failed ("table v: no row 1 to update"), or the view differed from its query without a word. Each ROLLBACK TO has its own table of moves now, and a row goes through them one after another.
- **MERGE into a table without a key took equal rows for one**, and refused what met two of them ("cannot affect row a second time"). They are counted, if any were met.

**Held**: 2,000 random histories of the first law, 400 of the second, 70 of the third (some 60 statements cancelled in each part of six, 20 without memory). Unique indexes on views, deferred keys, cursors that a change goes on under, `WITH HOLD`, prepared queries, a temporary table with a table's name;
what may change without a change of a table (time, settings, functions of the user) is refused in an incremental view, with the place.

**As it was decided**: an AFTER trigger reads the views as before its statement (sql-datalog-views-design.md, 13).

## R3. DDL under views

`sql_incremental_views_test.cpp` has a law more: **DDL of every kind**, among changes of rows, in blocks that go back, with the store opened again. Tables' columns renamed, added, dropped, of another type, with `USING`; tables renamed, truncated, made again;
keys and indexes; partitions made, attached, detached, dropped; views replaced, renamed, dropped, refreshed. Every incremental view is compared with its query after every statement, in the three stores. Beside it, by hand: privileges, row security, schemas, `WITH NO DATA`, pg_dump.

**Broken and fixed: the incremental views**

- **`ALTER COLUMN .. TYPE` crashed the server** when a view cast the column and another view did not read the table: rows of the new type were read as words of the old one.
- **`ALTER COLUMN .. TYPE .. USING` to the same type, and `SET EXPRESSION` of a computed column, left the views as they were**, and wrong from then on. Such a table is said to the keeper as rewritten now, and what reads it is computed from the tables again.
- **`DETACH PARTITION` of a partition whose columns get other numbers** (it had other columns' order, or its table had lost a column): its rows stayed in the views, and memory was written past an array's end. A partition's columns are found by name.

**Broken and fixed: SQL below them**

- **A database did not open again** after ATTACH or DETACH of a table that a view, a policy, an SQL-standard function body or a trigger's `WHEN` read, if the table's columns got other numbers: "an L3 tree names attnum 4, a column p2 does not have". With the numbers in range they would have named other columns.
  From the same cause **a privilege on a column (`GRANT SELECT (b)`) and a column's comment went to another column at once**, and a `serial` lost its sequence. `Storage::renumber_columns` renumbers all of these, of the table and of its partitions, as `remap_fkeys` did foreign keys; those of partitions are too.
- **pg_dump's output did not restore** when a materialized view's name sorted before that of one it reads: `pg_depend` had no row of a relation's schema, from which pg_dump goes to find the order of REFRESH.
- **`pg_get_viewdef` of a query over a materialized view not populated yet was cut**: "x, public.byb.n AS n FROM ..". The columns of a view over such a one were not in the catalog either, and `ALTER TABLE .. DROP COLUMN` took it for a view that the change breaks. `pg_matviews.definition` of one without data is PostgreSQL's text now, to the letter
  (a known difference less in `tests/pgdiff`).

**Held**: 420 random histories in each store. A view under an incremental one replaced, in a block and back; NOT NULL that a program counts on; row security refused on a table that is read; a privilege is of the view and not of its tables; DROP CASCADE and back; a unique index on a view; `REFRESH .. WITH NO DATA`; dump, restore, and dump again.

**As it is**: a column's type can be changed under a view whose own columns keep their types by it, `c::int` for one. PostgreSQL refuses any. A text that is no number is then an error of the INSERT that brings it.

**Costs**: none at run time; ATTACH and DETACH that change numbers read every stored tree once, as a rename does.

## R4. Values

`tests/datalog/view_values.py` is the law of the round: a table of values of one type, the ends of the type and the pairs that are equal and not alike among them, 43 types; queries and programs that compare, group, join, sort and count them; each as a computed view and as an incremental one, after every statement of a random history.
And without views: the keys of indexes against comparing (`sql_dense_key_test.cpp`, `tests/sql/slt/keys_of_values.test`), Datalog's functors at the ends of their types.
The same, and the unit tests of the engine, the corpus and `tests/sql/slt`, under ASan and UBSan.

**Broken and fixed: keys**

- **A primary key of a composite type was the bytes of its record.** `(1, 1.0)` and `(1, 1.00)` are equal and were both taken; a lookup missed rows; the order was that of the bytes. The key is of the fields' keys now.
- **Arrays of another shape and the same elements were refused as duplicates**: `{1,2}`, `{{1,2}}` and `[0:1]={1,2}`. The key ends with the shape, and `compare` looks at all lengths and then at all lower bounds, as PostgreSQL's.
- The circuit's groups are made of the same keys: **GROUP BY, DISTINCT, set operations and `count(DISTINCT)` of such values gave an incremental view more groups than its query has**.
- The catalog's format is 5 for it, and a store of format 3 or 4 is refused with what to do (dump and restore): its indexes may have the old keys.

**Broken and fixed: comparing**

- **`NOT IN` in an incremental view took a record whose fields all are NULL for NULL.**
- **`text[]` under a nondeterministic collation** was compared by it and hashed by bytes: GROUP BY, DISTINCT and hash joins had equal arrays apart.
- **`IN` with an array, a record, an enum**: `ARRAY[1] IN (SELECT ..)` was "cannot cast type integer to unknown", `r IN ('(1,1)')` "input of anonymous composite types is not implemented"; and enums or ranges of two types were compared without a word. One function says what two types are compared in, `compare_type`, for `=`, `IN`, `ANY` and `ALL`.
- **A NaN in Datalog**: equal to itself in a join, in `=` and `<=`, and `!=` to itself as well, in the batch engine; the circuit said it was not. It is one value, equal to itself and after `+inf`, with the JIT and without. Its text is `nan`; it was `-nan` for a NaN with a sign, so that two equal values had two texts.

**Broken and fixed: found by the sanitizers**

- **`jsonpath`: `.time(3)`, `.timestamp(3)` and `.split_part(',', 2)`** read their number from a node that was gone already.
- **`pg_index` and `pg_opclass` for a GIN or GiST index on an expression** looked for the type of column -1, before the table's columns in memory.
- **A sort's spill** wrote words at addresses that are not a word's. **A run of a sequence whose pattern takes the whole word** was shifted by 64. **A set's chunk was one of two classes**, by the walk that found it, and was cast to the other. A variance of integers near 2^63 took its last square back from a sum that had wrapped; `word_similarity` of a text without words read past an array of no elements (PostgreSQL's code has it too). No answer was wrong by these five; a compiler might have made it so.

What is left of UBSan's reports is in Writ (`ArenaString::create` copies nothing from nowhere; the Logos session has it). Under ASan three tests want more stack than they have, `fib(15)` in PL/pgSQL among them: its frames are larger.

**Held**: integers and floats at the ends of their types; numerics of 400 digits and of scale 1,000, their `NaN` and infinities; `char(n)`'s blanks; -0; dates, times and intervals at their ends, `infinity`; `jsonb` with numbers equal and not alike; bit strings, `uuid`, ranges, multiranges, enums, domains, `tsvector`.

**As it is**

- A field of a composite type is compared without its own collation (PostgreSQL uses the one the type was made with).
- Which of equal values is shown, `1.0` or `1.00`, may be another in a view than in its query: PostgreSQL does not promise it of two runs either.
- A sum of floats near the end of the type may be `inf` or an error by the order of the rows, and a view's order is not its query's.
- `int[] = bigint[]` is allowed.

**Costs**, `scripts/perf-probe.sh` on `sql_bench` with 100,000 rows, before and after: group 189.27 M and 189.29 M, distinct 186.29 and 186.30, sort 115.76 and 115.60, join 284.01 and 284.01, insert 1057.3 and 1057.6 (its spread is 0.15 %). An array's key is as long as before for one dimension from 1.

## R5. Programs that are almost right, and large ones

`tests/circuit/programs_test.cpp` takes the corpus's programs apart and puts them together wrongly, by a seed: each goes through the reader, the analysis, the machine and the batch engine, whose rows are compared, and its rules are taken out again. `MEMORIA_TEST_SEEDS="FROM TIMES"` runs others.

**Broken and fixed: no end**

- **A component that makes itself**, more than once in each, and `#define`s that double: errors now, by the component's name, with limits of 64 components in one another, 1,000,000 items and 16 MB of text.
- **The analysis typed a functor's arguments twice, at each level again**: 30 parentheses in one another took minutes, and nothing could cancel it. The same with aggregates in aggregates, twice over: the graph of the relations looked at their bodies in the same way. And types: 30 unions, `.type t0 = t1 | t1`, each of the next.
- **`range(0, 2147483648)`** in a machine was counted by no limit of work and could not be cancelled; in `why` neither.

**Broken and fixed: a crash**

- **An aggregate of a variable that its body does not bind**, `x = max x : a(_)`, or a witness that only an aggregate inside has. The machine threw, the batch engine had another message. Both are refused by the analysis, with the place.
- **An expression of 3,900 operands** ran `mdatalog` out of its stack; it is "stack depth limit exceeded", as in SQL.

**Broken and fixed: another answer**

- **A number where a record is wanted** was taken in a field of a record, in a subtype of `number`, by `=`, and out of `+`: a list could be its own tail, and its text had no end. So were a record in arithmetic, in `<` and in an aggregate, whose number says nothing. A union type with records in it is refused.
- **Of equal rows `min` and `max` took the witnesses of the first that came**, which differs by engine and by run. They are the least, texts by their texts, in both engines.
- **The batch engine had -0**, which the circuit has not: `-x` of 0 was shown as `-0`, and as `0` by an incremental view.
- A syntax error at the first word was told "at the end"; a phase in a program that has no steps, without its place. Variables bound from the last to the first, `x0 = x1, x1 = x2, ..`, had their types told for 8 of them, and the next were numbers: "variable x4 is a float, not a number".

**Broken and fixed: a step that is quadratic**

- **A chain of rules, each of what the one before reads**, moved all before it with each rule, and the names nearest to a relation without rules were looked for twice for each: 8,000 rules took 52 s. The order moves the smaller side only (datalog-program-design.md, 2). The batch engine and the reader looked through all relations for each.

**Held**: a million texts made so, and 13,000 of them as views in SQL, computed, materialized and incremental, over tables that change and go back; 2,000 attributes; a symbol of 10 MB; 300,000 facts; rules of 2,000 conditions and of 1,000 atoms; 4,096 alternatives in one body, and more refused; line ends of both kinds. The limits that were there: 200 levels, 4,000 operators in a clause.

**As it is**

- A clause may have 4,000 operators, but an expression of more than some 500 operands in a row is refused when it runs, by the stack (2 MB, as SQL's expressions). The machine takes it.
- In a program of more than 10,000 relations a note that nothing fills one of them names none near to it. A refused rule always does.
- `ord` is of symbols only.

**Costs**, instructions, before and after: `rules_bench 100000 circuit`: a rule in or out 54,909 and 55,299, a step 43,082 and 43,565; with 1,000 shapes 57,564 and 57,987, 110,189 and 111,584. `rules_bench 20000 rules 100`: the run 1,587.4 M and 1,587.1 M, a rule read 112,946 and 115,531 (its records' types, the aggregates' own variables). `recursion_bench`: the start 737.5 M and 737.6 M, an edge out 16.28 M and 16.27 M, one in 2.58 M and 2.59 M. A chain of 200,000 rules (`-O2`): the batch engine 4 s, and more than 100 s before; the machine 36 s.

## R6. Programs against another evaluation

`tests/datalog/oracle.py` (`ctest -R datalog.oracle`, long runs by hand) evaluates random programs by itself, from the trees that it made their texts from: every rule, over sets, until nothing is new. Each program stands over SQL tables, with equal
rows and columns that it does not see, and is compared as a computed view, read whole, asked by constants, from a join and from a correlated subquery (magic sets); as a materialized one; as an incremental one after each of some INSERTs, UPDATEs, DELETEs and
TRUNCATEs, some rolled back; and with the rows as facts, in batch and as a machine. `dldiff.py`, against Soufflé, has computed arguments now.

**Broken and fixed: a program that is right was refused**

- **An atom's argument computed from what the atom binds itself**, `r(x) :- t(x, x + 1)`, or from what another binds that waits for this one: "a rule's body has literals no order can ground", without a place. It is a condition now, and a key where its
  variables are bound before.
- **The kinds of a rule depended on the order of its literals**: `s = to_string(n), n = 1` was "the type of variable n is not known", and the same the other way round was taken.
- **`min` and `max` of texts** were functions of numbers only.

**Broken and fixed: another answer**

- **A variable that the head takes from the rows of two aggregates**, `r(y) :- a = max x : { t(y, x) }, b = min z : { t(y, z) }`, was the first one's, whatever the second had. Refused.

**Broken and fixed: a message that blames another**

- A witness that is read in the body was told as "variable a in the head is not grounded", where `a` is the aggregate's value. It says what the variable waits for.

**As it is**

- **Soufflé gives a row for each tuple that has the extremum**, here an aggregate is one value, with the least witnesses. So what would read a witness anywhere but in the head is refused, and does not give another answer (sql-engine-design.md, 5.2).
- **Soufflé 2.5 counts one for `count : { b(x, _) }`** where `x` is bound, and all of them for `count : { b(x, y) }`. Ours are both all; `dldiff.py` does not write the first.

**Held**: 60,000 programs over tables of up to 9 rows, in which 5 were refused for their literals' order and no answer was wrong; after the fixes 4,000 with equal rows and UPDATEs and 15,000 of which each fifth has up to 40 or 150 rows in a
table; 14,000 against Soufflé. Two of the wide ones were too large for `incremental_work_mem`: the statement is refused as a whole, and the views are as they were.

**Not found**: in a run of 4,000 programs, 24 at a time, one `msql` did not end in 300 s; its script takes 0.13 s and sets a `statement_timeout` of 20 s. Some 30,000 more runs of the script, 150,000 of `SELECT 1`, and an hour of 400 such scripts, 12 at a time, ended.

**Costs**: the analysis 8,834 → 8,921 instructions a rule (`rules_bench 100000 circuit`), the load and the steps as before.

## R7. The machine over MCP

`tests/circuit/mcp_talk.py` (`ctest -R circuit.mcp_talk`, long runs by hand) talks to `mdatalog --mcp` in three ways. *Answers*: a random program over inputs that change; what `query` says is what `oracle.py` derives, and what `why` and
`why_not` say is checked against the rules by the oracle: the rows that are told give the row by that rule, what is absent or missing is not there, what is in the way is, and each rule is told or counted. *Sessions*: calls in any order, over states,
events, timers, demand and limits; what only asks changes nothing, and what is dropped, taken back, gone back over and made again, or killed and opened again is as it was. *Garbage*: arguments and lines that are wrong in any way.

**Broken and fixed: a wrong explanation**

- **A variable that is a constant**, `r(x + 1, y) :- b(y), x = 6`, had no value in the search that `why` and `why_not` make. So `why` of a row that such a rule computes was "no rule gives a row of r that is there", an internal error, and `why_not
  r(5, 1)` of `r(x, y) :- b(y), x = 6` said that `b(1)` is missing, which is there. It says `6 = 5` is false now.
- **A row that a cut recursion has not come to yet**, though what gave it went, was the same internal error. It is told as left (`Reason::left`).
- **An alternative of a rule**, `a(x) :- b(x); c(x)`, is a rule with a number of its own, but had the text of both: with one of them removed `program` went on to show the other as the whole. Each has the text that it can be given again by.
- As rows, an explanation did not say that there is more, or how many rules have other heads.

**Broken and fixed: something was lost**

- **`what_if` with a long chain of steps took the history**: its steps pushed those before it out, and after it there was no step to go back over. The bounds hold again when nothing is supposed.
- **`back` over more steps than there are** went back over all there are, and told an error. It is all or none.

**Broken and fixed: memory without a limit**

- **`n(cat(x, x)) :- n(x)`** has a row a level, and came to no limit: it took 25 GB in half a minute, and ended when there was no more to be had. Texts that a step makes count as work now, 16 bytes a row. A view that is computed ends with "requested length too large", as in SQL,
  at 1 GB; an incremental one had `incremental_work_mem`.

**Broken and fixed: an answer that is no JSON, or no use**

- A float that is infinite was `null` in `query`. It is a text, `"inf"`.
- A step after the last time there is, 9223372036854775807, was told to be at -9223372036854775808.
- The same note was told for each alternative of a rule.

**As it is**

- `why_not` tells of the rules as they are, and does not look for facts that would do.
- A step may put out 100,000,000 rows before it is refused, which are some 2 to 9 GB. The tool `limits` says less, or more.

**Held**: 6,000 programs, of which 132,000 answers of `why` and 185,000 of `why_not` were checked; 6,000 sessions, some with a file and killed; 4,000 of garbage. The circuit's tests and 80 seeds of each kind under ASan and UBSan.

**Costs**, instructions: `rules_bench 100000 circuit 1000`, a step 103,545 → 104,484, a rule in or out 55,955 → 56,066, the parse 99,979 → 100,852 a rule.

## R8. Views under many sessions

`tests/msqld/views_test.py` (`ctest -R msqld.views`, on the three stores; long runs by hand): writers with transactions, savepoints, ROLLBACK and a PREPARE TRANSACTION that is refused; readers, some with a snapshot that lasts; views made, dropped and
replaced; ALTER TABLE, renames, REFRESH, indexes; cancels, ended sessions, timeouts of milliseconds; SIGKILL and a new start. In every snapshot a view is what its query gives. Besides it, by hand: branches of a SWMR store with views in each, five databases on
two threads, a disk that is full, one long statement beside a session that asks `SELECT 1`.

**Broken and fixed: the server ended**

- **Entries removed from a branch node that is full.** Two databases in memory on two threads ended the server in one run of three: "packed update failed: there is no space for an update that must fit". It is no fault of the views, whose state only is what removes many
  ranges, but of the containers, and of every store. A branch node of a container with several streams has a compressed bitmap that says which children begin a key. An entry taken from its middle may make it longer, and a node with no room had none for that. A leaf was split
  then, a branch node was trusted to have room. It is split too (`ctr_remove_branch_entries`; `ctr_branch_remove_test.cpp`, which ended the process before).

**Broken and fixed: rows lost**

- **A TRUNCATE that was cancelled in a savepoint, then ROLLBACK TO and COMMIT: the table was empty** (OLTP and SWMR stores). Their savepoints have the inverses of rows written one by one, so ROLLBACK TO over DDL is refused, 0A000. What told it of DDL was the catalog's change, made when
  the statement had succeeded: one that a cancel, a timeout or the error of an AFTER TRUNCATE trigger ended half way was not seen, and the ROLLBACK TO went through. The views, rolled back right, had the rows that the table had lost: so it was found, by one run in fifteen under TSan. Each
  write past the undo log counts now, before it is made (`Impl::unlogged`; "oltp: savepoints by the undo log"). The same in PL/pgSQL's blocks with EXCEPTION. A statement refused before it wrote is rolled back to a savepoint as before.

**Broken and fixed: races**, which TSan told of on a store in memory

- `stop()` of the server looked at the database of a session while the session's thread made or ended it. The session has its interrupt by itself now.
- A session's process ID was written after others could see the session.

**Broken and fixed: a branch that was reset**

- **`memoria_branch_reset` left the server's database of the branch open**, the old branch's. Sessions that came later were in its containers: "Container with id .. is not found". It is closed, as a deleted branch's was, and at once with finding that no session is there: a session that had
  found it and not joined it yet looks again.
- **The database stood still for 5 seconds**, each time a branch with sessions was deleted or reset. The statement waits for them to end, and kept the thread on which they were to end. So it nearly always waited in vain.
- Two resets of one branch at once could lose it. The second is refused, 55006, and so are a session and a new branch of that name.
- A branch or a point that was removed while a reset waited is told as missing, not as an internal error.
- `memoria_checkout` to a branch that was gone by the statement's end left the session where it was, without a word. The session ends with the error.

**Broken and fixed: neighbours that wait**

- A statement looks for a cancel, and lets the others of its thread run, as the circuit's nodes put out rows. While tables took rows, a step was taken back or the state was sorted for the store it did neither. A session beside an UPDATE of 90,000 rows under a recursion of
  700,000 waited 0.4 to 0.7 s, and up to 0.8 s after a cancel. It is 0.27 s now at most, 0.15 s after a cancel; with 1,350,000 rows 0.34 s. A table takes all of a batch or none, so an error that comes there ends the step a little later (`Circuit::set_poll`).

**As it is**

- A cancel is answered when the step has been taken back: in the largest of these, after 3 s of work, in 1.1 s.
- ALTER TABLE that adds or drops a column throws the circuit away, and the next write fills it (sql-datalog-views-design.md, "Rows").
- PREPARE TRANSACTION is refused, as by PostgreSQL with `max_prepared_transactions = 0`.
- A condition on one side of an outer join is not passed below it: `pgdiff.spills_hostile` takes a minute for one LEFT JOIN of a skewed key, and passes its 300 s when the machine has other work. For R10.
- A correlated NOT EXISTS is computed for each row (sql-l4-design.md): 18,000 rows against 20,000 take 17 s, NOT IN and LEFT JOIN milliseconds.

**Held**: under TSan, the three stores with two seeds each, and the branches, without a report; SIGKILL at any moment, among them while the circuit is written: it is taken from the store after it, and the views are their queries; cancels and timeouts at any moment; a disk that is full: the statement is refused, the views stay, and all goes on when there is
room.

**Costs**, instructions: `rules_bench 100000 circuit 1000`, a step 104,484 → 105,385; `views_bench` of all kinds within 0.7 %; `recursion_bench` the same.

## R9. SQL queries over the new IRs

M2 to M5 put trees between the parser and the engines: L2, L3, L4. This round asks for the queries that the tests in the tree do not have: subqueries at any depth, each with columns, aggregates, windows, LIMITs and WITH queries of the levels around them, in every place of a
SELECT, an INSERT, an UPDATE, a DELETE and a MERGE. Two ways to know the answer: PostgreSQL 19, and msqld itself, which runs one query in fourteen ways.

- `tests/sqldiff/deepgen.py`, random queries of this kind: `sqldiff.py --deep`, against PostgreSQL. **Before the round 6.7 % of them differed, now none of 89,000**, but for the order in which two errors of one query are told.
- `sqldiff.py --dml`: the same in changes. The statement's rows and every table's rows after it are compared. **Before 8.5 %, now none of 188,000.**
- `waysdiff.py`: the query itself, as a view, as the view's printed text, WITH, a FROM item, prepared, with its literals as parameters, a cursor, SQL and PL/pgSQL functions, CREATE TABLE AS, a materialized view, a small `work_mem`, and an incremental view beside its query as the tables
  change. 50,000 queries on the three stores, and 12,000 on the round's last build: no way differs.
- `tests/pgdiff/inputs/query_levels.sql`, `dml_levels.sql`; `sql_query_levels_test.cpp`.

**Broken and fixed: wrong answers in queries**

- **An aggregate of an outer query's columns was the inner query's.** `SELECT (SELECT max(t.k)) FROM t` gave a row for each of `t`, not one. An aggregate is of the innermost query that its arguments' columns are of. So it is with `grouping()`, FILTER, ORDER BY in the arguments, WITHIN GROUP, and so are the refusals: in WHERE, JOIN, UPDATE, inside another aggregate.
- `SELECT DISTINCT FROM t` was taken, as were `SELECT DISTINCT` and `DISTINCT ON (x)` with nothing after it. PostgreSQL refuses them.
- The printed text of a view was read again as another query, or not at all: a GROUP BY item that is a constant with a cast, or has a subquery (it is printed as its number now); a cast over a cast; IS DISTINCT FROM as the lower bound of BETWEEN.

**Broken and fixed: wrong changes**

- **An UPDATE or a DELETE under row level security changed nothing, without a word**, when the table's large values are kept apart from its rows. The scan that finds the rows did not read the policy's column.
- **A MERGE into a table without a unique key changed or deleted a wrong row.** Each WHEN clause is a statement of its own, which finds its rows by their values. A row that one of them had just written could be taken by the next. The number of rows was wrong too.
- **The clauses of a MERGE saw each other's changes**, in subqueries of SET, VALUES and RETURNING. So did the rows of INSERT .. ON CONFLICT DO UPDATE. What the expressions read of the target, of its partitions by their names, of a view over it, or of a table that its foreign keys change, is of before the statement now. The same for what a data-modifying WITH writes through a view or a partition.
- **A MERGE's foreign keys were checked after each clause**, so that a statement which is right at its end was refused, 23503; AFTER triggers ran in the middle, and statement triggers once for each clause. They come at the end now, in PostgreSQL's order.
- **Names in UPDATE .. FROM, DELETE .. USING and MERGE.** The statement's expressions were rewritten as text. A column of FROM that is written without its table was not found in a subquery, a window, a LIMIT, or was another table's; an ambiguous one was taken; a whole row, `(y).*`, `*` after USING, and two columns of one name were wrong. They are bound now as one row, the target's columns and FROM's.
- **A MERGE and an UPDATE .. FROM did not ask for the SELECT privilege on the target's columns that ON, WHEN and WHERE read.** By the number of rows changed a user who may only UPDATE found out what they hold. They also asked for columns of the source that nothing reads.
- A volatile condition of UPDATE .. FROM was computed twice.

**Broken and fixed: refused**

- A LATERAL item of a join that reads an item before the join (`FROM t, generate_series(1, t.k) g LEFT JOIN u ON ..`), under every kind of join.
- FILTER of an aggregate over a window. HAVING without GROUP BY and aggregates. LIMIT, OFFSET and a frame's bounds with an outer query's columns.
- A WITH query that reads outer columns, read from a subquery.

**As it is**

- PostgreSQL 19 is wrong here, we are not: of a MERGE with two clauses `UPDATE SET (a, b) = (SELECT ..)`, the values of one are put in the rows of the other.
- Not taken: an alias of a join (`(a JOIN b ON ..) AS j`, `USING (k) AS j`), `RETURNING old.a, new.a`, MERGE into a view, `tableoid` of a MERGE's source.
- A STABLE function called for each row of a MERGE or an ON CONFLICT sees the rows written so far; a BEFORE ROW trigger sees none of an INSERT's rows (sql-functions-design.md).
- A key is checked when the statement has written its rows: `UPDATE t SET k = k + 1` goes through, PostgreSQL stops at the first row that meets another. With a MERGE that deletes and inserts one key, which comes first is PostgreSQL's order of rows, our order of clauses.
- Two equal subqueries, in the select list and in GROUP BY, are two expressions: 42803. `GROUP BY 1` is right.
- A row of a table by its name (`SELECT t FROM t`) is a `record`: not a column of a view.
- For R10: conditions on one side of an outer join are not passed below it; a condition of a subquery that reads none of its own columns is computed for each of its rows, not once before them (a DELETE with such an EXISTS took 89 s, PostgreSQL milliseconds); UPDATE .. FROM reads all of its target, however few rows FROM has.

**Held**: 120,000 more random changes on the three stores, UPDATE .. FROM, DELETE .. USING, MERGE and ON CONFLICT against PostgreSQL: what differs is its bug above, and keys checked by row; 33 statements of a user who has rights to some columns, with row level security. Under ASan and UBSan: the unit tests of queries, functions, triggers, partitions, foreign keys, row level security, 1,440 random changes and 1,440 random queries.

**Costs**, instructions: `sql_bench` within 0.35 % (window aggregates 123.9 → 124.0 M, a prepare of a view 251.3 → 252.2 M, the others the same); through msqld UPDATE .. FROM of 20,000 rows 594.7 → 592.9 M, MERGE 737.5 → 736.2 M, INSERT .. ON CONFLICT of one row 277,356 → 287,414 (+3.6 %): its RETURNING and SET are looked at for what they read of the table.

## R10. Sizes and time

The rounds before asked whether an answer is right. This one asks what it costs as the data, the statements and the programs grow: each kind of statement at n and at 4n, the memory after it, the depth it may have, and PostgreSQL 19 beside it. One of its questions, what a value's size is,
found wrong answers again.

- `tests/unit/sql_plan_conditions_test.cpp`: random queries, a condition `c` in one and `(c OR random() < 0)` in the other, which stays where it is written. `sql_sizes_test.cpp`: arrays changed in place against a model, moving frames against `array_agg`, chains of thousands of conditions, sizes of types.
- `tests/pgdiff/inputs/type_modifiers.sql`, 599 statements.
- `machine_test.cpp`: which relations' rows stay, as rules come and go.

**Broken and fixed: wrong answers**

- **A value too long for a column was written into it.** `greatest(v, 'longer'::varchar)` of a `varchar(3)` was said to be a `varchar(3)`, so nothing was checked. The same for `coalesce`, CASE, ARRAY, `lag`, `lead`, VALUES and USING, for `numeric(p, s)`, `timestamp(p)`, `varbit(n)`, and for the results of `||`, `array_append`,
  `array_replace` and others on arrays. A common type has a size only when all that it is made of have it.
- **What is compared was cut.** `v = ANY('{abcd}')` of a `varchar(3)` was true for 'abc'.
- **PL/pgSQL did not know the sizes of its variables' types.** `DECLARE a varchar(2) := 'abc'` kept 'abc', `numeric(4,1)` all the digits. The same for a record's fields, `%TYPE`, `INTO`. A literal of a composite type cut its fields and told nothing.
- An element of an array that is a record's field, `r.xs[1] := v`, could not be assigned.
- `octet_length` of a `character(n)` counted without its spaces; there was no `bit_length` but for bit strings.
- **An MCP server passed over an argument that its tool has not.** A model that asks `step` with `text` for `facts` got the answer "done", and nothing was. It is refused with the names that there are; so in `mdatalog`, `msql` and `datascope`, which have one server.

**Broken and fixed: time that grows faster than the data** ([sql-plan-conditions-design.md](sql-plan-conditions-design.md) has the plans)

- The conditions on one side of an outer join are passed below it; a condition that reads none of its query's columns is computed once, before the tables are read; an outer join that WHERE makes an inner one is one.
- A correlated subquery whose table has no index for it makes one for the statement's time.
- UPDATE .. FROM, DELETE .. USING and MERGE read the target by its key when FROM has few rows: one row of 20,000 3.8 → 0.1 ms. A query whose large table is written first begins with the few rows too.
- The step of WITH RECURSIVE keeps the hash table of the edges.
- **PL/pgSQL copied an array to change an element of it.** `a := a || x` and `a[i] := x` change it in place: 12,000 of them 783 → 7 ms, 1,566 → 12 ms.
- **A window's moving frame was added up anew for each row.** Rows that leave it are taken from `count` and from the sums and averages of integers: 80,000 rows, a wide RANGE, 1,062 → 123 ms. A window is cancelled in the middle now.
- **`x = 1 OR x = 2 OR ..` was refused past 704 of them**, and an IN of pairs and AND past 1,000. A chain of more than 64 is kept as a balanced tree, and printed flat.
- **A rule that leaves the machine looked at all the rules of its relation.** 4,000 at once 224 → 102 ms, one by one from ^1.5 to ^1.05.

**As it is**

- How deep a statement may be (54001 past it), PostgreSQL's in brackets: a chain of `+` or `||` 704 (3,840), parentheses, calls, NOT and scalar subqueries 200, CASE in CASE 100, UNION 704, UNION ALL 992 (8,704), a WITH query over another 176, FROM in FROM 192. A PL/pgSQL function may call itself 160 times deep (700), an SQL one 144 (7,600).
- `min` and `max` over a moving frame are computed for each row anew, as sums of floating point numbers and of `numeric` are: 80,000 rows with a wide frame 6.6 s.
- A string that grows by `s := s || x` is copied each time; so is a `jsonb`.
- COMMENT ON COLUMN of a table with 1,200 columns takes 1.5 ms; 2,400 CREATE TABLEs in one message 5.5 s, each goes over all.
- A recursion of 20,000 levels in the machine takes 18 kB a level, which is used again and does not grow.
- `nullif(v, 'abc')` of a varchar is a varchar, PostgreSQL's a text; a `text[]` is compared with a `varchar[]`, which PostgreSQL refuses.
- What a block nested loop is left for, a join by an expression that no hash takes, is slow: of 75,000 random changes four statements took more than 0.5 s, the longest 3.8 s (PostgreSQL 0.5 s).

**Held**: the memory of the server after 19 large statements, six times each, on the memory and OLTP stores: nothing grows. The random comparisons of R9 on the round's last build: 40,000 queries and changes against PostgreSQL, 4,000 queries in 54,000 ways, no difference; 1,740 joins of large and small tables, partitioned ones too, with their keys told and hidden. Under ASan and UBSan: the unit tests of arrays, functions (but for a recursion, whose 15 calls are more than the stack of such a build), triggers, levels, `work_mem` and of this round, and the machine's; 720 random changes, and 360 queries in 5,000 ways.

**Costs**, instructions, R9 → R10: `sql_bench`: a prepare of a view 251.3 → 266.0 M (+5.8 %), of a join of three tables +3.0 %, of a point query +1.0 %; a moving frame by rows +0.9 %, by a range −2.5 %; `= ANY(array)` −6.1 %, WITH RECURSIVE −1.3 %; `ts_stat` +1.8 %; a point query 102,635 → 102,728; the others within 0.6 %. `rules_bench 100000 circuit 1000`: a step 105,385, as it was.
