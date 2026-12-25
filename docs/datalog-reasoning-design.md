# Datalog for reasoning: a scalable incremental engine

Status: draft 2026-12-25, for the user's review; nothing built. Written after a discussion of the
concept with the user the same day; what they decided is marked **(user)**. It is the first
part of stage M6 of [sql-architecture-design.md](sql-architecture-design.md). SQL's
incremental views, with queues and channels, are the second
([sql-incremental-design.md](sql-incremental-design.md)).

## 1. What it is for

Models unload their reasoning into the engine **(user)**: they write facts and rules, ask
questions, read how a conclusion came about, correct a rule and go on. The consequences:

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

Pieces to build on: L4 with a rule's body as one block (M5); the column batches of
`ee/batch.hpp`, a prototype measured in [sql-engine-design.md](sql-engine-design.md), 5.4;
`datascope`, whose relations over a store's insides a model already queries over MCP.

## 3. Requirements

- **R1. A step's work depends on what changed**, not on how many rules, facts and
  conclusions there are **(user)**.
- **R2. Not weaker than RETE** **(user)**. By default the engine does no more matching work
  than RETE does on the same rules and events (law L3). A weakening that is faster in a special
  case is an option its author writes, as UNION ALL is in WITH RECURSIVE. The planner never
  takes one by itself.
- **R3. A rule is added and removed as a fact is.**
- **R4. The whole of a computation can be seen** **(user)**: the state, each step, why a
  conclusion holds, why another does not.
- **R5. One machine, several GPUs** **(user)**. Operators that suit a GPU can be offloaded to
  it; those that do not are never ported. Everything works without one.
- **R6. No dependence on branches** **(user)**. Not every store has them, and where one does
  they may not be available. No feature and no answer needs them. A store is asked for an
  atomic write and an ordered map; a computation that need not outlive its process needs no
  store at all.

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
    symbol is compared across batches in every join, and on a GPU, where an equality that may
    need the text does not work. So the table is the engine's, and its growth is dealt with:
    a merge of batches is where symbols still in use are seen, and the rest are freed.
- **Why this format.** It is what a vectorised loop, a GPU and a disk page all want, and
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
the same bits from a step, a run from scratch, a processor and a GPU.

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

**Only finished steps are visible.** A rule may read them, so a model can write rules about its
own reasoning; it cannot depend on the trace of the step it runs in.

**Why.** A tree of rules and facts for a row: the matches are found from the row back through
the memories. In a recursion a row is explained by rows of earlier rounds, so the tree ends. Each
explanation can be checked by a small program that knows only the rules and the facts (law L6).

**Why not.** The rules whose head could give the row, and for each how far its body matched and
which condition failed. The memories hold this; without them (D8) it is computed on request.

**Limits are diagnoses.** A bound on rounds, rows and time per step. A step past one is undone,
and the error names the rules that kept firing, the values that grew and the last rounds'
examples. A contradiction, a rule whose head is `false`, is a finding with both sides'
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

### D11. Execution: operators over batches, some on a GPU

The step's work is a small set of operators on batches: sort and consolidate, merge, join
(count, then write), filter and compute, reduce. The set is the boundary: a circuit names
operators, and an executor runs each where it is told.

- **The processor has all of them** and is the reference.
- **A GPU has some**: those on large batches of fixed-width rows. The choice is made for each
  operator by the size of its input and by what is on the device already. A step of one event
  stays on the processor.
- **The state's home is memory and the store**; a device holds batches it was given, by their
  numbers, and can lose them at any time.
- **Partitions by key** from the start: a hash of an arrangement's key names its partition, and
  an exchange moves rows between joins on different keys. A partition is worked on by a core or
  a GPU. In a recursion the devices exchange rows each round; a key with very many rows needs
  splitting on its own. Several GPUs will gain less than their number.
- **No trace on a GPU**: a step is replayed on the processor, and gives the same rows (law L5).

**What this changes.** The step is not run by the row engine, as the first draft had it. The
operators over column batches are the beginning of the columnar engine, which M6 has as its
second engine; SQL's incremental views will run on them.

