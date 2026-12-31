# Deem: the logic and the language

**Status:** draft 2026-12-29, written after a discussion with the user; Q1 to Q3 decided 2026-12-30. Built are what section 2 lists the two sides (DL1, [deem-sides-design.md](deem-sides-design.md)) and exceptions (DL2, [deem-exceptions-design.md](deem-exceptions-design.md)), and of section 8 the components with relations as parameters (LB1, [deem-components-design.md](deem-components-design.md)). What the user decided is marked **(user)**; the rest is proposed, and section 14 has the questions. First of three documents; the others are [deem-library-design.md](deem-library-design.md) and [deem-structures-design.md](deem-structures-design.md).

Deem is Memoria's dialect of Datalog with what is around it: events, states, actions, phases, actors **(user)**. Logos has a facility of the same name. The dialect moves to Logos later and gets a somewhat different specialization there **(user)**; section 11.

## 1. What it is for, and the three parts

Models reason well and expensively, and cannot say how they came to an answer. Deem takes over the part of the reasoning that can be written as rules **(user)**. What is wanted of it, in this order: the same answer again, an answer that can be examined, speed, a foreseeable cost. Correctness is welcome and comes after them **(user)**. The core works in real time. Deep search is done by services: the rules state the task, send it off and take the result in as an event **(user)**.

A program runs in an actor ([actors-shard-design.md](actors-shard-design.md)), the unit into which computation is divided. Actors move only when told to, and no reasoning goes on across the network: they send each other messages **(user)**.

Determinism is needed as far as it makes an explanation possible, and no further **(user)**. So chance, races and a cut by time are allowed where their outcome is recorded.

| Part | What is in it | Test |
|---|---|---|
| **The language** (this document) | what a rule means, what the engine tells the rules about itself | it changes what follows from the rules, or needs what only the engine knows |
| **The library** ([deem-library-design.md](deem-library-design.md)) | general concepts written in the language, ready to use | rules can say it at an acceptable cost |
| **The structures** ([deem-structures-design.md](deem-structures-design.md)) | containers that hold relations and what is computed from them | its cost or its size comes from how the data lies |

Where the concepts of the discussion went:

| Concept | Language | Library | Structures |
|---|---|---|---|
| trace | ends and their places (5) | | records of steps |
| two sides, `must` and `may` | all of it (3) | `cases` makes them closer | errors with a known side |
| description length | `bits`, whole numbers (7) | `code`, `learn` | the codes |
| context | | `context` | |
| exception | labels, `over`, `key` (4) | | |
| space | the type `path` (7) | `tree` | covers, order by path |
| time | events, timers, `now` (built) | `time` | |
| uncertainty | `draw`, `pick` (7) | `measure` | weights with sums |
| need | | `need` | |
| budget | budgets and what is left of them (6) | `need` divides it | |
| self-application | facts and rules as values (8) | `forecast` | |
| a gap for a model to fill | `open` relations (3) | `question` | |
| Observer | gaps, ends, places (9) | `observer` | |
| commitment | | `commit` | |

## 2. What there is

`circuit::Machine` and `deem`, the tool that runs a program: Soufflé's dialect with `event`, `state`, `timer`, `action`, `demand`, `.phase`, `.budget`, the relations `sys_*`, `why` and `why not`, suppositions, a store. The documents are [datalog-reasoning-design.md](datalog-reasoning-design.md) and those it names. All of it stays. Components (`.comp`, `.init`) work in the machine as well (tried 2026-12-29), and the library is built from them.

The tool was called `mdatalog` until 2026-12-30, and is so in the reviews and trials from before. The new dialect is tried in it **(user)**.

Three things are missing.

**The rules cannot tell "no" from "I did not get that far".** `sys_unfinished` speaks of a relation as a whole. Tried 2026-12-29: a chain of nine edges, ice at node 6, `.budget reach N`, and rules that say "stay" if ice was found, "go" if it was not and the search ended, "wait" if it was cut.

| Budget | Decided |
|---|---|
| 3 | wait |
| 6 | **stay, and also wait** |
| 20 | stay |

The boundary moves with the budget, as it should. At 6 the machine decided two things at once: the row was found and the positive condition saw it, while the negation asks what the recursion was *when it was last finished* and saw nothing. The first design (D13 there) had such a negation wait.

