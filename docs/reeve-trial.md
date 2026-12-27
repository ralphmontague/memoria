# Reeve on paper: two trials

# The first trial

**Status:** done 2026-12-26. What came of it is in [reeve-design.md](reeve-design.md) and [reeve-brief.md](reeve-brief.md); the user has agreed, 2026-12-26.

## How it went

Three models (Opus, Sonnet, Haiku) got the brief as it was at `c0385593c`, some 1,100 words and six programs, and two sets of three tasks. Six runs, each with one set, 18 programs. They were told to read nothing else, to mark guesses in the code, and to write down where the
brief was silent. The tasks, the programs and the notes are in [reeve-trial/](reeve-trial/).

What was checked, and how:

- **The rules by the real engine.** The rules of the six actors and six rule sets, with declarations made from the program, went through `mdatalog` of `096425990`. Types of rule sets' columns were set by the script.
- **The word `sql`, comments and literals** by a script.
- **The rest by reading**, by the author of the language. There is no compiler, and SQL was not run.

So this says whether the language can be learned from two pages. It does not say that the programs work. All three models are of one family.

## What held

- **`sql` before all SQL**: some 220 uses, not one forgotten.
- **Rules**: eleven of the twelve pieces were taken by the engine once a relation called `contains` had another name (below). The twelfth cancels an action from a rule, which the brief promises and the engine does not have.
- **Relations as values** were used by all, with other relations and rule sets as parameters. Nobody fell into the trap of a query that is read later than it is written; two runs used `keep` where rows are needed several times.
- **`retry` and `once`** were chosen with reasons, and all three charged the fee with `once` and handled `unknown`.
- **Two services at once** became two actions and a state that waits for both answers, in all three. Nobody asked for threads. This speaks for Q6 of the design.
- **Quotes**: I found no text in `"` inside SQL.

## What failed

| What | Who | Changed to |
|---|---|---|
| `//` comments inside SQL | 8 places, three of six runs, all three models | `//` is a comment in a module's SQL too. The design had recommended a message |
| a table whose name is in a text, in CREATE TABLE and INSERT | all three, in three ways: `$target`, `table($target)`, `${ident(target)}` | `$t` of a `table(name)` stands wherever SQL wants a table's name; the table need not be there yet |
| a relation named `contains` | two of three; it is a word of Datalog's and a syntax error | such words become names where a relation of the module has this name |
| `find.failed(id, why)` for an action with two arguments | one | nothing: the number of arguments is checked at definition |
| `[]` in place of `@[]` | one, once | a message |

## Where the brief was silent

Answers that are now in the design. The number is of the runs, out of six, that named the gap or guessed at it.

| Question | Runs | Answer |
|---|---|---|
| do rules see `+s` for a row that a handler has put in? | 6 | yes |
| is `now()` in a handler the step's time? | 6 | yes |
| may a handler write a timer, may `on` take a timer or `x.failed`? | 5 | yes, all three |
| may a field `T?` be missing; are unknown fields refused? | 6 | `as` puts null in; they are refused, unless the schema ends with `..` |
| `new()` with arguments | 5 | `on new(..)`, the first message |
| `value(q)` without rows | 3 | null |
| is an error retried as a crash is; what is a timeout of a `once`? | 5 | yes; `unknown` if there was no answer |
| how is an actor tested: time, services | 3 | `pass(interval)`, `stub` |
| an array of texts in SQL | 5 | it is an SQL array: `any($a)`, `unnest($a)` |
| `$m.src` in a document literal; they wrote `@{src: ${m.src}}` | 3 | allowed, as in SQL |
| adding to an array in a loop | 3 | `out.push(x);` |

## What they wanted and could not write

