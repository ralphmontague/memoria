# Deem: lengths, chance, places (DL4)

**Status:** built 2026-12-31. The fourth step of [deem-language-design.md](deem-language-design.md), its section 7 made precise. The user left the decisions to the author (2026-12-30); they can be changed.

Uncertainty here is information theory **(user)**, and it needs numbers: how long is the code of something seen `w` times of `s`, and which of several things comes up when each has a weight. Space and time need places that lie within one another. All three are functions of values. The circuit gets no new kind of node, and nobody who does not use them pays.

## 1. `bits(w, s)`

The length of the best code for something seen `w` times of `s`: `log2(s / w)`, a `number` in units of 1/65536 bit.

- **Whole numbers.** A node's result must be the same on every machine, and sums must be exact when rows come and go. It is computed with whole numbers alone; a library's logarithm differs between machines in its last places.
- **Never too short.** The result is not less than the true length (but for the 2^-40th part of a unit), and less than two units more. So the lengths of all that can come under one `s` belong to a code that exists: `Σ 2^-length ≤ 1`. Rounded to the nearest they need not, and what is counted twice looks simple.
- **`bits(s, s)` is 0.** What is certain costs nothing.
- **No value** if `w < 1` or `w > s`: the rule has no match, as with a division by 0. What was never seen has no length by counts; the escape is the library's (`measure`).
- Weights are whole. A sum over a row's occurrences is `w * bits(w, s)`, and an entropy is that sum divided by `s`.

```
cost(k, x, bits(w, s)) :- seen(k, x, w), total(k, s).
```

## 2. `lot(w, seed, y, ..)`

The first design had two aggregates, `draw` and `pick`. **`draw` needs none.** Each row draws a number from the seed, itself and its weight, and the least wins. The aggregate `min` is there, with the row that has it:

```
won(q, y) :- ask(q, seed), _ = min n : { offer(q, y, w), n = lot(w, seed, y) }.
```

- `lot` is `-log2(u) / w`, `u` between 0 and 1 from the seed and `y`. The least of such numbers belongs to a row with the probability `w / S`, whatever the others are (the exponential race; Efraimidis and Spirakis for samples with weights).
- **The winner is stable.** If another row comes, the winner stays or it is that row. If a row goes that did not win, nothing changes. If a weight grows, only its own row can win by that. A sum of weights is not needed, and no order of the rows.
- **It can be explained**: the seed, the weights and the numbers are rows that a rule can read, and a trace goes through the aggregate as through any.
- **More than one**: the second least is the draw without the first. By the same seed the `n` least are a sample without replacement.
- **What comes after the weight is what the number is made of**: one value or more, numbers, floats and symbols. `lot(w, seed, q, y)` draws for each question apart. What goes in is the text of a symbol and not its number in the machine's table, so that a machine opened again, a copy and a replay draw the same.
- **A record and a fact are refused**, as in every function: a cell has only their number in the table, and another machine has another one. The program gives the fields.
- **No value** if `w < 1`: what has no weight is not drawn. The greatest weight is 2^32; above it there is no value either.

**Where the seed comes from is the program's matter.** It is a column: the matter's name, the time, a number from an event. So a draw is repeated by a replay without anything being recorded for it (law B9). Who can guess the seed can foresee the draw, and may choose what to ask. Where that matters, the seed comes from outside with the event, drawn by somebody who is trusted with it. The function is no cipher: a secret among the values does not stay one if the numbers can be seen. There is no `seed()`: it would be a source of what no input explains.

**`pick`** was put off to the structure that makes it worth having, a table with sums (ST1): one descent instead of a look at the group. Its draw is of the same probability and another row.

## 3. `path`

A place in a tree of two branches a node, in one 64-bit cell: the steps from the top, a 1, zeros. At most 63 steps.

| | |
|---|---|
| `path("0110")` | the node reached by 0, 1, 1, 0; `path("")` is the top |
| `path(v, n)` | the first `n` steps of the 63-bit number `v >= 0`, from its highest bit |
| `steps(p)` | the reverse, `"0110"` |
| `len(p)` | how many steps |
| `up(p, n)` | the first `n` steps of `p`; no value if it has fewer |
| `common(p, q)` | the deepest place that both lie within |

