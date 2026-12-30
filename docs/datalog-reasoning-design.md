# Datalog for reasoning and events: a scalable incremental engine

Status: draft 2026-12-25, for the user's review; nothing built. Written after a discussion of the
concept with the user the same day; what they decided is marked **(user)**. It is the first
part of stage M6 of [sql-architecture-design.md](sql-architecture-design.md). SQL's
incremental views, with queues and channels, are the second
([sql-incremental-design.md](sql-incremental-design.md)).

## 1. What it is for

An event-oriented programming language inside a DBMS, in which models build their event-oriented
"body" (embodiment) **(user)**. Events come in, rules hold what follows from them and from what
is known, and actions go out. A model also unloads its reasoning into it **(user)**: it writes
facts and rules, asks questions, reads how a conclusion came about, corrects a rule and goes on.
The body works between the model's turns, without it.

The consequences:

- **There are very many rules**: hundreds of thousands, millions and more **(user)**.
- **Rules change all the time**, as facts do. A program is not a file that is compiled once.
- **Rules are often wrong.** They recurse without end, negate in a circle, contradict each
  other, misspell a relation. The engine has to say so in a form a model can act on.
- **The reader is a model.** The volume of what can be looked at is no limit **(user)**; it
  must be reachable by queries, in the language the reader writes already.

## 2. What exists

`DatalogEngine` (`lib/datalog`, `ee`): Soufflé's dialect, checked against Soufflé; `run()`, then
`step(changes)`, changes in and out as Z-sets; `ctest -L datalog-dbsp` compares each step with
a run from scratch over 144 tests. A step chooses for each stratum:

| Stratum | Way | A step's work |
|---|---|---|
| no recursion, no changed aggregate | derivations counted | the changed literals' joins, made again from the relations |
| recursive, insertions only | semi-naive rounds go on | the new derivations |
| the rest: a deletion into a recursion, any change under an aggregate | the stratum evaluated again | the whole stratum |

It is fast on what it was built for (`cep_bench`: 3.07 µs an event with the JIT, Drools 3.53,
one small rule set, 2026-12-05). It does not scale, by construction:

- **The program is fixed** when the engine is made. `analyse` takes a whole program.
- **A step walks the program**: every relation (its flags, its changes) and every stratum,
  changed or not; in a changed stratum, every rule and literal.
- **A rule is a plan**, lowered on its own and compiled on its own. A thousand rules that differ
  in a constant are a thousand plans, each run for each event.
- **No partial match is kept.** A changed literal is joined with the rest of the body again
  each time. That is TREAT's algorithm, not RETE's.
- **Everything is in memory**, a `Value` at a time.

**Measured** (K0, 2026-12-25; `benchmarks/rules_bench`, build/release, instructions of the thread in
user space). A rule is `out(x, "r1") :- f3(x, "c7"), f9(x, "c2")`; an event completes one match and
meets about 10 rules, whatever their number. "Table" is the same rules written as rows of a
parameter relation and one rule a shape, on the same engine.

One shape, the JIT off, a step's median:

| Rules | As rules | As a table |
|---|---|---|
| 1,000 | 2,982,666 | 22,791 (JIT on) |
| 10,000 | 29,910,441 | 23,894 (JIT on) |
| 100,000 | 301,010,472 | 23,525 (JIT on) |
| 1,000,000 | not run | 24,471 (JIT on: 23,948) |

10,000 rules of more shapes, the JIT on:

| Shapes | As rules | As a table |
|---|---|---|
| 1 | 26,424,899 | 23,894 |
| 10 | 11,165,599 | 43,685 |
| 100 | 12,488,074 | 262,034 |
| 1,000 | 12,272,526 | 2,269,007 |
| 10,000 | 13,595,832 | |

- **A step pays about 3,000 instructions for each rule there is.** As a table it pays 5 % more for a
  thousand times the rules: D2 alone gives L4 for one shape, before any new engine.
- **It then pays about 2,300 for each shape there is.** So D2's index over shapes is needed as
  much as shapes are: without it the varied sets are as slow as now.
- **Compiling a rule costs about 8 million instructions** in LLVM: 1,000 rules load in 1,452 ms with
  the JIT and in 15 ms without, 100,000 in 143 s and in 1 s. Code belongs to a shape, and only to
  one used much.
- **The text of a rule costs 70,000 instructions and 5 KB** to parse and keep: a million takes 13 s
  and 5.2 GB. A rule has to become a row as it is read, without its tree being kept.

Pieces to build on: L4 with a rule's body as one block (M5); the column batches of
`ee/batch.hpp`, a prototype measured in [sql-engine-design.md](sql-engine-design.md), 5.4;
`datascope`, whose relations over a store's insides a model already queries over MCP.

## 3. Requirements

- **R1. A step's work depends on what changed**, not on how many rules, facts and
  conclusions there are **(user)**.
