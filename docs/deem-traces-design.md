# Deem: facts as values, traces, suppositions, dated states (DL3)

**Status:** DL3a (facts as values) and DL3b (`sys_trace`) built 2026-12-30, the rest a draft. Section 5 of [deem-language-design.md](deem-language-design.md) made precise. That a rule may ask for a supposition was decided by the user on 2026-12-30; the rest was left to the author and can be changed.

## 1. A fact as a value

A trace speaks of facts, so a fact has to fit into a column. This was planned for DL4 and comes first now.

```
.decl doubt(f: fact, why: symbol) state
+doubt(fact decided(q, w), "weak") :- decided(q, w), weak(q).
again(q) :- doubt(fact decided(q, _), _).
```

- **`fact r(x, y)`** is an expression. In a head it makes the value, in a body it also takes it apart, as a record does. `r` is a declared relation, and its columns give the types. In a component a name is the instance's, and a parameter is the relation given.
- **`fact`** is a type of its own. Two facts are equal when the relation and all cells are. There is no order among them.
- **`fact !r(x)`** says that the row of an open state is known not to be so.
- Whether the fact holds is another question: `fact r(1, 2)` can be written of a row that is not there.
- Inside it is a record, with the relation's name as the first field. It is a name and no number, since a program's relations come while it runs. It is printed as it is written: `fact decided("ice", "stay")`.
- A machine keeps the type `fact r` from the first fact of `r` that it meets, in its record too. A program without steps has no facts as values, and is refused with the place.
- **An open cell** is written `_` in a fact that the machine makes (section 2, `absent`). It is met by `_` only.

## 2. A trace

```
+sys_trace(fact decided(q, w), 200) :- hard(q), decided(q, w).
```

After the step in which this is wished, the machine looks for the reasons of the row, as `why` does, over what the step left. It explains 200 facts at most. The answer comes as events in the next step:

| Relation | A row says |
|---|---|
| `sys_step(f, g, rule, h)` | in the trace of `f`: `g` is there by the rule, and rests on `h` |
| `sys_end(f, g, kind, place)` | the trace ends at `g` |

**The facts are the nodes.** The first design numbered the nodes and gave each a parent. A row that is met twice is explained once, so the trace is a graph over facts, and rules join it by them without numbers. It has no circle: no row rests on itself.

**Which of its reasons.** A step runs in phases, and a fact can come into it more than once: a row that was in a state before the step is wished again by a rule that has read it. Told by the wish, the row would be its own reason. So a fact is told of where it was first:

1. a row that was there before the step ends the trace (`given`, `said` or `lost`), whatever wishes it again;
2. a wish of an earlier phase goes before one of a later phase;
3. what is so goes before what may be, unless the first rests on the second within one recursion (`d(x) :- may d(y), ..`);
4. a relation on demand has a table for each way to ask; the row is told from the table that stands lowest, by the depth of the rules and then by the round of the recursion.

**Kinds of an end:**

| Kind | It ends because | More work helps |
|---|---|---|
| `given` | `g` came from outside, or is a fact of the program's text | no: nothing is behind it |
| `said` | `g` came from outside, by a relation declared `said`: a model or a service gave it and cannot say why | no |
| `absent` | the rule needed that `g` is not there | no |
| `cost` | the work asked for was done | yes |
| `lost` | an earlier step made it, and its reasons are gone | no |
| `moved` | the rule that made `g` found some row absent, and at another moment of the same step a rule put it there | no |

`moved` stands at `g`, and the row that came is not named. An edge to it would say that `g` rests on a row it was made without: `+s(x) :- ask(x), !s(x)`. Its place is `self`: only rules put rows there within a step.

`said` was called `label` in the first design. A label is the name of a rule since DL2. A relation is declared so: `.decl verdict(c: symbol, v: symbol) event said`.

**Places:**

