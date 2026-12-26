# Series 14: adversarial testing of the Datalog engine and what SQL has of it

Status: started 2026-12-26 (the user: «начинаем 10 раундов состязательного тестирования нового функционала», «Всего SQL/datalog движка»).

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
