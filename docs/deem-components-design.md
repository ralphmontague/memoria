# Deem: components and the first four of the library (LB1)

**Status:** built 2026-12-30, but for what section 7 puts off. The first step of [deem-library-design.md](deem-library-design.md), its section 1 made precise. The user left the decisions here to the author; they can be changed.

## 1. What is written

```
.use time

.decl hot(m: symbol) state
.init h = time.Held<symbol>(hot)
h.span(60).
alarm(m) :- h.came(m, 60).
```

- **`.use time`** brings in the components of the library's text `time`. They are called by the text's name and their own: `time.Held`. So a program's names and the library's never meet, and a new component in the library breaks no program.
- **`(hot)`** gives the component a relation. It reads that relation in place, and nothing is copied.
- **`.init`** may come later, in another piece of text, while the machine runs.

The component states what it needs:

```
.comp Held<T>(on(x: T)) {
    ...
    +since(x, t) :- on(x), now(t), !since(x, _).
}
```

## 2. A relation as a parameter

- **The parameter is a declaration**: a name and the columns with their types. `.init` is checked against it, and what is wrong is said at the `.init`: no such relation, another number of columns, a column of another type.
- **Inside the component** the parameter's name stands for the relation given, in every place where a condition can have it: `on(x)`, `!on(x)`, `+on(x)`, `may on(x)`, in an aggregate.
- **A component does not write into what it was given.** A rule with the parameter in its head, a wish for it, `.budget`, `.output` of it are refused. Its results are in relations of its own, and the program takes them from there. So who fills a relation is seen in the program.
- What is given may be any relation: a plain one, an event, a state, a relation of another instance (`t.within`), a parameter of the component around.
- A base takes parameters too: `.comp Warm<T>(on(x: T)) : time.Held<T>(on) { ... }`.
- Types are given as before, `<symbol>`. They could be found from the relation. That is left for later: when they are wrong, the message says what they have to be.
- **No constants as parameters.** `h.span(60)` is a fact. It can be changed while the machine runs, and a rule can compute it.

## 3. Names in an instance

What belongs to an instance `h` is called `h.` and its name. Until now this held for relations and types only. Seen on 2026-12-30:

| | Before | Now |
|---|---|---|
| labels | the rule `one:` of two instances had one label, so `.over` in one spoke of both | `h.one` and `g.one`; `.over` inside speaks of the instance's own |
| `.phase` inside a component | went on after the `.init`, for the program's rules | ends with the component; before the first the rules are of the phase in which the `.init` stands |
| `.budget` inside | was not found | is for the instance's relation |
| the text of a rule in `sys_rule` and in `rule` of MCP | as written in the component, `v(m, 1) :- on(m)`: no rule of the machine | `h.one: h.v(m, 1) :- hot(m).`, which can be given back to take it out |

- A label can be named from outside: `.over h.one mine`. A rule outside can have the instance's label too, `h.one: h.v(m, 7) :- ...`.
- In a component `sys_over("one", "two")` with constants speaks of the instance's labels, as `.over` does. A label that comes in a variable is a whole one.

## 4. Definitions that a machine keeps

- **The machine keeps the text** of every `.comp` it was given at the top level, and of every text of the library it used, with their places. They are declarations, like types: in the record of what was done, in the image, in a type of machines.
- **A later piece of text** finds a component in itself first, then in the machine.
- **The same definition again** is taken. Another one by the same name is refused, and the message names the place of the first.
- **`.use time` in a machine that has `time`** uses the machine's. A server with a newer library changes nothing in a machine that lives.
- Without a `.init`, a piece of text costs what it did: kept texts are read when a component is looked for.
- **Places.** A rule of the library is at `library/time.dl:12:5`, one of a kept component at the file and line where it was written. What the reader finds wrong in an instance is told at its place inside, with the `.init` after it.
- **Notes** (a relation that nobody reads, conditions that nothing joins) are given for a component of one's own. Of the library's rules they are not given: a program need not read all that a component says. That a relation given to it is filled by nothing is told as before.

To take an instance out, its rules are taken out, by number or text. A single command for it can come with DL5, where rules go in and out by rules.

