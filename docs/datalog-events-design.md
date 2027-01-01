# Events, actions, time, phases

**Status:** built, 2026-12-25: K5a and K5b (sections 2 to 5: `circuit::Machine`, `deem --steps`), K5c (section 6). Step K5 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D12, D13),
on [datalog-program-design.md](datalog-program-design.md) and
[datalog-recursion-design.md](datalog-recursion-design.md).

## 1. The idea

A circuit is a view: its rows follow its inputs. A body needs three things more: to be told that
something happened, to change its own state, and to act. All three are kept outside the circuit, in a
small loop around it, so that the circuit stays what the laws speak of:

    step(time, events, changes):
        the inputs of the circuit change: the state's changes, last step's events out, this one's in
        the circuit runs, phase after phase
        what the rules want changed becomes the next inputs; what they want done is handed out

Within a step everything is a function of the state and the events it began with. So a step is
incremental as before, one answer is one answer, and a recorded sequence of inputs replays.

## 2. The language

Soufflé's, with these additions:

```
.decl order(id: number, amount: number) event        // there for one step
.decl open(id: number, amount: number) state         // stays until it is taken away; rules may change it
.decl remind(at: number, id: number) timer        // an event of the time `at`
.decl send(id: number, text: symbol) action       // handed out at the step's end

.phase sense
+open(id, s) :- order(id, s).
+remind(t + 3600, id) :- order(id, _), now(t).

.phase act
send(id, "still open") :- remind(_, id), open(id, _).
-open(id, s) :- paid(id), open(id, s).
```

- **`+s(...) :- body`** wants the row in the state, **`-s(...)`** wants it out. The state after is
  `(s without the outs) and the ins`: when both are wanted, the row is there. So `-c(n), +c(n + 1)`
  replaces a value, whatever the values are.
- **A wish is seen from the next phase on**, one of the last phase from the next step on. No rule sees
  its own phase's, so the order of rules never matters.
- **`+s(x)` in a body** is an event: the row is there and was not when this phase last ran; `-s(x)`: it was
  there and is not. It may be asked of a derived relation or an input too, but not of an event or a timer.
- **`now(t)`** is an event of every step: its time. The engine has no other clock.
- A relation with none of the words is derived by rules, or an input, as before.

**Events** may be raised by rules, `+order(...) :- ...`. A raised event is seen from the next phase on
and lives until the end of the step that first sees it. `-` of an event is refused: it goes by itself.

**A timer's** first column is a time. A row wanted in it waits, seen by nobody. The first step whose
time is not before it has the row as an event. The caller is told the nearest time there is
(`wake()`), and makes a step then. A window is written with it: a row in, a timer for its end, the
row out when the timer comes. Words for windows can come later, as rules made from these.

**An action** is a row handed out at the end of the step whose events led to it.

**Momentary.** A row that rests on an event is gone when the event is. A rule is momentary if some match of its
body, not a negation and not inside an aggregate, is of a momentary relation: an event, a timer, `now`, `+s` or
`-s`, or a derived relation all of whose rules are momentary. Rules for actions, for events (`+e`) and for timers
must be: a rule without an event would hand its rows out at every step, for ever. Such a rule is refused, and the
message says what to add. So is a rule that makes a relation lasting on which an action already rests. This is
decided by the rules there are, never by the order in which they came. A wish for a state may last: it is wished
once, and holds.

## 3. Phases

`.phase name` puts the rules after it into that phase; the phases' order is that of their first
appearance. A program without the word has one phase; rules before the first word are in the first that is named, together with the rules after that word. So two phases need the word twice.

- **A derived relation is of one phase**, that of its rules. Later phases read it as it is there. A rule for
  it in another phase is refused, and so is reading it from an earlier one: what must go back in
  time goes through the state.
- **A version of the state for each phase that changes it, but the last**, is one relation more, by two rules of
  the ordinary kind:

      s'(x) :- s(x), !out(x).
      s'(x) :- in(x).

  A phase reads the last version made before it. The last phase's wishes are put together with it outside the
  circuit, row by row, only for rows that changed: so a program of one phase keeps its state once.
- **A version comes with the first wish that needs it.** The rules of later phases that read the state are then taken out
  and put in again to read the new one, from the bytes that every rule is kept as (section 5).

## 4. A step

`circuit::Machine` has a `Program` and keeps what is outside of it:

| | |
|---|---|
| `declare`, `add`, `remove`, `check` | the program's, a rule with its phase; the rules above are among the checks |
| `change(relation, row, weight)` | an event, a timer, a state's or an input's row from outside, for the next step |
| `step(time)` | times do not go back |
| `begin(time)` | the first step of a machine that goes on with another's rows: they are no news, nothing is handed out because of them, and what the rules wish of the states is done |
| `actions(fn)` | of the last step |
| `rows(relation, fn)` | a state's as the next step begins with it |
| `wake()` | the nearest time a timer waits for, if any |
| `waiting()` | whether the last step left wishes or raised events: a step now would change something |