- **R2. In theory not weaker than RETE** **(user)**. The scheme does no more matching work than
  RETE's, by the argument in D1. Being faster in practice than a RETE engine is not required
  from the first day, and none is built or run beside this one to compare. A weakening that is
  faster in a special case is an option its author writes, as UNION ALL is in WITH RECURSIVE. The
  planner never takes one by itself.
- **R3. A rule is added and removed as a fact is.**
- **R4. The whole of a computation can be seen** **(user)**: the state, each step, why a
  conclusion holds, why another does not.
- **R5. One machine, with accelerators** **(user)**: several GPUs, and also FPGAs and ASICs. The
  internal dataflow is made from the start so that single nodes can be moved to one. Nodes that
  do not suit an accelerator are never ported. Everything works without any.
- **R6. No dependence on branches** **(user)**. Not every store has them, and where one does
  they may not be available. No feature and no answer needs them. A store is asked for an
  atomic write and an ordered map; a computation that need not outlive its process needs no
  store at all.

- **R7. The engine applies to itself, at a low cost** **(user)**. Rules can react to the state of
  the computation they are part of (D13). This is one of the key requirements. At first it is
  enough to begin: the engine has the foundations and gives a part of it. What to add and what to
  make faster is decided later, by what practice shows **(user)**.

## 4. Design

### D1. RETE's network is a DBSP circuit

The two were made for different ends and meet:

| RETE | The circuit |
|---|---|
| alpha memory | a relation arranged by a key |
| beta memory: partial matches | a join's result, arranged by the next join's key |
| a node shared by rules | a node shared by rules |
| a token added or removed | a row of weight +1 or −1 |

A rule's body is a chain of joins. **Each prefix of the chain keeps its matches**, a *memory*. A
change of the k-th literal's relation is joined with the memory of the k − 1 literals before it
and goes on down the chain; the literals before it are not matched again. When a step changes
several literals of one rule, or one relation the rule reads twice, the bilinear rule counts
each new match once: `ΔA ⋈ B + A' ⋈ ΔB`, with A' the state after the change.

Beyond RETE the same circuit has recursion with correct deletions (D5), aggregates (D6) and
steps of many changes, where an insertion and its deletion cancel before any join.

- **Negation**: a count of the matches a key; a change passes where the count leaves or
  reaches 0. RETE's negated group of conditions is a relation defined by a rule, then negated.
- **A relation is a set**: a derived row keeps the number of its derivations, and appears and
  disappears as that leaves and reaches 0.

**Why it is not weaker than RETE.** Take a set of rules and one join order for each.
- *What is kept.* A node's memory holds the matches of a prefix, a row for each: the same as the
  beta memory of RETE's node there. Prefixes equal in conditions and constants are one memory,
  as RETE's shared nodes are (D2).
- *What a change does.* It meets the memory before it, through an index on the join's key, and
  its results go on down the chain. These are RETE's activations, one for one. A step of
  several changes sums them, and those that cancel are not passed on: never more, sometimes
  fewer.
- *Which rules wake.* Those the event's constants name, by an index, as RETE's hashed alpha
  network finds them; and a node with an empty side is left out (Rete/UL).
- *Where it differs.* A lookup in a memory asks each of its batches, and there are as many as the
  logarithm of its size, where a hash table is asked once. This is the price of batches (D4).

So the partial matches are as many and the lookups are the same to a logarithm.

### D2. Rules are data: shapes and parameters

```prolog
risk(x, "bleeding") :- takes(x, "aspirin"), takes(x, "warfarin").
risk(x, "sedation") :- takes(x, "codeine"), takes(x, "diazepam").
```

Two rules, one **shape**: `risk(x, $3) :- takes(x, $1), takes(x, $2)`. A shape is a rule with its
constants replaced by parameters, its variables numbered and its literals in a fixed order, so
equal shapes are equal trees (`writ_equal`, `writ_hash`). A rule is a row of its shape's
*parameter table*: its constants and its number. The shape's body has the parameter table as
one more literal.

- **An event finds its rules by an index.** `takes(ann, "aspirin")` looks up `"aspirin"` in the
  parameters and meets the rules that name it, whatever the number of others.
- **A rule added or removed is a row of weight +1 or −1**, and the circuit derives what follows
  from it as from any change (R3).
- **A plan, and compiled code, belong to a shape.**

**Sharing.** A memory holds the parameters its prefix reads, not the rule's number. So two rules
with the same first conditions *and constants* share the matches, as in RETE, and a condition's
rows are stored once. Shapes with a common beginning share its nodes: the shapes form a tree by
prefix. The rule's number comes back at the last join, with the constants of the head.

**Many shapes.** Rules may be more varied than hoped. An event must then not visit each shape
that reads its relation:
- One index for a relation and a set of constant columns covers all shapes: (constants) →
  nodes. An event makes one lookup for each such set of columns, and there are few.
- A node whose literal has no constant is visited only while the memory before it has rows.
  This is Rete/UL's unlinking, found necessary when Soar's agents had learned more than a
  hundred thousand rules.

