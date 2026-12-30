# Deem: two sides, `must` and `may` (DL1)

**Status:** draft 2026-12-30, nothing built. The first step of [deem-language-design.md](deem-language-design.md), its section 3 made precise. Decided by the user: what acts reads `must` only, and a recursion that was cut leaves everything possible. The rest is decided here, to be changed if it proves wrong.

## 1. Two kinds of gap

| | A cut | An open fact |
|---|---|---|
| what is not known | all of a relation that was not found yet | single rows |
| how long | till the recursion is finished, mostly a few steps | till somebody answers, maybe never |
| `may` | everything: not a set of rows that could be kept | a set of rows, finite by the bound |
| who knows it | the circuit, when it stops | the state |

One way of doing both would be dear or wrong. If a negation over a cut recursion were empty until the end, every row that rests on it would go at each cut and come again after it: work by the size of the relations, for a cut that has to do with one question. If open facts were a mark on the relation, one question to one customer would stop the answers about all others.

So a cut is a **state of a relation** and is asked where something acts (DL1a). An open fact makes **a second relation** with the rows of `may` (DL1b). The two meet in rules that act.

## 2. A cut (DL1a)

### What the circuit has

Nothing changes in how rows are kept ([datalog-events-design.md](datalog-events-design.md), 6). At a cut a relation is one of

| | Rows that are there | `must` | `may` |
|---|---|---|---|
| finished | all | the rows | the rows |
| `part`, and only additions came since the last finish | those found so far | the rows | everything |
| `part`, and something went | some of them may still go | nothing | everything |
| `old`: over a negation or an aggregate of one of these | as at the last finish | nothing | everything |

The third line is coarser than the language's design, which would keep the rows of the levels below the tail. That needs a level in whatever reads them. A recursion is told to have lost something when a derivation of one of its rows went since it was last finished, a rule taken away included.

### Rules that act

A rule **acts** if its head is an action, an event, a timer or a wish for a state. Its conditions are read on the side of `must`:

- `r(x)` waits while `must r` is nothing, by the table above;
- `!r(x)` and an aggregate over `r` wait while `r` is not finished.

To wait is to have no match. An event does not come again by itself, so its action is left out, and not put off. A wish that lasts comes when the recursion is finished.

**How.** The machine has a relation of its own, `cut(relation, side)`, with a row while that side of the relation cannot be used, and a rule that acts has `!cut("danger", "may")` as its last condition for each derived relation it reads. When a phase has run, the machine asks the circuit what is unfinished, puts the rows of `cut` in or out, and lets the phase finish once more. Only heads of rules that act can change by that, and nobody reads these in the same phase. While nothing is cut and no row of `cut` is there, nothing is done.

- The conditions are there only in a machine with a budget, or with a rule that has `may` or `gap`. The first of these brings them into the rules that there are.
- They come last, so rules go on sharing what they shared.
- **What was decided is certain.** A state holds what was wished, whatever was unfinished then. So a cut is not passed on through a wish: a later phase reads the state as finished. Today it is passed on, and a negation of a state in a later phase waits for a recursion it has nothing to do with.

### `may` and `gap`

```
warn(q) :- ask(q), may danger(q).
look(q) :- ask(q), gap danger(q).
```

Both are conditions of the body, not to be negated and not inside an aggregate. A rule with one is several rules of the circuit, any of which may match:

| | `may r(x)` | `gap r(x)` |
|---|---|---|
| the rows | `r^(x)` | `r^(x)`, and `r(x)` is not there |
| `r` is not finished | `cut(r, may)` | `cut(r, may)`, and `r(x)` is not there |
| nothing of it is certain | | `cut(r, must)` |

`r^` is `r` itself while it has no second relation (section 3). The negation here asks what is there now, and not what was at the last finish: otherwise a row just found would be certain and in the gap at once.

- **Variables.** Everything is possible while `r` is not finished, so the second and the third line name no rows: they need every variable of `r(x)` bound by another condition. If one is not, those lines are left out, the rule gives the rows that are known, and a note says so.
- **In a rule that derives** only the first line is there. The head is then unfinished with `r`, which says the same.
- `may` and `gap` are words only before a relation's name. A relation can be called so.

### What a program with a budget has to change

