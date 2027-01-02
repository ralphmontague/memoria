# A stack in the heap

**Status:** 2026-12-28. That it has to be is decided **(user)**: a walk as deep as its data does not belong on the system's stack; it needs a container that can be a stack for C++. That it has a limit unless asked otherwise, too **(user)**. HS1, HS2 (in Logos), HS3 and HS4 are built.

## 1. What for

A document of Writ, a JSON text, a value of Reeve can be nested to any depth, and who sends it chooses how deep. We walk them by recursion, so the depth is paid in the stack of the thread or of the fiber:

| the walk | where | its limit was |
|---|---|---|
| the check of an image, its copy, comparison and text | Logos, `src/writ` | 4096 levels, about 300 bytes of stack each; 64 MB of heap since HS2 |
| JSON's parser | `sql/lib/types/json.cpp` | 6400 |
| Reeve's values to a message and back | `sql/lib/reeve/wire.cpp` | 1000, and what the stack has left |
| a value of Reeve as JSON | `sql/lib/reeve/value.cpp` | 500 |
| records and arrays out of JSON | `sql/lib/exec/json_ops.cpp` | 1000, and what the stack has left |

Each limit is a guess about a stack that the code does not know. In Logos the guess was wrong: its fibers had 256 KB, and a message of a thousand levels ended the process of whoever received it. Larger stacks for the fibers move the point and do not remove it, and a thousand fibers pay for it.

The depth of data has to cost heap, and its limit has to be bytes, which a server can count.

**Not here:** recursion whose depth is the program's own, such as the walk of a B+Tree. And that of the SQL compiler over a statement's text: PostgreSQL has a limit there too, and `stack_too_deep()` knows the stack that is left. It can follow, if the first ones prove good (HS4).

## 2. The container

`HeapStack` (`memoria/core/stack/stack.hpp`), memory that is given back in the opposite order of its taking:

```cpp
std::byte first[2048];               // on the caller's stack, or in an object of its own: a shallow walk allocates nothing
HeapStack stack(first, 64 << 20);    // at most so many bytes from the heap; 64 MB if not said

void* p = stack.take(size);          // null: past the limit, or there is no memory
stack.give_back(p);                  // the last one that was taken
```

It takes chunks from the heap, each twice as large as the one before, up to 1 MB. A chunk never moves, so a frame can point into the one below, as frames of C++ do. One chunk that is empty stays, or a walk that goes to and fro over a border would allocate at each step.

**There is always a limit**, 64 MB if the caller gives none. `HeapStack::NoLimit` has to be written. The system's stack ends a recursion without an end after 8 MB; a stack in the heap without a limit takes the machine's memory, and one did: 113 GB in a minute, from a test of five levels (see 3).

`take` and `give_back` are all that it needs. `make<T>(..)` and `drop(t)`, an object in it, are made of them. So is `HeapFrames<F>`, for a walk that is a loop with a structure for each level: `push(..)`, false at the limit, `top()`, `pop()`, `empty()`; it has a `HeapStack` and room for eight frames in itself, and destroys what is left in it, the last one first. Declare it `[[indeterminate]]`, or C++26 fills that room with zeros at each use.

## 3. Functions with their frames in it

A walk by hand, with a loop and a structure for each frame, is easy to get wrong when a function has twelve places where it calls itself; the check of an image has as many. C++ makes such structures itself: a coroutine's frame. So the second part is a type of result:

```cpp
Deep<Expected<int>> depth_of(HeapStack& stack, const Node& n)
{
    int most = 0;
    for (const Node& c: n.children) most = std::max(most, co_await co_await depth_of(stack, c));
    co_return most + 1;
}

std::optional<Expected<int>> r = depth_of(stack, root).run();    // none: the stack's limit was reached
```

It reads as the recursion that it is. The frame of each call is taken from the `HeapStack` that is its first parameter (the first after the object, for a member). `co_await` of a call runs it and gives its result. `co_await` of an `Expected` gives the value, or ends the function with the error, as `LOGOS_TRY` does, which cannot be used here since it says `return`.

