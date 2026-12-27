# The memory of machines

**Status:** built, 2026-12-26: stage 1, the buffers (sections 1 to 3); stage 2, one network for all machines of a type (4 to 11);
stage 3, what a step does not read, small or in the store (12 to 14).

A `Machine` ([datalog-events-design.md](datalog-events-design.md)) was made to be one in a process, with a million rules. Actors want the
other end too: thousands of small ones in a process, many of them with the same rules.

**The principle (user, 2026-12-26):**

1. In memory is what is often read and written while a step is made. The rest may lie on the disk.
2. What is common and only read is shared.

## 1. What a machine took

`benchmarks/machine_memory_bench`, the bytes that malloc has given out, `build/release`, at `2c52667d8`. The rules are those of
machine_store_bench; a machine of 100 of them has 112 rows of its own.

| Rules in a machine | 1 | 100 | 1,000 |
|---|---|---|---|
| KB a machine | 4,693 | 4,898 | 6,835 |

- **Empty buffers**, 4.2 MB: 143 frames of 1,024 rows. Each of 52 tables had two from the beginning, and the others lay in the
  machine's own pool.
- **What nodes work in**, 0.3 MB: the registers of a `Select`, the rows that a join has chosen.
- **The rules**, about 2 KB each: the text, sets of numbers, maps with keys of texts.

A large machine has little of the first two: 2,795 bytes a rule with a million rules, 2.8 GB. The parsed program, which a benchmark
may still hold, is 3,993 bytes a rule more.

## 2. Buffers

**Whose they are.** A buffer that is needed while something runs is the thread's ([flow-design.md](flow-design.md), 6); one that holds rows is
their owner's, and of their size. So a machine that waits has none of the first.

- **`Rows`**, the rows between operators, know of no pool. They take frames of the running thread and give them to the one that runs
  then. Rows that are put in one by one begin with a frame of 8 and grow; an operator fills one of 1,024.
- **What stays from one step to the next** is put into frames of its size at the step's end: what the last step changed, what was put
  off, the levels of a recursion that was cut (`Circuit::Impl::fit`). A machine may then go on in another thread.
- **Tables** have a frame of their rows' size, and none if they are empty. After a burst they are merged, so that rows
  which came and went do not stay ([flow-design.md](flow-design.md), 6).
- **One row is in order.** It is not sorted: with this a step costs less than before.

**Laws** (`tests/circuit/memory_test.cpp`, `tests/flow`):

- **N1. A machine takes what its rules and its rows do.** One of two rules is under 256 KB, and after an event of 20,000 rows that
  went again it is what it was.
- **N2. A machine goes on in any thread.** Machines whose steps are made in one thread or another, others beside them, say what they
  say in one. Under TSan too.
- **B7** of flow-design: an arrangement takes the memory of its rows; nodes that take turns do not disturb each other.

## 3. What it came to

| Rules in a machine | 1 | 100 | 1,000 | 100,000 | 1,000,000 |
|---|---|---|---|---|---|
| before | 4,693 KB | 4,898 KB | 6,835 KB | 2,877 bytes a rule | 2,795 bytes a rule |
| after | 125 KB | 336 KB | 2,268 KB | 2,370 bytes a rule | 2,269 bytes a rule |

A machine of a million rules opened from its store takes 2,324 bytes a rule, 2,830 before; with 100,000 it is 2,796, 3,362 before.

Nearly all that is left is the network and the declarations: of the 125 KB the frames and the runs are 13.

**Costs**, instructions in user space, before and after:

| Probe | Before | After |
|---|---|---|
| `machine_bench 1`: an event's step, those after it | 86,868, 102,081 | 76,129, 95,569 |
| `machine_bench 100 2` | 199,083, 225,300 | 188,598, 222,009 |
| `machine_bench 100000 2` | 231,357, 262,903 | 220,231, 257,758 |
| the same with a history, 10,000 rules; back over a step | 232,255, 47,398 | 220,932, 44,106 |
| `rules_bench 100000 circuit`: a rule in or out, a step | 55,299, 43,565 | 53,163, 38,661 |
| the same with 1,000 shapes | 57,987, 111,584 | 55,665, 106,682 |
| `recursion_bench circuit`: loading, an edge out | 737.6 M, 16.27 M | 721.1 M, 16.34 M |
| `recursion_bench circuit tree 20000` | 1,428 M, 655 K | 1,398 M, 580 K |
| `views_bench memory 30000`: a write under `join`, `count`, `reach`, `sql-left` | 647 K, 886 K, 1,636 K, 908 K | 644 K, 882 K, 1,601 K, 905 K |