<!-- kb-anchor: docs.deem.library -->
## 5. The library

- **Texts** are in `dsl-engine/deem-lib/*.dl`. A text has components, `.use` of other texts, and comments. The build puts them into a small library of its own, `MemoriaDeemLib`; the SQL engine does not depend on it. Whoever reads a program gives the reader a library or none.
- **`deem --lib DIR`** looks in a directory first. `deem --library` lists the texts with the first line of each, `deem --library time` prints one. For a model the MCP server has the same as a tool, `library`.
- **Not in views and in modules of Reeve yet.** Their program is stored as text and read again at each start, by whatever library the server has then. They need the used text stored with them. Until then `.use` there is refused, with the reason. Components of their own work there, with relations as parameters.

### `time`

```
.comp Held<T>(on(x: T))
    span(s)          in: how many seconds to wait for; one fact or more
    since(x, t)      a state: it has been so since t without a break
    came(x, s)       an event: it has been so for s seconds, now
    held(x, s)       a state: it has been so for s seconds or longer
```

A break between two steps is a break. A `span` that comes while something is so counts from its `since`. Intervals with Allen's relations wait for `path` (DL4). Since when the machine knows a thing needs no component: `dated r(x, t, by)`.

### `tree`

```
.comp Tree<T>(up(x: T, parent: T))
    node(x)
    within(x, y)     x is y, or lies below it
    depth(x, n)      how many nodes are above it, itself counted
    common(x, y, z)  the nearest node that both lie within; on demand
    circle(x)        x lies below itself: no tree
    parents(x, y, z) x has two parents, y and z: no tree

.comp Default<T, V>(within(x: T, y: T), depth(x: T, n: number), given(y: T, v: V))
    from(x, y)       the nearest node at or above x that has a value given
    value(x, v)      the value there
```

`.init color = tree.Default<symbol, symbol>(t.within, t.depth, painted)`: one tree serves many attributes. A tree with a circle in it ends all the same, since `within` is a set and the depth is counted from it.

### `precedent`

```
.comp Precedent<C>(level(c: C, factor: symbol, n: number), favours(factor: symbol, outcome: symbol), decided(c: C, outcome: symbol), asked(c: C))
    short(c, p, f)   in the factor f, case c is less than the precedent p for p's outcome
    follows(c, p, o) short in nothing: c is decided as p was
    outcome(c, o)    key c; certain when precedents decide it and agree
    closest(c, p, n) not decided: the precedents that c falls short of in the fewest factors, n
```

A factor speaks for one outcome, and more of it speaks for it more. A factor that a case does not have is at level 0. Case `c` follows `p` when it has at least as much of all that speaks for `p`'s outcome, and at most as much of all that speaks for another.

`outcome` has a key. Two precedents that decide the case differently are rivals that nothing decides between, and both outcomes are in the gap. Where no precedent decides, every outcome that the factors know is a candidate, and they are in the gap for the same reason. So "not decided" is one thing for whoever reads it: `gap p.outcome(c, _)`.

### `cases`

```
.comp Cases<Q>(way(q: Q, n: number, f: fact), outcome(q: Q, o: fact))
    ask(q, work)     an event, wished by the program: the question, and the work for each unknown
    settled(q, o)    o comes out in every case
    turns_on(q, n)   two cases differ in the unknown n alone, and in what comes out
    done(q)          a state: the answer is whole
    case(q, p)       a state: the case p is decided; so(q, p, o): o comes out in it
    left(q, p)       a state: the case p is still open: nothing is left to split, or no work
```

`way(q, n, f)` says what the outcome may turn on: `f` is one way for the unknown `n`, mostly `fact r(..)` and `fact !r(..)` of an open state. `outcome` is what the program says of `q`, and it is open where it is in the gap.

The component supposes each way of the first unknown (`sys_suppose`). Where the outcome is certain then, the case is decided. Where it is not, the case is split by the next unknown. So two steps go by for each unknown, at the same time, and an unknown that no longer matters is not split. A case is a list of what was supposed, `[fact consent(1), [fact !harm(1), nil]]`.

