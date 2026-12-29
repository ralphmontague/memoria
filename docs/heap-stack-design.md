# A stack in the heap

**Status:** 2026-12-28. That it has to be is decided **(user)**: a walk as deep as its data does not belong on the system's stack; it needs a container that can be a stack for C++. That it has a limit unless asked otherwise, too **(user)**. HS1 is built; HS2 is Logos's to accept.

## 1. What for

A document of Writ, a JSON text, a value of Reeve can be nested to any depth, and who sends it chooses how deep. We walk them by recursion, so the depth is paid in the stack of the thread or of the fiber:

| the walk | where | its limit now |
|---|---|---|
| the check of an image, its copy, comparison and text | Logos, `src/writ` | 4096 levels, about 300 bytes of stack each |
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

`take` and `give_back` are all that it needs. `make<T>(..)` and `drop(t)`, an object in it, are made of them.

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

So a call costs 160 to 190 instructions more than the machine's own. The check comes out cheaper than it is, since frames that stay where they are make the path to a fault for nothing: each has its step and a pointer to the one below. All three gave the same fault, or none, for 80,000 spoilt images. An image of a hundred thousand levels was checked on a thread with a stack of 64 KB, where the recursion ended the process; one of three hundred thousand was refused at the usual limit.

`benchmarks/heap_stack_bench`, the sum of a tree's values, instructions a node with GCC 16, `-O3`:

| tree | recursion | `Deep` | by hand |
|---|---|---|---|
| one node | 34 | 359 | 248 |
| 4 in one another | 30 | 229 | 98 |
| 1000 in one another | 29 | 188 | 50 |
| 6 levels of 5 | 29 | 185 | 48 |

Where 160 instructions a level are too many, the frames can be made by hand with `make` and `drop`; JSON's parser needs one bit a level, whether it is in an array or in an object.

## 6. Whose it is

Writ is Logos's, and is used without Memoria. The header needs nothing but the standard library, so that Logos can have it as its own. Memoria keeps one too, as its minimum of Logos does not have it. When it does, Memoria's becomes the name of theirs.

## 7. Steps

1. **HS1 (built).** The container, `Deep`, the laws as tests (`tests/unit/heap_stack_test.cpp`), a benchmark.
2. **HS2.** Writ (Logos): the check, the copy, comparison, text; `kCopyMaxDepth` goes, and a limit in bytes comes for it. Until then a document of more than 4096 levels is refused as now, and Memoria's fibers have room for as many.
3. **HS3.** Memoria's walks of the table above, one at a time, each with its costs before and after. Then the limits of depth go. PostgreSQL's error for a value that is too deep, `54001`, stays for one that takes too many bytes.
4. **HS4.** To be decided: the SQL compiler.

Destructors are walks too: a value of Reeve that holds a value that holds a value is destroyed by recursion. HS3 looks at each.
