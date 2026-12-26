# Recursion in the circuit

**Status:** built 2026-12-25. Step K4 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D5),
on [datalog-circuit-design.md](datalog-circuit-design.md) and
[datalog-program-design.md](datalog-program-design.md).

## 1. The idea

Counting derivations does not do for a recursion: two rows may hold each other up when nothing else
does. D5 keeps the round each derivation enters at. Here that round is **a column like any other**.

- Relations that read each other are a *group*. Each member R has a second relation inside the
  circuit, **R@, R's rows with a level**, one level a row.
- A rule of the group reads the members' R@ and so has the levels among its values. Its head puts out
  a derivation of R@ whose level is one more than the highest of them, or 1 without any. A fact
  given from outside is a derivation of level 0.
- A row is there while it has a derivation **of its own level or below**. Such a derivation rests on rows
  of lower levels only, so no circle holds itself up.
- R is R@ without the level. All outside the group reads R.

So the tokens, the tables, the patterns and the nodes are those there are. New are only what picks a
row's level (section 3) and the bringing of rules in and out of a group (section 4).

## 2. Levels are not the shortest

A row gets its level when it comes, and keeps it while it has support at that level or below. A
shorter derivation that comes later changes nothing. In DBSP's nested time the row would move to the
earlier round, and all that rests on it after it: work with no change in the result.

- **A new edge in a closure** costs what it adds, and not what it shortens.
- **A deletion** touches the rows that lose all support at their level. Those with a higher
  derivation come back there. This is where levels change, and what rests on them is made again
  with the new ones. It is D5's cost of a deletion.
- **Levels depend on the history**, the rows do not, nor do the numbers of rows in the tables (C1), but for one: where a rule
  forgets a member's column, as in `d(_, q)` or in `d(x, q)` whose `x` nothing else asks for, there is a partial match,
  and a row that waits, for each level among the rows forgotten.
- A level may grow over many steps without a bound that the data gives. It is a 64-bit number, and
  levels with nothing in them cost nothing.

## 3. The turn of a group

A group has one rank: its turn comes when all it reads outside is done. In it the least level that
has something to do is taken, again and again:

At level `l`, for each row of R@ with a changed derivation at `l`, or put on the agenda for `l`:

| The row is | Then |
|---|---|
| there, its level above `l` | if a derivation went: on the agenda for its level |
| there, at level `l` | if no derivation is at `l` or below: it goes, and is on the agenda for its next derivation's level |
| there, below `l` | nothing |
| not there | with a derivation at `l` or below it comes, at `l`; else on the agenda for the next one's level |

The rows that come and go are changes of R@ and spread as any relation's do. What they lead to in
the group has a level above `l`, so nothing before `l` has to be looked at again. A step changes a
row at most twice: out at the old level, in at the new.

**Right in any order.** At the end each row that is there has support at its level, and each that is
not has no derivation. That is the least model, whatever the order of the levels was. The order
saves work, it is not what the result rests on. An aggregate below the group, asked for a new group
of rows by a rule in it, therefore may have its turn in between.

**A recursion without an end** (`n(x + 1) :- n(x)`) is stopped at `Options::rounds` levels with an error.
K5's budgets, with the tail kept, take its place.

## 4. Groups come and go with rules

- **A rule that closes a circle** without a negation or an aggregate in it: the relations that lie on
  circles through it become one group, with the groups among them. The rules of these relations are
  taken out in the form they have and put back in the new one, keeping their numbers.
- **A circle with a negation or an aggregate** among those relations is refused before anything is
  changed (P3), with that circle in the message.
- **A rule taken away** may have been the last by which one member reads another. Then the group's
  relations are looked at again, and it is parted if they are no longer one.

This costs what the relations of the group hold (D3). It happens when the relations' dependencies
change, not with each rule: a rule more between members of one group is rows of the net, as before.

**A rule's other form is made from the net**, not from its tree, which nobody keeps: from the
rule's number back along the edges to the root; then each match of a member reads R@ and has one
value more, and the values after it move by one. The way back drops those values.

**Given facts** of a relation with rules are kept apart, to move them from R to R@ and back. They are
copied when the relation gets its first rule.

## 5. What it costs beside RETE and DBSP

RETE has no recursion with deletions: a truth maintenance by support counts keeps circles alive.
Beside DBSP's nested time the tables are smaller, one level a row and one row a partial match, and
insertions do less. The price is one column more in the tables of the group's rules, and a turn a
level: a chain of 10,000 rows is 10,000 turns, as it is 10,000 rounds elsewhere.

**Costs** (`recursion_bench`, build/release, 2026-12-25: the closure of a graph, `path(x, z) :- path(x, y),
edge(y, z)`, then edges that go and come again one a step; instructions, the medians of 40):