**An explanation goes outwards only.** `why` answers a person or a model. No rule can read where a trace ended.

**Some things are refused where an approximation would do**: a circle through a negation, and with it an exception inside a recursion.

## 3. Two sides

### The meaning

Every relation has two sets of rows:

- **`must`**: the rows that are certainly there;
- **`may`**: the rows that are not excluded. `must` is a part of `may`.

The rows between them are the relation's **gap**. A relation without a gap is **exact** and is kept once, as now. A program in which nothing makes a gap means what it means today and costs what it costs today.

In a rule a positive condition keeps the side and a negation turns it over:

| The head's side | `r(x)` | `!r(x)` |
|---|---|---|
| `must` | the row is in `must r` | the row is not in `may r` |
| `may` | the row is in `may r` | the row is not in `must r` |

**What acts reads `must` (user, 2026-12-30).** Rules for actions, events, timers and wishes (`+s`, `-s`) are evaluated on the first line only. A cut or an unknown fact can leave an action out and never causes one. Who wants to act on less writes it:

```
warn(q)   :- ask(q), may danger(q).      // not excluded
look(q)   :- ask(q), gap danger(q).      // not excluded and not certain
```

`may r(..)` and `gap r(..)` read a relation that is finished, as a negation does. Inside a circle with `r` they are refused.

### Where a gap comes from

| Cause | `must` | `may` |
|---|---|---|
| `open`: a fact that is not known | known to be so | not known to be otherwise |
| `cut`: a recursion that was stopped | the rows found; after a deletion, none till the end | everything |
| `conflict`: rules that exclude each other (section 4) | rows without an unbeaten rival | rows that are not beaten |
| `circle`: a negation that rests on itself | true whichever way the circle goes | true in some way |
| `structure`: a container that answers approximately ([deem-structures-design.md](deem-structures-design.md), 3) | by its side | by its side |
| `declared`: the author's word | see below | |

`sys_gap(relation, cause)` names the relations that have a gap now, and `sys_sides(relation, through)` those that can have one, with the condition that brings it in. So an author sees why a relation came to have two sides.

**Open relations.** Datalog takes for absent what it was not told. An open relation has three answers:

```
.decl consent(c: symbol, v: symbol) state open

may consent(c, v) :- case(c), answer(v).

+consent(c, v)  :- said(c, v).        // it is so
+!consent(c, v) :- denied(c, v).      // it is not so
-consent(c, v)  :- withdrawn(c, v).   // it is not known again
```

Rules with the head `may consent(..)` bound it: what is possible is their rows without those known to be otherwise. They come and go as any rules, so a model can add what it holds for possible. What no rule names is not possible, and so `may` is finite. A row given both ways is a conflict.

