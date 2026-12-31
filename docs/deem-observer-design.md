# Deem: forecasts of oneself, and the observer (LB3)

**Status:** built 2026-12-31. The third step of [deem-library-design.md](deem-library-design.md), its section 6 made precise, and step 4 of the first agent. It needs three corrections of the trace (section 2). That E and M are drawn by rules was decided by the user on 2026-12-30; the rest was left to the author and can be changed.

Two texts of the library, `forecast` and `observer`. The first tells what the machine would decide with less work, and how often that was right. The second looks at a decision, says where the trace of it ended, and whether what was not traced is in the machine.

## 1. The terms, from Synthea

| Synthea | Here |
|---|---|
| the act | a fact: `fact act(c, a)` |
| the analysis of the act, and its budget | `sys_trace(f, work)` |
| the boundary | the trace's ends behind which there is more |
| **E**: something in what I did is not fixed by anything I can trace | `open_to_me(f)` |
| **M**: what is not traced is in me, and not in what is around me now | `mine(f)` |
| screening off: the past acts through the state alone | a trace ends at the rows that the step began with |
| capture: an outside cause taken for one's own | what the place `unseen` is there to prevent |
| a self-model that the agent can afford | a row of `model`, with what it supposes and its work |
| the residual under the best self-model found | the least share of failed forecasts |

A step is a function of the state and of what came in. So a trace that has gone through the whole step ends at events, which are known, and at rows of the state, whose reasons are gone. The second kind is the boundary, and it lies inside. A trace that was stopped before that may still have something of the present input before it. So M is false at a small budget and becomes true at a greater one, with the same input. Tried 2026-12-31, a decision that rests on an event and on a state:

| Work | Ends at | E | M |
|---|---|---|---|
| 1 | a derived row, `cost`, `world` | yes | no |
| 3 | the event `cost`, `world`; the state `lost`, `self` | yes | no |
| 5 and more | the event `given`, `world`; the state `lost`, `self` | yes | yes |

**A decision without a boundary.** If all ends are known, neither E nor M is concluded: nothing is left to be placed. Most events are such, and cost nothing here.

## 2. What the trace lacks

Tried on the machine of DL3. All three are corrected in the engine, since no rule can see them.

**1. What is not known does not show.** A rule can go by that: `hold(c) :- gap consent(c).`, and on the side of `may` each `!r(x)` over a row in the gap. The trace says `absent` of such a row, or tells why it would be possible and not that it is unknown. A new kind of end:

| Kind | It ends because | More work helps |
|---|---|---|
| `open` | `g` is in the gap: the rule went by that, or `g` is of an open state and nobody has said either | no, an answer does |

- A row of an open state has the end `open` beside the steps to its bound. The bound says why it is possible.
- A row that a rule needs not to be there, and that may be there, has the end `open` instead of `absent`. The trace does not go on behind it. A program can ask for it in the next step: `+sys_trace(g, w) :- sys_end(_, g, "open", _).`
- Its place is found as that of `absent`: whose rows could tell.

**2. A row that rests on itself.** `+consent(c) :- ask(c), gap consent(c).` gave a step from `consent(c)` to `consent(c)`, and so did a longer way round. When the row came in the same step, the end `open` stands at the row that was made, as with `moved`, and there is no edge.

**3. A hand from outside looks like an input.** `unseen` is a row of a state that rules write, put there past them. Two cases said `world`:

- a `dated` state, where it is known of each row who wrote it;
- a state for which there is a rule that has not written yet.

Both are `given`, `unseen` now. An event, an input, and a state that no rule writes are `world` as before. The words of `dated r(x, t, by)` stay `"self"` and `"world"`.

**What stays coarse: absences.** The trace does not say why a row is not there, only whose rows could have brought it, by relations and not by rows. "Stay" is chosen because nothing keeps it from being chosen, and that ice was found is among the reasons why "go" was not; the trace of "stay" does not come to it. So after a hand has written into a state once, every absence that this state could have ended is `unseen` from then on, for other matters too. It is on the safe side, and a program that lets people write into its states will find that it stands by little. The way for a person to tell the machine something is an event and a rule.

## 3. `forecast`

