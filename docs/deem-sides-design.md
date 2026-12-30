# Deem: two sides, `must` and `may` (DL1)

**Status:** 2026-12-30. Built: DL1a, the sides of a cut (`tests/circuit/machine_test.cpp`, `[sides]`; `tests/circuit/steps/sides`), and DL1b, open states (`[open]`; `steps/open`). The first step of [deem-language-design.md](deem-language-design.md), its section 3 made precise. Decided by the user: what acts reads `must` only, and a recursion that was cut leaves everything possible. The rest is decided here, to be changed if it proves wrong.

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
- `+r(x)` and `-r(x)` in a rule that acts are read as `r(x)` is. Once a row went, nothing of its relation is certain till the end, so `-r(x)` waits: the row may come again. What came or went in a step that was cut is not told again when it is finished.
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
| `r` is not finished | `cut(r, may)`, and `r(x)` is not there | the same |
| nothing of it is certain | | `cut(r, must)`, and `r(x)` is there |

`r^` is `r` itself while it has no second relation (section 3). If it has one, the two can be cut apart from each other, and the last line asks too that `r^(x)` is there or that `r^` is not finished: a row of `r` that may go is not possible once `r^` knows better. The negation here asks what is there now, and not what was at the last finish: otherwise a row just found would be certain and in the gap at once.

- No two lines match by the same row, so a rule fires once for it.
- **Variables.** Everything is possible while `r` is not finished, so the second line names no rows: it needs every variable of `r(x)` bound by another condition. If one is not, that line is left out, the rule gives the rows that are known, and a note says so.
- **In a rule that derives** only the first line is there. The head is then unfinished with `r`, which says the same.
- `may` and `gap` are words only before a relation's name. A relation can be called so.
- At most four of them in a rule: each makes up to three rules of one.
- Not for a relation on demand yet.

### What a program with a budget has to change

`!r(x)` in an action over a recursion that was cut gave the answer of the last finish. Now it gives none. Whoever wrote

```
say("not known yet", x) :- ask(x), !path(x), sys_unfinished(_, "path", _).
```

writes `gap path(x)` for the last two. `sys_unfinished` stays as it is, for the relation as a whole.

## 3. An open state (DL1b)

```
.decl consent(c: symbol, v: symbol) state open

may consent(c, v) :- case(c), answer(v).
+consent(c, v)    :- said(c, v).
+!consent(c, v)   :- denied(c, v).
-consent(c, v)    :- withdrawn(c, v).
```

### Its rows

Beside the state there are two relations more, declared with it. Their names have a space, so no program can name them.

- `not consent`, a state: what is known not to be so.
- `may consent`, derived: **the bound**, what could be so as far as nobody has said anything. Its rules have the head `may consent(..)` and come and go as any others. Without one, what is not known is not possible.

| Said | `consent` | `not consent` |
|---|---|---|
| `+consent` in a head; the fact `consent(..).` | in | out |
| `+!consent` in a head; the fact `!consent(..).` | out | in |
| `-consent` in a head; a fact that is taken away | out | out |

So the later word replaces the earlier one. The three are wishes for `consent` in the program, and three rules of the machine for each phase that wishes, over its wishes, bring the other relation after. Both said in one phase: in wins over out in either state, the row is in both, and that is a conflict.

- `must consent`: in `consent` and not in `not consent`.
- `may consent`: in `consent`, or within the bound and not in `not consent`.

A row said both ways is in `may` and not in `must`: in the gap. Each phase has the two sides as it sees the states. They are rules of the machine too, so `why` goes through them: a row that is only possible is there by a rule of the bound.

In a body, `+consent(..)` and `-consent(..)` ask what came to be known and what is not known any more, and `+!consent(..)` that it came to be known not to be so. These are changes of states, and certain.

**The bound is certain itself**: it cannot rest on an open state. It is not derived in a later phase than the first that reads the state.

### What rests on it

A derived relation is **two-sided** if a rule of its own reads a two-sided one, other than by `may` or `gap`. It then has a second relation, `r^`, and each of its rules is in the circuit twice:

| | positive condition | negation |
|---|---|---|
| for `r` | `s(x)` | `!s^(x)` |
| for `r^` | `s^(x)` | `!s(x)` |

Rules that act are there once, by the first line. All others are as they were: a program without an open state has not one row or edge more (B2).