**Declared sides.** Datalog with a fixed program and without computed values ends in polynomial time, so many tasks can only be approximated in it **(user: the formalism's limits are a finite budget too)**. The engine does not see this boundary: it reaches its fixpoint and has nothing left to do. Only the author can say it:

```
.decl solvable(p: symbol) upper    // what is not here is certainly not solvable; what is here may be
.decl safe(p: symbol) lower        // what is here is certainly safe; more may be
```

`upper` leaves `must` empty, `lower` makes `may` everything. Two relations, one of each kind, make a pair whose gap is what the rules cannot decide. The engine carries a declared side through the rules and cannot check that it is true. A stronger solver can, on samples.

### Circles through a negation

A circle through a negation is mostly a mistake, and is refused with the circle shown, as now. A relation declared `circular` may be in one:

```
.decl win(a: symbol) circular
win(a) :- move(a, b), !win(b).
```

It is evaluated by the alternating fixpoint (Van Gelder): `may` begins as everything; `must` is computed from it, then a smaller `may` from `must`, until nothing changes. The result is the well-founded model. Each round lies inside the one before, so the rounds can have a budget. A cut must fall between rounds: a half computed `may` is no upper bound, and the one before it is taken.

This answers Q2 of [datalog-reasoning-design.md](datalog-reasoning-design.md).

### Aggregates

A `count`, a `min`, a `max`, and a `sum` of values that are never negative have two values over a relation with a gap: `count` from `must` and from `may`; `min` from `may` and from `must`. A comparison with one takes the side of the head: for `must`, `n > 5` holds if the lesser value is above 5. An aggregate's value can go into a head as a pair, `n in lo..hi`. A `sum` that can have negative terms, and a `mean`, have no known side: refused over such a relation, with the reason.

### What is certain and yet in the gap

The sides are sound and not tight:

```
p(c) :- consent(c, "yes").
p(c) :- !consent(c, "yes").
```

`p(c)` holds either way, and `must p` does not have it while consent is unknown: no single rule gives it. The library's `cases` looks at each answer in turn and moves such rows into `must`, for more work. So the gap is a measure of the work not done, as well as of the facts not known.

### Tried

An evaluation over sets, on 12,000 random ground programs of 8 atoms with open facts and negations in circles. Every round's pair enclosed every stable model for every way the open facts could turn out, no round widened, and four rounds were enough. In 19 % of the programs the sides were not tight.

## 4. Exceptions

People reason with general rules and exceptions, and so do models. A general rule, a narrower one and which of them wins:

```
.decl ship(o: number, d: symbol) key o

std:    ship(o, "today")    :- paid(o).
heavy:  ship(o, "tomorrow") :- paid(o), heavy(o).
abroad: ship(o, "week")     :- paid(o), abroad(o).

.over heavy std
.over abroad std
```

- **`key o`**: two rows with the same `o` and another `d` exclude each other, they are *rivals*.
- **A label** names a rule, or several that count as one.
- **A row by a rule is beaten** if a rival comes by a rule that is over it.
- **`must`** has the rows by a rule all of whose possible rivals it is over. **`may`** has the rows by rules that no certain rival beats.

So an order that is heavy and goes abroad has two rows in the gap with the cause `conflict`, and nothing is sent. The same if it is not known whether it goes abroad. `gap ship(o, _)` is the call for a procedure that resolves it, by a simple heuristic or by getting more information **(user)**. The library has both.

`over` is a relation, and `.over a b` is a row of it. So precedence can be data: given from outside, learned, derived in an earlier stratum. Labels in a circle are not over each other, and conflict. The narrower rule does not win by itself: what "narrower" means is disputed, and a wrong guess would be silent.

The meaning is that of the rules it stands for, one relation of candidates and one of the beaten a side. Tried 2026-12-29 by writing them out: all the cases above come out as described.

**In a recursion** an exception is a circle through a negation, and works where the relation is declared `circular`.

## 5. Where a trace ends

Made precise, and changed in places, in [deem-traces-design.md](deem-traces-design.md).

A rule can ask why a fact is there, for as much work as it says:

```
+sys_trace(fact decided(q, w), 200) :- hard(q), decided(q, w).      // look at 200 rows at most
```

The answer comes as events, in the next step, and is recorded with it. The engine makes the search between the steps, as it does `why` now, and the circuit does not change for it.

| Relation | Its rows |
|---|---|
| `sys_step(f, node, parent, rule, g)` | the tree: the fact `g` by the rule |
| `sys_end(f, node, kind, place, g)` | its leaves |

**Kinds:**

| Kind | The trace ended because | More work helps |
|---|---|---|
| `given` | the fact came from outside | no: nothing is behind it |
| `label` | a model or a service said so, and cannot say why | no |
| `cost` | the work asked for was done | yes |
| `lost` | the record that would explain it is not kept | no |

**Places:**

| Place | The leaf is |
|---|---|
| `world` | an event, a timer, an input, an answer of a service |
| `self` | a row of the machine's own state, wished by its own rules in an earlier step |
| `unseen` | a state or a rule changed past the rules: by an administrator, by a new version |

The place follows from how a step works: it is a function of the state and of what came in, so what is not traced further is in one of the two. `unseen` is what keeps a machine from taking for its own what somebody put there; without it a rule could not know.

**Behind the present step.** A state's row can be traced further if it is known which step wrote it. `.decl s(..) state dated` keeps its time with each row, and who wrote it. The first design went on: the step is then made again from the record ([datalog-overlays-design.md](datalog-overlays-design.md)) and the search goes on in it. That is work, and is counted. A step that is no longer in the record gives `lost`.

**Provenance is complete and the trace is still bounded.** Someone outside with a greater budget follows a decision through all its steps. The machine, asking with its own budget, ends sooner. Both accounts are true.

**A supposition is asked for in the same way (user, 2026-12-30)**: `+sys_suppose(id, fact, budget)`. Between the steps the machine evaluates its program with the fact and that budget, as `what if` does, and goes back. What would be handed out comes as events in the next step and is recorded with it. A supposition does not start another one: its own requests are among what it would hand out. The library's `cases` and `forecast` stand on it. The relations of the answer are still to be designed.

**An explanation can be checked** by taking the reason away: with `what if` the fact goes, and what was explained by it has to change or to have another derivation.

## 6. Budgets

| Of | Unit | Today |
|---|---|---|
| a recursion | levels | `.budget r n` |
| the rounds of a circle | rounds | |
| a step | rows put out | a limit: the step is refused |
| a trace | rows looked at | `WhyLimits`, from outside |
| any of them | time | |

- **A budget in time** cuts where the clock says, and the place of the cut goes into the step's record. A replay cuts there and does not look at the clock.
- **What was spent is visible** by what there is: `sys_rounds` and `sys_tail`, `sys_end(.., "cost", ..)`, `sys_supposed(id, "cost")`. The number of rows that a step put out is not told to rules, for it depends on how the machine came to its state.
- **Rules may set budgets** for the next step: `+sys_budget("reach", 100)`, a state as others (built, [deem-program-design.md](deem-program-design.md), section 4).
- **More budget never widens a gap**, for the same inputs (law B4).

What a budget buys depends on the machine's needs, and dividing it is the library's work.

## 7. Values

(Built with DL4, [deem-values-design.md](deem-values-design.md): `path` is a name for `unsigned`, `draw` is `min` over `lot(w, seed, y)`. `pick` is built with ST1 and written as `min` is, `_ = pick w by seed : { r(k, y, w) }`, [deem-pick-design.md](deem-pick-design.md).)

**`path`**: a place in a tree, in one 64-bit cell: the path's bits, a 1, zeros. Up to 63 binary steps. A path is inside another when it lies in a range of cells around it, so `p within q` is a range of an ordinary sorted table, and "which paths are above p" is one lookup for each level. Functions: `up(p, n)`, `len(p)`, `common(p, q)`. Tried 2026-12-29 with `band` and comparisons on today's engine. Intervals of time, regions and classes of concepts all use it; the library makes the covers.

**`fact r(x, y)`**: a row of a relation as a value. It is a record, as the engine has them, with the relation's name. Traces, needs and questions speak of facts.

**`bits(w, s)`**: the length of a code for something seen `w` times of `s`: `-log2(w/s)`, a whole number of 1/65536 bits. Whole numbers, because a library's logarithm differs between machines in its last places, and a node's result must be the same everywhere ([datalog-reasoning-design.md](datalog-reasoning-design.md), D11). Sums of them are exact.

**Chance.** Two aggregates over a column of weights, whole numbers from 0:

| | `x = draw y by w, seed : { r(k, y, w) }` | `pick`, written the same |
|---|---|---|
| meaning | each row gets a number from the seed, itself and its weight; the least wins | a number below the sum of the weights; the row where the running sum passes it |
| if another row comes or goes | the winner stays unless it is that row or loses to it | may change |
| for a new seed | the whole group is looked at | one descent, with a structure that has sums |
| where | anywhere | in rules that rest on an event |

In both a row comes with the probability w / S, and the result is a function of the group and the seed. The seed is data: from an event, or `seed()`, a number of the step that its record keeps. So a draw can be explained by its seed, the weight and the sum, and a replay repeats it.

**Least and greatest in a recursion.** `min` and `max` inside a recursion whose steps can only improve them, for distances and the like. Logos's Deem has them. (Built with DL6, [deem-circles-design.md](deem-circles-design.md), 3: a relation is declared `least d` or `greatest d`, and `min` and `max` in a recursion are refused as before.)

## 8. The program as data

- **Rules in and out by rules** (built with DL5a, [deem-program-design.md](deem-program-design.md)). The texts are a state: `+sys_program(name, text)` and `-sys_program(name, text)`, from the next step on. A step's program does not change under it. The checks are those for any rule. A refusal comes as the event `sys_refused(fact sys_program(name, text), why)`.
- **Mostly a fact is enough.** A general rule that reads a relation of cases learns by a row: cheaper, and easier to examine than a rule. A new rule is for a new form.
- **What a rule comes from**: `sys_rule(rule, phase, place, text, label, name)` (built, DL5b): `name` is of the row of `sys_program` that the rule came with, and `dated sys_program` says since when and by whom. A trace goes on through that row.
- **Components with relations as parameters** (built). A component filled from outside, `g.e(a, b) :- road(a, b)`, has a copy of the relation. `.init g = Closure<symbol>(road)` reads it in place.
- **Codes are data** too: a code has a name, a version and parameters, and a comparison of lengths says by which code ([deem-library-design.md](deem-library-design.md), `code`).

## 9. The Observer

The observer has to be a first-class concept of the logic, a central one, at the level of Thing and Nothing **(user)**. The account followed here is Synthea's: an agent traces the causes of its own decision, the budget ends, and at that boundary it concludes

- **E**: something in what I did is not fixed by anything I can trace;
- **M**: the part that is not traced is in me, and not in what is around me now.

The Observer is this conclusion, drawn anew as the agent goes on, and acted on afterwards. An actor is the place where it can be drawn. An actor that meets the boundary and concludes nothing is a proto-Observer.

What the logic gives for it directly:

| Needed | Here |
|---|---|
| to run into the boundary | gaps (3), ends of the kinds `cost` and `lost` (5) |
| to represent it | both are rows that rules read |
| to place it | the ends' places: `self`, `world`, `unseen` |
| to know its own limits | budgets and what was spent (6) |
| to look at itself | facts and rules as values (8), a trace of its own decision |

So a question has three outcomes. The row is so, it is not so, or the answer ended at the one who asks. The third is a value as the others are, and it is relative: with another budget it lies elsewhere. In this sense the observer is in every relation. A relation without a gap is one where it does not show.

**The conclusion itself is drawn by rules (user, 2026-12-30)**, the library's `observer`. Each of the three conditions (to meet the boundary, to conclude, to act on it) can then be taken away on its own and its effect seen. A conclusion written into the engine would be there whatever happened and would say nothing. The test is that the boundary moves when the budget does and the input does not.

**Curvature.** Some of what a bounded agent gets wrong can be corrected by a rule it can afford, and some cannot. Synthea calls the second the computational curvature of its reasoning. A formalism has it as an agent does: it cuts the same corners each time. Telling the two apart takes a record of forecasts and outcomes, and is the library's.

## 10. Containers behind relations

```
.decl seen(k: path, x: symbol, w: number) state by counts(k, x; w)
```

`by` names a structure and the columns it is given. The relation means the same with and without it (law B8), except for a structure that answers approximately: it makes a gap or an estimate. What a structure has to promise and what it can offer is in [deem-structures-design.md](deem-structures-design.md).

An **estimate** is a number with no certain side. It may order work: which question first, where the budget goes. No row of `must` can rest on it, and a condition on one leaves the head in the gap. An author who accepts one wishes it into a state from an event, and the trace shows the acceptance.

## 11. In Memoria and in Logos

A program is not promised to run in both **(user, 2026-12-25)**. The meaning of sections 3 to 9 is meant to be shared.

| | In Memoria | In Logos |
|---|---|---|
| programs | change as they run, many rules, written by models at work | known when compiled |
| evaluation | an interpreter over batches, a JIT for what is used much | compiled, optimised as a whole |
| data | in a store, larger than memory | what the program meets |
| types | a cell's: number, float, symbol, path, record | Logos's own |
| `sys_rule`, `sys_refused` | yes | no |
| two sides, exceptions, ends, budgets | yes | yes |
| structures | Memoria's containers | those of the program, Memoria's when they are there |

Logos's Deem had a part of this once: its ADR 0015 has a budget, the truncated tail with the side of its bound, control atoms and an Observer of the first level. The code went with the interpreter it stood on (2026-08-09). Its contract that a negation over an unfinished stratum may not say "absent" is section 3 here. For its core (ADR 0031) two sides and exceptions are rewrites of the core into itself.

The name was to come later (D14 of [datalog-reasoning-design.md](datalog-reasoning-design.md)); it is Deem.

## 12. Laws

- **B1. The sides enclose the answer.** For every way the open facts can turn out and every stable model of the program then: `must` is a part of it and it is a part of `may`. Random programs, all completions counted out.
- **B2. A program without a source of gaps** has the same rows, the same network and the same cost as before.
- **B3. Circles**: the result is the well-founded model of an evaluation over sets.
- **B4. More budget does not widen**: with the same inputs `must` grows and `may` shrinks. Holds for every kind of budget.
- **B5. A cut is honest** (L10 there): cut and resumed ends as uncut, and nothing is concluded from a row that may still come.
- **B6. An exception equals the rules it stands for.**
- **B7. An end is where it is said to be.** A test that knows how each fact came in checks kinds and places. With enough work and a full record there is no `cost` and no `lost`.
- **B8. A structure does not show**, except in the gaps and estimates that it declares.
- **B9. Chance is recorded**: a replay draws the same; over many seeds a row comes as often as its weight says.
- **B10. A step equals a run from scratch** (L1 there), for both sides.

## 13. Costs, risks, steps

**Measured** 2026-12-29, the example of section 4 by rules written out, `mdatalog` (now `deem`) of `build/dev` (assertions on), a new order each step, user instructions a step with the script's reading:

| | Instructions |
|---|---|
| conditions excluded by hand, no exceptions | 659,819 |
| exceptions, one side | 732,243 (+11 %) |
| exceptions, two sides | 886,578 (+21 % more) |

These are rules that are given twice. Keeping `must` and the gap, instead of `must` and `may`, should be cheaper where gaps are small. This has not been tried.

**Risks:**
- **Two sides spread.** One open fact makes everything above it two-sided. `Machine::has_sides` tells it. An author stops it with a wish into a state: a decision, taken from `must`.
- **Programs with budgets change their meaning.** A negation over a cut recursion gave the old answer and now gives none until it is finished. It follows from Q2, decided, and is what the first design said. The tests of K5c have to be looked through.
- **Circles kept up to date by steps.** A round of the alternation would be a second level beside the recursion's. Whether the circuit bears it is not known. Evaluating the circle again at each change is the way out.

**Steps**, each with its laws and its costs:

0. **DL0.** Built: `mdatalog` renamed to `deem`, with its sources and the tests' options. No change of behaviour.
1. **DL1.** Built. Two sides from `open` and `cut` ([deem-sides-design.md](deem-sides-design.md)). What acts reads `must`. B1, B2, B4, B5.
2. **DL2.** Built. Labels, `key`, `over` ([deem-exceptions-design.md](deem-exceptions-design.md)). B6. With DL1 this carries the first agent of the library.
3. **DL3.** `fact`, `sys_trace`, kinds and places, `sys_suppose`, `dated` ([deem-traces-design.md](deem-traces-design.md)). B7.
4. **DL4.** Built. `bits`, `lot` for `draw`, `path` ([deem-values-design.md](deem-values-design.md)). B9. `pick` came with a table that has sums ([deem-pick-design.md](deem-pick-design.md)).
5. **DL5.** Rules in and out by rules, budgets by rules (built, DL5a and DL5b), budgets in time to come ([deem-program-design.md](deem-program-design.md)).
6. **DL6.** Built. `circular`; `least` and `greatest` in a recursion ([deem-circles-design.md](deem-circles-design.md)). B3.
7. **Reeve.** What Deem has got since DL1, in the modules of Reeve (asked by the user, 2026-12-31), after DL6 and with a design of its own. Today `rules { .. }` and actors take the Datalog of before. An actor's rules run in a machine that can do all of it, so there it is a matter of words: a state that is `open`, `dated` or has a `key`, `may` and `gap`, labels and `.over`, `.budget`, traces and suppositions, and a reader for `sys_program`. `.use` needs the library's text kept with the module. `rules` outside an actor run in the batch engine, which has no steps, and what of this has a meaning there is the first question.

## 14. Questions

- **Q1. Who draws E and M, the engine or rules?** Decided by the user, 2026-12-30: rules (section 9). The engine gives the boundary and its place.
- **Q2. Do actions read `must` unless told otherwise?** Decided by the user, 2026-12-30: actions read `must` only (section 3). The other way round a cut could cause an action.
- **Q3. Is a gap of a cut recursion "everything"?** Decided by the user, 2026-12-30: yes. It is coarse: a budget that ran out in one part of a graph leaves every other question open too. A finer way is to follow which questions' rows wait in the tail; it needs relations on demand, where each question has rows of its own.
- **Q4. The words** `open`, `upper`, `lower`, `circular`, `key`, `over`, `dated`, `draw`, `pick`, and `may` and `gap` before a condition.