- **A step made by another's wishes** is made by the caller, as any other: while `waiting()`, up to a bound of
  its own. The engine makes no step by itself.
- **What comes from outside has the last word before a step**: a state's row given or taken then is so, whatever the
  rules wished. A wish that lasts is there again after the step.
- **What a step costs** is what changed: a wish that holds on and on is no change, and is not looked at
  again. (A row whose wishes did not change is in the next state as it is in this one.)
- **What the next step begins with** is kept as a difference, `pending = s after - s before`. A row can be in it only
  if the step changed the row in `s`, in its last version or in a wish, so only those are looked at.
- **`+s(x)` in a body** needs what the phase saw last: a copy of the relation one step behind, brought up to date by
  the last step's changes. It is there only for relations asked so.
- **Timers wait in a relation** that no rule reads, and by time in a set outside.
- **A step that failed ends the machine**: the circuit has no way back from half a step. Undoing one comes with overlays
  (K7), and budgets (K5c) take away the usual reason.

## 5. Reflection (K5b)

What the phases did, for rules to react to. A `sys` relation is kept only while a rule reads it.

| Relation | Its rows |
|---|---|
| `sys_fired(phase, rule, came, went)` | rules that began or ceased to give rows: how many matches more, how many fewer, summed for each row of the head. Of the rules there are: one taken away says nothing |
| `sys_changed(phase, relation, came, went)` | rows of a derived relation, of an action, and of the phase's wishes (`"+open"`, `"-open"`) |
| `sys_rounds(phase, relation, rounds)` | of a recursion |
| `sys_unanswered_E(...)`, E's columns | the rows of the event or timer E that some finished phase saw, and no rule of a finished phase had a match with |
| `sys_rule(rule, phase, place, text, label, name)` | the rules there are, by the numbers the others name them by; `name` is of the row of `sys_program` that the rule came with, or empty |

**When they are seen.** A phase sees what each phase did *when it last ran*: the phases before it in this step, itself
and those after it in the step before. So a program of one phase can look at itself too, one step later. Within a phase
nothing changes under a rule's eyes, as with the state. `sys_unanswered_E` speaks of this step only, and
is refused in the first phase: nothing has seen the event yet.

A phase's last run is known from the step on in which some rule first asked. The first four relations are momentary, so an action may rest on them. They are no reason for a step: `waiting()` does not count them.

**How it is made.**

