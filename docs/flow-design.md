# The dataflow: batches, nodes and their contract

**Status:** draft, 2026-12-25. Step K1 of [datalog-reasoning-design.md](datalog-reasoning-design.md)
(D4, D11), in detail. Built: the batch, five operators, their descriptions, the stranger,
arrangements, the symbol table. The graph comes with K2.

The library is `dsl-engine/flow` (`memoria::flow`). It knows Writ and nothing of the DBMS: no
SQL values, no stores, no Datalog. It is the part meant to be shared with Deem's engine after
the move to Logos.

## 1. The cell

A cell is a 64-bit word, and words compare as unsigned numbers. One comparison serves every type,
on every executor:

| Value | Word |
|---|---|
| integer (i64) | its bits, the sign bit flipped |
| float (f64) | its bits, all flipped if negative, else the sign bit flipped; -0 is 0; every NaN is one, after +infinity |
| symbol | its number in the engine's symbol table (section 6): equal texts, equal words; the order is not the texts' |

A float's equality and order are therefore total: NaN equals NaN, as in PostgreSQL and in a
Datalog relation, which could not hold a set of rows otherwise.

A row's **weight** is an i64: how many times it is derived, negative in a change that takes it
away. Sums and products of weights wrap at 2^64; a row would need that many derivations.

## 2. The batch

A batch is a Writ image: one segment, position-independent. Its root is an array of the header
(`ArrayU64`), the weights (`ArrayI64`) and each column (`ArrayU64`). The header is the first
object, so it is at the same offset in every batch (`HEADER_AT`), and a device that knows no Writ
reads the columns through it:

| Word | |
|---|---|
| 0 | the magic `MemFlow` and the version |
| 1 | the rows |
| 2 | the rows there is room for |
| 3 | the columns, without the weights |
| 4 | the weights' offset from the image's start |
| 5... | each column's offset |

`Batch::make(columns, capacity)` makes an empty one with the whole layout in place. Who fills it
writes the columns and then word 1: a processor, or a device through its bus. The same image is a
chunk on an edge (its capacity set by the receiver, used again) and a sealed batch of a memory
(its capacity its rows). `BatchView::open` checks the header against the image's size, as the bytes
may come from another executor.

**Sorted** means by all columns, first to last, equal rows made one and no weight 0. A batch in a
memory is sorted with its key's columns first.

## 3. The node

A node's description is a Writ document (`ir/flow.logos`), its columns named by position:

| Node | Ports | What it puts out |
|---|---|---|
| `Sort` | rows in any order | the rows sorted, consolidated |
| `Merge` | sorted batches | one sorted run |
| `Join` | left, right: sorted batches | for each two rows equal in the first `key` columns: columns of both, the weights' product |
| `Distinct` | a change of counts; the counts before | the rows that enter the set of those counted, weight 1, or leave it, -1 |
| `Extreme` | groups; sorted batches | each group's first row, or its last, of those there more than 0 times |
| `Select` | rows | the rows a condition holds for; columns, and columns computed |

`Select` holds a straight-line program: a register for each input column, then for each constant,
then for each operation, which reads two registers. No jumps, so it is a loop on a processor, a
kernel on a GPU and a pipeline on an FPGA. Operations: comparisons of words, `and`, `or`, `not` on
0 and 1, integer `+ - *` (wrapping), float `+ - * /`, integer to float. What can fail (an integer
division) or needs texts is not among them: that node stays in the engine.

**Running it** (`Node`): `push(port, image)`, `finish(port)`, then `pull(frame)` until it says there
is nothing more, then `reset`. `pull` fills the frame it was given and keeps its place. Images
pushed stay as they are until `reset`.

**The output's order is part of the contract.** The same images pushed in the same order give the
same rows in the same order whatever the frames' capacity, on any executor. That is what "bit for
bit" (L5) is checked by. With the input cut in other chunks, `Sort` and `Merge` give the same rows
still; `Join` and `Select` give the same after a `Sort`.

## 4. The stranger

`flow_stranger` (tests/flow) is another program. It gets a shared memory, which it maps at another
address, and commands of numbers only: a description's place, a port and an image's place, a frame's
place. It runs the nodes with the same library, but nothing of the engine's process is within its
reach: an address in an image, a table looked up on the side, a static would show at once.

## 5. Laws

- **B1. The word's order** is the value's, and a value comes back from its word.
- **B2. An operator equals its definition**: a reference on maps of rows, on random inputs with
  repeated keys, negative weights, all widths of values.
- **B3. L5**: any capacity of frames, and the stranger, give the same rows in the same order.
- **B4. An image is a valid Writ document** (`check_image`), and a header that lies is refused.

## 6. Arrangements and symbols

**An arrangement** (`Arrangement`, D4) is a relation or a memory kept sorted: the sum of the
changes given to `add`, each a sorted batch.

- **Young rows** are one sorted frame of 1,024 rows at most, which is of their size: 8 rows, 16 and so on, and
  none while there are none. A few new rows are put in at their places by moving the rest; more are merged
  into another frame, which takes its place. One that would be over 1,024 becomes a sealed run.
