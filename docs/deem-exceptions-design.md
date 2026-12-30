# Deem: exceptions, `key` and `over` (DL2)

**Status:** draft 2026-12-30, nothing built. The second step of [deem-language-design.md](deem-language-design.md), its section 4 made precise. It stands on the two sides of [deem-sides-design.md](deem-sides-design.md). The user left the decisions here to the author; they can be changed.

## 1. What is written

```
.decl ship(o: number, d: symbol) key o

std:    ship(o, "today")    :- paid(o).
heavy:  ship(o, "tomorrow") :- paid(o), heavy(o).
abroad: ship(o, "week")     :- paid(o), abroad(o).

.over heavy std
.over abroad std
```

- **`key o`**: two rows with the same `o` that differ elsewhere are **rivals**. At least one column is in the key and at least one is not.
- **A label** stands before a rule's head. Rules with one label count as one. A rule without a label has the empty one, which is over nothing and under nothing.
- **`.over a b`** is the fact `sys_over("a", "b").` The relation is there once a relation with a key is declared.

| Order | `ship` |
|---|---|
| paid | today |
| paid, heavy | tomorrow |
| paid, abroad | week |
| paid, heavy, abroad | nothing is certain; tomorrow and week are in the gap |
| paid, not known whether heavy | nothing is certain; today and tomorrow are in the gap |

## 2. Precedence is data

`sys_over(above, below)` takes facts from outside and rules of the program, so precedence can be learned, bought, or derived.

- **It is an order.** If `a` is over `b` and `b` over `c`, then `a` is over `c`. Without that the first would lose to a rule that the second beats, and which row stays would depend on a rival that is out of the game.
- **Labels in a circle are not over each other.** They conflict, as labels that nobody has compared. A circle is not refused: two sources that disagree about precedence are a conflict too, and it shows in the gap.
- **It has to be certain.** A rule for `sys_over` cannot rest on an open state or on a relation with a key. Refused, with the reason.
- The narrower rule does not win by itself. What "narrower" means is disputed, and a wrong guess would be silent.

## 3. The meaning

A **candidate** is a row with the label of a rule that gives it. It has two sides, as anything derived has. Let `t` be a row and `u` a rival of it.

- **`must`** has `t` if it is a certain candidate by a label that is over the label of every possible candidate `u`.
- **`may`** has `t` if it is a possible candidate by a label, and no certain candidate `u` has a label over that.

The same row by two labels is no conflict, and the stronger one speaks for it.

**What follows:**
- `must` has at most one row for a key.
- `must` lies within `may`: whoever is over all possible rivals is beaten by no certain one, for of two labels at most one is over the other.
- Without rivals both sides are the candidates.

## 4. The rules it stands for

Beside `ship` the machine declares `by ship(rule: symbol, o: number, d: symbol)`, a derived relation. No program can name it. A rule `heavy: ship(o, "tomorrow") :- ..` is kept as `by ship("heavy", o, "tomorrow") :- ..`. So all that DL1 does for a derived relation it does for this one: its second side, its cuts, its place in a phase. The machine's own rules do the rest, with `r^` for the side of `may`:

```
over(a, b)       :- sys_over(a, b).
over(a, c)       :- over(a, b), sys_over(b, c).
above(a, b)      :- over(a, b), !over(b, a).

held(m, o, d)    :- by(m, o, d), by^(n, o, e), d != e, !above(m, n).
ship(o, d)       :- by(m, o, d), !held(m, o, d).

beaten(m, o, d)  :- by^(m, o, d), by(n, o, e), d != e, above(n, m).
ship^(o, d)      :- by^(m, o, d), !beaten(m, o, d).
```

With several columns outside the key there is a rule for each: rivals differ in some of them. The first three are there once for the whole machine.

- **A relation with a key always has two sides.** Any two rules for it can conflict, so what reads it has two sides as well. An author stops that where it is decided, by a wish for a state.
- **A cut** of a recursion below leaves `ship` unfinished, and rules that act wait, by DL1a. That holds for a recursion under `sys_over` as well.
- **In a recursion**: a rule for `ship` that reads `ship`, by whatever way, makes a circle through a negation and is refused. The message names the key as the reason. It waits for `circular` (DL6).

## 5. What is refused

- `key` for a state, an event, a timer or an action. Derive a relation with a key, and act by it.
- `key` together with `demand`, `input` or `open`; a key that has all of the columns or none; a column that is not there.
- A label on a rule whose head has no key. It would decide nothing, and mostly `key` was forgotten.
- A fact for a relation with a key. A rule can carry it over from an input.

## 6. What it says

- `why ship(1, "tomorrow")` tells the rule with its label, and then each rival with what decides: `"heavy" is over "std"`.
- `why not ship(1, "today")`, of a candidate that lost: the rule that gives it, and each rival in its way: beaten by it, or neither over the other, or possible only.
- `? ship` shows the rows in the gap, as for any relation with two sides. A rule finds a conflict by `gap ship(o, _)`, and starts whatever resolves it.
- `sys_rule` has the label of each rule.

## 7. Laws and tests

- **B6.** Random programs with keys, several value columns, labels and an order that changes, with circles in it too: the rows and the gap are those that an evaluation by section 3, over sets and outside the engine, gives from the candidates. The candidates come from the same rules without a key.
- **B1**, with an open state among the conditions: for every way it can turn out, `must` holds, and what comes lies within `may`.
- **B4**: with a budget, what acts is among what acts without it.
- **B10**: rules, labels and precedence in another order, a machine opened again, one that went back: the same.
- **B2**: a program without a key has not one row or edge more.
- The five orders of section 1 as a script, `tests/circuit/steps/exceptions`, and what is refused.

**Costs** are measured by `benchmarks/machine_bench` against the same decisions with the conditions excluded by hand, as in section 13 of the language's design. The number there is +34 % for a step.

## 8. Steps

1. **DL2a.** The grammar, `by`, the machine's rules, `sys_over`, what is refused; B6, B1, B10.
2. **DL2b.** `why` and `why not`, labels in `sys_rule`, costs.

**Left for later:** a label that is computed, as the depth in a tree of defaults ([deem-library-design.md](deem-library-design.md), `tree`): `by` has a column for it already, and the syntax is open. Keys for actions. What a conflict costs to resolve is the library's.
