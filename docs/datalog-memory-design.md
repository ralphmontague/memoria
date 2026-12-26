# The memory of machines

**Status:** stage 1 built 2026-12-26 (sections 1 to 3). Stage 2, one network for all machines of a type, and stage 3, what a step
does not read kept in the store, come next.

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