| Place | `g` is |
|---|---|
| `world` | a row of an event, a timer or an input; a fact of the text; a row of a state that no rule writes |
| `self` | a row of a state that the machine's rules wrote |
| `unseen` | a row of a state that rules write, put there past them |

- **Of a derived relation** (`cost`, `absent`) the place is that of what it rests on, by the rules. Where these differ, `unseen` goes before `world`, and `world` before `self`: what may have come from elsewhere is not called one's own.
- **Of a state** it is known for each row if the state is `dated` (section 4). If it is not, one row put there from outside makes `unseen` of all that cannot be told apart.
- A change of a rule past the rules is `unseen` too. It waits for DL5, where a rule has an author.

**A rule that asks for no row**, or an aggregate of none, has one step with `h = nil`. If the rule reads nothing at all, it is a fact of the text and has an end `given` too.

**An aggregate** has no node of its own: `g` rests on the rows that were aggregated. If they were not all looked at, `g` has an end `cost` beside its steps.

**A key.** Where a label decided, `g` rests on the row of `sys_over` that said so. The candidates that lost are not in the trace. They are in `why`, for a person.

**Of a row that is not there** the answer is one end, `absent`, for `f` itself.

The same row may be asked for with two budgets. The greater one is used, once.

**Who may write what.** `sys_trace`, `sys_step` and `sys_end` are declared by the machine when some text names one of them. A rule wishes `+sys_trace(..)` in any phase, and it can be given from outside like any event. A rule that wishes it has to say when: by an event, `now(t)`, or a row that came or went. No rule reads it, and none makes `sys_step` or `sys_end`.

**The work** is counted in facts that were explained, and in rows of aggregates. For one fact the search looks at no more than 100 000 rows, whatever the work; past that the fact ends with `cost`.

## 3. A supposition

```
+sys_suppose(fact wonder(c), fact open_door("yes"), 5000) :- wonder(c).
would_leave(c) :- sys_would(fact wonder(c), fact go(_)).
```

The name of a supposition, `id` below, is a fact too. A program makes as many names as it needs out of its own rows, and the answers join back to them. The fact need not hold.

After the step the machine supposes the fact, makes the steps that follow from it at the same time, writes down what they say, and goes back. It is what `Machine::suppose`, `step` and `drop` do for a caller from outside.

| Relation | A row says |
|---|---|
| `sys_suppose(id, f, work)` | wished: suppose `f`, for so many rows of work; several rows with one `id` are one supposition of several facts, and the least of their numbers holds |
| `sys_supposing(id)` | an event, there in the supposed steps and nowhere else |
| `sys_would(id, g)` | an event of the next step: `g` would be handed out, or a rule wished this row in a supposed step |
| `sys_supposed(id, how)` | an event of the next step: `done`; `cost`, the work was used up; `refused`, `f` is no fact that can be given |

- **What can be supposed** is what can be given: a row of an event, an input, a state, a timer. A derived row, an action, `nil`, and a fact with an open cell are `refused`, and nothing of that `id` is supposed. To suppose that an open fact is not so, there is `fact !r(x)`, a value of its own.
- **Asking for more than actions.** A decision is often a derived relation, and nothing is handed out. Then a rule says what it wants to know, and that rule may stand in a component:

  ```
  +sys_would(id, fact outcome(c, o)) :- sys_supposing(id), outcome(c, o).
  ```

  Outside of a supposition there is no `sys_supposing`, and the rule costs nothing.
- **The steps** go on as `deem --steps` makes them: while something waits for this time. The work is counted as `set_limits` counts it, in rows, and a step costs one at least, so that a program that goes on by itself ends too. If the machine has limits of its own, they hold besides.
- **After `cost`** there are no rows of `sys_would`: a step that was refused has said nothing.
- **A supposition starts no other one.** A wish for `sys_suppose` or `sys_trace` in a supposed step is not carried out.
- **Each begins from the same state**, the one after the step, with what waits for the next one. Two of them do not see each other, nor the answers to one another.
- **No action leaves**, and what was supposed is gone afterwards.

