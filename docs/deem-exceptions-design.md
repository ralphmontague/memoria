# Deem: exceptions, `key` and `over` (DL2)

**Status:** built 2026-12-30 (DL2a, DL2b). The second step of [deem-language-design.md](deem-language-design.md), its section 4 made precise. It stands on the two sides of [deem-sides-design.md](deem-sides-design.md). The user left the decisions here to the author; they can be changed.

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
- **It has to be known before it is asked.** A rule for `sys_over` is of the phase in which the relations with keys are derived, or of an earlier one. Its facts, and `.over`, are of no phase: a program can state some precedence at its top and learn the rest later.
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
sys_over(a, b)   :- by_sys_over(a, b).          what facts say
over(a, b)       :- sys_over(a, b).
over(a, c)       :- over(a, b), sys_over(b, c).
above(a, b)      :- over(a, b), !over(b, a).

held(m, o, d)    :- by(m, o, d), by^(n, o, e), d != e, !above(m, n).
ship(o, d)       :- by(m, o, d), !held(m, o, d).

beaten(m, o, d)  :- by^(m, o, d), by(n, o, e), d != e, above(n, m).
ship^(o, d)      :- by^(m, o, d), !beaten(m, o, d).
```

With several columns outside the key there is a rule for each: rivals differ in some of them. The first four are there once for the whole machine.

- **A relation with a key always has two sides.** Any two rules for it can conflict, so what reads it has two sides as well. An author stops that where it is decided, by a wish for a state.
- **A cut** of a recursion below leaves `ship` unfinished, and rules that act wait, by DL1a. That holds for a recursion under `sys_over` as well.
- **In a recursion**: a rule for `ship` that reads `ship`, by whatever way, makes a circle through a negation and is refused. The message names the key as the reason. It waits for `circular` (DL6).

## 5. What is refused

- `key` for a state, an event, a timer or an action. Derive a relation with a key, and act by it.
- `key` together with `demand`, `input` or `open`; a key that has all of the columns or none; a column that is not there.
- A label on a rule whose head has no key. It would decide nothing, and mostly `key` was forgotten.
- A fact for a relation with a key. A rule can carry it over from an input.
- A rule for `sys_over` in a later phase than a relation with a key, or one for such a relation in an earlier phase than `sys_over`.

## 6. What it says

`why` tells the rule with its label, what its body met, and then each row that excludes the asked one, with how the two labels stand:

```
why ship(4, "week")
  may ship(4, "week")  by 'abroad', ship.dl:21:9
    paid(4)  given
    abroad(4)  given
    IN THE WAY  ship(4, "tomorrow")  by ship.dl:20:9: neither of 'abroad' and 'heavy' is over the other
    wins over ship(4, "today")  by ship.dl:19:9: 'abroad' is over 'std'
```

`why not` begins with the rows that rules give and that do not win, each with what is in its way. If none of them is certain, the rules follow that nearly give one, as for any relation:

```
why not ship(2, "today")
  no ship(2, "today")
    ship(2, "today")  by 'std', ship.dl:19:9, does not win:
      IN THE WAY  ship(2, "tomorrow")  by ship.dl:20:9: 'heavy' is over 'std'
```

- Of more than eight rivals the first eight are told, those in the way before the others.
- The same is told of every such row further down, as below an action that rests on it.
- In `Explanation` these are the kinds `candidate` and `rival`; `what` has the label, and of a rival how the labels stand.
- `? ship` shows the rows in the gap, as for any relation with two sides. A rule finds a conflict by `gap ship(o, _)`, and starts whatever resolves it.
- `sys_rule` has a column more, the last one, with the label of each rule. A machine that was kept before opens as it did, unless a rule of it reads `sys_rule`: that rule has a column too few, and the machine is not opened.
- `by ship` is told of nowhere: `sys_changed`, `differs` and the tools speak of `ship`.

## 7. Laws and tests

- **B6.** Random programs with keys, several value columns, labels and an order that changes, with circles in it too: the rows and the gap are those that an evaluation by section 3, over sets and outside the engine, gives from the candidates. The candidates come from the same rules without a key.
- **B1**, with an open state among the conditions: for every way it can turn out, `must` holds, and what comes lies within `may`.
- **B4**: with a budget, what acts is among what acts without it.
- **B10**: rules, labels and precedence in another order, a machine opened again, one that went back: the same.
- **B2**: a program without a key has not one row or edge more.
- **What is said**: on the programs of B6, `why` of each row in `r` and in its gap names the rivals that there are, none in the way of a certain row, and `why not` finds something in the way of each certain candidate that did not win.
- Half of the programs have phases, with the rules for `r` in the second.
- The random programs of the machine's other laws (kept and opened again, of a type, gone back, supposed and dropped) have relations with keys, labels and changing precedence in a sixth of the cases.
- Scripts in `tests/circuit/steps`: `exceptions` (the orders of section 1, precedence that changes and goes round, labels), `exceptions_learned` (precedence by facts and by rules), `exceptions_sides` (keys among open states), `exceptions_refused`.

**Costs**, `benchmarks/exceptions_bench`, `build/release`, median user instructions for an order with three rules, two of them exceptions; 100 orders there before, and 10,000:

| | 100 | 10,000 |
|---|---|---|
| each rule excludes the others by its own conditions | 171,715 | 177,888 |
| a key and labels | 386,801 | 411,760 |
| the same, and one condition an open state | 573,307 | 606,591 |

So a key costs 215,000 to 234,000 instructions a step here, 2.3 times the step written by hand. The estimate in section 13 of the language's design had +11 % and +21 %: it counted the reading of the script too, in a build with assertions. The relations beside `ship` are what costs. Where all candidates are certain, `held` and `beaten` join the same rows twice, and that is the first thing to try.

A program without a key: +0.1 % for an event, up to +1.6 % with a budget, +4 to 5 % to add a rule, +37 % if there is a budget and the rule reads a derived relation (`machine_bench`, DL1 and DL2 together against `dev`).

## 8. Steps

1. **DL2a.** Built: the grammar, `by`, the machine's rules, `sys_over`, what is refused; B6, B1, B10.
2. **DL2b.** Built: `why` and `why not`, labels in `sys_rule`, costs.

**Left for later:** a label that is computed, as the depth in a tree of defaults ([deem-library-design.md](deem-library-design.md), `tree`): `by` has a column for it already, and the syntax is open. Keys for actions. What a conflict costs to resolve is the library's.