- **The system's stack stays as it is** at any depth. A call returns to one loop, in `run()`, and that resumes the callee. The other way, a callee resumed by its caller's last jump, is cheaper, and stands on the compiler's making a jump of a call; GCC does not without optimization, nor under sanitizers.
- **At the limit nothing goes on.** The frames are destroyed from the last to the first, with their locals, by a loop: destroying the outermost one would destroy the next one in it, and so on, on the system's stack again. `run()` gives nothing. A function does not see it, as it would not see the end of the system's stack.
- **A frame goes as soon as its caller has the result**, not at the end of the caller's expression, where C++ would destroy it. A caller that ends with an error never comes to that end: it kept the frame, its own caller kept it, and in the end all of them were destroyed one within another, on the system's stack. HS1 had this mistake; a sanitizer's larger frames showed it in HS3.
- **No `co_await` after `?`, `&&` or `||` in a statement.** GCC 16.2 compiles `co_return n ? co_await f(s, n - 1) : 0;` so that the call is made with `n == 0` too, and only its result is not used; the same in the conditions of `while` and `for`. It needs nothing of ours to show, and clang 22 is right. The recursion then has no end. Use `if`. `scripts/check-deep.py` finds such places in the sources, and is a test of L1 (`unit.heap_stack.sources`).
- **Objects made by `make` have no owner.** At the limit the frames are destroyed, and what they made by `make` is not, unless a local's destructor drops it.
- **A function that does not call itself for most values** should look at them before the call, in a plain function. That is where the time goes: see 5.

## 4. Laws

- **S1.** What was made last is destroyed first, also when an error or the limit ends the walk.
- **S2.** An object stays where it is from `take` to `give_back`.
- **S3.** The use of the system's stack does not depend on the depth.
- **S4.** What is held from the heap is at most eight times what is in use and 12 KB, whatever was in use before; and never more than the limit.
- **S5.** A walk that fits into `first` allocates nothing.
- **S6.** A function gives the same as the recursion that it was made of.

## 5. Costs

Tried with the check of an image, Logos's `check_image`, in three forms: as it is; the same recursion, with the path to a fault made when there is one, not at each step; and that one with its frames in the heap. Instructions, clang 22 and GCC 16, `-O2`:

| image | as it is | path at a fault only | its frames in the heap |
|---|---|---|---|
| an empty array | 585 / 575 | 621 / 613 | 756 / 790 |
| 4 arrays in one another | 2685 / 2390 | 1626 / 1642 | 2223 / 3011 |
| 4000 of them | 4.05 M / 3.64 M | 2.58 M / 2.59 M | 3.21 M / 3.37 M |
| 1000 rows of 4 arrays | 5.11 M / 4.63 M | 3.23 M / 3.22 M | 4.01 M / 4.27 M |
| the description of the tests' services, 20 KB | 806 K / 733 K | 498 K / 497 K | 596 K / 576 K |

So a call cost 160 to 190 instructions more than the machine's own (and 13 more since a frame goes at once, see 3). The check comes out cheaper than it is, since frames that stay where they are make the path to a fault for nothing: each has its step and a pointer to the one below. All three gave the same fault, or none, for 80,000 spoilt images. An image of a hundred thousand levels was checked on a thread with a stack of 64 KB, where the recursion ended the process; one of three hundred thousand was refused at the usual limit.

`benchmarks/heap_stack_bench`, the sum of a tree's values, instructions a node with GCC 16, `-O3`:

| tree | recursion | `Deep` | by hand |
|---|---|---|---|
| one node | 33 | 384 | 248 |
| 4 in one another | 30 | 258 | 98 |
| 1000 in one another | 29 | 219 | 50 |
| 6 levels of 5 | 29 | 216 | 48 |

Where 190 instructions a level are too many, the frames can be made by hand with `make` and `drop`; JSON's parser needs one bit a level, whether it is in an array or in an object.

**What instructions do not show** (Logos found it, with `check_image`): S4 gives chunks back as a walk returns, and glibc gives those of 128 KB and more back to the system, so that the next walk faults the pages in again. A walk of `Deep` functions 4000 levels deep takes 47 ns a level there and 94 page faults, one of 1000 levels 17 ns; one stack kept for all walks does not help. Memoria's programs have an allocator of their own, which keeps the pages: 400 conversions of a value 4000 schemas deep, in msql, have 600 faults together. So nothing is changed for it here.

**A frame's size** with GCC 16 grows with each place that has a `co_await` and with the locals of every branch, which it does not lay over one another: about 1 KB for a function with nine calls, 0.3 KB when they are made one. That is what a limit in bytes is divided by.

## 6. Whose it is

Writ is Logos's, and is used without Memoria. The header needs nothing but the standard library, so that Logos can have it as its own. Memoria keeps one too, from before Logos had it.

## 7. Steps