## 4. A dated state

```
.decl belief(x: symbol) state dated
old(x) :- dated belief(x, t), now(n), n - t > 86400.
```

- **`dated r(x, t)`** in a body: the row is there since the step at the time `t`. A row that is wished again while it is there keeps its time. A row that goes and comes back has a new one.
- The machine keeps beside it who wrote the row: its rules, or somebody from outside. A trace reads its place from there.
- A state that is not declared so costs what it did.
- It answers the second of the library's two times, when the machine learned something ([deem-library-design.md](deem-library-design.md), 2).

**Behind the step.** The first design let a trace go on into the step that wrote the row, by making it again from the record. The history that `back` uses is in memory only. A machine opened again has none, and would answer the same question otherwise than before, so its steps could not be repeated from the record. The first form ends such a trace with `lost` and says where. A program that needs the reasons of an old decision asks for the trace when it decides, and keeps what it needs of it in a state.

## 5. Why a machine can repeat it

An answer is a function of the state and of the request. It is not written into the record: a machine that is opened again makes the step again, and with it the search and the suppositions. So the search must not depend on anything that is not in the state, such as the order in which rows lie in tables.

`why` does depend on it: it takes the conditions of a rule in the order that the sizes of the tables make cheap. A trace searches in an order of its own. The next condition is the one with the fewest rows if those are 16 or fewer, else the one with the most columns known. Rows are taken by their contents: symbols by their texts, records field by field, since their numbers differ from machine to machine. T4 checks it for programs by chance.

A trace and a supposition belong to the step. With limits a step refused takes them back, `back` too.

## 6. Laws and tests

- **T1. A fact is what was written**: made and taken apart, printed and read again, it is the same, for all types of columns.
- **T2. A trace is true** (B7). Each `sys_step` is an instance of its rule: with the rows `h`, and with the absent rows absent, the rule gives `g`. Each leaf has an end, and `f` reaches all of it.
- **T3. An end is where it is said to be.** A program by chance whose test knows how every row came in; kinds and places against that. With enough work there is no `cost`.
- **T4. Again the same**: the machine opened again after any step, one of a type, one that went back and forward, all have the same answers.
- **T5. More work, more trace**: the steps found with less work are among those found with more.
- **T6. A supposition is `what if`**: the answers equal what a caller gets by `suppose`, `step`, `drop`. The machine afterwards equals one that supposed nothing, rows and edges.
- **T7. Who does not ask does not pay**: a program without these relations has the same circuit and costs the same.
- Scripts in `tests/circuit/steps`: `facts`, `trace`, `trace_first`, `trace_late`, `suppose`, `dated`, and what is refused.

**Costs.** A program that asks nothing pays nothing: `exceptions_bench` has 173 497, 394 409 and 580 545 instructions for an order, and had 173 435, 394 300 and 580 449 before (`hand`, `key`, `open`).

A trace costs about 40 000 instructions for a fact that it explains, 3 us, whatever else the machine keeps. `reasons_bench`, for an order whose decision rests on its lines, median instructions for its two steps:

| Orders kept | Lines, facts in the trace | Not asked | Asked |
|---|---|---|---|
| 1 000 | 4, 9 | 340 441 | 671 591 |
| 1 000 | 40, 45 | 485 411 | 2 205 846 |
| 20 000 | 4, 9 | 362 549 | 724 795 |
| 20 000 | 40, 45 | 516 967 | 2 364 376 |

To be stated: a supposition against `what if` from outside; `dated` for a row.

## 7. Steps

1. **DL3a.** Facts as values. T1.
2. **DL3b.** `sys_trace`, kinds and places. T2 to T5.
3. **DL3c.** `sys_suppose`. T6.
4. **DL3d.** `dated`.

After it the library's `cases` is written, on `sys_suppose`.
