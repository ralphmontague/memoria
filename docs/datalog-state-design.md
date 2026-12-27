# The machine's state in a store (M6, K8)

**Status:** 2026-12-26, decided under the standing instruction, built. It continues [datalog-reasoning-design.md](datalog-reasoning-design.md) (section 6, K8),
[datalog-events-design.md](datalog-events-design.md) (`circuit::Machine`) and [datalog-overlays-design.md](datalog-overlays-design.md). For the views' circuit the same was
done as V-e ([sql-datalog-views-design.md](sql-datalog-views-design.md), 17), whose format of tables is used here too.

Nothing here is about actors ([datalog-operation-design.md](datalog-operation-design.md)): there is no queue, no fiber, nobody who turns the loop. It is what that document lacks in "After a crash": saving and restoring.

## 1. The question

A `Machine` lives as long as its process. Its rules, states, timers and partial matches are in memory, and a model that keeps its body there loses it when the server stops. A view's circuit may be
lost: it is computed from tables. A machine's states and timers are not computed from anything that is kept, so here the store has the only copy.

What is asked:
1. After an open the machine **is what it was** at the last commit: rows, rules and their numbers, timers, events that wait, time, what each phase saw last. Not only equal in its answers now, but in all steps after.
2. **A commit costs by what was given**, not by the state, nor by how many rules there are.
3. **An open costs less than the work** that made the state.
4. A crash at any time leaves the last commit.
5. A new build of the program must not lose a machine.

## 2. Two parts: an image and a record

**The record** is the list of what was done to the machine, each call that was taken: declarations, rules in and out, rows in and out, steps with their times, `back`, `take_back`. A replay of it gives the
same (law L9: the machine is a function of its inputs). A commit appends to the record. For a step made by one event that is some twenty bytes.

**The image** is the state at the end of one step: the circuit's tables, the rules, the machine's own memory. It is written now and then, and the record begins anew after it. An open reads the image and replays the
record.

V-e has a journal of what steps *added to the tables*, 260 bytes a step of `join`, and a machine could have one. The record was taken in its place:

| | rows that a step added | what was given |
|---|---|---|
| a commit | all tables' new rows, and the machine's own memory in each commit, or a journal of it too | what was given |
| an open | merges rows | makes the steps again |
| who must be told | each place that changes something between steps | the calls of `Machine`'s interface, some ten |
| other uses | none | the steps themselves: what L9 replays, what D13 calls the record of steps |

The price is that an open works as long as the steps since the image did. So the image is written when that work has grown (section 5).

A view cannot do so: its inputs are the tables' changes, which are gone when the store is opened.

## 3. Whose numbers

The image has cells, and cells have numbers in them: of symbols, records, patterns, edges, rules, relations. All are kept as they were:
- symbols and records by number (V-e);
- edges and patterns by **names**, 128 bits of what each is (V-e). The rules come again, and each edge gets the number that its name had;
- the circuit's relations, the machine's hidden ones too, are declared again in their order, so that a number is the same one;
- rules of the user have the numbers they were given.

The record has **no such numbers**. A replay may give a new symbol another number than it had: the numbers that are free, and when a sweep comes, are not in the image. So the record's rows are values: numbers, texts,
records by their fields. It can be read without the image, by another build too.

## 4. What the machine is made of

| Part | In the image | After an open |
|---|---|---|
| what was declared, and the hidden relations | yes, in order, with their stages and budgets | declared again |
| a rule | its text packed, its file, phase, times, and what `look_at` found out | put into the circuit again, in the forms and versions there are |
| the machine's own rules (versions, watches, `sys_unanswered`) | no | made from the relations they are of |
| states wished, events and timers that wait, what a phase saw, the reflected rows | yes | as they were |
| which rules fill and read a relation, marks, suspects | no | from the rules |
| the circuit's tables that do not follow from others | yes (V-e) | as they were |
| a recursion that was cut: rows by level, changes put off | yes | as they were |
| history, limits, suppositions | no: how a machine is used is told by who opens it | the history begins anew |

Everything that a commit may meet is between steps. **An image is made at the end of a step**, where nothing given waits in the circuit. If something was given since, it is taken back, the image is made, it is given again,
and it is the first of the new record.