- **The answer is of the moment of the question** and stays until the next one of the same `q`. A question that comes while one is at work waits for its end. `+done(q)` comes for every question, also where the answer was there before: a rule that acts reads `+k.done(q), k.settled(q, o)`.
- **Work.** `work` is for all the cases of one unknown together, in the measure of `sys_suppose`. With `k` unknowns no more than `k` times that is spent. What it did not suffice for is in `left`, and nothing is `settled` then. `turns_on` holds as soon as two cases show it.
- **For questions**: an answer is worth asking for only if the outcome turns on it.

### Costs

`benchmarks/library_bench`, `build/release`, median user instructions for a change and the steps that it leads to, with so many rows there before: things that are so, nodes of a tree with eight below each, decided cases of six factors.

| | 100 | 1,000 | 10,000 |
|---|---|---|---|
| `Held`: something begins to be so | 244,752 | 255,635 | 263,458 |
| `Held`: its time comes | 332,844 | 341,018 | 352,032 |
| `Tree`, `Default`: a leaf comes | 625,597 | 699,595 | 795,747 |
| `Default`: a value is given at a node with some 70 nodes below it | 1,587,222 | 1,646,052 | 2,028,712 |
| `Precedent`: a case is asked about | 2,970,600 | 23,372,768 | 167,252,281 |
| `Cases`: a question with one open fact | 5,491,253 | 5,527,904 | 5,615,968 |
| `Cases`: with two, and with three | 12,920,646 and 23,449,709 | 13,026,870 and 23,670,192 | 13,155,431 and 23,852,634 |

`Held`, `Tree` and `Cases` cost by what changes. A question of `Cases` takes some 2.7 million instructions for each case that it supposes, 0.3 ms, whatever else the machine keeps: the supposed steps, and its own rules. `Precedent` compares the case with every decided one, 17,000 to 30,000 instructions for each: with ten thousand precedents a question takes some 15 ms. An event of `Held` takes some 25 µs. To look at a part of them only, `decided` is given a relation with that part.

To read `.use tree` and two instances takes 1.5 million instructions, to add their ten rules 2.5 million, once. A program without components costs what it did: `exceptions_bench` gives 173,301, 392,908 and 579,197 with 1,000 orders before, between its numbers for 100 and for 10,000 of the day before.

## 6. Laws and tests

- **C1. A component is its text.** A random program put into a component and instantiated has the rows, the gaps and the actions of the program itself, under the instance's names, and as many rows and edges in the circuit. For the last the program's names are put into the order that the instance's have: the order in which a rule joins may go by names, with or without components (seen 2026-12-30, 35 edges and 37 for the same rows). Two instances side by side do not see each other.
- **C2. Definitions keep.** A program in one text, and the same in two with the definitions in the first, and with the machine opened again between them: the same.
- **C3. A parameter reads in place**: the same rows as with the relation's name written in, and no row more.
- **C4. A rule's text is the rule**: every rule of an instance can be taken out and put in again by its text in `sys_rule`.
- **Each component against a plain model**, with random events: `Held` against a table of times, `Tree` and `Default` against walks up (circles among them), `Precedent` against a comparison of every pair, `Cases` against a table of all the ways that up to four unknowns can be.
- Scripts in `tests/circuit/steps`: `components`, `components_refused`, `time`, `tree`, `precedent`, `cases`. They run on machines of a type and on machines opened again after each line, as all scripts there.
- **An entry in `kb/`**, [event-rules](../kb/event-rules.md): rules over events with the three components, when and when not, and an example that runs as a test.
- **Mutants**: 63 single changes to the reader, to what the machine keeps and to the rules of the first three components, and 40 to the rules of `cases`, each to be caught by these tests.

## 7. Steps

1. **LB1a** (built). Sections 2 to 4: parameters, names, kept definitions. C1 to C4.
2. **LB1b** (built). Section 5 with its three components, their models and costs.

Put off:

- a type argument found from the relation that is given (section 2);
- `.use` in views and in modules of Reeve, which need the text stored with the program (section 5);
- one command that takes an instance out (section 4), with DL5;
- Allen's relations: built with DL4, `time.Spans` and `time.Allen` ([deem-values-design.md](deem-values-design.md), 4).