The views' circuits take 25 to 69 percent less memory a row. A row added to a table by itself costs 4 percent more (`flow_bench`, 1,768 and
1,846): the frame that grows. **The first step in a thread** costs some 5,000 to 75,000 more, for the thread has no frames yet.
A thread keeps at most some 10 MB.

## 4. One network for the machines of a type

**Status of sections 4 to 11:** built, 2026-12-26.

What is left of a machine is its rules, and those of a type are the same. So they are kept once:

```cpp
// A machine with its declarations and rules, before its first step and with nothing given, that does not change any more.
class MachineType {
public:
    static Expected<std::shared_ptr<const MachineType>> make(std::unique_ptr<Machine> of);
    const Name& name() const;                   // of all that is in it: its version
};

Machine(std::shared_ptr<const MachineType> type);
```

**A machine of a type stands on another machine, which is frozen.** There are no two classes, one of the rules and one of the state: every
container of `Machine`, `Program`, `Circuit` and `Ranks` may have one below it that it does not change, and says of the two what one with all
of it would say. So a machine's own rule, a rule of the type that is taken away, a relation declared later go through the code that is there. Any other
machine has nothing below it, and pays a comparison for that.

What was proposed instead: a full copy of the network for a machine whose rule changes how the network is made (a recursion's group, a stage, a
version of a state). It is not needed: such a change costs by the relations and the rules that it touches, as it does in a machine that stands alone.

## 5. What is below, and what is above

| | Below, of the type | Above, the machine's |
|---|---|---|
| **tables** (`Arrangement`) | sealed runs, one for each table | levels of its own and a young frame; a row's weight is the sum over all, and the two are never merged |
| **symbols, records** | those of the rules | numbers after them; a sweep looks at these alone |
| **edges, patterns, relations, rules** | their numbers | numbers after them |
| **maps and sets** by a number or a name | what the rules made | what came, what is another now, and a mark for what is gone |
| **a relation, a pattern, a group** | what it is | the same, once a rule of the machine's changes it |
| **their rows**, and what waits | none, or facts of the type | made at the first change |
| **nodes** | sets of them, lent for a step | those of its own patterns |

**The containers** are `OverVector`, `OverMap`, `OverSet` and their kin of the hash tables (`memoria/ee/over.hpp`). Reading gives `const T&`, from
above or below; `change(key)` gives a `T&` that is the machine's, a copy if there was none. A copy of something that has containers stands on it in
turn, so a relation filled by a million rules is not copied for one more. That the type is not written to is the compiler's to check: all below is
`const`.

**What a rule changes and what a step changes are apart.** `Rel` was both the relation's patterns and its rows. Now `Rel` is what the relation
is, and changes with the rules; `Has` is its tables, its changes, what waits for it, and is made when there is some. The same goes for patterns, readings,
groups, aggregates, and in `Machine` for `Known`.

**Weights.** A rule of the type that a machine takes away is a row of weight −1 in its own part of `net`, as a removed rule's always is till runs are merged.
Here it is never merged, and stays: a join asks one run more.

**Nodes hold what they work with**, so two threads cannot run one. A type has **crews**: a crew is all the nodes of its patterns, each made at its first
use. A step takes a crew that is free, or a new one, and gives it back at its end. So there are as many as steps were ever made at once, no more than threads
as long as a step is not interrupted, and right also when it is. (One for each thread was proposed. A step that waits in the middle, with another machine of the type
going on in the same thread, would have broken it, and a type that goes would have to be looked for in every thread.)

## 6. The first step

A machine that stands alone takes its rules into the network with its first step: each edge meets the tokens and the facts that there are. Of a
type this was done when it was frozen, or each machine would do it.

- **No edge finds anything then**, for there are no facts, but those from the root that need none: a rule that begins with an absence, a test, a fact
  of its own (`a(1) :- !b(2).`). Those edges are in the net too, and are kept as a list, `first`: a machine's first step takes them, and them alone,
  through what `take_edges` does with a new edge.
- **Facts of the type.** Now there are those of `sys_rule` alone, the rules' texts, if some rule reads it: rows of the type, not of each machine. An edge from
  the root that reads such a relation is one of `first` too. Till a machine's first step the relation is empty, and with it all its rows come: so it says
  what a machine that stands alone does. Facts with versions, of the type's own data, will come in here.