A shape with one rule is an ordinary rule and costs what one costs.

**Join order.** Chosen for a shape when it is made, by the sizes and the constants of the
moment. A shape can be planned again: the new nodes are filled beside the old, then take their
place.

### D3. A program that changes

- **A rule of a known shape** is a row (D2).
- **A new shape** adds nodes. They are filled from the memories and relations there are; the
  cost is that of the shape's first evaluation.
- **Strata are kept as the program changes.** The relations' dependencies are a graph with an
  order. A new edge searches only the part of the order between its two ends.
  - A cycle without a negation or an aggregate makes its relations one recursion, whose nodes
    are made again. This is the one change of a program that costs what its relations hold.
  - A cycle through a negation is refused. The error is the cycle itself: the relations, the
    rules of its edges, their places.
- **Checked before a rule goes in**, without a run: a relation nothing fills (the nearest names
  offered), a duplicate, a condition that shares no variable with the others (a product), types,
  variables bound by nothing.

### D4. State: sorted column batches

A memory or a relation is an **arrangement**: rows of fixed width, sorted by the key, in
immutable batches with a weight a row. A step appends a small batch; batches merge by sizes,
and rows whose weights sum to 0 go then (an LSM tree; Differential Dataflow's spine).

- **Fixed width.** A symbol is a number in the engine's symbol table; numbers and floats are
  themselves. A comparison by `<` of symbols goes to their text, an equality does not.
  - The prototype did otherwise: a table of values in each batch and a hash in each cell, so
    that no table of the whole program grows without bound (sql-engine-design.md, 5.4). Here a
    symbol is compared across batches in every join, and on accelerators, where an equality that
    may need the text does not work. So the table is the engine's, and its growth is dealt with:
    a merge of batches is where symbols still in use are seen, and the rest are freed.
- **Why this format.** It is what a vectorised loop, an accelerator and a disk page all want, and
  immutable batches can be read while a step runs, sent to a device once, and kept there by
  their number.
- **What it costs** (the prototype, sql-engine-design.md, 5.4). A batch costs about 2.4 times a
  hash store to build: it is sorted. A probe through an index over a batch costs 3.6 times
  less than the hash store's, in rows and in columns alike; a column scans at 1 instruction a
  row against 5. A step of one event must not pay for a sorted batch: young rows stay in a
  small unsorted table until there are enough to seal.
- **In a store**, a sealed batch is a value in an ordered map, under its arrangement and number,
  with a list of the batches that are live. A step's new batches and the list are written in
  one transaction. A restart reads the list. Nothing else is asked of the store (R6).

### D5. Recursion: nested time

A recursive stratum runs in rounds, and a row's derivations are kept by the round they enter
at. A row is present in round r while its derivations up to r sum above 0. A conclusion of
round 5 rests on rounds before it, so a cycle cannot hold itself up: when its outer support goes,
its rounds empty one after another. No stratum is evaluated again because of a deletion.
Logos's Deem runs this scheme (its ADR 0033, I4).

A deletion that breaks most of a closure costs about as much as the closure. Evaluating the
stratum again gives the same answer, and the engine may do it where that is estimated to be
less work; the step's record says so.

### D6. Aggregates

A group's accumulators are state, and a change touches its groups alone. Count and integer sum
add and take away; min and max keep the group's values in order, so the next best is there when
the best goes. A sum of floats is made in an order of the values themselves, not of the rows:
the same bits from a step, a run from scratch, a processor and an accelerator.

### D7. Questions

Not every conclusion is worth keeping: a million rules may imply more than anyone asks.

- **Kept up to date**: what has a subscriber or is an output, and what those read.
- **On demand**: the rest. `risk("ann", ?)` is rewritten so that only what bears on `"ann"` is
  derived (magic sets). The rewrite adds relations of what is asked, so a question is a row
  too: rules by the same shapes serve all questions of one form, and a question asked often
  can stay.

### D8. Weakenings, by name only

| Option | What it gives up | What stays |
|---|---|---|
| no memories for a rule | R2 for it: matches are made again (TREAT) | the answer |
| no removal of duplicates for a relation | a set: a row may come more than once | which rows there are |

The first trades memory for work, the second changes the meaning, so they are two options with
two names. A trace and an explanation say when a rule has one.

### D9. Everything can be looked at

The state is relations already, so looking at it is reading them. `sys` relations, queried by
Datalog, by SQL and over MCP, as `datascope`'s are:

| Relations | What they hold |
|---|---|
| program | rules, their texts and authors, shapes, nodes, strata, dependencies |
| state | each memory's partial matches; rows, their derivations' counts and rounds; sizes |
| steps | a step's changes, rounds, firings (rule, match, weight), work done by each node |
| findings | D3's checks, contradictions, limits reached, errors with their places |

**Only what is finished is visible**: earlier steps, and the finished phases of this one (D13).

**Why.** A tree of rules and facts for a row: the matches are found from the row back through
the memories. In a recursion a row is explained by rows of earlier rounds, so the tree ends. Each
explanation can be checked by a small program that knows only the rules and the facts (law L6).

**Why not.** The rules whose head could give the row, and for each how far its body matched and
which condition failed. The memories hold this; without them (D8) it is computed on request.

**Limits are diagnoses.** A bound on rounds, rows and time per step. A step past one is undone,
and the error names the rules that kept firing, the values that grew and the last rounds'
examples. A budget instead cuts the recursion and lets rules react (D13).
A contradiction, a rule whose head is `false`, is a finding with both sides'
explanations, not a failure.

**Traces are replayed, not recorded.** Every firing of a large step written down would cost more
than the step. What is kept is the input: each step's changes, of facts and rules. A finished
step is run again with everything recorded (D10). Recording as it runs can be turned on for a
rule or a relation. Stopping points (a row derived, a round reached) work on a replay.

### D10. Overlays: "what if" without branches

An overlay is a session's private layer of changes over the shared state: added rows of
positive weight, removed ones of negative. Every arrangement is read as the base's batches with
the overlay's after them, and the same circuit runs. It costs what its assumption implies, not
what the base holds, and is dropped by forgetting it.

- **What if**: the assumption goes in as a step of the overlay. The overlay's rows are the
  difference from the base, which is what the question asks for.
- **The base moves on**: its later steps run through the overlay too, one more small step for
  each. A frozen overlay takes them back instead, and costs more the longer it lives.
- **A replay** of step n: the steps after n are undone in an overlay, then n is run with its
  trace. The state is a function of the inputs, so undoing them restores it (law L2). A step long
  past is far: a kept copy of the state, where one is asked for, shortens the way.
- **Two hypotheses compared**: two overlays over one base.

Where a store has snapshots or branches the engine may start from one. It is an acceleration,
and the answers are the same (law L8).

### D11. Execution: a dataflow whose nodes can be moved

The circuit runs as a graph of nodes joined by edges, and **an edge carries Writ** **(user)**.
A Writ image is one contiguous run of bytes whose references are relative to their own places
(Logos's ADR 0062, U6), so it means the same at any address: in another process, in a GPU's
memory, behind an FPGA's bus. That is what Writ was taken for. A node that sees only its
edges does not know where it runs, and neither do its neighbours.

**The contract of a node.** It holds for every node from the first one, on the processor too:

1. **Everything comes in and goes out by ports.** What crosses is a sealed batch, or the number
   of a batch the other side has. No pointer, callback, lock or shared table crosses.
2. **A node is described by data**: its operator, keys, filters and computed columns are a
   Writ document. An executor interprets it, compiles it (a GPU's kernel) or is configured by
   it (an FPGA's, an ASIC's fixed function).
3. **State belongs to one node.** Its memory is batches by number. The home of the state is main
   memory and the store; a device holds copies and can lose them at any time.
4. **Output is chunks of a given capacity.** A join's result has no size known before, and an FPGA
   cannot allocate. A node fills the buffers it was given, says there is more, and goes on when it
   gets others. This is the edge's backpressure too.
5. **Time does not show.** A step is an epoch; each port says when its epoch is complete. Nodes may
   finish in any order, and the result does not depend on it.
6. **Fixed-width columns only.** Text stays with the engine: a node that needs it (an order of
   symbols, `match`) runs on the processor. Arithmetic is that of integers and IEEE's basic
   operations, whose results are the same everywhere.

**The batch on an edge** is a profile of a Writ image: one segment, and a header with each
column's offset, width and count. A device streams the columns from these, without walking the
document. Buses move 64 bytes and more at a time, and an image is aligned to 8: whether columns
need a larger alignment is measured in K1, and if so it is asked of Logos.

**Executors.** Each says which operators it has, for which widths and sizes.
- **The processor has all of them** and is the reference.
- **A GPU** suits sorting, merging and joining large batches.
- **An FPGA or an ASIC** suits what streams at a constant rate: filters, the lookup of an event's
  constants (D2), merges, sums of weights.

**Placement** is the planner's, a node at a time, by the size of the input, what is on the device
already and what the transfer costs. Two rules keep it from costing where it does not help:
- **Neighbours in one place are joined without a message**: on the processor a batch is handed on
  as it is, without a copy, and a chain of small nodes runs as one loop. A step of one event
  never leaves the processor.
- **A cycle goes as a whole** where it can. A recursion's rounds between two devices pay for a
  transfer each round, so its stratum is placed on one device or on one kind.

A device that fails or is busy loses nothing: a node's inputs are immutable, so the processor
runs it again.

**Partitions by key** are part of the graph: an exchange node routes rows by a hash of the next
key, and the instances of a node are placed each on its own, on a core or a device. A key with
very many rows needs splitting on its own. Several devices will gain less than their number,
most of all in a recursion.

**No trace on a device**: a step is replayed on the processor, and gives the same rows (law L5).

**Hest.** Logos's ADR 0034 (proposed) has the same graph as a language construct: vertices,
`Delay`, `Integrate`, `Exchange`, sources and sinks, one value an epoch on a port, relocatable
payloads wherever memory is not shared, hardware as a backend. This graph uses its words and
its rules, so that a circuit can become a Hest graph later. It does not wait for it.

**What this changes.** The step is not run by the row engine, as the first draft had it. The
nodes over column batches are the beginning of the columnar engine, which M6 has as its second
engine; SQL's incremental views will run on them.

**Where it stands among the layers.** A shape is an L4 document. The incremental rewrite takes
it to an L4 document that names its memories; the batch engine plans that into the graph, as
`exec/l4_row` does into the row engine's plan. The graph is a Writ document too.

### D12. Events, actions, time

What makes a language of it, and not only a view that follows its tables:

- **An event** is a row that comes in with a step. A relation is declared as a state, whose rows
  stay until they are deleted, or as an event, whose rows are there for the one step; what must
  outlast it is derived into a state.
- **An action** is a row a step puts into an output channel. It leaves when the step is
  committed, not before. A step undone by a limit or an error has done nothing.
- **A rule changes the state for a later phase**, not for its own (D13): the next phase of the
  step, or the next step. Outside the database nothing happens before the commit, and an action
  carries a key by which its receiver knows it if it comes twice; replays (D9) and overlays (D10)
  rest on this, and in both, actions are shown and not carried out.
- **Time comes in as an event.** The engine has no clock that rules can read: a step carries its
  time, so a replay gives the same. "Within 60 seconds" is part of the language; the engine asks
  to be woken at the moment a row's end comes, and the end is a deletion in that step.
- **Queues** that outlive the process, and channels between databases and sessions, come with
  SQL's part. The core has the two ends, a source and a sink of the graph (D11), and works with
  ones in memory until then.

### D13. Phases and reflection

**The foundations**, which the engine has from the start, because they cannot be added later
without making it again:
1. *One mechanism.* What a computation says of itself is rows with weights on ports of the same
   graph, arranged, joined and kept up to date as any others. There is no second path for it.
2. *Paid for by the reader.* A node puts out what it did only where a rule or a query reads it, and
   a step's cost for it follows what changed, not what there is (R1).
3. *Phases*, so that what is finished can be read in the same step.
4. *Rules are data*, so that a reaction can change them.
5. *A step's inputs are recorded*, the physical ones among them.
6. *A recursion can stop between rounds* and keep what it stopped at.

**The rest of this section is direction, not a specification**: which `sys` relations, which
budgets and controls, how hypotheses are chosen. K5 builds the least that lets a rule react to its
own computation; the rest follows from use.

**Phases.** A program may name phases in an order, say `sense`, `think`, `act`, and place its rules
in them. A step runs them in turn. **A change of the state made in one phase is seen from the next
one on** **(user: from the next step, or even the next stratum)**; a change made in the last, from
the next step on. A program without phases has one.

- *Why the author names them.* The strata the engine computes (D3) move when a rule is added. If a
  change were seen "from the next stratum", a new rule elsewhere could change what the old ones
  mean. Strata stay inside a phase, as the engine's own matter.
- *What it is underneath.* A state relation has a version for each phase, `S1 = S0 + changes of
  phase 1`, and a rule reads its phase's. The versions are ordinary relations of the circuit, so
  steps stay incremental and one answer stays one answer. A version that differs from the one
  before by nothing costs nothing.

**Reflection.** What a finished phase did is a set of `sys` relations, and the rules of later
phases read them as any others. No rule can see its own phase, so none depends on the trace it
leaves; what a reflecting phase does is seen by the phase after it. A model can write:
- *stuck*: an event no rule has answered; a goal whose rules all lack one condition;
- *conflict*: two conclusions that exclude each other, with their rules;
- *running away*: a recursion cut at its bound, a chain of reactions longer than it should be;
- *surprise*: a rule that fired for the first time, or far more often than before.

Soar's architecture for agents was built on the first of these: an impasse is itself an event that
rules answer.

**Two kinds of state of a computation**, and the difference is what keeps replays true:

| Kind | Examples | How rules see it |
|---|---|---|
| logical: follows from the inputs | matches, firings, rounds, rows, contradictions, what is missing | at once, from the next phase |
| physical: depends on the machine | time spent, memory, a queue's length, a device's load | as an event of a later step, recorded with its inputs, like the clock |

**Budgets and the truncated tail** (Deem's ADR 0015, S2). A recursion may have a budget of rounds,
rows or time. It is cut between rounds, and what the next round would have started from is kept:
the *tail*. The result is then a pair, the rows and a description of the tail: how many rows wait,
why it was cut, and what the rows are worth:
- *without negation or aggregates*: all that is derived is true, some is missing;
- *min and max*: the value is a bound, and its side is known;
- *a negation or another aggregate over it*: **not evaluated**. "Not derived" would be read as
  "not so". What depends on it waits, and `sys` says on what. A cut may omit; it never lies.

An empty step goes on from the tail, and a recursion cut and resumed ends where an uncut one does
(L10). Rounds and rows are counted at the ends of rounds, the same on every executor. Time is
physical, so the round it cut at is recorded with the step, and a replay cuts there.

That a mind stopped before it was done, knows this, and acts from it is what ADR 0015 builds its
Observer on: the tail is met (a fact), judged (a rule) and acted on (a control).

**Controls.** Reactions steer the computation by rows of `sys.control`, taken in by the next step
and kept in its record: raise or lower a budget, go on from a tail, stop, and *escalate*: hand
the matter to the model, with what led to it. The last is how the body calls for its mind.
**Rules that change the program.** Rules are data (D2), so a reaction may add a rule, remove one, or
turn a named group on and off. This is seen from the next step, never from the next phase: the
program of a step does not change under it. The checks of D3 apply, and a refused rule comes back
as an event with its diagnosis.

**Chains.** A step made by another's changes knows its cause, so a chain has a length and a
bound, and "why" (D9) goes back through the steps to the event it began with.

**Choosing between hypotheses.** A rule may open several overlays (D10), each with its assumption,
let them run, compare them by a score and keep one; the others stay in the record with their
scores. An assumption is about inputs only, and conclusions follow from it: they are never merged.
ADR 0015 forks its store for this; here overlays do it, as branches may not be there (R6).

**What it costs.** A `sys` relation is kept up to date only while something reads it (D7). Rules
that reflect on everything pay for everything.

### D14. The environment, and the move to Logos

Deem, Logos's Datalog, has the same operational model or one close to it, and another use
**(user)**:

| | Deem | This engine |
|---|---|---|
| what it is | a compiled DSL | a dynamic language in a DBMS: an interpreter and a JIT |
| programs | small, known when compiled | millions of rules, changing as it runs |
| data | what the program meets | large |
| what matters most | the optimisation of the whole program, down to an FPGA's firmware | scale |

The environments differ so much that the execution models may differ too, and **a program is not
promised to run on both** **(user)**: this is not Java. What is alike is alike because the same
idea is good in both places. Where the DBMS or the scale asks for another rule, this engine takes
it, and no law of section 5 is about Deem. The portability of programs is not a goal now.

**The code is another matter** **(user)**. All of Memoria is to be rewritten in Logos, and *then*
Deem's engine and this one, in Logos too, will use a common code base. What it asks of the code
written now: the parts that know nothing of a DBMS (shapes, batches, the graph and its nodes, the
circuit) stay apart from those that do (tables, transactions, rights, sessions), as `ee` and `sql`
are apart, and meet at the boundary named below. This engine's name came later: Deem as well (the user, 2026-12-29; [deem-language-design.md](deem-language-design.md)).

**The syntax** here is classical Datalog, in Soufflé's dialect, and stays so. Deem's own has grown
heavy, and the user may bring it back to classical Datalog too. What this engine adds (phases,
events, channels, time) is therefore written as directives and declarations beside the rules, in
Soufflé's manner, and a rule stays `head :- body.`

What follows for it from its side of the table:
- **The interpreter comes first**, and works on batches, so that its cost is paid once a batch. The
  JIT is for shapes that are used much; K0 measured what compiling each rule costs. Nothing
  waits for a compilation.
- **No optimisation may need the whole program.** What Deem finds by looking at all of it, this
  engine must find in the part a change touches, or leave.
- **A meeting point, not planned**: a small part of a program that has stopped changing could be
  written again in Deem, compiled, and stand in the graph as one node, on an FPGA too. The
  contract of a node (D11) is enough for it.

Deem's ADRs record intentions; its design will change too, and they are not a specification
**(user)**. They were read for ideas, and these are in use here:

| Deem's intention | Here |
|---|---|
| epoch: a batch of changes run to the end (0013, 5) | step |
| effects only from the committed output, feedback by the next epoch (0013, 7; 0033, D7) | D12; the user's decision adds the next phase |
| the run's facts are inputs about the finished past (0015, I1) | D13; the logical ones already in the next phase, the physical ones as inputs |
| budgets, the truncated tail, control atoms, the journal (0015, S2, S3) | D13 |
| bookkeeping switched on where it is wanted (0015, I3) | D7, D13: kept while it is read |
| forks of the store and `select_one` (0015, S4) | overlays (D10) |
| `explain` read on demand from the rounds' traces (0033, I9) | D9 |

ADR 0015's code ran on one kind of recursion and was deleted with Deem's interpreter
(2026-08-09), so it is a source of semantics and tests, not of code. Its upper layers, a record of
decisions and a "personality core" of those made under conflict and an unfinished deliberation,
are for the model to write as rules. The engine owes them the relations they read: the rivals and
their scores, the tail, and which control was carried out.

**What is particular here is the environment: a DBMS.** A step is a transaction. Facts are tables,
and their changes are its input. The record of steps, the rules and the state live in the
database. Rights are its roles': which relations a program reads, which channels it acts on, who
may change its rules. All of it stands behind one narrow boundary: a source of changes, a sink
of actions, a clock, a place for batches.

**Environments described by rules** (an idea of the user's, 2026-12-25; a direction). What an
environment has and how it behaves can be facts, `sys.env`: phases, channels, budgets, a clock's
grain, what is seen when. Sets of rules over them can then stand between a program and its
environment, and a program adapts itself to the one it finds, instead of an engine promising to
be like another. It is reflection turned outwards (D13), and needs no more of the engine.

**For the rewriting:**
- the meaning is defined by this document and its laws, not by what the C++ does;
- what is stored or passed (shapes, graphs, batches, `sys` rows, the record of steps) are Writ
  schemas declared as Logos items, as `lib/ir`'s are;
- the tests are programs, recorded steps and expected rows, which the rewritten engine can run.

## 5. Laws

- **L1. Steps equal a run from scratch**, for every relation after each of many random steps.
- **L2. A change and its reverse** restore every relation and memory, row for row.
- **L3. A match is made once.** A partial match is not made again while its facts are there. A
  test counts the rows each node puts out and compares them with the number of new matches of
  its prefix, which a plain query gives. That the scheme is not weaker than RETE's is D1's
  argument, not a test.
- **L4. Scale.** One event that meets ten rules costs at most twice as many instructions among a
  million rules as among a thousand. The same for adding and removing one rule of a known shape.
- **L5. One answer on any executor**, any number of partitions and devices, any placement and any
  size of chunks, bit for bit. One executor is a **stranger**, and needs no hardware: another
  process, which gets a node's description and images, maps them at other addresses and has
  nothing else. A node that passes there keeps the contract of D11.
- **L6. Explanations hold**: the independent checker accepts each `why`; for each `why not`,
  adding the condition it names moves the match on.
- **L7. A program's history does not matter**: after any additions and removals of rules, the
  state is that of the final program run from scratch.
- **L8. An overlay equals the base with its assumption**, on every store and without one.
- **L9. Reflection is deterministic.** A replay of a recorded sequence of steps gives the same
  `sys` rows of the logical kind and the same reactions, on any executor (L5). They tell what a step
  did, so L1, L2 and L7, which are about the state, do not speak of them.
- **L10. A cut is honest** (from ADR 0015). What a cut recursion gives is a part of the full
  result, or a bound on the side it says; cut and resumed, it equals the uncut one; nothing is
  concluded from the absence of a row that may still come. L1 speaks of steps without a tail.
  As built (K5c), a negation asks what the recursion was when it was last finished, and `sys_unfinished` names all that
  rests on that; who must not act on it asks there.
- **Outside check**: Soufflé on the corpus, as now.

L3 and L4 are counted, not timed, so they are tests and not benchmarks. L4 runs from the first
step that has a circuit: a property of this kind is lost by one loop over all rules.

## 6. Steps

Each leaves the suite green, brings its part of `sys`, and states its costs.

1. **K0. Measures.** A generator of rule sets (rules, shapes, relations, how many rules an event
   meets), and today's engine at 1k, 10k, 100k and 1M rules: load, memory, a step.
   Done 2026-12-25 (section 2).

   **K0a. Shapes on today's engine** (D2; the order agreed with the user). Built 2026-12-25:
   `ee/shapes.hpp`, a pass over the analysed program that knows nothing of the engine;
   `DatalogOptions::fold_from` (16 rules of a shape by default);
   `DatalogEngine::rule_changes`, rules and facts as changes for `step`. The corpus runs with
   every shape folded too (`ctest -L datalog-fold`), in batch and in steps.

   | Rules, shapes | A step before | A step folded | A rule in or out: read, step |
   |---|---|---|---|
   | 1,000, 1 | 2,634,171 | 22,781 | 81,650, 49,087 |
   | 10,000, 1 | 26,424,899 | 23,896 | 81,816, 13,123 |
   | 100,000, 1 | 301,010,472 | 23,533 | 82,005, 9,933 |
   | 1,000,000, 1 | not run | 24,039 | 82,156, 9,474 |
   | 10,000, 10 | 11,165,599 | 43,299 | 110,863, 45,522 |
   | 10,000, 100 | 12,488,074 | 257,701 | 111,351, 182,834 |
   | 10,000, 600 | not run | 1,359,865 | 111,320, 825,684 |

   Left for the next steps: a step still pays for each shape there is (K2); a new shape needs the
   engine made again (K3); a program read as one text keeps its trees while it is read, 5 KB a
   rule (rules given to `rule_changes` in parts do not); the matching inside is TREAT's (K2); a
   shape keeps its literals in the order written, so the same body in another order is another
   shape.
2. **K1. Batches and the graph.** Arrangements, the symbol table; the nodes' contract, ports and
   chunks; the operators on the processor and in the stranger (L5), with their laws.
   Built 2026-12-25 ([flow-design.md](flow-design.md)), `dsl-engine/flow`, apart from the DBMS and
   from Datalog. The graph's description comes with K2, the first to need it.
3. **K2. The circuit without recursion**: shapes, memories, sharing, unlinking, negation,
   aggregates. L1 to L4. In detail: [datalog-circuit-design.md](datalog-circuit-design.md). It goes
   further than D2: the network itself is rows, so a step does not pay for each shape either.
   Built 2026-12-25, `dsl-engine/circuit`: a step completing a match among 10,000 rules of 1,000 shapes
   is 102,924 instructions (2,269,007 before), of one shape 38,153 (23,896 before: many short
   node runs, to be joined later). 74 of the corpus's 144 programs run on it and are equal; most
   others need recursion (K4). The network as `sys` relations comes with K5.
4. **K3. A changing program**: rules in and out, strata, the checks before a rule. L7.
   Built 2026-12-25 ([datalog-program-design.md](datalog-program-design.md)). Planning a shape again by
   sizes (D2) is put off, with the reason there.
5. **K4. Recursion.** `DatalogEngine::step` moves to the circuit; counting, continuation and
   recomputation are removed.
   The circuit has it since 2026-12-25 ([datalog-recursion-design.md](datalog-recursion-design.md)): a round is a
   column, a row keeps its level while it has support there. The engine moved the same day; 3 rules of
   `cep_bench` cost 6 times more a step than before, 10,000 rules of 1,000 shapes 100 times less.
6. **K5. Events, actions, time, phases** ([datalog-events-design.md](datalog-events-design.md), built 2026-12-25; D12), with sources and sinks in memory, **and the first
   of reflection** (D13): firings, rows, rounds and unanswered events of a finished phase as `sys`
   relations; a budget of rounds with its tail. L9, L10. What reading them costs is stated in
   instructions.
7. **K6. Questions and explanations** ([datalog-why-design.md](datalog-why-design.md), built 2026-12-25): demand, why, why not, limits with diagnoses. L6. The MCP
   server.
8. **K7. Overlays and replays** ([datalog-overlays-design.md](datalog-overlays-design.md), built 2026-12-26). L8, L9. Not layers that are read
   beside the base's, as D10 draws them, but steps that are made and taken back over the one state, by their logs: nothing is read twice, and
   one supposition is there at a time, with others in it. Layers side by side are K9's, if sessions want them.
   **Next is the first use in the DBMS**: Datalog programs as views ([sql-datalog-views-design.md](sql-datalog-views-design.md), V-a to V-f,
   approved by the user 2026-12-26), before K8, which is its step V-e.
9. **K8. State in a store** ([datalog-state-design.md](datalog-state-design.md), built 2026-12-26): an image of the machine and the record of what was done to it since;
   a machine in a file of its own, `mdatalog --store`.
10. **K9. Partitions on cores**, then **K10. an accelerator**, then several.

Then SQL's part, with queues and channels.

## 7. Costs and risks

- **Small rule sets may get slower** than today's engine, which keeps no memories: they cost work
  where facts change often and rules are short. This is accepted at first (R2). `cep_bench` is
  measured at K2 and K4 so that the cost is known, and is not a condition; the option of D8 is
  there for such rules.
- **Memories can be large**: a partial match for each pair of rows that join. K8 lets them leave
  memory; until then a limit stops a step that outgrows it.
- **The contract costs something on the processor**: sealed batches and chunks where a pointer
  would do. Joining neighbours is there to take it away; K1 states what is left, in
  instructions a row against the same operators without ports.
- **Rules more varied than hoped** move work from parameters to shapes. K0's generator has the
  number of shapes as a parameter for this reason, and real examples would be better than it.

## 8. Questions

- **Q1. Strata by relation, or finer?** A model may write everything as triples, `fact(x, "is",
  y)`. All rules then read and write one relation, which is one recursion, and any negation in it
  is a cycle. *Recommended:* a column can be declared to name the relation (`"is"`, `"has"`), and
  dependencies are followed by its constants.
- **Q2. Negation through recursion.** "True unless shown otherwise" easily makes a circle.
  Proposed since in [deem-language-design.md](deem-language-design.md), 3. *Recommended:* refused at first, with the cycle shown. The well-founded semantics, with a third
  value "undefined", can come later as a stratum's own way of running.
- **Q3. Which accelerator first?** The contract is neutral (decided by the user, 2026-12-25), so
  this is only K10's choice, made by the machine there is then.
- **Q4. Real rules.** A hundred or more rules as a model writes them would settle what K0 can only
  assume: how many shapes, how long the bodies, which constants.
- **Q5. When does a rule's change of the state take effect?** Decided by the user, 2026-12-25: from
  the next step, or even the next stratum. Phases named by the author are how this is
  proposed (D13).
