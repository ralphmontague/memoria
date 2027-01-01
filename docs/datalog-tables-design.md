# How Datalog reads tables

**Status:** findings of 2026-12-31 and a draft of what to change. Asked for by the user. Nothing of section 3 is built.

## 1. What there is

| Who | Where the rows come from |
|---|---|
| a program in SQL: a view `AS DATALOG`, a program in FROM, a module's rules in the batch engine | each `.table` is a query, planned by SQL's planner. **All its rows are read into a relation in memory** (`DatalogEngine::run_program`), then the rules run |
| the same, asked with `column = value` from outside | by magic sets, if the program allows it: the tables are read by their indexes, for the values that are asked (`lib/datalog/asked.cpp`) |
| an incremental view | the storage tells the circuit of each changed row. The circuit keeps the columns it reads, sorted, in memory; on a store in a file they are kept in the store too |
| a module's rules in a machine | all rows are given to the machine for the call |
| an actor | reads no tables of the database. It has messages and its state |
| `deem`, `DatalogEngine` without SQL | facts of the program and files |

**Other containers.** `tables::ctr_relation` makes a relation of a Map, a Set, a Multimap or a Vector, and `Database::attach` gives it a name in SQL, with a search by the key and by a range. Only C++ can do that; the datascope does it for its own relations. A `.table` is bound like any FROM, so an attached relation should do there too. No test says so. Neither the circuit nor Datalog itself knows a container.

## 2. What is wrong with it

A join that a program makes inside itself does not use an index. `t` has 200,000 rows and a primary key `a`, `u` has two (`build/dev`, a memory store, the second of two runs):

| | |
|---|---|
| SQL: `select t.a, t.b from u join t on t.a = u.a` | 0.15 ms, `Bind Join`, `Index Scan t (a)` |
| `r(a, b) :- u(a), t(a, b).` | 159 ms, `Scan t` |
| the same with `where a = 5` from outside | 0.7 ms, `Index Scan t (a)` |

- The price is that of the whole table, whatever the rules need of it.
- The copy is in memory, and `work_mem` does not bound it ([sql-datalog-views-design.md](sql-datalog-views-design.md) says so, as a gap).
- The planner orders a rule's body by what it knows of the copies, and does not see the tables' indexes or their statistics.

Rules go through L4, SQL's planner and SQL's operators already. Only the leaves are others: a rule reads a `Relation`, a query reads a table.

## 3. What to change

**A rule reads the table.** An atom over a `.table` becomes, in the rule's L4, the query of that `.table` in place of a read of the copy. The planner then does for it what it does for FROM: an index, a hash join, a condition passed down.

- **Recursion.** Rounds are over what is derived. A table does not change while a program runs, so an atom over it is the same in each round. In a round with few new rows an index search for each is right. With many, the hash table of a scan is, and it can be kept over the rounds as one of a correlated subquery is (P5 of [sql-plan-conditions-design.md](sql-plan-conditions-design.md)).
- **Sets.** A relation has a row once, and a query may have it twice. That does not matter for what a rule derives, since its head is a set. It matters inside `count` and `sum`: there the query is made distinct, unless a key of the table is among its columns.
- **Values.** The conversions of today (`to_datalog`: a numeric without its zeros, no -0) have to hold for what is compared, and an index knows the table's own values. For integers, texts, dates and booleans both are the same. For the others the atom reads the converted query, without an index.
- **NULL** is an error when a row with one is read, as now. A plan that does not read the row does not find it: the error belongs to what is read. The view's definition refuses columns that may be NULL already, so this is about queries.
- **The copy stays** where it is cheaper: a small table read by many rules. The planner knows the number of rows.

The laws: the corpus of Datalog and the random programs of R5 give the same by either way; and the three queries of section 2 cost about the same.

## 4. Later

- **Containers in a program.** A test for an attached relation in `.table` comes with section 3. Whether SQL should be able to name a container of a store is a question for the user.
- **The circuit over tables.** A join of an incremental view keeps its columns of both tables. Where a table has an index by the join's key, the circuit could search the table as it was before the statement. That would take the largest part of `incremental_work_mem` away. It is a change of the circuit, and comes after this.
- **Actors and tables.** An actor is not to read the database's tables in a step, or a replay would see others. What it needs comes as messages, or later as changes of a table (`changes_of`).