1. **HS1 (built).** The container, `Deep`, the laws as tests (`tests/unit/heap_stack_test.cpp`), a benchmark.
2. **HS2 (built in Logos, 2026-12-28).** Writ: the check, the copy, comparison, text; a limit in bytes in place of 4096 levels.
3. **HS3 (built).** Memoria's walks of the table above; see 8.
4. **HS4 (built).** Documents of Writ and `jsonb`, on HS2; see 9.
5. **HS5.** To be decided: the SQL compiler. Its parser is done (2027-01-01), see 10.

## 8. Memoria's walks (HS3)

| the walk | how | its limit now |
|---|---|---|
| JSON's parser, `json_strip_nulls` | a loop, `HeapFrames` | 64 MB: about two million levels |
| arrays out of JSON | the number of dimensions is found first, by a loop; the rest goes as deep as the type | 6 dimensions, PostgreSQL's |
| a value of Reeve as JSON, `==` | a loop, `HeapFrames` | 64 MB; the text 1 GB, `54000` |
| a value to a schema's (`x as Tree`), out of a service's texts, the queries in it read | `Deep` | 64 MB |
| a value to an actor's message and back | a loop, `HeapFrames` | 16 MB written, 64 MB read |
| a value to a service's document and back | `Deep` | 4096 levels, HRPC's |
| **the end of a value** | a list of what nobody holds any more, `Gone` in `reeve/value.hpp` | none, and it takes no memory |

What is too deep is `54001` everywhere. For a `jsonb` see 9.

**Found on the way:**

- A program of Reeve that put a value into a value a million times, `a = @[$a]`, ended the process, whoever ran it: the value was destroyed by recursion. Documents, functions that hold functions, queries of queries did the same, and so did `==`. An object that nobody holds needs its count no more, so the list goes through the place where the count was.
- `x as Tree`, for a schema that has itself in it, had no limit at all.
- A message to an actor could be written with more than 1000 levels and not read: it was sent, and reading it failed, `XX001`. What is written has a quarter of the reader's bytes now, and a level takes the reader at most twice as many as the writer.
- `"${a}"` of a value with one part in many places, `a = @[$a, $a]` forty times, asked for as much memory as there is; its text has a limit now.

**Costs**, instructions before and after (build/release; `benchmarks/json_bench`; the others by `perf stat` of msql and msqld, a list of a hundred documents of four fields, one of them a list and one a document):

| | before | after |
|---|---|---|
| JSON's syntax, a small document | 2905 | 3094 |
| 1000 rows, 86 KB | 2.93 M | 3.06 M |
| 1000 arrays in one another | 145 K | 175 K |
| `jsonb` in, 1000 rows | 36.59 M | 36.74 M |
| `list as [Item]`, a document | 11344 | 8489 |
| its text | 5415 | 4879 |
| `==` | 1391 | 1542 |
| made and destroyed | 3199 | 3331 |
| a call of a service over HRPC | 121.2 K | 122.8 K |
| a call with the list as its argument and its answer | 7.97 M | 8.23 M |

`as` is cheaper since the place of a value in its document, `kids[0].name`, is made a text only for an error, as `wire.cpp` did already.

**Checked:** the parser against the one before it, 3.2 million random and spoilt texts, with handlers that stop anywhere: the same events, errors, places. The laws of the container for `HeapFrames` in `tests/unit/heap_stack_test.cpp`; values with hundreds of thousands of levels in `sql_json_test.cpp`, `sql_reeve_test.cpp`; 4000 levels to a service and back in `sql_reeve_services_test.cpp`, `ctest -R msqld.services`, `msqld.modules`.

## 9. Documents of Writ, and jsonb (HS4)

Status: built, 2026-12-29. Writ (Logos, HS2) checks, copies, orders, hashes and prints a document on a `HeapStack` below its first 64 levels: 271 bytes a level in the check and in the copy. So 4096 levels are no limit of Writ's any more, and Memoria has rules of its own:

1. **What is written can be read.** A document's image is made with 16 MB for the walk, 61 thousand levels (`WritWriteStack`, `writ_image()`); all that read it have 64 MB. So a walk over an image that was checked does not end for its depth, and the order and the hash of one, which have no way to tell of it, need none.
2. **A `jsonb` has the same limit**, not 4096 levels; past it `54001`, wherever it is made: from a text, by `||`, `jsonb_set`, an aggregate.
3. **Memoria's walks over a `jsonb`** are loops with `HeapFrames`, or `Deep` where a level does much: its text, `jsonb_pretty`, the hash, `@>`, the size of a key, the entries of a GIN index, `jsonb_set`, `jsonb_strip_nulls`, a path's `**` and its ids of `keyvalue()`. The image has been checked, in frames larger than theirs, so they have no limit of their own.
4. **What grows with the square of the depth is limited in bytes**, `54000`: the text of `jsonb_pretty`, four spaces a level, 1 GB; what a path gives, where `$.**` has each level with all below it, 1 GB, and 256 MB in one `jsonb`.
   **A `jsonb` is a tree.** A value that a path gave twice was kept once, and thirty rounds of `jsonb_path_query_array(x, '$[0,0]')` made a document of 2 KB whose text, hash and `@>` had no end. It is there twice now, so a `jsonb`'s bytes tell of what a walk over it costs.
