# An actor's state, once

**Status:** draft 2026-12-31, looked over against the code 2027-01-01, after QC3 of [query-core-design.md](query-core-design.md). Its steps are next. Asked for by the user: an actor is a fragment of state, and SQL and rules are to work on the same rows. It changes sections 2 and 3 of [reeve-actors-design.md](reeve-actors-design.md).

## 1. What there is

A state of an actor is in four places:

| | What for |
|---|---|
| the machine's relation, sorted runs of words (`flow::Arrangement`) | the rules; it is the truth, and what the shelf has |
| a table on the bench, a database in memory | SQL of the handlers |
| an index of that table, by the actor and the first column | `where id = $id` |
| `ActorBody::sets_`, a hash of each row with its RID on the bench | to find a row of the one in the other |

`ActorBody` carries the changes over, both ways: what a handler's statement wrote goes to the machine (`changed`, `wrote`, `give`), what the rules wished goes to the bench (`put`). When an actor wakes all its rows are written to the bench, and taken off when it is put away. Law S4 and `differs()` exist to see that the copies agree.

**Decision: the machine keeps the rows, and SQL reads and writes them there.** The other way, the circuit on the bench's tables, is not taken. Joins of the circuit want sorted words, and what goes back, what if, the dates and the image are the machine's already.

## 2. A table that somebody else keeps

Whatever runs a statement reads and writes rows through `Storage`. So a table gets a **keeper**, and `Storage` asks it where it would have gone to the table's containers:

```
class RowKeeper {                                   // lib/storage/row_keeper.hpp
    keeps(table)                                    // of its OID
    index(ctr) -> table, columns                    // of an index of such a table
    stream(table, columns used, from, fn(rid, row))
    fetch(table, rids, columns used, fn(rid, row))
    find(table, values of the first columns) -> rids
    count(table)
    insert(table, row) -> rid      update(table, rid, row) -> rid      remove(table, rid)
    ended()                                         // a statement has
    mark() -> place      back(place)      finish(committed)
};
```

| `Storage` | What becomes of it |
|---|---|
| `scan`, under `stream`, `fetch` and `read` | the keeper's `stream` and `fetch` |
| `put_row`, under `insert` and `update`; `remove` | the keeper's; no undo log, no index, no large values |
| `lookup` by a key and by a range | `find` by the equal values, and the range computed on what was found |
| `index_page`, rows in an index's order | `find`, sorted by the values; `at` is the place of the last one given |
| `row_count`, `relation_size` | `count`; 0 |
| savepoints | `mark` and `back`, where those of the listener are |

- A kept table is in the catalog as any other, with its columns, its types and its index, and its containers are empty. It is the keeper that says which tables it keeps, so the catalog's format does not change. The planner, the executor, views, `RETURNING` and `ON CONFLICT` do not either. A recursion, a question to one and rows kept for a statement (QC2, QC3) read by the same functions.
- For other tables the price is a test of one pointer for a call, and none for a row that is read.
- A kept table cannot be changed by DDL, have a GIN index, be partitioned or be read by a bulk load. These are errors XX000: a bench has no such statement.
- `External`, by which the engine reads relations of the table model (`Database::attach`), is not enough: it cannot be written to, and its cells are made one by one as Writ values.
- Who the keeper is, the session says for each run: the bench stays one for a kind and a thread, and the actor that runs is the keeper. The columns `reeve_actor` and `reeve_row`, the views over them and the actors' numbers on the bench go.
- A keeper is told of everything, so it stands for the listener of section 3 of [reeve-actors-design.md](reeve-actors-design.md) too, and `ChangeListener::keys` goes.

## 3. The machine as a keeper

- **Which rows.** Those the next step begins with: `Machine::rows` of a state gives them, with what was written since the last step. A handler's second statement sees what its first one wrote, as today. It needs the same by the first columns' values. The runs are sorted by all columns in order, so this is a search in each run.
- **A value asked for that is no symbol** of the machine is in no row. The question must not make one: symbols would grow by what is asked.
- **A RID** has to hold within an entry only. The keeper numbers the rows that it gives out, and keeps their words by the number.
- **The order of rows** without `ORDER BY` has to be the same in a replay (law S1). The order of words is not: a symbol's number depends on when it came. So what a read has found is sorted by the hash of what is in the row, as the bench's keys do it now. A search finds few rows; a scan pays for the sort.
- **A state is a set at a statement's end.** Within a statement it is not: of the rows 1 and 2, `update t set n = n + 1` makes 2 and 3, and while it runs there are two rows 2. So the keeper has a list of the rows that were written since the last end, each with its own number, and a row may be there twice. `ended()` leaves one of them, and takes a row of an open state out of the other table. It is what `wrote` does now, without a write to the bench. `INSERT .. RETURNING` and the number of rows are as now.
- **A numeric** loses its zeros at `ended()` too, since `RETURNING` shows them.
- **An open state** is two kept tables over one relation.
- **Going back.** A savepoint (`error_of`, a `try` in a handler) marks a place in the list of what was written, and what came after it is undone in the machine's waiting changes. An entry that fails is `drop()` of the supposition, as now.
- **A timer** that a handler sets for a time already past waits for the next step; the keeper shows it, and the machine gets it later, as `late_` does now.
- **The number of rows** that plans reckon with stays 10,000, so that a plan does not depend on the state.

Nothing is brought to the bench when an actor wakes, and nothing is taken off.

## 4. Laws

- **N1. As an ordinary table.** Random statements over kept tables and over ordinary ones with the same rows, the corrections of a set made by hand in the second: the same rows, counts, `RETURNING` and errors after each statement, savepoints among them.
- **N2. Replay** (S1, S3, S5 of the actors), with the machine opened again between entries, so that symbols have other numbers.
- **N3. Nothing else changes.** All tests of actors as they are, but those of the bench's own tables.
- S4 goes, with `differs()`: there is no second copy.
- **Costs**, `benchmarks/reeve_actor_bench`: `nothing`, `ruled`, `handled` and `both` are not to be dearer (115,160, 374,000, 810,352, 2,078,500 instructions), and what wakes an actor is not to grow with its rows in the bench's part. An awake actor of ten rows has 30.3 KB now. A handler that reads a whole large state has to be measured apart, because of the sort.

In `handled` the larger part is the statement itself: reading, binding and planning. The gain is to be looked for in waking, in memory and in rules that change many rows, more than in one small statement.

## 5. Steps

1. **KT1.** `RowKeeper` in the storage and a keeper of a plain vector for the tests: N1, and what a statement over ordinary tables costs, which is not to change.
2. **KT2.** `Machine::rows` by the first columns, without a symbol made; the machine as a keeper; the bench without rows. N2, N3, costs.
3. **KT3.** What is left over goes: `sets_`, `put`, `wrote`, `differs`, the slots. [reeve-actors-design.md](reeve-actors-design.md) tells it so.

## 6. Left open

- **Relations that rules derive**, readable by handlers. With a keeper they cost nothing until they are read. They are of the last step, and a handler would have to know that.
- **Incremental views** have their output twice as well, in the circuit and in the view's table. There the table is the truth, in a store on the disk, and the saving would go the other way: a circuit that reads tables. See [query-core-design.md](query-core-design.md), 4.