- **A type takes facts of the relations that no rule of its fills**, and refuses those of the others: such a row would have to be derived from, and that is a step.
- **The edges by their constants** (`net_by_consts`) are made for all patterns when the type is frozen, not when they are first wanted, or a machine would make a copy
  by all the rules. An index of facts in another order is still a machine's own decision: it is of its rows.

## 7. What each part does

- **The journal, `back`, `suppose`, `take_back`, `clear`** keep what they change, and change what is the machine's: nothing to do. The rules of the type are
  as rules that came before the limits were set: `take_back` does not take them.
- **`undo`** clears what waits in every relation: of those that have a `Has`.
- **`ranks`**, the order of the relations, is a map in order, and a use against the order moves some of them. Its iterators go over both parts, in order.
- **`why`** walks edges and rows, whosever they are.
- **`declare`** adds to the end. `ee::Program`'s relations and names are containers of these kinds too.
- **A type** cannot be changed. Another version is another type, and a machine goes from one to the other as from one program to another, which is not here.

## 8. The image

An image of a machine of a type ([datalog-state-design.md](datalog-state-design.md)) has what is above, and the type's name in the directory.

- **Who opens it has the type**, and makes the machine on it: `MachineState::type_of(shelf)` says which is wanted. With another one the open is refused:
  `the machine is of the type 3f.. and was opened with the type 91..`; with none: `the machine is of the type 3f.., and was opened without one`.
- **The name** is a hash of the declarations, the phases, the budgets, the rules with their numbers and places, and the texts with theirs. Not of the network: a program of
  another build may make other patterns of the same rules, and then the rows are derived again, as now. So the numbers of patterns and edges have a hash of their own.
  Both are made at the first question, once for a type.
- **A type is kept as a machine is**: one with rules and no step. `StoredMachine::type(path)` reads it, `StoredMachine::open(path, settings, type)` opens a machine of it.
- **The format is 2**, for machines without a type too: of one, all is its own. What was a list of all relations is a list of those that are the machine's, each with its
  number; what the type has and the machine has not is told by number; and an image tells whether a step has been made. Files in format 1, of machines without a type, are
  read (`tests/circuit/old/format1.txt`), and the next image is in format 2.

**The network at an open.** The type's edges and tokens are there. What has to come in is the machine's own, and what of the type's is another here:

1. Rules of the type that the machine has not, and those that it has in another way: a version of a state came between, a form was asked for, a phase answers an event. The
   machine notes the numbers of such rules when it puts them in (`stirred_`), and the image has them. They are taken out in the type's terms, by a second machine of the type that
   works on the same circuit.
2. The machine's rules, its versions and watches, and those that were taken out, are put in in the machine's terms, with the numbers that the image has for their edges.

Out goes first: an edge that comes may have the number of one that went. For the same reason an edge of the type that goes and comes back later in the machine's life gets the type's
number again: an open finds it there.

A machine **before its first step** has no rows, and its rules wait for that step after an open as they did.

## 9. Laws

- **T1. A machine of a type says what one of the same rules alone does**, after any history: rows, actions, `why`, `why_not`, `ask`, `back`, `suppose`,
  limits, own rules in and out, the type's rules out and in again, declarations, an open. The scripts of `tests/circuit/steps`, the session of `mcp.jsonl` and the
  random machines of E1 to E4 run so too: part of the program in the type, the rest given to the machine.
- **T2. The type stays as it is**, whatever its machines do, and machines of one type in several threads do not disturb each other. Under TSan too.
- **T3. One more machine costs by its rows**, not by the rules: the same bytes and the same instructions with 100 rules in the type and with 10,000.
- **T4. The containers**: any history of changes above leaves what one container with all of it has, in its order, and the one below is as it was.

## 10. Steps

| Step | What |
|---|---|
| S2a, built | `memoria/ee/over.hpp`; an `Arrangement`, `Symbols` and `Records` that stand on others; T4 |
| S2b, built | `Circuit`: what a relation is and what it has, nodes in crews; nothing else changes. Probes before and after |
| S2c, built | `Circuit` on a circuit: `freeze`, the first step; T1 for circuits |
| S2d, built | `Program`, `Machine`, `MachineType`; T1 to T3, `machine_memory_bench typed` |
| S2e, built | the image, `mdatalog --typed --store`, `StoredMachine` with a type; T1 and T3 for an open |

## 11. What came out

`machine_memory_bench typed RULES`: machines of one type with 40 rows of their own, after 20 events, `build/release`.

