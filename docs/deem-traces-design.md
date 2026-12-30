# Deem: facts as values, traces, suppositions, dated states (DL3)

**Status:** DL3a (facts as values) built 2026-12-30, the rest a draft. Section 5 of [deem-language-design.md](deem-language-design.md) made precise. That a rule may ask for a supposition was decided by the user on 2026-12-30; the rest was left to the author and can be changed.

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

After the step in which this is wished, the machine looks for the reasons of the row, as `why` does, over what the step left. It looks at 200 rows at most. The answer comes as events in the next step:

| Relation | A row says |
|---|---|
| `sys_step(f, g, rule, h)` | in the trace of `f`: `g` is there by the rule, and rests on `h` |
| `sys_end(f, g, kind, place)` | the trace ends at `g` |

**The facts are the nodes.** The first design numbered the nodes and gave each a parent. A row that is met twice is explained once, so the trace is a graph over facts, and rules join it by them without numbers. It has no circle: no row rests on itself.

**Kinds of an end:**

| Kind | It ends because | More work helps |
|---|---|---|
| `given` | `g` came from outside, or is a fact of the program's text | no: nothing is behind it |
| `said` | `g` came from outside, by a relation declared `said`: a model or a service gave it and cannot say why | no |
| `absent` | the rule needed that `g` is not there | no |
| `cost` | the work asked for was done | yes |
| `lost` | an earlier step made it, and its reasons are gone | no |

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

**An aggregate** has no node of its own: `g` rests on the rows that were aggregated. If they were not all looked at, `g` has an end `cost` beside its steps.

**A key.** Where a label decided, `g` rests on the row of `sys_over` that said so. The candidates that lost are not in the trace. They are in `why`, for a person.

**Of a row that is not there** the answer is one end, `absent`, for `f` itself.

The same row may be asked for with two budgets. The greater one is used, once.

## 3. A supposition

```
+sys_suppose(id, fact open_door("yes"), 5000) :- wonder(id).
would_leave(id) :- sys_would(id, fact go(_)).
```

After the step the machine supposes the fact, makes the steps that follow from it at the same time, writes down what they say, and goes back. It is what `Machine::suppose`, `step` and `drop` do for a caller from outside.

| Relation | A row says |
|---|---|
| `sys_suppose(id, f, work)` | wished: suppose `f`, for so many rows of work; several rows with one `id` are one supposition of several facts, and the least of their numbers holds |
| `sys_supposing(id)` | an event, there in the supposed steps and nowhere else |
| `sys_would(id, g)` | an event of the next step: `g` would be handed out, or a rule wished this row in a supposed step |
| `sys_supposed(id, how)` | an event of the next step: `done`; `cost`, the work was used up; `refused`, `f` is no fact that can be given |

- **What can be supposed** is what can be given: a row of an event, an input, a state. To suppose that an open fact is not so, there is `fact !r(x)`, a value of its own.
- **Asking for more than actions.** A decision is often a derived relation, and nothing is handed out. Then a rule says what it wants to know, and that rule may stand in a component:

  ```
  +sys_would(id, fact outcome(c, o)) :- sys_supposing(id), outcome(c, o).
  ```

  Outside of a supposition there is no `sys_supposing`, and the rule costs nothing.
- **After `cost`** there are no rows of `sys_would`: a step that was refused has said nothing.
- **A supposition starts no other one.** A wish for `sys_suppose` or `sys_trace` in a supposed step is not carried out.
- **Each begins from the same state.** Two of them do not see each other.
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

An answer is a function of the state and of the request. It is not written into the record: a machine that is opened again makes the step again, and with it the search and the suppositions. So the search must not depend on anything that is not in the state, such as the order in which rows lie in tables. `why` promises this already (the scripts run on machines opened again compare its output), and T4 checks it for programs by chance.

A trace and a supposition belong to the step. With limits a step refused takes them back, `back` too.

## 6. Laws and tests

- **T1. A fact is what was written**: made and taken apart, printed and read again, it is the same, for all types of columns.
- **T2. A trace is true** (B7). Each `sys_step` is an instance of its rule: with the rows `h`, and with the absent rows absent, the rule gives `g`. Each leaf has an end, and `f` reaches all of it.
- **T3. An end is where it is said to be.** A program by chance whose test knows how every row came in; kinds and places against that. With enough work there is no `cost`.
- **T4. Again the same**: the machine opened again after any step, one of a type, one that went back and forward, all have the same answers.
- **T5. More work, more trace**: the steps found with less work are among those found with more.
- **T6. A supposition is `what if`**: the answers equal what a caller gets by `suppose`, `step`, `drop`. The machine afterwards equals one that supposed nothing, rows and edges.
- **T7. Who does not ask does not pay**: a program without these relations has the same circuit and costs the same.
- Scripts in `tests/circuit/steps`: `facts`, `trace`, `suppose`, `dated`, and what is refused.

**Costs** to be stated: a trace by the rows looked at; a supposition against `what if` from outside; `dated` for a row.

## 7. Steps

1. **DL3a.** Facts as values. T1.
2. **DL3b.** `sys_trace`, kinds and places. T2 to T5.
3. **DL3c.** `sys_suppose`. T6.
4. **DL3d.** `dated`.

After it the library's `cases` is written, on `sys_suppose`.