- **An answer from an actor.** `lend` cannot tell its caller whether the book was lent or the reader has to wait, and nobody sees a `reject`. Now `call` and `reply`, the largest addition.
- **A time limit of an action.** Two runs built a timer, a state and two rules to stop waiting for a service. Now `do .. within "5 minutes"`.
- **A helper that writes, in an actor.** `fn` only read. Now a function called from a handler may write the state; `ask` refuses one that does.
- **Cancel by a part of the arguments**: `-diagnose(n, _)`.
- **One subject in two places.** In "a machine watched" each program is cut between handlers (the last 20 readings, easy in SQL) and rules (both answers are in, easy in Datalog). All three remarked on it, and I have no remedy. What was unclear, whether one sees the other's changes, is answered above.

# The second trial

**Status:** done 2026-12-26, with the brief as it was at `ac0fb8294`. What it changed is marked *(trial 2)* in the design; the user agreed to it on 2026-12-26.

The same three models, two new sets, six runs. Each set had two programs to write, with tests, and one text to read: seven questions about what a program does, and a module with twelve faults put in on purpose. The key was written before the runs and not shown. The reading was the same in both sets.
The rules went through `mdatalog` as before; all else was judged by reading.

## Reading

| | right |
|---|---|
| seven questions: a query read later than it is written, captured values, `push`, `try` and variables, null in conditions, schemas, timers, retries | 42 of 42 |
| twelve faults found | five runs all twelve; one run eleven, and one of its corrections is wrong (`save.failed` with two arguments in place of three) |

So the points that I feared most, a relation that is run late and a `retry` that repeats a committed INSERT, are understood from one sentence each.

## Writing

- **`sql`**: some 200 uses, none forgotten.
- **Rules**: all eight pieces were taken by the engine. The three actors for rooms have no rules at all, only handlers: SQL finds the smallest free room more easily.
- **What the first trial added was used**: `call` and `reply`, `task`, `within`, `on new`, `stub`, `pass`, `push`, `$t` in CREATE TABLE. There are 25 tests now; the first round could not test an actor.
- **Nobody pays twice.** All three order the payment `once` and take `failed` and `unknown` alike as "ask the bank".

**Mistakes in the programs**, all in Haiku's:

- a timer's handler without its first argument, `on lapse(id)`; the definition would refuse it;
- `transaction { .. }` in a function; refused at definition as well;
- the person is told about a payment only if the bank answers "not known". If its service fails each time, nobody is told. No language finds this;
- in "courses" a circle that has a way out by an equal course is reported as closed.

## Where the brief was silent

| Question | Runs | Answer |
|---|---|---|
| when is a `once` that broke off `failed`, and when `unknown`? | 3 of the 3 that had one | `failed` only if a service answered with an error, or none had been called yet. All else, `within` too, is `unknown` |
| does `return` leave a handler? | 4 | yes |
| when is what a test sends delivered? | 4 | `pass` and `call` deliver it first |
| what are a timer handler's arguments? | 3 | all columns, `at` first |
| in what transaction is a function that a task calls? | 3 | in one of its own |
| may a function of the actor order an action? | 3 | yes, if a handler called it |
| what does `try` undo in a task? | 2 | nothing that is committed. `try { transaction { .. } }` undoes |
| may a state have equal rows? | 2 | no, it is a set |
| `+s(x)` and `-s(x)` of one row in one step | 2 | the row stays; this is the engine's rule already |

## Wanted

- **Parts of an array**: `a[i..j]` (three runs).
- **A number for a new booking**: all three keep a counter by hand, as in the first round. Now `next_id()`.
- **A default for null**: `coalesce(x, 1000)`, which SQL has already.
- **A key of a state** (two runs). Not decided: what `+s` of a second row with the same key means in a rule has to be thought through.
- **Events that only the actor sends.** Opus: "`settled` is only for the actor's own actions, but anyone who holds the actor can `send a.settled("r1", "refused", "")` and get money back." This is a hole in the design, found by the trial. Now `pub event`, and the same rule for all in a module: closed unless it says `pub` (user, 2026-12-26).

## What it says

The gaps are smaller than in the first round and concern corners. The large ones of the first round did not come up again. I would not make a third round on paper: what is left, whether the errors are told well and whether programs run right, needs a parser and a runtime.