- **The type `path` is a name for `unsigned`**, there without a declaration; a program's own type of that name goes before it. A kind of value of its own was the first plan. It would touch every place where values are read and written, for the sake of how one is printed, and `steps(p)` tells it. A cell of 0 is no path, and has no value in any of these.
- **The order** of the cells is that of the tree from left to right, a node between its two sides.
- **"p lies within q"** is `up(p, len(q)) = q`, a test. Joined with a relation of places it has to be a lookup, and the circuit looks up equal values only. So a place is given with all that it lies within, `q = up(p, n), n = range(0, len(p) + 1)`, and what is asked for is equal to one of them. Tried 2026-12-31 with today's `band` and `bshl`.
- **What is counted under a place** has a row for each place above, and that is what `measure` wants: when a node has seen too little, the one above answers.
- A lattice, where a node has several parents, has no path. For a tree of names there is `tree.Tree`, which needs none.

## 4. Intervals

Allen's relations wait for a way to find the intervals that meet a given one without a look at all of them. Two intervals meet if one begins within the other. An interval falls into at most two pieces of each power of two, a moment lies in one piece of each size, and equal pieces are a lookup. Sizes that no interval has a piece of are left out.

Tried 2026-12-31 by rules and today's functions, against the condition written out, `a < d, c < b`: the same rows, 6,750 of them, over random intervals that come and go. Instructions for one more interval, `deem` of `build/release` with the reading of its line, intervals up to two hours long, spread so that a few meet:

| Intervals there | By pieces | By the condition |
|---|---|---|
| 100 | 1,050,429 | 470,033 |
| 1,000 | 991,615 | 589,131 |
| 5,000 | 1,040,681 | 1,326,250 |

So up to some thousands the plain condition is cheaper, above all if the intervals have something in common that is equal: a room, a person. The component is for what is more:

```
.comp Spans<T>(span(x: T, a: number, b: number))     // from a, and b not counted
    meet(x, y)              they have a moment in common
.comp Allen<T>(span(x: T, a: number, b: number), meet(x: T, y: T))
    how(x, y, relation)     of those that meet: overlaps, starts, during, finishes, equals, and from the other side
                            overlapped, started, contains, finished
    next(x, y)              x ends where y begins
```

Two components, since how they lie costs more than that they meet, and a clash of two bookings does not ask for it. Instructions for one more interval, about 24 of those that are there meeting it:

| Intervals there | `Spans` | with `Allen` |
|---|---|---|
| 100 | 944,594 | 3,066,048 |
| 1,000 | 903,867 | 2,646,629 |
| 5,000 | 964,011 | 2,753,599 |

`before` holds of nearly all pairs, and is a condition for the rule that needs it.

## 5. Laws

- **V1. `bits`** against the logarithm of 128-bit arithmetic: not less, and less than two units more; `Σ 2^-length ≤ 1` over random counts; falls as `w` grows.
- **V2. A row comes as often as its weight says**, over many seeds, and the draws of two seeds do not know of each other (law B9).
- **V3. The winner is stable** under rows that come, go and change their weight, as section 2 says.
- **V4. The same everywhere**: the circuit and the engine over batches have the same values; a machine opened again and one with another table of symbols draw the same. Some values are written into the test, so that a change of the function shows.
- **V5. `path`** and its functions against strings of 0 and 1.
- **V6. `Spans` and `Allen`** against the conditions written out.
- **Who does not use them does not pay**: the costs of `exceptions_bench` stay.

**Costs**, `deem` of `build/release`, instructions for a row that a rule makes: 3,662 with `(w * s) bxor y`, 4,307 with `bits`, 5,192 with `lot(w, s, y)`. An order of `exceptions_bench` takes 174,023, 394,839 and 581,319 (`hand`, `key`, `open`), and took 173,497, 394,409 and 580,545 before DL3d.

## 6. Steps

1. **DL4a.** Built. `bits`, `lot`. V1 to V4; 25 mutants, all caught.
2. **DL4b.** Built. `path`. V5; 20 mutants, which showed three conditions that did nothing.
3. **DL4c.** Built. `time.Spans`, `time.Allen`. V6; 25 mutants of the texts, which showed four conditions that did nothing.

## 7. Left for later

- `pick`: built with ST1, [deem-pick-design.md](deem-pick-design.md).
- Pieces of regions of two and three dimensions: a path takes a step of each in turn. When somebody needs it.
- A join by a range in the circuit. It would serve intervals and order, and is a new kind of pattern; the lookups above do without.