**Where it stands among the layers.** A shape is an L4 document. The incremental rewrite takes
it to an L4 document that names its memories; the batch engine plans and runs that, as
`exec/l4_row` does for the row engine.

### D12. Later: time, queues, channels, SQL

Planned with SQL's part, and only what they need of the core is fixed here:
- A window is part of the language and becomes deletions inside: a row's end is a change of a
  later step.
- A queue gives steps their changes; a channel takes a relation's. What a step puts out is
  visible when the step is committed, and may come back as a later step's input. Within a step
  nothing has effects, which is what makes replays and overlays possible.

## 5. Laws

- **L1. Steps equal a run from scratch**, for every relation after each of many random steps.
- **L2. A change and its reverse** restore every relation and memory, row for row.
- **L3. Not weaker than RETE.** A plain RETE in the tests runs the same rules, in the same join
  order, over the same events, one at a time. The engine makes no more partial matches than it,
  and at most twice its lookups. Rules with an option of D8 are not counted; recursion, which
  RETE does not have, is not either.
- **L4. Scale.** One event that meets ten rules costs at most twice as many instructions among a
  million rules as among a thousand. The same for adding and removing one rule of a known shape.
- **L5. One answer on any executor**, any number of partitions and devices, bit for bit.
- **L6. Explanations hold**: the independent checker accepts each `why`; for each `why not`,
  adding the condition it names moves the match on.
- **L7. A program's history does not matter**: after any additions and removals of rules, the
  state is that of the final program run from scratch.
- **L8. An overlay equals the base with its assumption**, on every store and without one.
- **Outside checks**: Soufflé on the corpus, as now; Drools for speed.

L3 and L4 are counted, not timed, so they are tests and not benchmarks. L4 runs from the first
step that has a circuit: a property of this kind is lost by one loop over all rules.

## 6. Steps

Each leaves the suite green, brings its part of `sys`, and states its costs.

1. **K0. Measures and references.** A generator of rule sets (rules, shapes, relations, how many
   rules an event meets); today's engine at 1k, 10k, 100k and 1M rules: load, memory, a step. The
   RETE of L3.
2. **K1. Batches.** Arrangements, the symbol table, the operators on the processor, with their
   laws.
3. **K2. The circuit without recursion**: shapes, memories, sharing, unlinking, negation,
   aggregates. L1 to L4.
4. **K3. A changing program**: rules in and out, strata, the checks before a rule. L7.
5. **K4. Recursion.** `DatalogEngine::step` moves to the circuit; counting, continuation and
   recomputation are removed.
6. **K5. Questions and explanations**: demand, why, why not, limits with diagnoses. L6. The MCP
   server.
7. **K6. Overlays and replays.** L8.
8. **K7. State in a store.**
9. **K8. Partitions on cores**, then **K9. a GPU**, then several. L5.

Then D12 with SQL's part.

## 7. Costs and risks

- **Small rule sets may get slower.** Keeping memories costs work where facts change often and
  rules are short, and today's engine does not keep them. `cep_bench` is measured at K2 and the
  numbers go to the user; the option of D8 is there for such rules.
- **Memories can be large**: a partial match for each pair of rows that join. K7 lets them leave
  memory; until then a limit stops a step that outgrows it.
- **Rules more varied than hoped** move work from parameters to shapes. K0's generator has the
  number of shapes as a parameter for this reason, and real examples would be better than it.

## 8. Questions

- **Q1. Strata by relation, or finer?** A model may write everything as triples, `fact(x, "is",
  y)`. All rules then read and write one relation, which is one recursion, and any negation in it
  is a cycle. *Recommended:* a column can be declared to name the relation (`"is"`, `"has"`), and
  dependencies are followed by its constants.
- **Q2. Negation through recursion.** "True unless shown otherwise" easily makes a circle.
  *Recommended:* refused at first, with the cycle shown. The well-founded semantics, with a third
  value "undefined", can come later as a stratum's own way of running.
- **Q3. GPUs of which maker?** *Recommended:* the operators' boundary neutral, the first
  implementation for NVIDIA, on libraries' operators where they exist.
- **Q4. Real rules.** A hundred or more rules as a model writes them would settle what K0 can only
  assume: how many shapes, how long the bodies, which constants.