- **It follows from the rules that are there.** When a rule makes a relation two-sided, the rules that fill or read it are put in anew, and what rests on it follows. When the rule goes, the second side goes. So a machine is the same whatever order its rules came in.
- **Aggregates.** In a rule that acts, an aggregate over a two-sided relation needs all of its rows to be certain: the matches are counted on both sides, and the numbers have to be equal. The side of `must` lies within that of `may`, so equal numbers mean equal sets, whatever the function. In a rule that derives it is refused: the possible values are not a set of rows. The way out is to decide first, by a wish for a state. Values as intervals (`n in lo..hi`) come later.
- **`+r(..)` and `-r(..)`** of a two-sided relation speak of its `must`, in rules that act. In rules that derive they are refused.
- **Relations on demand** cannot rest on an open state yet, and an aggregate within an aggregate cannot read one. Refused, with the reason. A rule that reads one on demand can fill a two-sided relation: what it gives is on both sides.

### What `must` and `may` leave out

Each open fact counts by itself. `alarm(x) :- p(x). alarm(x) :- !p(x).` holds whichever way `p` turns out, and `alarm` is not in `must`. Both sides are sound: what is in `must` holds in every case, what is not in `may` in none. They are not the narrowest bounds, and to find these is a search over cases, for a service.

### With a cut

A cut concerns the relations of the circuit, and `r^` is one: `!r(x)` in a rule that acts is `!r^(x), !cut("may r", "may")`. An open state is decided and never cut; its bound may be.

## 4. What it says

- `Machine::rows` has the rows that are certain, and of a state those known to be so. `Machine::gap` has those that may be so and are not certain. A row said both ways is in both, `Machine::both_ways` tells it.
- `? r` in `deem --steps` shows the certain ones, then the others with a `?` before them. `query` in `--mcp` has them as `possible`. `? !consent(_, _)` asks what is known not to be so.
- `why` of a row in the gap tells the way on the side of `may`, down to the bound. `why not consent(..)` of what is denied tells who denied it.
- `why not` of an action that a cut kept back says so: "'danger' is not finished", in place of a condition nobody wrote.
- A rule finds a gap by `gap r(..)`, and an unfinished relation by `sys_unfinished`. A relation of all gaps, `sys_gap`, comes with the others that the machine gets in DL3, if generic rules turn out to need it.

## 5. Laws and tests

- **B1.** Random programs with open states: for each way the open facts can be, a plain evaluation gives rows between `must` and `may`.
- **B2.** Without a budget and an open state: the same edges, rows and costs. Golden outputs stay.
- **B4, B5.** Random programs with recursions, once with budgets of one or two levels and once without, the same facts in both. At every step the actions of the first are among those of the second, those by `may` take in all of them, and `gap` is what `may` has more than `must`. When all is finished, both are equal.
- **B1 with B4.** The same programs with a budget of one level: what acts is among what acts without it, what is possible takes in all that is, and `gap` is what `may` has more than what is certain.
- **B10.** A machine whose rules came in another order, one that was kept and opened again, one that went back over its steps: the same.
- `tests/circuit/steps/budget`: the two actions that asked for "not known yet" are written with `gap`.

**Costs.** The bound was: with a budget and nothing cut, an event at most 10 % dearer; without a budget, nothing. Measured 2026-12-30 by `benchmarks/machine_bench`, 1000 events, user instructions, before DL1 and after DL1b, no open state:

| Rules, phases | Budget | Rules read | An event's step | Adding a rule |
|---|---|---|---|---|
| 1000, 1 | no | a state | 85,285 → 85,368 (+0.1 %) | 121,201 → 123,962 (+2.3 %) |
| 1000, 1 | yes | a derived relation | 86,025 → 86,444 (+0.5 %) | 121,869 → 164,062 (+35 %) |
| 1000, 2 | yes | a derived relation | 162,128 → 164,703 (+1.6 %) | 150,151 → 201,379 (+34 %) |
| 20000, 1 | no | a state | 94,518 → 94,597 (+0.1 %) | 119,182 → 121,754 (+2.2 %) |
| 20000, 2 | yes | a derived relation | 181,559 → 182,288 (+0.4 %) | 147,388 → 198,826 (+35 %) |

With a budget a rule that acts and reads what rules derive has one condition more, and is dearer to add by that. The cost of a program with open states has not been measured.

## 6. Steps

1. **DL1a.** `lost` in the circuit; `cut` and its conditions; states end a cut; `may` and `gap`; `why not`.
2. **DL1b.** `open`, `may r(..)` in a head, the second relations, aggregates in rules that act, what `deem` shows.