- **Sealed runs never change**, and have numbers: a device keeps a copy by the number. They are kept
  in levels by size, each twice the one below. Two runs of a level are merged into one, which goes
  to the level of its size; rows whose weights sum to 0 are gone from it.
- **A merge goes on a part at a time**: 4 rows of each level's merge for a row added, so it is
  done before the level gets another run, and no step waits for the largest. If it is not done,
  the third run waits for it; the answer is the same.
- So a relation of n rows is at most two runs a level, 2 log2(n / 1024) and the young frame. A
  join asks each.
- **Rows that cancel one another** would wait for the next merges, and nothing may ever come to the table again. So
  a table of at most 64 K rows of which over half take others back is merged whole at the end of the change. The
  rows that came pay for it, four rows merged for each, so it is not done again and again; and a larger table
  is left to its levels, for no step may wait for it.

**What a thread keeps** (`memoria/flow/spare.hpp`). Frames, and the room that nodes work in, are the thread's, not the
table's or the engine's: thousands of engines may wait in a process, and few run at a time.

- **Frames** of 8 to 1,024 rows, by columns and size: `take_frame`, `give_frame`. A thread keeps 4 MB of them at most;
  when there are more, others go in turn, whatever their size.
- **A room** is words to work in, taken by a node for one `pull`, or, where it holds something from one to the next,
  till `reset`: the registers of a `Select`, a sort. So nodes may take turns in one thread, a step that is
  interrupted holds what it needs, and one that is not running holds nothing.
- **What is taken in one thread may be given back in another.** It is memory of its own, and an engine goes on wherever it is
  called. A thread's end frees what lies in its store; what somebody gives back after that is freed at once.

**The symbol table** (`Symbols`) gives a text its number. It grows with what comes in, so it is swept
between steps, when it has doubled since the last time: the owner marks the symbols' columns of
all its runs, and the numbers in none of them are free for other texts. The engine that knows
which columns are symbols does the marking.

Laws: **B5**, an arrangement is the sum of its changes, its runs sorted, those with numbers
unchanged, their count bounded; **B6**, equal texts have one number, and a sweep frees what is not
marked and nothing else; **B7**, an arrangement takes the memory of its rows, and nodes that take turns, in one thread
or in several, give what each gives alone. A mark of a word that is no symbol's number is passed over, so an owner
that does not know a column's kind marks all of them and keeps a little too much.

## 7. Costs

`benchmarks/flow_bench N`, `build/release`, 2026-12-25: rows of three columns (two integers, a
symbol) at random, instructions a row (perf's counter around the operator), and the time in ns.
The hash store is today's Datalog relation, the first column batch the prototype of
[sql-engine-design.md](sql-engine-design.md), 5.4.

| | 100,000 rows | 1,000,000 rows |
|---|---|---|
| build: hash store | 292 (35 ns) | 275 (48 ns) |
| build: first column batch, no texts in it | 846 (146 ns) | 966 (249 ns) |
| build: `Sort`, frames of 4,096 | 168 (15 ns) | 201 (37 ns) |
| merge: first column batch | 206 (18 ns) | 206 (32 ns) |
| merge: `Merge`, frames of 4,096 | 75 (7.6 ns) | 75 (7.0 ns) |
| join: hash store, its index built with it | 471 (106 ns) | 470 (215 ns) |
| join: `Join` of two sorted batches, few matches | 73 (7.1 ns) | 72 (6.4 ns) |
| join: `Join`, a row put out | 56 (3.8 ns) | 56 (3.5 ns) |
| an arrangement of all rows made a row at a time | 1,768 (154 ns) | 2,068 (166 ns) |
| one row joined with it | 3,047 (438 ns) | 4,444 (1026 ns) |
| symbols: a text, two in three new | 296 (34 ns) | 321 (59 ns) |
| symbols: a known text | 213 (24 ns) | 217 (54 ns) |
| `Select`: two conditions and a sum | 27 (1.9 ns) | 15 (1.7 ns) |

- **A sorted batch is now cheaper to build than the hash store.** The columns of a key are packed
  into one word by their values' ranges, with the row's place below them, and sorted by digits.
- **A row pulled by frames costs what the operator alone does**: the contract is not seen in it.
- **An event is not a batch.** `sorted()` of one row costs 3,400 instructions, most of it the making
  of an image. A row added to an arrangement costs about 2,000 over its life, merges included.
- **A join of one row asks each run**: about 500 instructions for one of a million rows. A hash
  table is asked once; this is the logarithm that D1 of the engine's design speaks of. If K2's
  measures show it to matter, larger steps between levels make it smaller, for more work in merges.

The header gives each column's offset, so columns at multiples of 64 bytes change no format. The
processor's loops do not ask for them; the first device that does will be the measure.

## 8. Next

The graph: nodes, edges and epochs as one description. It comes with K2, whose circuit is the
first to need it.
