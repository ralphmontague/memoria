# A program that changes

**Status:** built 2026-12-25. Step K3 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D3, L7),
on the circuit of [datalog-circuit-design.md](datalog-circuit-design.md).

## 1. What is there and what is missing

In the circuit a rule is rows of the net, so a rule in or out, of a known shape or a new one, is
already a change like any other: its tokens come from the tables there are, and the tables
afterwards are those of a circuit that never saw another program (C1). Missing are:

1. **The order of relations** is made anew from all relations when a rule breaks it: a cost of the
   program's size, not of the change.
2. **A refusal comes too late**: a circle is found by the step, when the rule is in already, and the
   circuit is then stuck with it.
3. **Relations are fixed** when the circuit is made.
4. **Nothing is said of a rule that is allowed but senseless**: of a misspelt relation, a rule that is
   there already, a product.
5. **A rule is given as an analysed tree**; who gives it must keep the program for the analysis.

## 2. The order

Each relation has a rank, and a rule's head a higher one than what its body reads. The ranks are
changed where a new edge needs it:

- An edge `read → head` with `rank(read) < rank(head)` changes nothing. This is nearly every rule.
- Otherwise only relations with ranks between the two are looked at: those that follow `head`, and
  those that `read` follows, in turn, an edge of these and an edge of those. The search that is done
  first has the smaller side whole, and that goes to the other's side: what `read` follows right below
  `head`, or what follows `head` right above `read`. If either search meets the other's end, it has
  found the circle.
- An edge that goes changes nothing: the order stays right. A new relation takes the next rank.
- There is room between ranks (they are below 2^43, 2^16 apart to begin with). Where it is used up,
  the ranks about are spread over the least part of the space that is not full, which costs a move
  the logarithm of their number, taken together.

Until 2026-12-26 both sides shared out the ranks that they had (Pearce and Kelly), so a chain of rules
written from its end, each of what the one before reads, moved all the chain with each rule.

The ranks depend on the program's history, and the results do not: any order that agrees with the
edges gives the same rows and tables. L7's test compares those and not the ranks.

## 3. A refusal changes nothing

A rule that closes a circle is refused by the call that gives it, before any step. The circuit
applies the rule and, if the order cannot be kept, takes it back by the reverse change; edges that
came and went in one step cancel before they are read. The error is the circle, each edge with a
rule that makes it and its place:

```
rules.dl:7:1: the rule closes a circle through a negation:
  free reads busy, negated (rules.dl:7:1)
  busy reads free (rules.dl:3:1)
```

Only a circle with a negation or an aggregate in it is refused; any other makes a recursion (K4).

## 4. The program

`Program` is the circuit with its names: declarations, rules and their texts. It knows nothing of the
DBMS and nothing of a syntax: it takes `ee`'s trees, as a reader gives them.

```cpp
class Program {
    Expected<void> declare(const ee::Program&);         // its relations and types
    Expected<std::vector<Note>> add(ee::Rule, file);
    Expected<void> remove(ee::Rule, file);
    Expected<std::vector<Note>> check(ee::Rule, file);  // what `add` would say
    std::vector<Note> notes() const;                    // those that hold now
    Expected<void> step();
    Circuit& circuit();                                 // facts, rows, changes
};
```

An error refuses the rule. A **note** does not: it is what a model should know of the rule it has
just written.

| Note | When | What it says |
|---|---|---|
| nothing fills it | a relation read has no rule, no fact and is no input | the names nearest to it |
| there already | the rule's edges are all there | the place of the first one |
| a product | a match that shares no variable with those before it, and no condition after joins them | the two literals |
| nothing reads it | the head's relation is read by no rule and is no output | the relation |

Types and variables bound by nothing are errors already, of the analysis. So is a relation that is not
declared, and it too names the nearest: `relation 'takse' is not declared; did you mean 'takes'?`

The names nearest are looked for among all, which each note of the first kind would pay for: in a program of
more than 10,000 relations such a note names none. A refused rule always does.

`check` adds the rule and takes it away, which leaves nothing: edges that come and go before a step
are none.

**Notes are asked again.** "Nothing fills it" may cease to be so with the next rule. `notes()` gives those
that hold now, from the relations that lack one side and the rules that are products, not by a pass
over all rules.

**A rule is the same rule** if its edges are the same: the names of its variables do not matter, nor the
order of literals where the planner's order is the same. `remove` takes any text of it.

## 5. The order of a body

The plan stays that of the rule's shape alone (section 6 of the circuit's design). D2 speaks of
planning by sizes. That is put off, with a reason: a plan that depends on the moment must be
remembered for each rule to take the rule away, and rules planned at different moments share
less. When it comes, it is a choice for a *shape*, kept with it.

## 6. Laws

- **P1 (L7).** After any additions and removals of rules, relations and facts, with refused ones among
  them, the rows and tables are those of the final program run from scratch.
- **P2.** After each change the ranks agree with every edge; a circle is refused exactly when a plain
  search finds one.
- **P3.** A refused change leaves every table's size, and the next step's changes, as they were.
- **P4 (L4).** A rule in or out of a program of 10,000 relations looks at no more edges than twice those
  of the smaller side that lies between the ranks of its edge. Counted.

## 7. Steps

- **K3a.** Built. The order (`lib/ranks.hpp`), and refusals that change nothing. P2, P3, P4.
- **K3b.** Built. Relations that come while it runs: the circuit's own relations, for absences and
  aggregates, have ids of another kind, so those of the program stay dense. P1 with them.
- **K3c.** Built. `Program`, its notes, circles in the user's terms, each with its message tested. The
  corpus runs through it, with the relations declared in a random order.

**Costs** (`rules_bench N circuit SHAPES`, build/release): a step 38,200 instructions among 10,000 rules
of one shape and 102,987 of 1,000 shapes, a rule in or out 50,468 and 58,924: as before K3, to
1 %.

Found on the way: a relation that had two turns in a step reported the changes of the last one only.

**A text is read with what was declared before it** (series 14, R1): `sql::parse_datalog(text, file, &machine.declared())`. A type of the program can be named in a later text, a
constructor used, and a record is of the type that its place has; what the text returns has only its own declarations. A type may be declared again if it is the same one. The analysis
looks at records too, whoever read the rule: how many fields, which branch, a number where a record is wanted, a variable that is a record of one type here and of another, or a number, there.
Before, such a rule was taken and never matched, for a record is a number to the engines.
