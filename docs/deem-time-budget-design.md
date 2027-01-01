# Budgets in time

**Status:** draft 2026-12-31. Step DL5c of [deem-language-design.md](deem-language-design.md), after [deem-program-design.md](deem-program-design.md) (budgets by rules, in levels). The user left the decisions to the author; they can be changed.

## 1. What is wanted

An agent has to answer in time: "what you know after 50 ms". A budget in levels (`.budget reach 100`) does not say that, since a level may have ten rows or a million. So the budget has to follow the clock, and what a machine does has to stay a function of what it was given: a replay, a machine opened again and a copy on another server must cut at the same place, and their clocks differ.

## 2. Two ways, and which

**The clock cuts.** The step looks at the clock between two levels and stops when the time is up. The place of the cut is then known after the step. The record could keep it. A shard's log cannot: a turn is in the log before it runs ([shard-log-design.md](shard-log-design.md)), and the copies run the turn from there. The log would need a second entry for each turn with a cut, and a server that dies between the two leaves a turn of which nobody knows where it ended.

**The clock is an input.** How long a step took is given to the next one, as `now` is. Rules choose the number of levels by it. The cut stays a cut by levels, which the machine, its record, the log and the copies know already.

The second is taken. The circuit does not change. What it costs: the time is held on the average and not in each step. A step that meets a level much larger than those before it is late once, and the next one is told. The first way does not hold it there either, for it cuts between levels too. Against what never ends there is the limit of a step, as now.

## 3. What rules see

```
sys_took(us: number)        // an event: how long the step before this one took, in microseconds
```

- It is there only if a rule reads it. A program that does not costs nothing.
- It is given by whoever runs the machine, with the step: the machine has no clock. `deem --steps` gives what the script says, `@5 took 1200`, so that a script is the same each time.
- How far each recursion came is in `sys_rounds` and `sys_tail` already. One number for the whole step is enough with these, and a machine with several recursions divides it by its own rules.

A component of the library makes a budget of it, `dsl-engine/deem-lib/pace.dl`:

```
.use pace
.init p = pace.Pace(slow)            // slow("reach", 50000): 50 ms for the recursion of `reach`
```

It begins with few levels. While the recursion is cut and the step took less than half of what was allowed, the number doubles; if the step took longer than allowed, it is divided by as much as it was late. It says `+sys_budget(r, n)`, and is a text like others in the library: whoever wants another controller writes one.

Beginning with few levels is cheap, because a cut recursion goes on where it was: ten steps of a growing budget do the work of one, and have had an answer after each.

## 4. An actor

**What was found.** A step of an actor makes steps of its machine until nothing waits (`ActorBody::rest`). A recursion that was cut goes on within the same message. So a budget changes nothing in how soon the next message is taken, and what acts on `may r(..)` is done at the end with all the rest. That holds for budgets in levels today.

**An entry ends at the cut.** If only tails are left, the entry is done: its actions and messages go out, and `wake()` says "now". The shard gives a tick, and the recursion goes on there. Between the two, messages that wait in the queue are taken, and the machine has an answer for them from what it knows.

- A tick for a tail comes after the messages that are there already, or a long recursion would hold them up. It must come at some time even if messages never stop: after each message one tick is taken.
- `reply` and `ask` see the state at the cut. A handler's SQL sees states and timers only, which hold what was decided.
- A module's rules (`rules f(..)`) have no budgets and are not touched.
- In a test `pass` runs the ticks until nothing waits, as it does for timers.

**Who measures.** The shard measures `take` and keeps the number for the actor. It is written into the turn of the actor's next entry, so the log has it before that entry runs. A copy takes it from there and never measures. After a server's death the next leader gives what the log has; a number that was not written yet is lost, and the next entry has no `sys_took`. Only actors whose rules read it have one, so others' turns keep their size.

## 5. Laws

- **T1. A replay** of the record, with the times that were given, gives the same rows, `sys` ones too. S3 of DL5 with `sys_took` among the events.
- **T2. Copies** with clocks that run differently have the same state after each turn: the random histories of `tests/actors/shard_copies_test.cpp`, with times made by chance.
- **T3. It ends as without a budget** once nothing waits: E6, over any times that were given.
- **T4. The pace**: with levels of the same price, the steps come to between half of what is allowed and all of it, after a number of steps that is logarithmic, and stay there. By a script with a made-up clock.
- **T5. Messages do not wait for a tail**: with a recursion of a thousand steps and a message in the queue, the message is taken after one of them at most.
- **Costs**: an actor and a machine that do not use it pay nothing.

## 6. Steps

1. **DL5c1.** `sys_took`, in the machine, the record and `deem --steps`; `pace.dl`. T1, T3, T4.
2. **DL5c2.** An actor's entry ends at the cut. It is useful without the clock, and first in value. T5, and the laws of the actors (S1 to S5) with budgets.
3. **DL5c3.** The shard measures, and the turn has the number. T2. The format of the shard's turns changes; states of before are not carried over.

## 7. Left open

- **A budget for a whole actor**, for many small recursions and large joins. A join is not cut anywhere today. Budgets in rows ([datalog-events-design.md](datalog-events-design.md), 8) would be needed, and they cut a level in the middle.
- **Whether `.budget r 50 ms`** should be a word of its own, for the two lines with `pace.Pace`. After DL5c3, if programs turn out to write them often.
