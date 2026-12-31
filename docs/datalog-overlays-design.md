# What if, and once more: suppositions and replays

**Status:** built, 2026-12-26. Step K7 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D9, D10, laws L8, L9), on the machine
of [datalog-events-design.md](datalog-events-design.md) and the log of a step of [datalog-why-design.md](datalog-why-design.md), 7.

## 1. What is asked

| Question | The answer |
|---|---|
| what if this were so: facts, rules, some steps | what the steps hand out, and how each relation then differs from what it is |
| which of two assumptions is better | the same for each, one after the other, over the same base |
| what happened in step n | that step made again, with `why` and `why_not` for its rows, and the relations as they were |
| would it have gone otherwise with this rule | the steps from n on made again, with the rule |

## 2. One state that goes back

D10 draws an overlay as a layer of batches that is read after the base's. Every table would then be read in two parts, by every join, all
the time, for something that is there seldom. The log of a step does the same with nothing on the way of a step that has none: the
batches that were added are written down, and what goes back adds them again with the other sign. The cost is that of what
the steps changed, once more, and does not depend on what the base holds.

So **a supposition is steps that are made and taken back**, and a replay is steps taken back and made. Both need the log of more
steps than one, and that is all that is new below: a **history**, a stack of steps, each with what takes it back.

What this gives up: only one supposition is there at a time, and the base waits while it is. For one machine with one thread that is no loss:
two hypotheses are compared by what they said, not by both being there. Layers that are read side by side are needed when sessions share a base on
many cores; they belong to K9, and answer the same (L8).

## 3. The history

A step of the history has what takes it back, in the order in which it happened:

1. what was given before it: rules in and out, facts, as `take_back` has them;
2. what the machine had between the steps: events and wishes that waited, timers, what the phases had last seen;
3. the circuit's log: the batches added to its tables, and what waited in it.

`Machine::set_history(steps)` keeps the last so many; none is the default, and costs nothing. `Machine::back()` takes back the last step, and what was
given for it waits again, as after a step that was refused; `take_back` then drops that too. Rules are changed between
steps only, so the logs never meet a table that a rule has taken away or made: going back in order, each is applied to the tables that
it was written for.

What goes back is the state, not the numbers: rules keep theirs (a rule that comes back has its old one), symbols and records that were
made stay in their tables, and so do declarations, budgets among them, and the forms of questions. A form of a question that nobody asks any more
costs its share of a recursion's levels: where a relation on demand is in one that has a budget, a machine that has gone back may cut it earlier than one
that never made the steps, and a step made again (`forward`) may be cut where it was not.

What had to be seen to:

- **What waits is not dropped but added.** The net of the rules is changed when a rule is, the tables with the next step. So the tables of
  before the step, with what waited then *and* what has been given since, are what the rules there are now come to. A version of a
  state that a rule has brought since, or a recursion that has changed its form, needs nothing of its own by this.
- **An order of a relation that was made since** has no log of then: its rows go by the log of the relation's first order.
- **The numbers of a rule's edges** that went are kept with the step, so a rule that comes back meets its own rows; where it does not, its
  numbers count as one rule till the next step. An edge may have had more numbers than one between two steps, as rules came and went, and a
  number may be of a rule that was refused or taken back, which no row has. A rule that somebody gives anew has a new number, though the same rule
  went before the step: its rows go with the old one and come with the new.
- **The changes that a cut recursion puts off** are a set of relations: one relation may have more turns than one in a step, and what it leaves is
  taken from what waits once.
- **A sweep of symbols and records** counts the words of the logs as used, and those that the machine has in rows of its own.
- **A rule taken back leaves nothing that is read.** The first wish of a phase makes a version of the state, and later rules move to it; with
  the wish taken back they move back, else a question before the next step would find the version empty.

**Its size** is that of the changes, not of the base. `history()` tells the steps there are and the bytes of each, and a bound in bytes
lets the oldest go first.

**Costs** (`machine_bench RULES 1 10 1000 0 0 0 1`, `build/release`; median instructions):

| | no history | limits | history |
|---|---|---|---|
| an event among 10 000 rules | 93 308 | 107 817 | 107 505 |
| the steps after it | 116 852 | 127 357 | 130 169 |
| the event with two phases, rules that ask what the phases did | 360 968 | | 386 476 |
| back over a step, what was given taken back; 10 000 rules | | | 28 546 |
| the same, 100 000 rules | | | 26 791 |
| a step made again, and the next one's facts given; 10 000 rules | | | 127 201 |
| the same, 100 000 rules | | | 135 035 |
| bytes a step | | | 2 264 |

