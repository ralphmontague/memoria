# Deem: counts, likeness, rules worth having (LB4)

**Status:** built 2026-12-31. The fourth step of [deem-library-design.md](deem-library-design.md), its section 3 made precise: `measure`, `code`, `learn`. The user left the decisions to the author; they can be changed.

Uncertainty is information theory, simplicity and compression belong to the basis of the logic, the code is a parameter, and general probabilistic programs are not attempted **(user)**. The three texts need `bits` and `path` of DL4 and nothing else. The plan had them wait for a table with sums (ST1). They do not have to: `count` and `sum` cost a step by the rows that changed and not by the group.

## 1. The trial

[deem-library-design.md](deem-library-design.md), 8, asks for it first: does the length of a description, the rule's own counted, tell a rule worth having from one that repeats the cases?

2026-12-31, a script over 75,904 Debian packages. A rule is "depends on `a`, or on `a` and `b`: section `X`", for the eight largest sections. All rules that hold of two cases or more are candidates. They are chosen by some cases and judged by 20,000 others. A rule is kept

- **by length**, if with it the outcomes take fewer bits: those of all cases, less those of the covered and of the others apart, less the rule's own length (each condition by how often its attribute comes);
- **by accuracy**, if it is right in 9 of 10 cases that it covers.

| Cases | By length: kept, and help on new cases | By accuracy | Outcomes shuffled: by length | by accuracy |
|---|---|---|---|---|
| 100 | 2, all | 53, 91 % | 0 | 3, none helps |
| 300 | 10, all | 90, 92 % | 0 | 9, none |
| 1,000 | 62, all | 359, 93 % | 0 | 25, 8 % |
| 3,000 | 232, all | 1,066, 96 % | 0 | 114, 4 % |

- **What is kept by length can be relied on.** Every such rule helped, and where there was nothing to learn it kept none. Accuracy keeps rules from noise, more of them with more cases.
- **It keeps few.** Of the accurate rules that it leaves out, 92 to 96 of 100 help as well. So "not shorter" does not say that a rule is bad: it is not shown yet. This is the gap of the language, and `learn` says it in those words.
- **`bits` is enough.** Lengths from binomials and those from `bits` with half of `log2 n` and 1 for the counts keep nearly the same rules: 61 and 62 of 1,000 cases, 253 and 232 of 3,000, all of which help, and none of noise.

## 2. `measure`

```
.comp Tally<K, X, I>(came(k: K, x: X, i: I, w: number))
    of(k, x, w)          a state: what came as events, added up
.comp Counts<K, X>(of(k: K, x: X, w: number))
    total(k, s)          how many observations a number rests on
    kinds(k, d)          of how many different x
    entropy(k, h)        bits an observation takes, in 1/65536
    cost(k, x, b)        on demand: bits(w, s)
.comp Places<X>(of(p: path, x: X, w: number), asked(p: path, x: X))
    all, total, kinds    what was seen at a place was seen at all places above it
    level(p, x, n)       how many steps of p were kept to find x; -1 if nothing has seen it
    cost(p, x, b)        the length of x at p, backing off
```

