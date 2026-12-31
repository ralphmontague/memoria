# Deem: the structures

**Status:** draft 2026-12-29. Third of three documents, after [deem-language-design.md](deem-language-design.md) and [deem-library-design.md](deem-library-design.md). It says what is needed and how it meets the other two. How each structure is made is left out on purpose **(user)**, and has a design of its own when its turn comes.

Most of the difficulty of such a system is in its data structures, and most of the attention goes to its algorithms **(user)**. Memoria was taken up in its present form for the sake of a full set of probabilistic structures **(user)**. This is the list Deem asks for.

**A structure is a code.** A compressed structure's size is close to the entropy of what it holds under the model that its layout assumes. So it measures the length of a description by being what it is, and choosing a code (`code` of the library) is choosing a structure with its parameters.

## 1. How a relation gets one

```
.decl seen(k: path, x: symbol, w: number) state by counts(k, x; w)
```

- **The meaning stays.** With `by` or without, the relation has the same rows (law B8). An exact structure is therefore an author's or a planner's choice, and can be added to a program that works.
- **What is new are operations** that the engine would otherwise do by reading a whole group: a sum of a range, a draw, a row by its rank, the bits of an entry. A rule writes the ordinary aggregate or function, and the planner sees that the structure has it. `sys_plan` says whether it was used.
- **An approximate structure** is written so (`by about count_min(..)`), since it changes the answer: it makes a gap or an estimate.

## 2. What a structure promises

A concept with a minimal definition, laws and a law suite, as the containers' ([ctr-api-design.md](ctr-api-design.md)). Every structure has the first group; each of the others is a capability that it names.

| Promise | |
|---|---|
| **Changes come as rows with weights**, plus and minus, a batch a step | all |
| **A change and its reverse** give the state before | exact ones: the same answers. Approximate ones: see `retracts` |
| **The answers follow from the contents**, the parameters and the seed, not from the order of the changes | all |
| **A step can be taken back**, for refused steps, suppositions and replays | all; how is its own matter |
| **An image** in the store, and what one step changes of it is about what the step changed | all |
| **Costs** as functions of its size: a change, a question | all, stated and measured |

| Capability | Gives | Read by |
|---|---|---|
| `order` | rows in order, a range | joins, `path` |
| `sum` | the sum of a column over a range | aggregates, `measure` |
| `pick` | the row where a running sum passes a number | `pick` |
| `rank` | how many before a row, the n-th row | medians, limits |
| `bits` | the length of an entry, of a range | `code` |
| `side` | an answer that errs in one direction | two sides |
| `estimate` | an answer with an error on both sides, and its size | order of work |
| `retracts` | a row can be taken out: `yes`, `counted` (only one that was put in), `no` | what may stand behind a state |

**Retraction decides where a structure can stand.** Deem takes facts back all the time. One with `no` can stand behind an event's history that only grows, or behind a relation that is built again from time to time. Behind an ordinary state it is refused, with this reason.

## 3. Errors and the two sides

What is usually lost after an approximate answer is that it was approximate. Here it goes on through the rules to the conclusion.

| Error | Example | In the language |
|---|---|---|
| none | tables, trees with sums | exact |
| "no" is certain, "yes" is possible | a Bloom filter | a row it has is in `may`; one it has not is in neither |
| the true number is at most this one | Count-Min over counts that are not negative | the upper value of an aggregate; the lower is 0, or an exact part's |
| on both sides, likely small | HyperLogLog, Count-Sketch | an estimate: orders work, supports no `must` |

A probabilistic guarantee ("within 1 % in 99 cases of 100") is not a side. Only what always holds is one.

The filter in front of a table keeps the answer exact: "no" comes from the filter, and a "yes" is looked up. This use changes no meaning and needs no word in the program.

## 4. What is needed

**Exact ones first.** An ordered tree that keeps counts and sums in its branches gives ranks, medians, draws, sums and the entropy of a range, each by a descent or two. An approximate structure is for what would not fit.

### Exact

