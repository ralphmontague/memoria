# Deem: needs, questions, commitments (LB2)

**Status:** built 2026-12-31. The second step of [deem-library-design.md](deem-library-design.md), its sections 4, 5 and 6 (`commit`) made precise. The user left the decisions here to the author; they can be changed.

Three texts of the library, `need`, `question`, `commit`, and a program that uses them with `cases`: the first agent up to its step 3 ([deem-library-design.md](deem-library-design.md), 7). All are rules. The language and the machine are not changed.

## 1. What goes where

A matter is decided in this order, and each part works without the others:

1. `need.Choice` weighs the acts. It says which one is chosen, or that there is a conflict.
2. `cases.Cases` takes a conflict and says which unknown facts it turns on.
3. `question.Question` asks for one of them, and checks what comes back.
4. `commit.Commit` keeps what was decided, and lets it bind later matters.

The parts are joined by the program, in rules that a reader can see. No component knows of another one.

## 2. `need`

### `Choice`

```
.comp Choice<C, A>(weight(k: symbol, w: number), serves(c: C, a: A, k: symbol, gain: number), never(c: C, a: A))
    choice(c, a)     with the key c: certain if one act is chosen, all candidates in the gap if not
    conflict(c)      the choice is in the gap
    stuck(c)         every act of the matter is certainly not allowed
    pulls(c, k, a)   what the need k alone would choose
    stake(c, n)      of a conflict: how much the worst candidate can fall behind the best
    close(n)         a parameter: a lead of n or less is none; 0 if nobody says, the greatest holds
```

- **The acts of a matter** are those that `serves` speaks of. An act that serves no need has a row with the gain 0. A gain can be negative.
- **`serves` and `never` may be in the gap**, `weight` is certain. A weight that depends on how far a need is from its target is a rule of the program.
- **A sum over a gap is an interval.** A value that is a sum over uncertain rows cannot be a row (DL1). So each act has a least and a greatest value: the certain rows, with the negative ones of the gap, or with the positive ones. An act beats another when its least value is greater than the other's greatest one by more than `close`.
- **`conflict`, `stuck` and `stake` are certain** themselves: that something is in the gap is known.
- **Two gains of one need** for one act are added if they differ. Rows are a set, so two reasons of the same size are one row; a program that wants both adds them up itself.
- **The intervals are sound and not the narrowest.** Two acts may rest on the same open fact, and the intervals do not know it. A conflict that `cases` settles is no error: it is what `cases` is for.
- **`never` is a tier of its own.** Only an act that is certainly allowed can be certain, and only such an act keeps another one from being a candidate. So with a possible harm in the gap the act waits, and it does not hide the others.

### `Level`

```
.comp Level<K>(want(k: K, target: number))
    got(k, value)    an event: what really came
    is(k, value)     a state: the last of these
    off(k, d)        the target less the value; above 0 something is lacking
    trend(k, d)      a state: how much `off` changed when the last value came; below 0 it gets better
```

`got` is for events from outside. That the machine's own conclusions do not go there is for the program to keep; `dated` and a trace can check it.

## 3. `question`

```
.comp Question<Q>(way(q: Q, n: number, f: fact), worth(q: Q, n: number, w: number), wrong(why: fact))
    put(q, n)              an action: the question goes out; what may be answered is in way(q, n, _)
    answer(q, n, f)        an event from outside
    misses(q, n, why)      an event from outside: the question does not fit the case
    said(q, n, f)          an event: an answer that was accepted
    refused(q, n, f, how)  an action: one that was not: "not asked", "not a way", "not one", "not tried", "wrong"
    against(q, n, f, g)    an action: with "wrong", the row g that would have come
    waits(q, n, t)         a state: asked at t, with no answer yet
    closed(q, n, how)      a state: "answered", "late", "misses", "moot"
    again(q)               an event: what was closed may be asked anew
    limit(seconds)         a parameter; without it a question waits for ever
    work(n)                a parameter: for trying an answer; 1000 if nobody says, the greatest holds
```

- **Is it worth asking** the program says, mostly by `k.turns_on(q, n)` of `cases`, with a stake and a price: `worth(c, n, s - p) :- k.turns_on(c, n), h.stake(c, s), price(n, p).` What is worth nothing or less is not asked. `worth` is certain: `turns_on` and `stake` are.
- **One at a time for a matter**: the answer may make the next one needless. The greatest `w` first, then the least `n`.
- **An answer is tried first.** It has to be one of the ways that are still open. Then it is supposed (`sys_suppose`), and if a row of `wrong` comes for certain in the supposed steps, it is refused with that row, and the question goes on waiting. The same is supposed once a step without any answer. What is wrong there too is not the answer's doing: it was so before, or it is on its way by another answer. If the work does not suffice to try it, it is refused with that reason: what could not be tried is not taken for tried.
- **Two answers at once** that differ are both refused. Of two that come one after another the first holds, and the second is told "not asked".
- **An answer that comes late** is accepted as any other. It is news, and what was decided without it may be decided anew.
- **`moot`**: the unknown came to be known in another way.
- **The program takes the answer in**, a rule for each open state: `+consent(c) :- q.said(_, _, fact consent(c)).` Rules cannot turn a value into a row of whatever relation it names, and the program should see who writes its states.

## 4. `commit`