5. **HRPC keeps 4096 levels**, a rule of the protocol for both sides ([hrpc-transport.md](hrpc-transport.md)), whatever Writ copies: `MAX_DOCUMENT_DEPTH`. It was Writ's limit that made it hold; the session says so itself now, when it packs a message and when it checks one.
6. **A key of a container** (`WritKey`) stays within 4096 levels: it is a tuple of values.

**Costs**, `instructions:u`, `build/release`, `benchmarks/json_bench`, before and after, both on Writ after HS2:

| | a small document | 1000 rows, 86 KB |
|---|---|---|
| `jsonb` in | 31.2 K, 31.1 K | 26.4 M, 26.3 M |
| its text | 9446, 9452 | 8.35 M, 8.23 M |
| its hash | 6867, 7198 | 5.78 M, 6.02 M |
| `@>` of itself | 20.0 K, 18.5 K | 2.08 G, 1.93 G |
| `jsonb_pretty` | 12.3 K, 12.3 K | 10.5 M, 10.4 M |
| `jsonb_strip_nulls` | 24.8 K, 25.7 K | 21.1 M, 21.8 M |
| a GIN index's entries, `jsonb_ops` | 18.5 K, 19.1 K | 23.1 M, 23.7 M |
| `jsonb_path_query_array(x, '$.**')` | 37.2 K, 49.3 K | 24.5 M, 53.9 M |

The last one has each value as often as the path gives it now, and so it costs the square of the depth: 3.1 M and 817 M for 1000 arrays in one another.

**Checked:** `sql_json_test.cpp`, on the three stores: 50,000 levels through every walk of 3, what has the square of its levels, values given twice, `@>` against its definition. Random documents through the same walks in a build with ASan and in an ordinary one, with the same answers. 4000 levels to a service and back with ASan too, where 100 were as many as its larger frames let.

## 10. The parsers of SQL, Datalog and jsonpath

*2027-01-01, built. Logos's ADR 0070.* `peg_gen_cpp` makes each rule that can come to itself a coroutine now, with its frame on a stack in the heap. A parse takes the system's stack for one frame, however deep the text nests, and 64 MB of frames at most; `nested_too_deep()` tells that from a syntax error.

So `check_nesting()` is gone. It read each statement before the parser, and refused more than 200 levels or what a measured table said would not fit the stack that was left: 24 kB for a parenthesis, 49 kB for a `CASE`. Two hundred parentheses are no error any more.

**What comes after the parser still recurses** (HS5): the lowering, the binder, the planner. Each function of them that calls itself asks `stack_too_deep()`, and `54001` comes from there: after some hundreds of levels, and by the stack that there is. The estimate had hidden that some did not ask. 20,000 parentheses around a `JOIN` ended the process without it. In the lowering they are `table()`, `group_elem()` (`GROUPING SETS`), `json_table_cols()` (`NESTED`), `stmt()` and `field_assignment()` now, by way of one `Lower::deep()`; the arrays of a type are a loop.

Datalog's and jsonpath's own counts stay, 200 levels and 4000 operators: what runs after their parsers relies on them.

**Checked:** `sql_system_review_test.cpp`, `AllThatNests`: 41 ways to nest a statement or to make a long chain of it, up to 20,000 levels, on a fiber of 8 MB and on one of 1 MB. None ends the process, and the session goes on.

**Costs**, `instructions:u` of one parse, the texts of `sql_bench prepare-*`, the two generated parsers with the flags of `build/release`, before and after:

| | point | insert | update | join3 | view | a wide `CREATE TABLE` |
|---|---|---|---|---|---|---|
| a parse | 34.5 K, 50.6 K | 20.1 K, 32.2 K | 35.6 K, 50.5 K | 152 K, 205 K | 56.0 K, 81.4 K | 400 K, 485 K |

That is 2 to 7 µs for a statement that is seen the first time; one that a session has the plan of is not parsed (C2 of [sql-plan-cache-design.md](sql-plan-cache-design.md)).
