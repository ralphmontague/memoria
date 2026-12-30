# Questions and explanations

**Status:** built, K6a to K6e (sections 2 to 5: `Circuit::why` and `why_not`, `Machine::why` and `why_not`, `? why r(..)` and `? why not r(..)` in `deem --steps`; section 7: `set_limits`, `diagnosis`, `Machine::take_back`; section 6: `.decl .. demand`, `Machine::ask`, `? r(1, _)`; section 8: `deem --mcp`), 2026-12-25. Step K6 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D7, D9, law L6),
on the circuit of [datalog-recursion-design.md](datalog-recursion-design.md) and the machine of
[datalog-events-design.md](datalog-events-design.md).

## 1. What is asked

| Question | The answer |
|---|---|
| why is `risk("ann", 3)` there | a tree: a rule, the rows its body matched, and for each of these the same, down to facts given |
| why is it not | the rules whose head could give it, and for each how far its body goes and what stops it |
| what is `risk("ann", x)`, nobody having kept `risk` | the rows, derived for this question alone |
| why did the step stop | the rules that kept giving, the values that grew, the last rows |

All of it is computed when it is asked. Nothing is recorded beforehand, so a program that is never asked pays nothing.

## 2. A search in a rule's body

The first two questions, and the third in part, are one operation: **the matches of a rule's body with some of its
variables bound**. For "why" the head's row binds them, for "why not" as much of the row as was given.

The circuit's partial matches are not used for it: they are kept by what comes next in the rule, not by what is in its
head, so to find those of one row would be to look at all the rule's matches. The search reads the relations instead:

- The next condition is always the one with the fewest rows by an index that the relation has already for columns that are bound;
  a test, a computed value and a negation go as soon as their variables are bound.
- If no index serves, rows are read through; when a question has read as many for the want of an index as making it
  reads, it is made, and lives as long as the question. So a closure's chain of 400 is explained by some 20 rows a node, and not
  by all paths for each.
- The answer says how many rows were looked at, and there is a limit
  (`WhyLimits::rows`); a search that meets it says "not looked at further", which is not "no".
- It changes nothing in the circuit, and may be asked between any two steps. If something was given or a rule changed since the
  last one, a step comes first: the rules there are and the rows there are would not be of one moment.

So an explanation does not depend on memories that a rule may have been told not to keep (D8), and the code that
explains is not the code that derived.

## 3. Why

`why(relation, row)` gives **one** derivation a row, the first found. (Asking for the others is not built.)

- In a recursion a row has a level, and only matches whose rows of the same group have lower levels are taken. There is always one:
  that is what holds the row up. So the tree ends, though the graph has circles.
- An aggregate's value is explained by matches of its body: of a min or a max one that has it, else the first few, and whether
  there are more. Each match counts, also those with equal values.
- A negation is a leaf: "no row of `r` matches". It may be asked further as a "why not".
- A row that is met again in the tree is shown once and referred to afterwards. The tree is cut at a depth and a size, and says where (in the tools: 1,000 deep in a script, 100 for a model that does not say, 4 MB; a value past 64 KB ends in `...`).

**In a machine** the leaves are of more kinds, and each says which:

| Leaf | What is said |
|---|---|
| given from outside | an event, a timer, an input, a state's row |
| `now(t)` | the step's time |
| a state's row, an event's that a rule wished | the wish's phase, and that it was made in an earlier phase or step |

What the machine puts between is left out: versions of a relation from phase to phase, what is kept to see a change by. A row of a
state that this step's rules wished is shown as the wish, `+open(2)`.

A wish made in this step is explained further, by the phase that made it. One of an earlier step is the end of the
tree: what that step looked like is gone. Going back through the steps needs replays (K7), and this tree is where they join on.

The rows are those of the **last** step. A caller asks about an action before the next step, those that a step leads to
included; `deem`'s scripts have `@@TIME` for a step alone.

## 4. Why not

Built: `Circuit::why_not(relation, cells)`, `Machine::why_not`, `? why not r(1, _)` in scripts. A column may be left open. For
each rule whose head could give such a row:

- **the head does not fit**: a constant in it is another, or one variable is asked to be two values. Such rules are counted
  (`Explanation::unfit`), not listed.
- **one condition alone is not met.** Each is left out in turn; if all the others hold together and the head is the one asked
  for, that one is the answer, and the rule gives the row when it is met. These rules come first.
- otherwise **the longest beginning of a match**, in the order of the rule's steps: the conditions that hold together, with their
  values, and the first that then fails. The rule lacks more than that (`Reason::more`).