Two things may wait in the circuit even so:
- **Rules of the machine's own that came with something refused.** A rule that is refused, or taken back, leaves the versions and the sights that were made for it: they are kept for the next that asks. Their edges have not had a step
  yet, and the image names them. After an open the first step does not take them (`Circuit::hold_edges`): the record's replay brings them again, as they came.
- **A removal**, of a rule or of a form that nobody asks any more. An image that does not have to be made now is put off to the next step, which settles it. One that has to be (a first one, or a `back` past the last) is marked, and the open derives
  the rows anew, by section 7's way: 1 of 1646 opens in the law's histories.

**A rule's number in the circuit's program** is not the user's, and may change under it: the rules come again in the order of their numbers, not in that of their coming, and a rule that turns out to be part of a recursion later has another form
than it had. `Circuit::renumbered` tells which, and the program and the machine follow it.

**Suppositions** are not written. What is done under one waits in memory till `keep`, and `drop` makes it go; a crash is a `drop`.

**`back`** is a call like others while the step it goes over is in the record. A step that is older than the image cannot be gone back over in a replay: then the commit writes a new image.

## 5. When an image is written

With the first commit; when the record has a `back` past the image; and when a replay would cost more than reading the image does, about: 16 for each row that the nodes put out since the image and 8 for each byte of the record are
counted against half of the image's bytes, and what is under a megabyte is let be (`MachineState::Settings`). The work of writing images is so a part, bounded, of the work of the steps, whatever the size.

An image costs by what is new in it:
- **tables**: sorted runs that never change; a run is written once (V-e);
- **rules**: a value each, by number: those that came or went;
- **texts** and **edges' numbers**: by pieces of 256, those that changed;
- the rest whole: the machine's own memory, the directory.

So a machine of a million rules that gets one more writes that one, not the million.

## 6. In the store

A container: a number, a value, `Multimap<BigInt, UTinyInt>`, as V-e has. The circuit's library knows it as a `Shelf`: values by number, in order; put, read a range, drop a range. All of a commit is in one transaction of the store. The views'
keeper has its shelf in the database's store. `dsl-engine/machine` has one in an OLTP store of its own, `StoredMachine`: a machine without a DBMS around it. A file that is no store, a store with something else in it, one that
another process has open, and a machine of another format are refused, each with its reason.

What the views' state and the machine's have in common is one code: `circuit/packed.hpp` (numbers, words, names as bytes) and `circuit/saved.hpp` (tables by runs, each written once; texts by pieces).

**Each value has a seal** (series 14, R1): four bytes more, a sum of its number and its bytes (`circuit::SealedShelf`). What reads the values trusts what they say, a rule's packed text and a pattern's number above all, so a damaged one is refused before
anything of it is used: "value 3 of kind 1 is damaged". Values that are missing between others are told by their numbers; the directory has the number of rules, of texts in use and of the newest rows, so that what was lost at a kind's end is told too. One loss is not seen: the
record's last value, whole. The machine is then that of the commit before.

| Kind | Values |
|---|---|
| directory | the format's number, the build's; the tables with their runs; sizes |
| program | what was declared, relations' stages |
| memory | the machine's own |
| rules | by number |
| numbers | of edges, of patterns, by pieces |
| texts | of symbols and of records, by pieces |
| rows | of runs |
| record | in the order it was made |

## 7. Another build

The build may translate a rule to other edges than the one that wrote the image, and the tables of partial matches are then of no use. A view is computed anew from its tables. A machine has what is needed for the same: the rules, and the relations that rules
do not fill, whose names do not depend on the build. So when the numbers are not as expected, the machine takes those relations' rows, and one step derives the rest. What is lost is that a recursion that was cut is then finished at once.
It costs no more than an open that uses the tables, if rules make few rows of a fact (section 10); a closure is made again.

The record is replayed after either.

If the **format** is another, the machine is refused, with a message that says so. Format 2 (2026-12-26, for machines of a type,
[datalog-memory-design.md](datalog-memory-design.md), 8) came with a way over: images in format 1 are read, and the next one is in format 2.

## 8. The interface