`!r(x)` in an action over a recursion that was cut gave the answer of the last finish. Now it gives none. Whoever wrote

```
say("not known yet", x) :- ask(x), !path(x), sys_unfinished(_, "path", _).
```

writes `gap path(x)` for the last two. `sys_unfinished` stays as it is, for the relation as a whole.

## 3. An open state (DL1b)

```
.decl consent(c: symbol, v: symbol) state open case(c), answer(v)

+consent(c, v)  :- said(c, v).
+!consent(c, v) :- denied(c, v).
-consent(c, v)  :- withdrawn(c, v).
```

### Its rows

Beside the state there is another one, `not consent`, with what is known not to be so.

| Wish | `consent` | `not consent` |
|---|---|---|
| `+consent` | in | out |
| `+!consent` | out | in |
| `-consent` | out | out |

So the later word replaces the earlier one. Both in one phase: in wins over out in either state, the row is in both, and that is a conflict.

- `must consent`: in `consent` and not in `not consent`.
- `may consent`: in `consent`, or within the bound and not in `not consent`.

A row given both ways is in `may` and not in `must`: in the gap. Each phase has the two relations as it sees the states. They are rules of the machine at the place of the declaration, so `why` explains their rows as any others.

**The bound** is conditions over the attributes, by relations that are not derived in a later phase than the first that reads the state. Each attribute has to be in one of them.

### What rests on it

A derived relation is **two-sided** if a rule of its own reads a two-sided one, other than by `may` or `gap`. It then has a second relation, `r^`, and each of its rules is in the circuit twice:

| | positive condition | negation |
|---|---|---|
| for `r` | `s(x)` | `!s^(x)` |
| for `r^` | `s^(x)` | `!s(x)` |

Rules that act are there once, by the first line. All others are as they were: a program without an open state has not one row or edge more (B2).

- **A relation becomes two-sided** when such a rule comes. The rules that fill it get their second form, those that negate it are put in again, and what rests on them follows. It stays two-sided when the rule goes: `r^` then has the rows of `r`.
- **Aggregates.** In a rule that acts, an aggregate over a two-sided relation needs all of its rows to be certain: the matches are counted on both sides, and the numbers have to be equal. The side of `must` lies within that of `may`, so equal numbers mean equal sets, whatever the function. In a rule that derives it is refused: the possible values are not a set of rows. The way out is to decide first, by a wish for a state. Values as intervals (`n in lo..hi`) come later.
- **`+r(..)` and `-r(..)`** of a two-sided relation speak of its `must`, in rules that act. In rules that derive they are refused.
- **Relations on demand** cannot rest on an open state yet. Refused, with the reason.

### With a cut

A cut concerns the relations of the circuit, and `r^` is one: `!r(x)` in a rule that acts is `!r^(x), !cut("may r", "may")`. Nothing more is needed for the two to work together.

## 4. What it says

- `sys_gap(phase, relation, cause)`: the relations of a phase that have a gap now: `cut`, `open`. Seen as the others are.
- `? r` in `deem --steps` shows the rows of `must`, then those of the gap with a `?` before them.
- `why not` of an action that a cut kept back says so: "'danger' is not finished", in place of a condition nobody wrote.

## 5. Laws and tests

- **B1.** Random programs with open states: for each way the open facts can be, a plain evaluation gives rows between `must` and `may`.
- **B2.** Without a budget and an open state: the same edges, rows and costs. Golden outputs stay.
- **B4, B5.** Random programs with recursions, once with budgets of one or two levels and once without, the same facts in both. At every step the actions of the first are among those of the second, those by `may` take in all of them, and `gap` is what `may` has more than `must`. When all is finished, both are equal.
- **B10.** A machine whose rules came in another order, one that was kept and opened again, one that went back over its steps: the same.
- `tests/circuit/steps/budget`: the two actions that asked for "not known yet" are written with `gap`.

**Costs**, by `benchmarks/machine_bench`: with a budget and nothing cut, an event may cost at most 10 % more than now. Without a budget, nothing.

## 6. Steps

1. **DL1a.** `lost` in the circuit; `cut` and its conditions; states end a cut; `may` and `gap`; `why not`.
2. **DL1b.** `open`, the second relations, aggregates in rules that act.
3. `sys_gap` and what `deem` shows, with each of the two.