## 4. What if

```
Machine::suppose()            from here on, facts, rules and steps are a supposition
Machine::differs(relation)    the rows that came and went since suppose()
Machine::drop()               all as it was at suppose()
Machine::keep()               it was no supposition: the steps stay
```

A supposition is a mark in the history: `drop` goes back to it. What waited for the next step at that moment waits again. One may stand in
another. Limits hold in it, and a step of it that is refused is refused alone.

`differs` is read off the logs: the changes of a relation in the steps since the mark, summed. So it costs what changed.

What was given and still waits at `suppose` is of the supposition's first step too, and waits again after `drop`. `back` does not go before the mark.
The history's bounds do not hold while something is supposed: its steps are all kept, and so are those before it, which are the history again after
`drop`. After `keep` the oldest go.
Rows of one step (events, actions, what the phases did) and relations on demand have no difference to tell: `differs` says so of the one asked for,
and passes over them where all are asked for.

Actions of a supposition are handed out by no one but `step`'s caller, who knows that he supposed. The time in it goes on from the last step's, and
goes back with the rest.

## 5. Once more

A replay of step n goes back to before it, and makes it again: what was given waits, so nothing has to be recorded twice. Then `why`, `why_not`,
`ask` and `rows` speak of step n. `forward()` makes the steps after it again, from what was given for each; anything else given in between
makes another future, and the old one is forgotten.

`back` leaves the machine after a step, with what was given for the next one waiting, and `forward` does too: so what was given is written down
twice, as what takes it back and as what was said. `forward` is `step` at the time of then, and after it what had been given next is given
again. A step of its that is refused leaves the steps to come. A supposition has a future of its own, and `drop` brings back the one
that there was when it began.

A step is a function of the state and of what was given, its time among this (L9), so what is made again is the same: rows, `sys` rows, actions.
What is physical enters only as something given.

A step that is older than the history is out of reach. A copy of the state would shorten the way to it. The store (K8, [datalog-state-design.md](datalog-state-design.md)) has one, the last: a history is not kept with a machine.

## 6. For a model

| Tool of `deem --mcp` | |
|---|---|
| `what_if` | facts and rules in one call: steps with them, what they hand out, what differs; all is as it was after it |
| `suppose`, `drop`, `keep` | the same over more calls than one; while there is a supposition the answers have `supposed`, how many there are |
| `differs` | the relations that differ, with the rows that came and went; of one, or of all |
| `history`, `back`, `forward` | the steps there are: time, how much was given; to go over them, one or more |

The machine of a session keeps 1000 steps, 256 MiB at most: it has limits, and a history costs a step no more than these. `why`, `why_not` and
`query` speak of the step where the machine is.

In scripts (`deem --steps`):

| | |
|---|---|
| `? what if @TIME facts, rules` | in one line, as `what_if` |
| `! suppose`, `! drop`, `! keep`, `! differs [r]` | |
| `! history N`, `! history`, `! back [N]`, `! forward [N]` | so many are kept; those there are; over so many |

A step is the machine's: `@TIME` makes more of them than one when wishes wait after the first, and `back` goes over one.

## 7. For rules

That rules open suppositions themselves (D13, "choosing between hypotheses") needs a relation that asks for one and an event that brings its
answer. It is made of the above and a loop around the machine, as `step` till nothing waits is, and waits for a program that wants it.

## 8. Laws

- **O1 (L8).** After `suppose` and any facts, rules and steps the machine is the one that was given them without `suppose`: rows, actions, `sys` rows, what waits.
- **O2.** After `drop` it is the one that never supposed: the same, and the tables' sizes, the next steps and their work. Likewise after `back` as many
  times as there were steps, with what was given taken back.
- **O3.** `differs` is the difference of the relation's rows after and before.
- **O4 (L9).** `back` n times and `forward` n times gives what there was, and each step hands out what it did the first time.
- **O5. Costs**: `drop` costs what the steps changed, whatever the base holds. Without a history a step costs what it did.

## 9. Steps

- **K7a, built.** The history in the circuit and the machine: `set_history`, `back`. O2, O5.
- **K7b, built.** `suppose`, `drop`, `keep`, `differs`. O1, O3.
- **K7c, built.** `forward`. O4.
- **K7d, built.** Scripts and the MCP tools.
