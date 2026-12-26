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
