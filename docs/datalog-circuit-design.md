# The circuit: a network of rules kept as rows

**Status:** built 2026-12-25 (K2a to K2e). Step K2 of [datalog-reasoning-design.md](datalog-reasoning-design.md)
(D1, D2, D6), in detail; K3 follows from it almost for free. Below it is
[flow-design.md](flow-design.md): batches, nodes, arrangements.

## 1. The idea

D2 made rules rows of their shape's parameter table, and left the shapes themselves as code: a
chain of nodes each. K0a measured what that leaves: a step pays about 2,300 instructions for
every shape there is. Here **the whole network is rows**. What is code is a *pattern*, the way one
literal is read, and there are few of them however many rules and shapes there are.

RETE's parts and their places:

| RETE | Here |
|---|---|
| a beta node: a prefix of conditions, constants included | a number, `b` |
| the network's edges | rows of `net`: (pattern, b, constants, b') |
| a token: a partial match at a node | a row (b, the variables' values) |
| a beta memory | the rows of one `b` in the arrangement of tokens |
| an alpha memory | the facts of a relation arranged by a pattern's columns |

So rules added or removed, of a known shape or a new one, are changes of `net`; and one join
finds the partial matches of *all* rules that wait for a fact.

## 2. Patterns

A rule's body is put in an order (section 6) and its literals become patterns. A pattern says for
each column of the relation what it is:

| Column | |
|---|---|
| **key** | equal to a variable bound before: its place in the token |
| **constant** | equal to a constant of the rule: its place among the edge's constants |
| **new** | binds a variable: the token grows by it |
| **same** | equal to an earlier column of this literal |
| **any** | `_` |

`takes(x, "aspirin")` as a first literal and `takes(y, "codeine")` in another rule are one
pattern: (new, constant). There are at most a few for each relation, whatever the rules.

| Kind | What a token at `b` does |
|---|---|
| match | meets the facts equal in the key and the constants; each gives a token at b' |
| absent | goes to b' if there is no such fact |
| compute | goes to b' if conditions on its values and the edge's constants hold, with values computed |
| head | gives a row of the head's relation, its columns' values computed; the edge's b' is the rule's number |

**A match takes in what follows it**: the conditions and the computed values up to the next literal
are the match's own code, their constants the edge's. `a(x), b(y), x < y` then makes no token of a
pair that fails, as RETE's join node does not. Kept apart, the condition would leave in memory every
pair of rows that join. An absence multiplies nothing, and takes in nothing.

**Expressions.** A let or a test whose operations all work on words is a `Select`, a node like the
others. One that needs the texts or the records (`cat`, `match`, `[a, b]`), or can fail (`x / y`,
`to_number(t)`), runs in the engine, row by row (`lib/functions.hpp`). A call that fails gives no
match, as in Soufflé, and so does a `range` whose step leads nowhere: one rule's data never stops
a step. An expression as an argument is a let of a variable of its own; a head's come last,
so rules that differ in them alone share their bodies. `x = y` makes two names of one value and
is no pattern. `autoinc()` is refused for good: a step takes rows back by computing them again.

A record is a number for its list of fields (`Records`), as a symbol is one for its text. Both are
freed when no table holds them: once as many came as a sweep had left, and an eighth of the
tables' rows, so that sweeps cost a constant for each that comes.

A token holds every variable bound so far, dead ones too, so a prefix is shared by rules whose
later conditions differ, as in RETE.

## 3. State

All of it is arrangements of words; `n` is a number of columns, so tables of one kind but other
widths are apart.

| Table | Rows | Read by |
|---|---|---|
| facts of R, for each order asked for | key, constants, the rest | tokens that come |
| counts of R (derived) | the row; its weight the number of derivations | what makes R a set |
| tokens | b, values | a new edge from b; `sys`; explanations |
| waiting, for each (R, key columns, width) | key, pattern, b, the other values | facts that come |
| net | pattern, b, constants, b' | matches found by the key |
| net by constants | pattern, constants, b, b' | facts for patterns without a key, and for keys with many tokens |
| kids | b, pattern | tokens that come |

A token is stored once in `tokens` and once in `waiting` for each *pattern* among its node's
children, not for each child: a thousand rules that continue one prefix with `takes(x, c)` and other
constants make it wait once.

## 4. A step

Relations are taken in the order of their strata, and only those that have changes, from a queue.

**Rules first.** An edge (p, b, c, b') that comes or goes: the tokens at b (from `tokens`) meet the
facts by the key and c; the results are changes of tokens at b'. A prefix's first pattern is a
change of `kids`, and its tokens go to `waiting`. This uses the state before the step.

**Then each relation R**, when all that derives it is done:
1. Its changes of counts give its changes as a set, ΔR: a row whose count leaves or reaches 0.
2. For each `waiting` of R that has rows: ΔR ⋈ waiting by the key, then ⋈ net by (pattern, b,
   constants): changes of tokens. `waiting` is as it was before the step.
3. ΔR goes into R's arrangements.
4. The changes of tokens that wait for R, held until now, meet the new R by the key, then net.
   They go into `waiting`. New ones that wait for R again (a relation read twice) follow, until
   there are none.

**A match is counted once**: old tokens with the changed facts, changed tokens with the new
facts, `T·ΔR + ΔT·R'`; the edges before both, `T·Δnet·R`. The sum is `T'·net'·R' − T·net·R`. No order
among the tokens is needed, only that a relation is complete before it is read. The rows of one
`waiting` may be of any depth of any rules, for that reason.

A changed token goes through `kids` to its patterns: what computes and a head at once, a match and
an absence when their relation is complete.

**Absent**: `T·net − T·net·D`, D the set of the relation's rows cut to the key's and constants' columns,
kept by counts. Where a fact is there the two cancel. D is a relation of its own unless all columns
are asked: the circuit adds the rule that keeps it, `cut(x, y) :- r(x, _, y, x)`, with the first rule
that asks it and takes it away with the last. So an absence reads a set like a match does, and is
stepped by the same operators with the sign turned.

**The other way round.** By the key first, a fact meets the tokens of its `x`, and the edges sort out
the constants: the work is the partial matches about `x`, not the rules that name the constant.
Without a key that is every token of the pattern, so the edges come first then: (pattern,
constants) → b → its tokens. RETE has the second way alone.

With a key and constants both ways are open, and an `x` with a million partial matches or facts must
not cost a million. A table says how many of its rows begin with a key by two searches a run:

| What comes | By the key | By the constants |
|---|---|---|
| a fact | the tokens that wait with its key, then their edges | the edges of its constants, then the tokens of (key, pattern, b) |
| a token | the facts with its key, then the edges | its edges, then the facts of (key, constants) |
| an edge | its tokens, then the facts with their key | the same tokens, then the facts of (key, constants) |

The first way is taken while a key has at most 64 rows in a run, without a further question. Above
that both counts are asked, for each row and pattern, and the less is taken. What the second way
needs (the net by constants, the facts by key and constants) is made for a pattern when it is first
taken, and kept up to date from then on.

## 5. Aggregates

`c = count : { takes(x, d), d != "aspirin" }` is a value for each *group*: the rule's variables that
the aggregate reads, and its constants. Three relations stand behind it, the same three for all rules
whose aggregates differ in constants alone:

| Relation | Rows | From |
|---|---|---|
| asked | the groups, (x, "aspirin") | a head in the middle of each rule that asks |
| found | a group, the target's value, witnesses; as often as the body holds | the rule `found(g.., v) :- asked(g..), body` |
| values | a group, its value | found, reduced |

The rule goes on by matching `values`. So only groups that are asked for are computed; a body that
could not run alone (`m < n`, `n` the rule's) needs nothing special; a `count` or a `sum` of nothing is
0 since the group is there; and aggregates within aggregates are rules within rules.

**Reducing** costs the rows that changed, not the group:
- `count`, `sum` and `mean` are totals whose parts add up: rows (group, part) whose weights are the
  number of rows and the 32-bit digits of the sum in a fixed point with every double's place
  (`lib/aggregate.hpp`). A sum of floats is exact, so it does not depend on the order or on what
  came and went. The rows found are not kept.
- `min` and `max` keep the rows found, sorted; `Extreme` finds a group's first or last row that is
  there. Of equal rows the witnesses are the least, the first before the second, by their texts if they are symbols (a record's
  is its number, which is any); so the batch engine has it too, whatever the order of its rows. For `max`, and for witnesses
  that are symbols, the rows with that value are read.
- `min` and `max` of texts read the group: a symbol's number has no order of its text's.

**Asking is no dependency.** A group's value depends on the body alone, not on who asks. If `asked` were
ordered after the rules that ask, an aggregate that rules of two strata share would close a circle that
the program does not have. So `asked` has no place in the order, and an aggregate can have several
turns in a step: a group is there before any token waits for it, and leaves after the last, so what
was derived with other groups does not change.

## 6. The order of a body

The next literal is one that can be decided at once (a test, a let, an absence whose variables are
bound), else the match with the most columns known, constants and bound variables; among
equals, as written. Aggregates come last: the fewest groups are asked for. It depends on the rule's shape only, so equal prefixes stay equal and are
shared. Sizes come in when a shape is planned again (D2), which K3 brings.

## 7. What it costs, and why it is not weaker than RETE

- An event looks into each `waiting` and each arrangement of its relation: a number that depends
  on the patterns, not on rules or shapes. The rest of its work is partial matches of its `x`, or
  edges of its constant, whichever are fewer.
- RETE's right activation visits every node under the constant's alpha memory, with unlinking
  those whose left memory is not empty. That is the second way of section 4, and the cost here is
  never more, to the logarithm of the runs.
- RETE's left activation visits every child of the node. Here a token meets the facts of its `x`,
  or its children, whichever are fewer.
- Tokens are as many as RETE's, and stored a second time for each pattern that waits. This is
  the price of finding them by the key across all rules.
- A value computed after an absence or an aggregate makes a token of its own: one more for each,
  not more in order.

## 8. Laws, and how they are tested

L1 to L4 of the main design. On random programs and random steps of facts and rules:
- **C1.** After each step every relation, and every table of section 3, equals those of a new
  circuit made from the program and the facts of that moment (L1, L7).
- **C2.** A step and its reverse give the same tables back (L2).
- **C3.** The rows put out by a match are as many as the new partial matches, counted by a plain
  evaluation of the prefix (L3).
- **C4.** An event among 1,000 shapes of 1,000 rules costs at most twice what it does among one of
  ten (L4), in rows met and in instructions.
- The corpus's programs without recursion give what Soufflé gives.

## 9. Steps

- **K2a.** Built. Patterns from rules (`ee`'s analysed program), the tables, matches, tests of words, heads,
  counts; rules in and out. C1 to C4 without negation. `rules_bench` with the circuit.
- **K2b.** Built. Absences.
- **K2c.** Built. Functors that need texts, lets; the corpus: `tests/circuit/corpus.txt` says for each of
  its programs that it is equal, or what it needs that is not there yet.
- **K2d.** Built. Aggregates.
- **K2e.** Built. The choice between the two ways for patterns with a key; a match with its own
  conditions; C3's test. With 3,000 partial matches and 1,500 facts of one `x`, an event of a rule
  among them meets 24 rows; the first such event, which makes the second way's tables, 6,024.

**K2a's costs** (`rules_bench N circuit SHAPES`, build/release, 2026-12-25: instructions of a step that
completes one match, the median; beside it today's engine with its shapes folded, K0a):

| Rules, shapes | Today's engine | The circuit |
|---|---|---|
| 1,000, 1 | 22,781 | 36,955 |
| 10,000, 1 | 23,896 | 36,958 |
| 100,000, 1 | 23,533 | 40,999 |
| 10,000, 100 | 257,701 | 97,236 |
| 10,000, 1,000 | 2,269,007 (as a table, K0) | 98,120 |
| 100,000, 1,000 | not run | 105,018 |

- **Shapes no longer cost**: 1,000 of them cost what 100 do. Those sets have 40 patterns; the step from
  1 shape to 100 is that from 3 patterns to 40.
- **A rule in or out** costs 41,000 to 46,000 instructions, its tree given, a rule of a new shape too.
- **One shape costs 1.6 times today's engine.** The step is a chain of about 20 node runs over a few
  rows each. Making short chains one loop (D11's neighbours) is where to look, when the rest is
  there to be measured with.

**K2e's costs**, the same probe on the same day; beside it K2d by the same bench:

| Rules, shapes | K2d | K2e |
|---|---|---|
| 1,000, 1 | not run | 38,134 |
| 10,000, 1 | 37,174 | 38,153 |
| 100,000, 1 | not run | 42,192 |
| 10,000, 100 | not run | 101,535 |
| 10,000, 1,000 | 98,551 | 102,924 |
| 100,000, 1,000 | not run | 110,194 |

The 3 to 4 % are the question whether a key has many rows. A rule in or out costs 50,000 to 58,000
(46,000 to 54,000 at K2d).

The library is `dsl-engine/circuit` (`memoria::circuit`), on `flow` and `ee`, without the SQL engine.
Recursion: [datalog-recursion-design.md](datalog-recursion-design.md). A program the circuit does not take is
refused with the place of the first rule that needs what is missing.