```cpp
// circuit/shelf.hpp: where a state is kept.
class Shelf { each(from, to, fn); put(number, bytes); drop(from, to); poll(); };

// circuit/machine_state.hpp
class MachineState {
    // The machine that is on the shelf into one that is new; false: there is none.
    Expected<bool> open(Shelf&, Machine&);
    // What was done to the machine since the last one that was committed, in the transaction that is about to be.
    Expected<void> write(Shelf&, Machine&);
    void done(bool committed);
};

// memoria/machine/stored_machine.hpp: one in an OLTP store of its own.
class StoredMachine {
    static Expected<std::unique_ptr<StoredMachine>> open(const std::string& path, const Settings&);
    bool is_new() const;
    Machine& machine();
    Expected<void> commit();        // durable when it returns
};
```

`mdatalog --steps` and `--mcp` take `--store FILE`. A model's machine is then there after its server was stopped: each call that changed something is on the disk before it is answered. The program that is named on the line is that of a new
machine; one that is there goes on with its own. The server's instructions tell the model that the machine was there before, with how many rules, and what is not kept: the history, the limits, what is supposed.

If the store cannot take a commit, the machine has gone on and its file has not. The next commit has all of it; a script stops, and a model is told so with the answer.

## 9. Laws

- **S1. An open changes nothing.** After any script, with a commit and an open put anywhere in it, all the machine is asked (`rows`, `actions`, `rule`, `why`, `why_not`, `ask`, `sys_*`, `wake`, notes) and all it says later is what the machine that was not closed says.
  `tests/circuit/state_test.cpp`: random programs with phases, events, timers, budgets, relations on demand, `back`, suppositions, what is declared later, a shelf that fails in the middle of a commit; `circuit.reopened.*`: each script of `tests/circuit/steps`, each line a process of its own.
- **S2. A crash is the last commit.** A copy of the store's file at any commit opens to the machine of that commit; `circuit.mcp_killed`: a model's session, whose server is killed as soon as it has answered, at each call.
- **S3. No filling.** In S1 the image was used, not section 7's way; and with that way forced S1 holds too, but for a recursion that was cut.
- **S4. A commit's bytes** do not depend on the number of rules.
- **S5. Damage is refused.** A state with bytes changed, cut, taken from another value, or lost is refused with a reason, or it is the machine that was written: 6,000 of them in `state_test.cpp`.

Two differences are not held to be such:
- **A relation on demand** leaves the rules of the forms it was asked in with the machine that was asked, for the next question. A question is no change, and is not in the record. So the closed machine holds fewer rows, and a limit on a step's work is met at another place.
- **A refused rule** is not in the record either, and the rows of `sys_unanswered` that it was the first to ask for begin at another step.

## 10. Costs

`benchmarks/machine_store_bench`: rules of two phases over events and states, each event meets 10 of them and changes a state; instructions of the process, `build/release`, the file in `/dev/shm`.

| | 10,000 rules | 100,000 | 1,000,000 |
|---|---|---|---|
| the machine made, in memory | 1.83 G, 0.2 s | 18.6 G, 2.3 s | 188 G, 22 s |
| the first commit | 0.62 G, 0.07 s | 7.3 G, 0.7 s | 92 G, 8.6 s |
| the image | 3.0 MB | 32.7 MB | 338 MB |
| an event: its steps | 477 K, 68 µs | 514 K, 102 µs | 536 K, 110 µs |
| its commit | 104 K, 27 µs, 21 bytes | 108 K, 25 µs, 21 bytes | 121 K, 27 µs, 21 bytes |
| an open | 1.26 G, 0.13 s | 12.7 G, 1.5 s | 129 G, 17 s |
| a commit with an image, after one more rule | 3 M, 1 ms | 8 M, 1 ms | 8 M, 1 ms |

- **A commit** is some 110 K instructions, nearly all of them the store's transaction, for 21 bytes of the record, four of them the seal.
- **The memory** of the million rules and what they match is 0.76 GB, 0.97 GB without a store, and the file has 690 MB. (The 9 GB that stood here were
  the process's, with the program's text and its parsed tree, 4 GB of them; [datalog-memory-design.md](datalog-memory-design.md).)
- **An image** after one more rule does not read the others.
- **An open costs by the rules**: 129 K instructions each, two thirds of what it takes to add one, for they are put into the network again; the parse and the checks are saved, and all steps that were made. With the rows derived again (section 7) it takes 121 G for the million, here, where rules make few rows of a fact.
  To read the network itself, not the rules, would make it a fraction of that. It is a format of its own, which each change of the network's structures would change too, so it waits till an open's time is in somebody's way.