What fails is said by its kind:

- `lacks`: no row of `r` has these values. `equal` names open columns that must be equal, as in `r(x, x)`. Below it a few rows
  that differ in one column, `near`; of an aggregate the value that it has.
- `against`: a row that is there and is negated. It can be asked "why".
- `fails`: a test that is false, with both sides' values, of several tests the one that is false; `=` where the head's value is
  computed and is another; `no f(..)` where a function has no value.

What is said to be missing is missing: a condition is not named if rows for it exist and only do not go with the others. That was
the first version's fault; the search by the steps' order then says which of the others fails.

If the row is there, the answer is that it is, with the "why". Of the machine's states, events and timers it is also said what a
phase did in the last step: `-r(..)` with the rule that took the row away, `+r(..)` with the one that wished it, though a later
phase took it away or it comes with the next step.

It is honest about three more reasons: the relation has no rules (`"no rules"`); it is on something unfinished, a cut recursion
(section 6 of the events' design, `"unfinished"`); the search met its limit (`Explanation::whole`), or more rules than are shown
(`WhyLimits::rules`, 8, the nearest first).

A rule that acts waits for a recursion that was cut ([deem-sides-design.md](deem-sides-design.md), 2): the node is `cut`, "'path' is not finished", in the
way of the rule, or what `may` and `gap` were met by.

And "why" of one: a row whose reason went, in a recursion that was cut before it came to the row. No rule gives it, and it is there: the node is `left`.

## 5. The checker (L6)

A small program for the tests, which knows only the rules as they are written and the facts given: it takes a "why" and
checks each node: the rule is there, its body with the values shown is true, its head is the row; a leaf is a fact given; no row
rests on itself. For negations and aggregates it has the batch engine's result. For a "why not" it adds the row that is said to be
missing, or takes away the one that is in the way, and the match must get further.

## 6. Questions about what nobody keeps

`.decl risk(who: symbol, n: number) demand`: rows of `risk` are derived when somebody asks for them, a rule that reads it or a
question from outside, `? risk("ann", _)`. Its rules are written like any others.

**Forms.** A form is the relation, the columns that the one who asks knows, and the phase he asks in. It has two relations in the circuit:
what is asked, the known columns, and the rows found. Each rule of `risk` is there once for each form, with what is asked as its first
condition; each rule that reads `risk` reads a form of it, and has beside it a rule that asks:

```
path(x, z) :- path(x, y), edge(y, z).            path[x](x, z)  :- ?path[x](x), path[x](x, y), edge(y, z).
alarm(x) :- seen(x), path(x, "exit").            ?path[xz](x, "exit") :- seen(x).
                                                 alarm(x) :- seen(x), path[xz](x, "exit").
```

These are rules like any others, kept from step to step: what is asked goes and comes with its reason, and the rows with it. Rules of
one relation that differ in constants share their patterns as before, and what is asked is one more condition that tells them
apart.

- **What is known** at a condition is what those taken before it bind: first the kept relations that share a variable with what is known
  already, the most columns known first; then those on demand; a kept one that shares nothing only to begin with, or when nothing
  else is left.
  An aggregate's body and a negation ask when all else is bound, and are asked whole for what is known, so nothing is
  taken for absent that was only not asked.
- **No new circles.** A program without a circle through a negation may get one by asking: what is asked rests on the conditions
  before it, and these on negations of what is asked. So a condition binds nothing for the others' asking if somewhere below its relation
  a negation or an aggregate reads what rests on a demand relation. Then a circle through a negation is one that the program has itself.
  (Proof: what is asked rests then on no such negation. A circle through one has to pass from its rule's head to something asked,
  by a condition that binds; but that one has the negation below it.) A rule may change what binds; the rules that it
  matters to are taken out and come again.
- **The form with nothing known**, in the relation's own phase, is there from the first rule on, asked by nobody: so a rule that the
  circuit does not take is refused when it comes, and not when somebody asks.
- A form stays when it is made, asked or not. Without anything asked its rules cost their edges and no matches.
- `+risk(..)` and `-risk(..)` are refused: what comes and goes of it is what somebody asked, not what is so.
- A demand rule that matches an event does not count as one that took it (`sys_unanswered`): a question is no answer.

**A question from outside** is a step that is not made: `Circuit::suppose()` begins a log as limits do (section 7), what is asked is
given, the step runs, the rows are read, and all is undone. So a question changes nothing, not even what `+r` sees in the next step.
Its form stays, for the next question of that kind. Of a relation that is kept the question is a look through its rows. `why` and `why_not`
of a row on demand are such questions too. When something was given or a rule changed since the last step, a question on demand is
refused: a step first.

**Costs** (`benchmarks/demand_bench keep|demand GRAPH NODES EDGES STEPS right|left`, build/release, 2026-12-25: instructions, medians of 100). The
closure of a graph; the question is `? path(x, _)` for some x, and so is what the event asks. Right is `path(x, z) :- edge(x, y), path(y, z)`,
left `path(x, z) :- path(x, y), edge(y, z)`:

| | the graph loaded | an edge out | a question | an event that asks |
|---|---|---|---|---|
| tree of 3000 nodes, right, kept | 101.3 M | 451 K | 315 K | 59 K |
| the same on demand | 4.0 M | 28 K | 183 K | 218 K |
| tree, left, kept | 139.5 M | 539 K | 315 K | 59 K |
| the same on demand | 4.8 M | 34 K | 107 K | 149 K |
| random, 300 nodes, 600 edges, right, kept | 613.9 M | 16.5 M | 1.3 M | 339 K |
| the same on demand | 1.2 M | 27 K | **1066 M** | **926 M** |
| random, left, kept | 737.9 M | 18.1 M | 1.3 M | 339 K |
| the same on demand | 1.4 M | 29 K | 4.4 M | 3.5 M |

So a relation on demand is cheap to have and dearer to read, and **how a recursion is written matters**: right asks on from each node that it
comes to, and in a graph with cycles derives the closure of all of them for one question; left asks for x and nothing more. The engine does not
turn one into the other. A limit (section 7) stops such a question, and its diagnosis names the relation that is asked on and on.

## 7. Limits

`Limits{levels, work}` for a step: the levels of a recursion, and the rows that the step's nodes put out, which is what it costs; a text
that is made is as many rows as it has times 16 bytes, for `n(cat(x, x)) :- n(x)` has a row a level and doubles what it takes. A
step past one **is refused with a diagnosis**, and everything is as it was before it, with what it was given still waiting. The
caller then has two ways:

- to mend it: take out the rule that the diagnosis names, or set other limits, and step again; the rest need not be given again;
- `Machine::take_back()`: all that was given since the last step that was made goes, facts, events, rules in and out, as if never.
  What was declared stays, and what the rules wished for the next step.

`deem --steps` takes back, for a line of a script is one thing. `! limits levels 100 work 5000` sets them there; without it they
are 100 000 levels and 1 000 000 000 rows. A budget (datalog-events-design.md, 6) is the other choice, where going on is wanted.

**Undoing a step.** With limits set the circuit keeps a log: a step changes a table by adding a sorted batch, and by nothing else, so
the log is those batches, one after another in a flat buffer, with the table's place. Undoing adds them with the opposite weights. It
does not matter where the step stopped, in the middle of a join or of a recursion, so the limit is looked at where rows are put out.

- What is not a table is empty between steps, but for what was given and what a cut recursion left: that is kept at the beginning.
- An order, or edges by their constants, that a step made for itself is made again, or forgotten.
- What the machine gives the circuit itself at a step's beginning (what was seen last, timers that are due) belongs to the step:
  `Circuit::hold()` comes before it.
- Whatever error stops a step, not a limit alone, is undone so. Without limits the circuit is of no use after one, as before.

**Taking back what was given.** Each change that the machine is given leaves its opposite, and they are done from the last to the first. A
rule that was removed comes again under the numbers it had, the circuit's too: its edges go and come in one step, which is nothing,
so taking back costs what was given and not what follows from it.

(The first draft undid a step by another with the opposite facts. That is as dear as the step and leans on a recursion being cut and
gone back over; the log needs neither.)

**The diagnosis** is made before the undoing, from the tables as they are where the step stopped:

- which limit, and the relations whose turn it was, with how many rows they had and have;
- of a recursion, a "why" of a row of the last level: the rules on that way are the circle that goes on;
- the columns whose values get greater or less with each level of that way, or whose texts get longer (`n(x + 1) :- n(x)` is the
  usual reason); if there is none the circle makes new rows of old values, and may end;
- without a recursion, the first few rules that have the pattern the circuit was at.

A recursion that was taking rows away when it stopped may have rows without what held them: then there is no "why", and the rules are
those at work.

```
refused: a recursion went on for more than 30 levels, over reach
  reach had 3 rows, and 91 when it was stopped
  the recursion was at level 30
  reach.n gets greater with each level
  by limits.dl:18:1  reach(a, c, n + 1) :- reach(a, b, n), edge(b, c).
  one of its last rows:
    reach(1, 1, 30)  by limits.dl:18:1
      reach(1, 3, 29)  by limits.dl:18:1
      ..
```

**Costs**, in instructions (`machine_bench`, `recursion_bench`, `rules_bench` on `build/release`; before, now without limits, with them):

| | before | no limits | limits |
|---|---|---|---|
| an event among 10 000 rules | 126 223 | 127 300 | 140 019 |
| the same, two phases, rules that ask what the phases did | 346 252 | 349 236 | 365 845 |
| a closure of 59 819 paths, all at once | 737.5 M | 737.6 M | 745.7 M |
| an edge into a tree of 3 000 nodes | 630 172 | 634 436 | 648 147 |
| a rule added | 114 348 | 114 426 | 120 920 |

and the memory of the rows that a step adds, till its end.

## 8. For a model

`deem [program.dl] --mcp`: a server of the Model Context Protocol with a machine in it, on the standard input and output. The
protocol is `tools/mcp` (`memoria::mcp::Service`), which `datascope` stands on too. The server's instructions tell the language in twenty
lines; each tool says what it returns:

| Tool | |
|---|---|
| `add`, `remove`, `check` | text in, or rules by their numbers; the rules' numbers, notes and refusals out, each rule by itself |
| `step` | a time, facts; the steps till nothing waits, with their actions, and the nearest time a timer waits for. One past a limit says why, and what was given is taken back |
| `query` | a relation's rows by a pattern, as JSON values; of one on demand a question of section 6 |
| `why`, `why_not` | the trees, as text or as rows `(node, parent, kind, relation, row, rule, change, what)`, so that a program can read them |
| `program`, `notes` | the phases, the relations, the rules by relation or by number, a page at a time; what looks senseless now |
| `take_back`, `limits` | section 7 |

What the machine says is in the user's terms: a note or a circle names the relations that the program has, not those that the machine
makes of them, and a note that a later rule of the same text makes untrue is not told. A fact of an input is of no phase.

SQL over the relations comes with SQL's part. A machine lives as long as its server, or in a file, `--store` (K8, [datalog-state-design.md](datalog-state-design.md)). A fact of an
input that comes as text is a rule without a body, with a number, and costs as much; states and events come as rows.

## 9. Laws

- **W1 (L6).** The checker takes each "why", on random programs with recursions, negations, aggregates.
- **W2.** Each row that is there has a "why"; each that is not has none, and its "why not" is not empty or says there are no rules.
- **W3.** A question changes nothing: the sizes of the tables, the next step's changes and its work are as without it.
- **W4.** What a question of section 6 gives is what is there for those values when the relation is kept whole.
- **W5.** After a refused step the machine is as before it; with what was given taken back it equals one that was never given it.
- **W6. Costs**: a "why" of a row whose rules are found by an index looks at the same rows whatever the relations' sizes.

W1 to W3 are checked by `tests/circuit/circuit_test.cpp`, `[why]`: 300 random programs with recursions; for each node the rule, as
written, is run by the batch engine over the rows shown, renamed, and gives the row. Of a machine, `machine_test.cpp` checks
each row there is after each step of its 150 random programs: the children are what the rule asks, by relation and sign.

One cost is not the question's alone: the rules of a relation are looked through one by one, by the constants of their heads, so a
relation filled by a million rules takes a look at each.

## 10. Steps

- **K6a, built.** The search, `why`, the checker, `? why r(..)` in scripts. W1, W2 (of rows that are there), W3, W6.
- **K6b, built.** `why_not`. W2 of rows that are not there: what is said to hold or to lack is looked up, a rule that lacks one
  condition alone is run by the batch engine with it met and gives the row, and each rule is spoken of or counted.
- **K6c, built.** Limits and diagnoses. W5: in the random tests of the circuit and of the machine every other program has steps that
  are refused at some row or level, once or twice: before the step proper, which then goes on; or with rules, facts and an endless
  recursion that are taken back. The rows, the tables' sizes, what is unfinished, the next steps are as without them.
- **K6d, built.** Demand. W4: 150 random programs of two machines, one that keeps each relation and one that has some of them on
  demand, rules coming and going; both take and refuse the same rules, and have the same rows after each step; questions give the
  rows that are kept, with a "why" for each, or a "why not". `tests/circuit/steps/demand`.
- **K6e, built.** The MCP server; `tools/mcp` apart from `datascope`. `tests/circuit/mcp.jsonl`: a session of 44 requests, its answers compared.