- **Stages.** A relation of the circuit has a stage, its phase's number. Turns are taken by stage and then by rank, and a run
  can stop when a stage is done: `begin()`, `run(stage)`, `end()`. A relation the circuit makes for itself (a cut, an
  aggregate's values) has the least stage of the rules that use it. A stage too low costs a turn more and changes
  nothing (any order of turns is right), so no stage ever needs repair.
- **The first three are the host's**: read from the circuit when a stage is done, and given to it as rows. A phase that
  reads one has a relation of its own for it, since each sees another moment.
- **`sys_fired` is counted from the changes the rules give their heads**, which carry the rule's number until they are
  summed. They are kept aside, by rule and row, for one stage, and only while somebody asks. What is taken back within the step
  (by an absence that finds its row) sums to nothing, so the numbers are a function of the state before and after.
- **`sys_unanswered_E` is rules**: for each rule with `E(...)` in its body, `answered(...) :-` the same body, one relation
  a phase; and one more, `E`'s rows without those of the earlier phases. The network shares the body, so this costs a head more a rule, and only
  where it is asked for.
- **A rule is kept as bytes** (`ee/pack.hpp`): its tree as read, a hundred or two instead of the tree's thousands. From
  them come the text, `answered`'s rules when somebody begins to ask, and the rules of later phases when a version of
  the state is put before them.

## 6. Budgets (K5c)

`.budget path 100` bounds the levels that the recursion of `path` takes in one step. It is cut between levels, and what is
left, the rows still to be looked at, is there already: the circuit's agenda. It is the **tail**. The next step goes
on from it, whatever else that step brings, and `waiting()` is true while there is one. Several relations of one
recursion have one budget, the least. Without one the bound on levels stays an error, as before.

**What is there at a cut.** Three kinds of relations, besides those that have nothing to do with it:

- **Unfinished**: those of the recursion, and all that read them, but not through a negation or an aggregate. They have what was
  found so far. The rows of levels before the tail's are as they will be. If the changes since the last finish only added,
  nothing is there that will go.
- **Waiting**: those that read an unfinished one through a negation or an aggregate, and all that read these. A negation and an
  aggregate over something unfinished ask what it was *when it was last finished*. So nothing is taken for absent
  because it was not found yet, once it had been there; but something new may be.
- **Rules that act wait** (since [deem-sides-design.md](deem-sides-design.md), 2): an action, an event, a timer or a wish does not follow from
  `!r(..)` or an aggregate while `r` is unfinished or waiting, nor from a row of `r` that may go. `may r(..)` and `gap r(..)` ask for what is
  possible. A state holds what was decided, so a later phase reads it as finished.

| Relation | Its rows |
|---|---|
| `sys_tail(phase, relation, level, rows)` | the recursions that were cut: rows of levels below `level` are final, so many rows wait at it and after |
| `sys_unfinished(phase, relation, how)` | `"part"`: an unfinished relation; `"old"`: a waiting one; one may be both |

They are seen as those of section 5.

**How it is made.**

- A negation reads its relation through a copy of what it asks (the circuit's `cut`, which is left out where the whole row is asked;
  with budgets it is always there), and an aggregate reads its rows into a relation of its own. These two are the only places where a turn is
  put off: their changes are kept until what they read is finished. Everything else runs as it does.
- What is unfinished and what waits is found by following the uses from the cut recursions, when one is cut or finished; without a cut it costs nothing.
- **Rules may change meanwhile**, and make the recursion larger or let it fall apart: its rows keep their levels, and the tail is
  only a list of rows to look at.
- The copies cost work and memory, so they begin with the first budget: a program without one pays nothing. Declared late, it takes the
  rules with such a negation to their new form, as when relations are grouped: both forms' edges change in the next step, and no row does.

## 7. Laws

- **E1. A step is a function** of the rules, the state, the events and the time (and, for `+s` in a body, of what was
  seen last): however the machine came to them.
- **E2. Order does not matter**: of rules, of events within a step, of a phase's wishes.
- **E3. A machine equals a plain interpreter** of section 2, written over sets for the tests, on random
  programs with phases.
- **E4. A refused rule changes nothing**, the momentary check included.
- **E5 (L9).** A replay gives the same `sys` rows and actions. More: `sys_fired`, `sys_changed` and `sys_unanswered` are what the
  interpreter of E3 says they are.
- **E6 (L10).** Cut and resumed ends as uncut. At every cut, what is not said to be unfinished is as uncut; and if all that came
  since the last finish only added, what is only `"part"` has nothing that the full result denies.
- **E7. Costs**: an event that meets ten rules among 100,000 costs at most twice what it does among 1,000.

E1 to E5 are checked by `tests/circuit/machine_test.cpp`: 150 random programs of one to three phases, whose rules come and
go as they run, against an interpreter that evaluates each phase by a run of the batch engine; what is there at
the end is taken in any order, and what was refused is refused in any. E7 is `benchmarks/machine_bench RULES PHASES`:
one event, a state's value replaced, five actions of ten rules met. Instructions, median:

| Rules | one phase: the step | the steps after it | two phases: the step | the steps after it |
|---|---|---|---|---|
| 1,000 | 119,947 | 123,993 | 196,983 | 223,364 |
| 100,000 | 134,164 | 140,869 | 225,809 | 255,916 |

With a third phase that asks what the two did (the last argument of the benchmark):

| Rules | `sys_fired`, `sys_changed`: the step | the steps after it | and `sys_unanswered`: the step | the steps after it |
|---|---|---|---|---|
| 1,000 | 327,933 | 374,701 | 418,365 | 482,487 |
| 100,000 | 364,782 | 416,199 | 463,217 | 532,249 |

`sys_unanswered` makes a rule twice as dear to add, 263,000 instructions for 143,000: its body has a second head.

With a recursion that has a budget (`BUDGETS=1`), two phases: 230,027 and 247,158 among 1,000 rules, 262,009 and 282,879 among 100,000,
16 % more for the event's step: each negation keeps its copy, those that ask what recursions have nothing to do with too.

E6 is checked by `tests/circuit/circuit_test.cpp`: 400 random programs with recursions, budgets of one and two levels declared at once or late,
rules and facts that change between the cuts. What cutting costs, by `benchmarks/recursion_bench circuit GRAPH NODES EDGES 1 BUDGET`, a
closure loaded whole, instructions in millions:

| Graph | Budget | Steps | All | The dearest step after the first |
|---|---|---|---|---|
| a chain of 300, 44,850 paths | none | 1 | 478 | |
| | 10 | 30 | 501 | 29.7 |
| | 1 | 299 | 551 | 8.2 |
| 300 nodes, 450 edges, 36,785 paths | none | 1 | 371 | |
| | 5 | 5 | 388 | 155.6 |

A budget counts levels, not rows, and a level may be large, as the last line shows.

The steps after it, until nothing waits, take the event out again and bring the state's new value in: as much work as the
event was. A caller with a stream of events need not make them: the next event's step does it.

## 8. Steps

- **K5a, built.** The words of the language; `Machine` with states, events, actions, timers, phases. E1–E4, E7.
- **K5b, built.** Stages in the circuit; reflection. E5.
- **K5c, built.** Budgets and tails. E6.

Put off, with reasons: rules common to several phases (a copy for each phase: written out until
real programs show the need); lifetimes and windows as words (timers express them); actions with
answers (an answer is an event from outside); controls by `sys_control` (when real programs show which are used); a budget in rows, which would cut a level in the middle.