| Rules of the type | 1 | 100 | 1,000 | 10,000 |
|---|---|---|---|---|
| KB a machine that stands alone | 138 | 350 | 2,292 | |
| KB a machine of the type | 34 | 36 | 36 | 36 |
| of these before the events | 28 | 29 | 29 | 29 |

- **10,000 machines** of 100 rules take 36.3 KB each, 0.36 GB in all.
- **One more machine** with its 40 rows and 20 events is 7.73 M instructions with 100 rules in the type and 7.81 M with 10,000.
- **The estimate was 10 to 20 KB.** What is more: 10 KB of frames for the changes of the last step, 32 of them with room for 8 rows, the least there is; 9 KB of tables, 24
  of them; 9 KB of `Circuit` and `Machine` themselves, that is their empty containers.
- **What it costs a machine that stands alone**: an event's step is what it was (`machine_bench` with 1, 100 and 100,000 rules), a rule added 1 to 3 % more
  (153,279 → 157,232 instructions with 100,000 rules), a step of `rules_bench` and the views the same.

**Kept and opened** (`machine_memory_bench`, on a shelf in memory: the machine's part of a commit and of an open; the same 91 rows of a machine, after 20 events):

| Rules | 100, alone | 1,000, alone | 1 to 10,000, of a type |
|---|---|---|---|
| the image | 30 KB | 295 KB | 0.5 KB |
| instructions to write it | 1.05 M | 7.9 M | 58 K |
| instructions to open it | 13.6 M | 123 M | 0.11 M |
| KB of the machine that was opened | 264 | 2,077 | 10 to 11 |

So a machine that has just been opened is what the estimate said; its first steps make the frames and tables of the rest.

A machine that stands alone is opened and kept at the costs it had ([datalog-state-design.md](datalog-state-design.md), 10): 100,000 rules 12.71 G → 12.75 G instructions an open,
a step's commit the same 104.8 K.

The patterns that watch their relations made a step go over all watches, two for each relation that changes are asked of. Now it looks at those whose relation changed.

## 12. What a step does not read

A machine of a million rules took 2.3 KB for each before this stage, and more if it was made in a store. Whose they were (`machine_memory_bench big`, 20,000 rules; what the process has once is left out):

| What | Bytes a rule | Read by a step |
|---|---|---|
| the network's tables: edges by their beginning and by their constants, tokens | 200 | yes |
| the maps of edges: by what an edge is, a key as a string; by its number | 430 | no |
| sets of rules' numbers in what a relation is: who fills it, reads it, matches it, rests on it | 390 | no |
| a rule: its text packed, its file and place, the sets of what it reads and rests on | 740 | its phase and its head, for `sys_fired` and its kin |
| the same relations and rules for the program of the circuit, for its notes and for what it says of a circle | 350 | no |
| the machine's number of a rule by the circuit's | 80 | yes |

There are two ways for what a step does not read: to lie on the disk, or to be small.

- **The rule's text goes to the disk.** It is the longest part, nothing walks over it, it is read a rule at a time, by the rule's number, and it is in the image already, a value for each rule. A machine
  without a store has it in memory, packed.
- **Numbers stay in memory, and small.** A set of rules' numbers as a tree takes 48 bytes for a number of four; the maps of edges have the same cells twice, in strings of their own. Packed, all of them
  are some 200 bytes a rule. To read them from the disk would save these, and would cost a second format of each with its pieces to be written at a commit, and a read of the disk or more
  for each rule that comes: a model that adds a thousand rules would wait for a thousand reads. If a machine is ever to have so many rules that this counts, the containers have one place where another
  kind can be put under them.

**Packed containers** (`memoria/ee/packed.hpp`), which stand on others of their kind as those of `over.hpp` do:

- **`OverIds`**, a set of numbers in order: chunks of 65,536 by the upper bits, each a sorted array of 16-bit numbers, the first eight within the chunk, or a bitmap once that is smaller. Two bytes a
  number, and an eighth of one in the densest. One of up to eight numbers near to each other takes what one node of a `std::set` does.
- **`OverFlat<V>`**, a hash table by a number with its elements in one array: 1.3 to 1.9 times their size, no node for each. A reference is good till the next insertion.
- **`Few<T, N>`**, a few plain things that do not change: within, or in an array of the exact size.
- **The edges** (`circuit/lib/edges.hpp`): a record for each, with the pattern, the number it begins at, its own, how many rules go through it, and where its constants are; and two tables of the
  records' places, by the hash of what an edge is and of its number. An edge is compared with the record, there is no string.

**A rule** has in memory its number in the circuit, its phase, its head, how many times it is there, its file, line and column, two flags, and the relations that it reads, four bytes each, with
whether it rests on them and whether a negation or an aggregate reads them. The checks of a new rule walk over these, from relation to rule and on, so they stay. The text, `ee::pack` of the rule as
it was read, is there or on the shelf.

- **Where it is read from.** Who opens a machine may give, besides the shelf, a way to get a shelf of the last commit at any time: `MachineState::open(shelf, machine, between)`. `StoredMachine` gives a
  snapshot, made when the first text is asked for after a commit. The texts of an opened image are not kept; those of rules that came since are in memory until an image has them.
- **Who reads.** A rule that goes, for `back` and the notes; a rule that has to be put in another way, when a state gets a version or a relation on demand a form; `Machine::rule`, for `why` and the
  texts of diagnoses; `sys_rule`, all of them once some rule asks for it. No step.
- **An error of the disk** is an error of whoever asked. A change of rules reads what it needs before it changes anything, and has it till its end, so that what it did can be taken back without
  reading; a rule that was to go and cannot be told stays. Where that is not so, the machine says that it is of no use.
- **A type** has the texts in memory, once for all its machines.

## 13. Laws and steps of stage 3

- **C1. The packed containers** say what those of `std` do, over any history, one on another too.
- **C2. A machine says the same** with its texts on the shelf and in memory: S1 to S3 of [datalog-state-design.md](datalog-state-design.md) run on machines that read theirs.
- **C3. A step reads nothing from the shelf**: counted by the test's shelf.
- **C4. An error of the shelf** at any read leaves the machine as it was, or says that it is of no use: one of the two, never another answer.

| Step | What | Bytes a rule, 100,000 rules: made, opened from a file |
|---|---|---|
| | before | 2,370, 2,796 |
| S3a | `OverIds`, `OverFlat`, `Few`: the sets of a relation's rules, the program's bookkeeping, the numbers of rules | 1,628, 2,056 |
| S3b | the edges | 1,380, 1,808 |
| S3c | a rule's description apart from its text | 1,028, 1,456 |
| S3d | texts read from the shelf | 1,028, 1,188 |


## 14. What came out of stage 3

`machine_memory_bench big RULES FILE` and `many`, `build/release`:

| | Before stage 1 | Before stage 3 | Now |
|---|---|---|---|
| bytes a rule, 1,000,000 rules, no store | 2,795 | 2,269 | 974 |
| the same, made in a store | 3,326 | | 764 |
| the same, opened from the store | 2,827 | 2,324 | 754 |
| bytes a rule, 100,000 rules, no store | 2,877 | 2,370 | 1,028 |
| the same, made in a store | 3,694 | 3,109 | 1,215 |
| the same, opened from the store | 3,362 | 2,796 | 1,188 |
| KB a machine of 1, 100, 1,000 rules | 4,693, 4,898, 6,835 | 122, 333, 2,264 | 118, 205, 1,031 |

- **The store's cache** is in these numbers, up to 64 MB of it (`cache_mb`), the same whatever the rules: 640 bytes a rule with 100,000 of them, 64 with a million.
- **Opened from a store, a million rules** take 0.75 GB: what a step reads and the numbers of section 12, without the texts, which are 270 bytes a rule.
- **A step** has the instructions it had: the medians of `machine_bench`, `rules_bench`, `recursion_bench` and `views_bench` are within 0.6 %, one view of theirs 1.6 %; the 90th percentile of a step of `rules_bench` with
  100,000 rules is 2.4 % more. It reads nothing of the store (C3).
- **A rule added** is 1 to 6 % less than after stage 2 (`machine_bench`), a program's load in `rules_bench` 7 % less, an open of 100,000 rules 8 % less, 12.75 G → 11.73 G.
- **A text in the file** costs 7,700 instructions more than one in memory: 20.5 K to tell a rule, not 12.8 K; 217 K to take one away, not 199 K (`machine_store_bench`), with the block in the cache.
- **`machine_store_bench`'s event** goes up and down between the steps of this stage, 417 K to 501 K with 100,000 rules, the same in each run of one binary. It is glibc: how it joins the chunks that an
  open has freed (`unlink_chunk`, by perf), not what the machine does.

What is not done: `sys_rule` holds the texts of all rules once some rule asks for it, for they are its rows then. The numbers and descriptions of rules stay in memory, some 500 bytes a rule with the
network's tables (section 12 says why).