```
.comp Forecast<C>(model(s: symbol, work: number), under(c: C, s: symbol, f: fact), outcome(c: C, o: fact))
    foresee(c)            an event: what would I decide of c? Asked again before that is settled, it changes nothing
    foretold(c, s, o)     a state: by the model s it would be o
    unsaid(c, s, how)     a state: s did not say: "open", "cost", "refused"
    late(c)               an action: it was decided already, and nothing is left to foresee
    came(c, o)            a state: what was decided then
    right(c, s)           the model said what came
    missed(c, s, place)   it did not: "self" or "world"
    tried(s, n), wrong(s, n)   states: how often in all
    share(s, p)           the part that was wrong, in thousands
    bar(p, n)             an input: a model does if fewer than p in a thousand are wrong, after n tries at least
    does(s)               it does
    curved(p)             all were tried enough and none does; p is the least share
    whole(s)              an input: s takes as much work as the decision, and does() and curved() leave it out
    forget(c)             an event: what is kept of c goes
```

- **A model of oneself** is the program under a supposition that makes it cheaper, and a bound of work. What is supposed is the program's: `fact !danger(c)`, "nothing will be found"; an event that switches a search off; the case itself, before it came. So a model costs one supposition, and no second program has to be written and kept in step with the first.
- **A model that supposes nothing** is the whole decision on what is known now. It costs as much as the decision, and is there for the question what a miss was about. `whole(s)` says so: a self-model that is no cheaper than the decision is none that the agent can afford.
- **What it says** are the rows of `outcome` that are certain when the supposed steps have ended. None is `open`.
- **A supposition starts no trace and no other supposition**, so in it nothing `stands` and `cases` finds nothing out. A program that decides after a look asks in `outcome` for what comes before the look: `act(c, a)`, and not `bound(c, a)`.
- **A forecast counts when it is one.** If `outcome` is certain already, `foresee` is answered by `late`, and nothing is counted. What comes first for certain afterwards settles all forecasts of `c`.
- **No answer is a miss**, except `refused`: there the supposition could not be made at all, which is an error of the program.
- **The place of a miss.** If another model of the same moment was right, nothing had to come from outside to tell: the difference is in the machine, `self`. If all missed, it may have been something that came in between, or work that no model had. This is `world`: it is not shown to be the machine's own.
- **Calibration and curvature.** A correction is one more model. If one does, the misses of the others were a matter of calibration. `curved` says that none was found, and no more: that there is none is not shown by trying.
- **Who reads its own forecast** can act against it. Then every model that is read is wrong on such a case, whatever its work, and `share` says so. It is the prospective part of the boundary.

The counts are of the program as it was. A program that changes much takes them away: `-p.tried(s, n) :- anew(s), p.tried(s, n).`, and `wrong` too.

## 4. `observer`

```
.comp Observer(own(f: fact), mark(f: fact, g: fact), blind(f: fact, why: symbol, place: symbol))
    looked(f)                   a state: the trace of f has been read
    left(f, g, kind, place)     a state: where it ended and there is more
    upon(f, e)                  a state: it came through the earlier decision e, which may be f itself, decided once more
    rest(f, g, kind, place)     what is not traced: left, and blind with g = nil
    open_to_me(f)               E: there is some
    mine(f)                     M: there is some, and none of it is strange
    strange(f, g)               may be from outside, and not seen to be
    stands(f)                   I can stand by it: looked at, and nothing strange
    foreign(f, g, kind, place)  an action: what is strange, when it is found
    forget(f)                   an event: the record of f goes
    off(part)                   an input: "meets", "concludes", "acts"
```

**The program asks for the trace**, in the step in which it decides, and with the work that the matter is worth. A step later the reasons are gone. `own` says which traces are of its decisions:

```
+sys_trace(fact act(c, a), 200) :- +act(c, a), hard(c).
own(f) :- sys_end(f, _, _, _), f = fact act(_, _).
```

**What is left**, by kind:

| End | Left | Strange |
|---|---|---|
| `given`, `said`, `absent` | no: this is what the act rested on | |
| `cost` | yes | if the place is not `self`: the present input may be behind it |
| `lost`, `moved` | yes | no |
| `open` | yes | no: that it is not known is what the machine went by |
| any, `unseen` | yes | yes |

**The machine's own record.** An act often rests on a row of the state that an earlier act left there: `bound("mon", "stay")`. The trace ends there, `lost`, `self`. But if that act was looked at, what was left of it is known. `mark(e, g)` says that the row `g` keeps the decision `e`:

```
mark(fact act(c, a), fact m.bound(c, a)) :- m.bound(c, a).
```

Then what was left of `e` is left of `f` in place of `g`, and `upon(f, e)` tells the way. So the retrospective boundary moves back as far as the record goes. Without this an outside cause would become the machine's own by one step through its state: the first act is not `mine`, and one that follows it would be. It is copied when `f` is looked at: what is decided later of the same matter does not change what `f` rested on. After `forget(e)` the row is again the machine's own and nothing more: who does not remember what was not its own cannot tell.