| Graph, paths | | Today's engine | The circuit |
|---|---|---|---|
| tree of 2,000 nodes, 12,991 | from nothing | 37 M | 81 M |
| | an edge out, in | 43.0 M, 11.0 M | 0.59 M, 0.60 M |
| random, 300 nodes, 330 edges, 5,643 | from nothing | 12 M | 45 M |
| | an edge out, in | 17.9 M, 4.9 M | 2.0 M, 1.3 M |
| random, 300 nodes, 450 edges, 36,785 | from nothing | 89 M | 371 M |
| | an edge out, in | 130 M, 32 M | 14.9 M, 5.5 M |
| chain of 300 nodes, 44,850 | from nothing | 86 M | 478 M |
| | an edge out, in | 103 M, 56 M | 305 M, 316 M |

- **A step costs what it changes.** Today's engine pays for the closure's size. In the chain a step changes a
  third of it, 15,093 rows, and there the constant shows.
- **The constant is 2 to 6 times today's engine's**: about 27 rows go through nodes for one path. It is the
  chain of short node runs again (circuit's design, section 9).
- **In random graphs the 90 % is five times the median**: an edge on the circle most nodes lie on takes
  much of the closure with it.
- A step without recursion costs what it did: 38,322 and 103,465 instructions among 10,000 rules of one
  shape and of 1,000.

**The order of a body matters more here.** `inline_nqueens` takes 94 s against 5.7 (build/dev): the planner
takes a match for one known column with many equal values, before the one that would make its key
known. That is what planning by sizes (section 5 of the program's design) is for.

## 6. Laws

- **R1.** C1 to C3 and P1 to P3 hold with recursive rules among the random ones, by the engine that
  evaluates from scratch. C3's count is of partial matches with their levels.
- **R2.** Rows with derivations of many lengths, most on circles, whose support comes and goes: three
  ways to the closure of a small graph, against walks counted one by one.
- **R3.** An edge added to a closure of n rows that adds k costs as k does, whatever n and
  however many paths it shortens. Counted in rows.
- **The corpus**: its recursive programs, equal.

## 7. Steps

- **K4a.** Built. The turn of a group; rules in their two forms (`lib/levels.hpp`); groups made and parted.
- **K4b.** Built. The corpus: 137 of 144 programs are equal, one of them slow (above). Of the other
  seven four have a choice-domain, two autoinc(), one records in its facts. Costs, above.
- **K4c.** Built. `DatalogEngine::step` on the circuit; counting, continuation and recomputation removed (section 7).

## 7. The engine's steps (K4c)

`DatalogEngine` stays what it is to its callers: a run, then steps, and relations to read between them.

- **`run()` stays the batch engine's.** From nothing it is 2 to 6 times cheaper than the circuit, and a
  program that is only run needs no circuit.
- **The first step with a change makes the circuit** (`lib/datalog/steps.hpp`): the program's rules, and the input facts as they are before the
  step. It costs a run of the circuit; those after it cost what they change.
- **The circuit counts, the engine's relations follow.** They take the rows that came and went, so
  `tuples`, `lines` and the outputs read as before. The price is that the rows are kept twice.
- **The engine takes what the circuit has when it is made**, not only its later changes. An aggregate's
  witness among equals is either engine's own choice, so the two may differ there; the difference is
  among the first step's changes.
- **A step that fails is none.** The changes are checked first; the engine's relations and facts change
  only after the circuit's step has succeeded. A circuit that failed is dropped, and the next step
  makes another.
- **Values go over by type**: a symbol by its text, a record field by field, since each side numbers
  its own. A record is looked up once a step; a list of many thousands is no recursion of calls.
- **What the circuit does not take is refused by the first step**, with the place: a choice-domain, as now,
  and autoinc(), whose numbers a step cannot give back.
- `DatalogStats` loses `continued` and `recomputed`: there is one way.

Law: `batch(D + changes) == step(batch(D), changes)` for every relation, as it was (`mdatalog --dbsp-check`),
over the corpus with records among the facts: seeds 1 to 6, and with every rule folded.

**What it costs** (build/release, 2026-12-25; the steps before in brackets):

| | A step |
|---|---|
| the closures of section 5 | the circuit's cost and 1 to 11% for the engine's own rows |
| 10,000 rules of one shape | 60,815 instructions (24,143) |
| 10,000 rules of 1,000 shapes | 118,810 instructions (12,246,569) |
| `cep_bench`, 3 rules, one event a step | 20.2 us (3.3, compiled by the JIT) |
| `cep_bench`, 100 events a step | 8.9 us an event (2.5) |

A small set of rules pays 3.5 to 6 times more, as the design expected (section 7 of the reasoning design); its profile is
flat, many short node runs. What takes it away is joining neighbouring nodes, or D8's option for such
sets. The row engine lost what only the old steps used: views of a relation before and after a step,
weights, counts.
