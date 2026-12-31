# Deem: circles through a negation, least and greatest in a recursion (DL6)

**Status:** built 2026-12-31. Step DL6 of [deem-language-design.md](deem-language-design.md) (sections 3 and 7), on the recursion of [datalog-recursion-design.md](datalog-recursion-design.md) and the two sides of [deem-sides-design.md](deem-sides-design.md). The user left the decisions to the author; they can be changed.

Two things that rules cannot say yet. One is refused as a circle, the other as an aggregate in a recursion:

```
.decl win(p: symbol) circular
win(p) :- move(p, q), !win(q).

.decl dist(p: symbol, d: number) least d
dist(q, d + w) :- dist(p, d), road(p, q, w).
```

## 1. A circle through a negation

`win(p)` holds if there is a move to a position that is not won. Where the moves go in a circle, some positions are neither won nor lost, and the rules do not decide. So the answer has two sides as everything in Deem, and a position in a draw is in the gap: `gap win(p)`.

**The meaning** is the well-founded model, found by the alternating fixpoint (Van Gelder). `must` begins empty. From it `may` is computed: a negation holds of whatever is not certain. From that a greater `must`: a negation holds of whatever is not even possible. Each round lies within the one before, and the last one is the answer when nothing changes any more.

**Rounds are relations.** A circular relation has two for each round, and each of its rules is in the circuit once for each of them:

| | reads its group's relations | their negation |
|---|---|---|
| `may`, round i | `may`, round i | `must`, round i - 1 |
| `must`, round i | `must`, round i | `may`, round i |

`must` of round 0 is empty. The relation is `must` of the last round, and what may be of it is `may` of the last round. There is no circle through a negation in the circuit, so nothing in the circuit is new: a step costs what it changes, in each round where it changes something. Each round may be a recursion of its own, a positive one.

**The number of rounds is the budget.** `.budget win 10` has ten of them; without one there are four. `+sys_budget("win", 20)` has more from the next step on. So the number is a part of the program and of a state, and does not depend on what the machine went through.

- **Too few rounds** leave more in the gap, and both sides stay sound: what is certain is certain. This is told by a row of `sys_unfinished`, as a cut recursion is, when `must` of the last two rounds differ and there is a gap. A cut recursion goes on with the next step by itself. Rounds do not, since each one more is a copy of the rows; a rule that wants the answer asks for more.
- **Too many** cost their work in each step and change nothing.
- **Two at least, 256 at most.** With one round a rule can be taken that is refused with two, since nothing negated is read of a round before. From two on, which circles there are in the circuit does not depend on the number, so no budget makes a rule impossible that is there. Each round is a copy of the rows, hence the other bound.
- **Why four**: in 12,000 random programs of 8 atoms four were enough. A chain of n moves needs n / 2.

**A group** is the circular relations that read each other. They have the same rounds: the least number that one of them was given, or four if none was. A relation outside the group is read as it is at the end, so what lies below a group is settled before its first round.

**What rests on it** has two sides by DL1, and nothing more is needed: a rule that acts asks for what is certain, `may win(p)` and `gap win(p)` ask for the rest. An open state below it works as well: of each side the rounds take that side.

**Refused**, with the reason:

- a circle with a relation on it that is not declared `circular`: the message shows the circle and says that `circular` is the way if it is meant so. It says this only where it would do: not of a circle through a state, an aggregate or a relation on demand, and not if all of it is circular already. A circle is mostly a mistake, so it is never taken silently;
- an aggregate on the circle: how many there are of what is not decided is not a number;
- `gap win(..)` in a rule for `win` itself, and `may win(..)` in one if a negation is on the way too: they ask for the end of the rounds. `win(p) :- move(p, q), may win(q)` alone is a recursion of what may be, and is taken;
- `circular` for what rules do not derive, for a relation on demand.

**Why.** `why win("a")` goes from round to round down: `a` is won by the move to `b`, which is not even possible, for each move of `b` goes to a position that is won in the round before. The rounds end, so the account does.

## 2. A key on a circle

An exception in a recursion is a circle through a negation: whether `ship(o, d)` is beaten rests on its rivals, which may rest on `ship`. With `key` and `circular` the candidates, those that are held back and those beaten have their rounds too. Within a round what holds a row back would read the row itself, and the circle would be there again. It does not need to:

| | rests on |
|---|---|
| held back, `must` of round i | the candidates of `may`, round i, and a rival among them that it is not over |
| beaten, `may` of round i | the candidates of `may`, round i - 1, and a rival of `must`, round i - 1, that is over it |

Rules for it that are written out by hand say less, unless they are careful: `lost(l, x, y) :- by(l, x, y), by(m, x, z), ..` leaves open what is lost whether `by(l, x, y)` holds or not. The key's own rules do not ask that.

`benchmarks/exceptions_bench` and `library_bench` tell what a program without any of this pays (section 5).

## 3. Least and greatest

`.decl dist(p: symbol, d: number) least d` keeps for each `p` the row with the least `d` alone. Its rules may read it: the way to `q` over `p` is known as soon as the way to `p` is. `greatest d` is the same in the other direction.