**The three conditions** of Synthea are three groups of rules, and each can be switched off:

| `off` | What is not there | What the machine then is |
|---|---|---|
| `meets` | ends are not kept | a bounded machine without a view of itself |
| `concludes` | `open_to_me`, `mine`, `strange`, `stands` | it has met the boundary, and draws nothing from it |
| `acts` | `stands`, `foreign` | it concludes, and does nothing by it |

**What to do by it** is in the program: decide what `stands`, tell somebody of what is `foreign`, look again with more work where `left` has a `cost`.

**What it does not say.** `mine` is a statement about the untraced part. An act that an event alone decided is fully traced, stands, and is not `mine`. And somebody with the record and a greater budget can follow the act through the state, back into what formed it. Both accounts are true.

## 5. The first agent, whole

`tests/circuit/steps/courier` gets both. A trip with no conflict goes as before.

- A conflict that the first search leaves makes a trip hard. What is then decided is traced, and is bound when it `stands`. So is what follows another decision.
- The conflict is traced as it comes. The ends say which choice is `open`, and that goes out with the question.
- The decision after a question that nobody answered, "stay", has under it that something was not known, and that the time ran out: E, and M, "I did not look further than this". It binds.
- The day after rests on it through `mark`, and has the same rest.
- Danger written into the state by hand while the machine waits: the act comes out, but it is not decided, and `foreign` says that a hand may be in it.
- Two models forecast a trip: "nothing will be found", and the whole. On the way by the lake the first says "river" and is wrong, and the second is right: the miss is in the machine, `blind`, `self`.

An event without a conflict is neither traced nor forecast, so by the cheap way a hand in the state is not seen. What is looked at is what the program thinks worth it.

## 6. Laws and tests

- **O1. E is honest.** `open_to_me(f)` is false only if every end of the trace is known. Random programs whose test knows how each row came in.
- **O2. M is sound.** If `mine(f)`, no row put there past the rules is under `f`, not through the record of earlier acts either. The other way is not promised: a machine may fail to see that an act is its own.
- **O3. The boundary moves with the budget** and the input does not: what is left with more work is not strange if it was not with less. Once nothing ends by `cost`, more work changes nothing.
- **O4. Each switch takes away its part** and what stands on it, and nothing else.
- **F1. `Forecast` against a model** of its steps: what is foretold, comes, is right, missed, counted.
- **F2. A forecast is what the machine does**: the model without a supposition is right whenever nothing comes in between.
- **F3. Who acts against its forecast** misses it every time.
- **T2, T3** of the trace, with `open` and the places as they are now; no row rests on itself by way of a gap.
- **Scripts** `forecast`, `observer`, `courier`, `trace_open`, on machines of a type and on machines opened again after each line.
- **Mutants**: 100 single changes to the rules of the two texts and 27 to the trace in the engine, all caught. They showed two conditions in the texts and one in the engine that did nothing, which are gone. `trace_open` was made stronger for ten that the laws alone had let through.

### Costs

`benchmarks/library_bench`, `build/release`, median user instructions for an event and the steps that it leads to, with so many matters there before.

| | 100 | 1,000 | 10,000 |
|---|---|---|---|
| `Forecast`: a matter is foreseen by two models | 4,386,060 | 4,450,039 | 4,501,419 |
| `Forecast`: it is decided, and the two are counted | 2,215,516 | 2,238,290 | 2,257,324 |
| `Observer`: a decision is made, traced, looked at and bound | 1,301,607 | 1,311,186 | 1,318,770 |
| `Observer`: one that follows it | 1,556,152 | 1,571,042 | 1,583,833 |

A trace costs 1 % more than before: the order of `reasons_bench trace` with 1,000 orders kept takes 678,685 instructions, and took 671,591. Who asks for none does not pay: 342,040, and 340,441 before.

**Many forecasts asked for in one step** cost more than one by one. A supposition begins where the step that asked for it ended, and each goes through all that this step brought and that goes with it. A thousand matters foreseen in one step took 14 s, and by fifty 0.8 s. The same holds for every `sys_suppose`. Going through that once for all is a thing for the engine, and is not done.

## 7. Steps

1. **LB3a.** The trace: `open`, no circle through a gap, `unseen`.
2. **LB3b.** `forecast`.
3. **LB3c.** `observer`, and the courier with both.