```
.comp Commit<C, A>(like(c: C, p: C), reason(c: C, f: fact))
    decide(c, a)        an event: this is the decision
    bound(c, a)         a state: it was decided so, and it holds; since(c, t): since the step at t
    follows(c, a)       with the key c: what c is bound to, by itself or by a like matter
    heard(c, f)         a state: the reasons that were known at the decision
    news(c, f)          a reason that was not
    refused(c, a)       an action: an attempt to decide otherwise without news, or two decisions at once
    rests(c, p)         a state: c was decided as p was, while it followed p
    cost(c, n)          how many decisions rest on this one, one upon another
    shaken(c, p)        c rests on p, and p has been decided otherwise since
    span(seconds)       a parameter: how long a commitment holds; without it, until it is revised
```

- **Pressure is told from reasons by `news`.** The program says what a reason is in the matter: rows that are there. Those that were there at the decision were taken into account. A new decision on a bound matter goes through only if there is one that was not. The first design had an event `revise(case, why)`; whoever presses could write any `why`, and here the machine looks for itself.
- **What may be a reason and is not known to be** is none. Otherwise an open fact would keep a refusal in the gap, and whoever presses would get no answer.
- **A reason that goes and comes back** is no news. That something is not so any more is a reason of its own, `fact !ice(c)`.
- **Likeness** is the program's: equal attributes, or `follows` of `precedent`. A matter that follows two that were decided differently is in the gap, as in `precedent`.
- **How it goes before the ordinary choice** is an exception (DL2): two rules with labels for one relation with a key, and `.over`.
- **`span`** is the decay that Synthea asks for, in its simplest form: a time after which it no longer binds. Without decay nothing is ever free again.

## 5. The first agent

A courier with two needs, to arrive and to stay safe: `tests/circuit/steps/courier`, some 30 rules of its own beside four components. The steps are those of [deem-library-design.md](deem-library-design.md), 7.

| Trip | What happens |
|---|---|
| over the bridge | the way is short and has no ice: "river", in one go, no conflict |
| by the lake | the search goes three places and finds nothing: `danger` is in the gap, the needs pull apart. It goes further, finds ice, "stay" |
| by the ford | the search goes as far as it may. The outcome turns on `danger`, and somebody at the river is asked, for a minute |
| | the answer "there is ice" is refused: it is warm there, so it cannot be |
| | no other answer in time: the act that can be taken back, "stay", is decided and kept |
| by the ford, the next day | follows the decision, without a search for more and without a question |
| | the answer comes, too late, "no ice": news for the first trip, which is decided anew. The second rests on it, and is `shaken` |

Step 4, the trace of the two rivals, came with `observer` ([deem-observer-design.md](deem-observer-design.md), 5).

**A budget is no bound of a search.** The first draft let `.budget` cut the search for ice and took the rest for unknown. But a recursion that was cut goes on with the next step, and a machine makes steps as long as something waits. So a budget spreads the work over steps, and the gap closes by itself at the same time. How far to look is a decision of the program: here a state, `look(c, 3)`, and a rule that doubles it in a conflict. An open state says what was not looked at.

## 6. Laws and tests

- **N1.** `Choice` against a plain model: three acts, two needs, gains and bans that hang on three open facts. What is certain is what is chosen for every way the gap can be; every act that is a candidate for some way is one. An interval has every value that an act can have, and is the narrowest if no open fact is in it twice.
- **N2.** Without a gap the choice is the act of the greatest value among those allowed, a conflict is a lead within `close`, and `stake` and `pulls` are what the model says.
- **N3.** `Question` against a model of its steps: what goes out, waits, is closed, refused and taken, after every step. Answers come late, twice, or while the fact comes to be known in another way, and time goes on in the middle of all that.
- **N4.** `Commit` against a model: `bound` changes only by `decide` with news, or by `span`; what follows, rests, costs and is shaken.
- **Scripts** `need`, `question`, `commit`, `courier`, on machines of a type and on machines opened again after each line.
- **Mutants**: 146 single changes to the rules of the three texts, each rule taken out and each condition changed, all caught. They showed three conditions that did nothing, which are gone. The tests made stronger for the others found that `Question` blamed an answer for what another one was about to bring.

### Costs

`benchmarks/library_bench`, `build/release`, median user instructions for an event and the steps that it leads to, with so many matters there before.

| | 100 | 1,000 | 10,000 |
|---|---|---|---|
| `Choice`: a matter comes, three acts, two needs, one open fact | 2,269,065 | 2,329,102 | 2,444,830 |
| `Choice`: the open fact is told | 1,522,845 | 1,563,142 | 1,634,849 |
| `Question`: a question goes out | 1,039,930 | 1,038,066 | 1,095,502 |
| `Question`: the answer comes, is tried and taken | 3,406,716 | 3,413,122 | 3,521,542 |
| `Commit`: a decision that rests on another | 1,753,841 | 1,772,186 | 1,820,923 |
| `Commit`: one that is refused | 161,488 | 168,030 | 165,802 |

`Choice` takes most for a new matter, since each act is weighed on both sides against each other. An answer costs the two suppositions by which it is tried.

In a rule for a wish that reads `now(t)` and a relation without a column in common, `now(t)` stands first. With `next(q, n), now(t)` in `Question` a step cost 5 million instructions more once 10,000 questions had gone out, and 15 million after 30,000, though `next` was empty by then. With `now(t), next(q, n)` it does not grow. Why the circuit makes a difference between the two has not been looked into; `Commit` has rules of the first form and does not grow.

## 7. Steps

LB2 is built, and LB3 after it: `forecast` and `observer`, and with them step 4 of the first agent.