| Structure | Holds | For | There today |
|---|---|---|---|
| **sorted table** | rows with weights | everything | yes: `flow`'s arrangements in memory, `Map`, `Multimap`, `Set` in a store |
| **table with sums** | rows with one or more columns summed in the branches: `w`, `w log w` | `pick`, frequencies, entropy | the search by sums is in the packed structures and heap tables use it for row numbers; a container with weights for a program's rows is not there |
| **counts on a tree of paths** | for each node, how often each symbol came under it | `measure`, backing off, a code | no |
| **mixture over trees** | the same, and how well each depth has predicted: context tree weighting (Willems, Shtarkov, Tjalkens) | `code` without choosing the depth | no |
| **cover** | regions and intervals as paths | `time`, `tree` | rules over a sorted table; a structure when they are slow |
| **compressed sequence** | symbols with rank and select, in about their entropy | columns with few values, `bits` | `Sequence<2>`, `Sequence<4>`; larger alphabets (a wavelet tree) and LOUDS trees have tests left from before (`tests/reactor/tests/packed`) and no code |
| **record of steps** | what came in and what was done, by the step's number | traces behind the present step, replays, `learn` | yes: `EntryLog`, a shard's log |

### Approximate

| Structure | Question | Error | Retracts |
|---|---|---|---|
| **Bloom filter**; with counters, or a cuckoo filter | was this seen | "no" is certain | no; counted |
| **Count-Min** | how often was this seen | at most this many | yes, while the counts are not negative |
| **Count-Sketch** | the same, for frequent ones | both sides | yes |
| **HyperLogLog** | how many different | both sides | no |
| **quantile sketch** | the median of a stream | both sides, bounded in rank | mostly no; the table with counts is exact and does |
| **sample** of fixed size, with weights | what does the whole look like | both sides, computable | with corrections for deleted rows |
| **MinHash**, with weights | how alike are two sets | both sides | no |

Structures over many dimensions at once (associative memory, codes of relations as hypercubes) are not taken up yet. Distances and codes come first, and the formalism is expected to follow from them **(user)**.

## 5. How the three parts meet

| From | To | What passes |
|---|---|---|
| a rule | a structure | rows with weights at a step's end; a key, a range, a number below the sum |
| a structure | a rule | rows, sums, bits, with a side |
| a structure | the engine | its costs and capabilities, for the planner; the bytes and rows it touched, for the budget |
| the engine | a structure | begin, take back, finish of a step; the seed |
| the library | a structure | which one, and its parameters: the hyperparameters of a code, a version of them |
| the structures | the library | the reasons for its limits: a component says which structure makes it fast |

Four matters that need care:

- **Whole numbers.** Weights and lengths are whole, so that sums in the branches are exact, do not drift under changes, and are the same on every machine. `w log w` is summed as `w` times a whole number of 1/65536 bits. The limits of 64 bits have to be stated: the largest weight, the most rows.
- **Seeds** of hashed structures belong to their parameters and go into the image. A copy on another server, a replay and the original then answer alike. A seed that an outsider can foresee lets him choose colliding keys, so it is drawn when the structure is made.
- **Symbols** are numbers in a machine's own table. What is hashed for an answer that others must repeat is the text.
- **Where it lives.** The circuit's tables are in memory, with an image in the store. A large structure stays in the store, and a step reads the few blocks it needs. The rules do not see which. A step's changes to it are in the transaction that ends the step.

## 6. Tests

- The law suite of section 2, on every structure, against a plain model: a sorted list with counters.
- **Sides**: random changes, retractions among them; a certain "no" and an upper bound never fail. One failure is an error of the code and not bad luck.
- **Estimates**: the stated error, over many seeds.
- **Chance**: how often a row is drawn against its weight.
- **B8**: the library's programs with their structures and without, row for row.
- **Bits**: the lengths a code gives add up to a real code, `Σ 2^-length ≤ 1` over the possible entries. A code that breaks this makes everything look simple.

## 7. Order

1. **ST1. A table with sums**: `pick`. Built in the circuit: [deem-pick-design.md](deem-pick-design.md). Frequencies and entropy did not need it: `count` and `sum` cost a step by the rows that changed. Tables of SQL can have it as well: `WITH (sample_by = w)`.
2. **ST2. Counts on a tree of paths**, then the mixture over depths. After the trial of `code` ([deem-library-design.md](deem-library-design.md), 8), which may change what is counted.
3. **ST3. Filters in front of tables**, which change no meaning; then Count-Min with its side.
4. **ST4. Compressed sequences** over larger alphabets.
5. The rest when a program asks for it.

## 8. Questions

- **Q1. One list for Deem and SQL?** *Recommended: yes*, containers of Memoria that both use. The capabilities of section 2 are what each planner sees.
- **Q2. May the planner choose an exact structure by itself?** *Recommended: not at first.* It costs memory at every step, and the author says so with `by`. The engine may advise from what it measured.
