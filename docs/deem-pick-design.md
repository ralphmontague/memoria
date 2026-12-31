# Deem: a table with sums, and `pick` (ST1)

**Status:** draft 2026-12-31; ST1a and ST1b built 2026-12-31, ST1c is to come. The first step of [deem-structures-design.md](deem-structures-design.md). The user left the decisions to the author; they can be changed.

A row is drawn with a probability in proportion to its weight, by a column of weights whose sums are kept **(user)**. Deem and SQL both need it.

## 1. What is there, and what is missing

`draw` is there since DL4: `_ = min n : { r(q, y, w), n = lot(w, seed, y) }`. Its winner is stable, and it costs a look at each row of the group for each new seed. Where a group is large and seeds are many (which case to try next, which rule to test, which of a million rows to look at), the look is what it costs.

The other uses that the plan had for this table do not need it. Frequencies and entropy are `count` and `sum`, which cost a step by the rows that changed ([deem-measure-design.md](deem-measure-design.md)).

So ST1 is `pick`: one search for a seed, whatever the size of the group.

## 2. In the language

```
won(q, y) :- ask(q, seed), _ = pick w by seed : { offer(q, y, w) }.
```

- **An aggregate**, written as `min` and `max` are. `w` is the weight, a number. What comes after `by` is one value or more, bound outside: a number, a float, a symbol. A record is refused, as in `lot`.
- **The row** comes by its witnesses, as with `min`: variables of the body that the head uses. Its value is the weight that they had together, so `n = pick w by seed : ..` tells it as well.
- **Weights add up**: if a row of witnesses comes from several rows of the body, it has the sum of their weights, as `sum` counts them.
- **A weight below 1 is never drawn**, and takes from nobody; one past 2^32 neither, as in `lot`. A group in which nothing can be drawn has no value.
- **The probability** of a row is its weight by the sum of the weights.
- **The plan had `y = pick y by w, seed : ..`**. The form here needs nothing new in how variables are bound, and takes more than one witness.

**What is drawn** follows from the contents of the group and what is after `by`. The rows stand in the order of a hash of their witnesses, by the text where one is a symbol. The number below the sum is a hash of what comes after `by`. So a replay, a copy and a machine opened again draw the same, and the batch engine as well. A witness that is a record is refused, since a record is a number in a machine's table; its fields can be drawn.

**`draw` or `pick`?** `draw` keeps its winner when others come and go, so it is for a choice that is held. `pick` may give another one after any change, so it is for a choice that is made once, at an event. A rule over states with `pick` in it is allowed, and gets its rows anew whenever the group changes.

The group is told by `by` too: `pick w by seed, q` draws apart for each `q`, and `pick w by seed` draws for two equal groups the same row.

## 3. The structure

The circuit keeps relations in `flow::Arrangement`, sorted runs in which a row's weight (how often it is there) is the sum of its weights in the runs. For `pick`:

- **A row is (group, hash, witnesses), and its weight is the weight to draw by**, times how often the body has it. Then the arrangement's own merges add up, a row that goes is a negative one, and a row at 0 is merged away. `count` and `sum` use the same device.
- **A run gets its running sums**, one number a row, made once: a run never changes, and has a number of its own. Making them costs an addition for each row, once in each merge that made the run.
- **A search** goes over the runs together. The row in the middle of the longest range left is looked up in the others, the sums before it are added, and one side goes. With `r` runs of `n` rows this is `r log² n` comparisons at worst.
- **The newest rows**, 1,024 at most, are a run without a number. Their sums are made again for each step that changes them.

A weight is 2^32 at most, so a group of less than 2^31 rows has a sum below 2^63, and nothing has to be refused at run time.

**What comes after `by`** is made one number before the rule is planned: `_ = pick w by a, b : ..` becomes `s = lot(1, a, b), _ = pick w by s : ..`. Both engines take the second form.

## 4. In a step

A `pick` has the relations of an aggregate and one more. The rows are found once for a group, however many numbers draw from it:

| Relation | Rows |
|---|---|
| asked | a group, the number it is drawn by |
| groups | a group |
| found | a group, the weight, witnesses |
| values | a group, the number, the weight of the winner, its witnesses |

Values are made again for the groups that changed, for each of their seeds, and for seeds that are new. A new seed for a group that did not change costs its search and nothing else.

**In other places**: the batch engine draws by a pass over the group, for the same row. `? why` names the winner's rows, and says that they were drawn, by what. The structure is not in an image: it is made of the rows, as the running sums are.

`by about` and other structures by name come with ST3. An aggregate says by itself what it needs, and the engine has one way to do it.

## 5. SQL

The same for a table of a store: `CREATE TABLE .. WITH (sample_by = w)`, and a row by its weight in one descent. The containers' trees keep sums in their branches already. How it is asked for has to be settled first: PostgreSQL's `TABLESAMPLE` takes a method with arguments, so `FROM offers TABLESAMPLE weighted (3) REPEATABLE (seed)` for three rows would be its form. It is a step of its own (ST1c), and touches the storage and the planner.

## 6. Laws

- **P1. The row is the plain model's**: a sorted list with a running sum, after random changes, for random seeds; the batch engine's too.
- **P2. Chance**: over many seeds each row comes in proportion to its weight.
- **P3. Nothing of the order of changes, of merges, of the machine**: the same contents and the same seed, the same row; on machines of a type, on one opened again.
- **P4. Refusals** in the user's words: `pick` without `by`, a weight that is no number, a record after `by`, a record drawn, nothing drawn.
- **Costs**: a seed for a group of 100 to 1,000,000 rows, a change of one row; beside `draw`.

## 7. Steps

1. **ST1a.** Built. The language and the batch engine: `front/datalog.cpp`, `ee/lib/analysis.cpp`, `exec/dl_pick.hpp`.
2. **ST1b.** Built. The circuit: `circuit/lib/sums.hpp`, `Circuit::Impl::draw`. `[pick]`, `tests/circuit/steps/pick`, `pick` in the random programs of the circuit, of the machine and of SQL's incremental views.
3. **ST1c.** SQL's tables, with a design of its own.

## 8. What it costs

`benchmarks/library_bench pick|draw N`, `build/release`, median user instructions of a step, one group of N rows:

| N | a new seed, `draw` | a new seed, `pick` | a row comes, `draw` | a row comes, `pick` |
|---|---|---|---|---|
| 100 | 428,931 | 103,177 | 46,148 | 54,775 |
| 10,000 | 30,462,233 | 119,554 | 51,210 | 72,324 |
| 100,000 | 367,051,779 | 129,977 | 83,847 | 81,046 |
| 1,000,000 | | 143,731 | | 94,937 |

In both a row that comes while one seed is there has its value looked up again. The mean of `pick` is a third above its median: some steps merge runs, and the running sums of a merged run are made anew.

The table takes a word more for each row than that of `min`.

Who does not use it does not pay: an order of `exceptions_bench` takes 173,967, 394,800 and 581,329, and took 174,023, 394,839 and 581,319.

## 9. What it showed

Random programs with `pick` found two faults that `min` and `max` had before it:

- **A question chose.** `? e(3, 6)` of a relation declared `demand` passed 6 down to a variable that an aggregate of the rule chooses, so the choice was made among the rows with 6 alone, and a row that is not there was the answer. What an aggregate chooses is no longer passed down.
- **A value that is known already.** In `n = min p : {..}` with `n` bound by another literal, the witnesses were not taken for bound, and the rule was refused.

And one that `pick` itself brought. The grammar took any name before an expression for an aggregate, so `n = sum strlen(y) : {..}` was read as an aggregate `strlen`. `pick` and `by` are words of the lexer now, and names wherever else a name can stand, as `may` is.

56 mutants of the new code, all caught in the end. Three places in the code did nothing, and these went; for the others that came through at first the tests were made stricter. The last of them changed no answer, only the number of turns that relations take in a later phase, so a test counts the turns.