- **An observation has a name.** Facts are sets: two orders of the same thing in one step would be one row of `came` without it.
- **`Counts` takes one row for `k` and `x`**, a state of the program or that of a `Tally`. What rules derive can be counted too.
- **Entropy** from two sums: `log2 S - Σ w log2 w / S`. Each is changed by the row that changed.
- **`cost` is on demand**, since one more observation changes the total and with it the cost of each kind.
- **What `Places` is asked comes as a relation**, `asked`, as in `precedent`: a question's own arguments do not reach the rules that `demand` stands on when they are in no fact.
- **Backing off** as in PPM (Cleary and Witten; the escape as in Moffat's method C). At a place with `s` observations of `d` kinds, a kind seen `w` times takes `bits(w, s + d)`, and "none of these" takes `bits(d, s + d)`, after which the place above is asked. So the lengths belong to a code that there is, and a place that has seen little gives way to the one above by itself, without a threshold.
- **What nothing has seen** costs the escapes up to the top, and `level` is -1. What it is has to be told by somebody else, a model.
- **How sure**: `total`. Two observations are two observations, and a rule that reads a cost can read them.

## 3. `code`

```
.comp Alike<T, F>(has(x: T, f: F), asked(x: T))
    near(x, y, share)    all that have a fact in common with x: of the facts that either has, so many in a thousand both have
.comp Distance<T>(alone(x: T, b: number), both(x: T, y: T, b: number))
    ncd(x, y, p)         the normalized compression distance, in thousandths
```

- **Common facts first.** The trial of 2026-12-30 found lengths no better for that than a count of what is shared.
- **`Distance` leaves the compressor to the program**: the length of `x` alone and of `x` and `y` together come as relations, by whatever code: a model's, `zlib`'s from outside, `measure`'s. The code is a parameter **(user)**. Lengths by different codes do not meet in one instance.
- **Neither supports a `must`.** Both are estimates: they order candidates. That is the program's to keep; the numbers do not carry it, until structures with errors come (ST3).

## 4. `learn`

```
.comp Worth<R, C, Y>(covers(r: R, c: C), says(r: R, y: Y), outcome(c: C, y: Y), price(r: R, b: number))
    tried(r, m, k)       it covers m cases with an outcome, and is right in k
    gain(r, b)           the bits that it saves, its own length taken off
    worth(r)             it saves some
    unshown(r)           it does better than chance, and does not save its own length yet

.comp Clash<C, A, Y>(has(c: C, a: A), outcome(c: C, y: Y))
    clash(c, d)          the same attributes and different outcomes
```

- **`covers` is what the rule's conditions say**, given for all cases. The rule itself need not be in force. A proposed one is one rule of the program, `covers("r7", c) :- depends(c, "libqt")`, that a model or a person adds.
- **`price`** is the length of the rule by the code of whoever proposes: `measure` of the attributes gives it, `sum` over the conditions of `bits(times, all)`.
- **The length of outcomes** of `n` cases, `k` of them as the rule says: `k * bits(k, n) + (n - k) * bits(n - k, n)`, and `log2(n) / 2 + 1` for the counts. `gain` is that of all, less that of the covered and that of the others, less the price.
- **A case has one outcome.** One with two is left out.
- **Outcomes come from outside.** Rules tested by what was concluded with their help confirm themselves. Where the outcome is a `dated` state, `dated outcome(c, y, _, "world")` gives those that did.
- **`Clash` compares sums**: the attributes of a case are added up as `lot(1024, a)`, cases with one sum are candidates, and each candidate's attributes are looked at. So it does not cost a comparison of all pairs. An attribute is a plain value, since `lot` refuses records.
- **`Clash`** is where to look: the attributes have lost what makes the difference, and the question to a model is a concrete one: what tells these two apart? Its answer is a new attribute or a rule, and `Worth` tests it.

A rule that is worth having goes into force by a wish once rules can wish rules (DL5). Until then the program tells of it.

## 5. Laws

- **M1. `Counts` and `Places`** against sums made anew at each step; entropy within 4 units of the logarithm's.
- **M2. A length is one of a code that there is**: at each place `Σ 2^-cost ≤ 1` over all that was seen anywhere, the escape's with it.
- **M3. `Alike`, `Distance`** against sets.
- **M4. `Worth`** against the formula by floats, within the rounding of its terms; `worth` and `unshown` exclude one another.
- **M5. Nothing is learnt from noise**: random outcomes, and of the rules tested less than one in a hundred is worth having, each with a price of 3 bits; a rule that the outcomes follow is found after some tens of cases.
- **M6. `Clash`** against a comparison of all pairs, and for two pairs of attributes whose sums are equal by chance.

They are `tests/circuit/measure_test.cpp`, `[measure]`. The scripts `measure` (what is ordered where, and which order is a surprise) and `learn` (mushrooms: a rule kept, two not shown, a clash and what resolves it) run on machines of a type and on machines opened again after each line. 74 single changes of the texts' rules are all caught; two conditions that did nothing were found by them and are gone.

### Costs

`benchmarks/library_bench`, `build/release`, median user instructions for an event and the steps that it leads to, with so many rows there before.

| | 100 | 1,000 | 10,000 |
|---|---|---|---|
| `Places`: something is seen at a place eight steps deep | 2,401,686 | 1,544,091 | 1,213,943 |
| `Places`: what something costs at such a place | 478,436 | 667,552 | 680,234 |
| `Alike`: a thing with five facts comes | 135,059 | 138,112 | 146,712 |
| `Alike`: it is asked about | 358,266 | 726,041 | 4,532,379 |
| `Worth`: a case comes, eight rules are tested | 1,516,885 | 1,664,552 | 1,748,796 |
| `Clash`: a case comes | 199,037 | 208,551 | 552,932 |

- What is seen at a place changes nine rows of `all`, and two totals at each of the nine places. With few observations most of these rows are new and cost more.
- **`Alike` costs by the neighbours**, those with a fact in common: some 36,000 instructions each, and in this trial 1 of 80 things is one. A fact that many have (every order has a customer) makes neighbours of them all, and is better left out of `has`.
- `Worth` costs by the rules tested and not by the cases kept. `Clash` costs by the clashes there are: with 10,000 cases of 3,888 possible kinds there are some for each.

## 6. Steps

1. **LB4a.** `measure`.
2. **LB4b.** `code`.
3. **LB4c.** `learn`, and an example: rules proposed for cases, one kept, one not shown, one clash.

Not here: a tree of concepts by merging, and the mixture over depths (context tree weighting), which wait for ST2; the likeness for a task, which gained only for narrow questions in the trial of 2026-12-30.
