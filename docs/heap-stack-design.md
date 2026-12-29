# A stack in the heap

**Status:** 2026-12-28. That it has to be is decided **(user)**: a walk as deep as its data does not belong on the system's stack; it needs a container that can be a stack for C++. That it has a limit unless asked otherwise, too **(user)**. HS1 and HS3 are built; HS2 is Logos's to accept.

## 1. What for

A document of Writ, a JSON text, a value of Reeve can be nested to any depth, and who sends it chooses how deep. We walk them by recursion, so the depth is paid in the stack of the thread or of the fiber:

| the walk | where | its limit was |
|---|---|---|
| the check of an image, its copy, comparison and text | Logos, `src/writ` | 4096 levels, about 300 bytes of stack each (it is so still) |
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

Writ is Logos's, and is used without Memoria. The header needs nothing but the standard library, so that Logos can have it as its own. Memoria keeps one too, as its minimum of Logos does not have it. When it does, Memoria's becomes the name of theirs.

## 7. Steps

1. **HS1 (built).** The container, `Deep`, the laws as tests (`tests/unit/heap_stack_test.cpp`), a benchmark.
2. **HS2.** Writ (Logos): the check, the copy, comparison, text; `kCopyMaxDepth` goes, and a limit in bytes comes for it. Until then a document of more than 4096 levels is refused as now, and Memoria's fibers have room for as many.
3. **HS3 (built).** Memoria's walks of the table above; see 8.
4. **HS4.** To be decided: the SQL compiler.

## 8. Memoria's walks (HS3)

| the walk | how | its limit now |
|---|---|---|
| JSON's parser, `json_strip_nulls` | a loop, `HeapFrames` | 64 MB: about two million levels |
| arrays out of JSON | the number of dimensions is found first, by a loop; the rest goes as deep as the type | 6 dimensions, PostgreSQL's |
| a value of Reeve as JSON, `==` | a loop, `HeapFrames` | 64 MB; the text 1 GB, `54000` |
| a value to a schema's (`x as Tree`), out of a service's texts, the queries in it read | `Deep` | 64 MB |
| a value to an actor's message and back | a loop, `HeapFrames` | 16 MB written, 64 MB read |
| a value to a service's document and back | `Deep` | 4096 levels, Writ's |
| **the end of a value** | a list of what nobody holds any more, `Gone` in `reeve/value.hpp` | none, and it takes no memory |

What is too deep is `54001` everywhere. A `jsonb` is a document of Writ and has 4096 levels, `54001` too, and so have the walks over one that are recursions still (`lib/types/jsonb.cpp`, `lib/exec/json_ops.cpp`, `lib/types/dense_key.cpp`): they follow with HS2.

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