**The condition** is that no step makes it better: what a rule gives has `d` no less than what it rests on. Roads have no negative length. Then rows can be settled in the order of `d`, as Dijkstra does it, and a deletion is as safe as an insertion: whatever held a row up has a lesser `d`, and is gone by the time the row is asked for.

**A step that would make it better is left out**, and told: `sys_refused(fact dist("q", 3), "...")`. So the condition is a part of the meaning, as if each rule had `d` compared with what it rests on, and the rows that are there do not depend on the order in which things came. An error instead would let one bad fact stop a machine. The same is said of a number out of bounds, below.

**What a row rests on.** A relation of the group without such a column may lie between: `seen(p) :- dist(p, _)`, `dist(q, 0) :- seen(p), near(p, q)`. For each of its rows the least number that it can be had with counts, so this too does not depend on the order. Zero is less than what `seen("p")` was had with, so the second rule gives nothing, and says so.

**How it goes with levels.** A recursive relation has rows with a level, and a row stays while it has a derivation at its level or below. In a group with such a relation the level is made of `d` and of the number of steps that did not change `d`: 47 bits and 16 bits of one number, the greatest `d` first if it is `greatest`. Rows are kept whole, `(p, d, level)`, so the bodies of rules read them as any other. New are three things:

- the level of a head is made of its `d` and of the highest level that it read: the same `d` is one step more, another begins at step 0. A head without such a column is one step more than what it read;
- a turn asks which row there is by `p` alone. One with a lesser `d` stays, and there is nothing to do. One with a greater `d` goes, and this one comes. The same `d` is as in any recursion: a derivation with fewer steps changes nothing;
- when a row goes and has no other derivation, the next best of its `p` is found by one search in the table of derivations, which is sorted.

A least relation is in a group with levels from its declaration on, alone if it is not recursive.

**A cut** falls between levels, and the least come first, so the nearest are found first: `.budget dist 100`. A row that is there may still have to go for a better one, so after a cut all of the group is in the gap.

**Refused**, with the reason: a least or greatest column that is no number or not the last one; such a relation with a key, circular, on demand, or not derived by rules; a rule for it that reads what is not certain, since the least of what may be is not the least; `least` and `greatest` on one circle. **Left out and told**: a number of 2^46 or more either way, and more than 65,535 steps that do not change it. A row keeps the count of steps that it came with, so behind so many of them, and only there, what is left out can depend on the order in which things came. Two rows are never compared by anything else: who wants the road as well derives it from the distances.

## 4. Laws

- **B3. Circles**: with enough rounds the sides are the well-founded model by an evaluation over sets; with fewer they enclose it; one round more never widens. At every step of a random story, with open states below.
- **B3 for a key**: the same as the rules of [deem-exceptions-design.md](deem-exceptions-design.md), written out by hand with `circular`.
- **L1. Least**: after each step the rows are those of an evaluation from nothing, over sets. Roads come and go, some of length 0, on circles, some that would make it better.
- **L2.** A road that shortens nothing costs what a row costs, whatever the graph and however many roads lead there.
- **L3.** What is left out is told in the step after the one in which it came, and nothing else is.
- The laws of the machine for all of it: opened again, of a type, back over steps, rules in another order.
- **Costs**: a program without any of these pays next to nothing (section 5).

## 5. Costs

Instructions of a step in `build/release`, with 300 orders or 700 positions there from before.

| `benchmarks/circles_bench win`, a move that decides a chain of six anew | median |
|---|---|
| 2 rounds | 201,000 |
| 4 rounds, the default | 437,000 |
| 8 rounds | 891,000 |
| 4 rounds, 7,000 positions | 490,000 |

A round is about 110,000 here, and what is there from before counts as little as in any circuit.

| `benchmarks/exceptions_bench`, an order | median |
|---|---|
| `key`: a key without a circle | 390,000 |
| `circle`: the same rules, `key o circular` | 1,402,000 |

So `circular` on a key is worth its price only where the exceptions are on a circle.

| `benchmarks/circles_bench least`, distances over roads, three to a place | 1,000 places | 10,000 places |
|---|---|---|
| all of it at once, for a place | 20,600 | 21,200 |
| a road that shortens nothing comes | 52,000 | 58,000 |
| a place with none behind it comes nearer | 187,000 | 211,000 |
| a road closes that 73 places are reached by | 6,238,000 | 6,023,000 |
| `reach`, the same without distances, all of it, for a place | 12,400 | 13,700 |

So a step costs what it changes, about 85,000 for each place that has to be reached another way, and the size of the graph counts for a tenth. The distances of a graph cost 1.6 times what it costs to know which places can be reached.

A program without any of this pays next to nothing. Against the engine before DL6 the medians of the steps of `library_bench` and `exceptions_bench` are up to 0.5 % higher, most of them less than 0.2 %, and a step in which a time of `held` comes 1 %. Adding a rule costs up to 0.7 % more.

## 6. Steps

1. **DL6a.** Built. `circular`: the rounds, the budget, `sys_unfinished`, `why`. B3.
2. **DL6b.** Built. `circular` with `key`.
3. **DL6c.** Built. `least` and `greatest`. L1, L2.
