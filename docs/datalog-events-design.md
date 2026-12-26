# Events, actions, time, phases

**Status:** draft, 2026-12-25. Step K5 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D12, D13),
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
.decl order(id: number, sum: number) event        // there for one step
.decl open(id: number, sum: number) state         // stays until it is taken away; rules may change it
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
  there and is not. It may be asked of any relation that is not momentary itself, a derived one too.
  The first time it is asked, what is there counts as seen.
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
appearance. A program without the word has one phase; rules before the first word are in the first.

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
  and put in again to read the new one. That needs their trees, so rules of later phases that read a state are
  kept as trees (some kilobytes each); a shape with its constants would do, when it matters.

## 4. A step

`circuit::Machine` has a `Program` and keeps what is outside of it:

| | |
|---|---|
| `declare`, `add`, `remove`, `check` | the program's, a rule with its phase; the rules above are among the checks |
| `raise(event, row)` | for the next step |
| `change(relation, row, weight)` | an input's or a state's row from outside, for the next step |
| `step(time)` | times do not go back |
| `actions(fn)` | of the last step |
| `rows(relation, fn)` | a state's as the next step begins with it |
| `wake()` | the nearest time a timer waits for, if any |
| `waiting()` | whether the last step left wishes or raised events: a step now would change something |

- **A step made by another's wishes** is made by the caller, as any other. `run(time, bound)` steps until
  nothing waits, and past the bound says which rules went on. The engine makes no step by itself.
- **What a step costs** is what changed: a wish that holds on and on is no change, and is not looked at
  again. (A row whose wishes did not change is in the next state as it is in this one.)
- **What the next step begins with** is kept as a difference, `pending = s after - s before`. A row can be in it only
  if the step changed the row in `s`, in its last version or in a wish, so only those are looked at.
- **`+s(x)` in a body** needs what the phase saw last: a copy of the relation one step behind, brought up to date by
  the last step's changes. It is there only for relations asked so.
- **Timers wait in a relation** that no rule reads, and by time in a heap outside.
- **A step that failed ends the machine**: the circuit has no way back from half a step. Undoing one comes with overlays
  (K7), and budgets (K5c) take away the usual reason.

## 5. Reflection (K5b)

What a phase did, for the phases after it. A `sys` relation is kept only while a rule reads it.
To tell the phases apart the circuit runs by them: its relations get a stage, turns are taken by stage and then by
rank, and a run may stop at a stage's end.

| Relation | Its rows, for each finished phase of this step |
|---|---|
| `sys_fired(phase, rule, came, went)` | matches of whole bodies that came and went |
| `sys_changed(phase, relation, came, went)` | rows |
| `sys_rounds(phase, relation, rounds)` | of a recursion |
| `sys_unanswered_E(...)`, E's columns | the event's rows that no rule of a finished phase made a match with |

- The first three are the host's: read from the circuit at a stage's end, and given to it as events.
- `sys_unanswered_E` is rules: for each rule with `E(...)` in its body, `answered_E(...) :-` the same body. The
  network shares the body, so this costs one head more, and only where it is asked for.
- A rule is named by its number and has its text in `sys_rule(rule, phase, text)`.
- They are momentary, so an action may rest on them.

## 6. Budgets (K5c)

`.budget path 100` bounds the rounds a recursion takes in one step. It is cut between rounds: its agenda,
which the circuit has already, is the tail.
- `sys_tail(relation, level, rows)`, for later phases and later steps: rows below `level` are final.
- A relation that reads a cut one through a negation or an aggregate **waits**: it has no turn, keeps what it
  had, and is in `sys_waiting(relation, on)`. Relations that read it without them go on.
- The next step goes on from the tail, whatever else it brings; `waiting()` is true while there is one.
- Without a budget the bound on rounds stays an error, as now.

## 7. Laws

- **E1. A step is a function** of the rules, the state, the events and the time (and, for `+s` in a body, of what was
  seen last): however the machine came to them.
- **E2. Order does not matter**: of rules, of events within a step, of a phase's wishes.
- **E3. A machine equals a plain interpreter** of section 2, written over sets for the tests, on random
  programs with phases.
- **E4. A refused rule changes nothing**, the momentary check included.
- **E5 (L9).** A replay gives the same `sys` rows and actions.
- **E6 (L10).** Cut and resumed ends as uncut; at every cut, nothing is there that the full result denies,
  except what is said to wait.
- **E7. Costs**: an event that meets ten rules among 100,000 costs at most twice what it does among 1,000.

## 8. Steps

- **K5a.** The words of the language; `Machine` with states, events, actions, timers, phases. E1–E4, E7.
- **K5b.** Stages in the circuit; reflection. E5.
- **K5c.** Budgets and tails. E6.

Put off, with reasons: rules common to several phases (a copy for each phase: written out until
real programs show the need); lifetimes and windows as words (timers express them); actions with
answers (an answer is an event from outside); controls by `sys_control` (after K5c shows which are used).
