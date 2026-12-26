# Questions and explanations

**Status:** K6a and K6b built (sections 2 to 5: `Circuit::why` and `why_not`, `Machine::why` and `why_not`, `? why r(..)` and `? why not r(..)` in `mdatalog --steps`), the rest a draft, 2026-12-25. Step K6 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D7, D9, law L6),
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
- A row that is met again in the tree is shown once and referred to afterwards. The tree is cut at a depth and a size, and says where.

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
included; `mdatalog`'s scripts have `@@TIME` for a step alone.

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

## 5. The checker (L6)

A small program for the tests, which knows only the rules as they are written and the facts given: it takes a "why" and
checks each node: the rule is there, its body with the values shown is true, its head is the row; a leaf is a fact given; no row
rests on itself. For negations and aggregates it has the batch engine's result. For a "why not" it adds the row that is said to be
missing, or takes away the one that is in the way, and the match must get further.

## 6. Questions about what nobody keeps

`?- risk("ann", x).` over rules that are **not** in the circuit, or whose relation is declared `.demand`:

- The rule is rewritten (magic sets): a relation of what is asked, `asked_risk(x)`, joins its body first, and each condition over another
  such relation asks it in turn, with the variables bound by then.
- These are rules like any others, so a question is **a fact**, `asked_risk("ann")`, in one step; the answers are there with it, and
  the fact goes with the next, or stays, if the question does. All questions of one form share the rules.
- Which columns are bound is a part of the form: at most a few forms for a relation, made when first asked.
- What a negation or an aggregate reads is asked whole for its bound columns, so nothing is taken for absent that was only not
  asked: the aggregate's groups work like this in the circuit already.

## 7. Limits

`Limits{levels, rows, work}` for a step of a machine. A step past one **is refused with a diagnosis**, and the machine is as it was before
it. Undoing needs the changes of the step taken back, which are all known: the facts and rules given, with the opposite weight,
in a step of its own. It is as dear as what was done. The diagnosis is made before it:

- the relations of the recursion that went on, and the rules that gave the most rows in the last levels;
- the columns whose values grew with each level (`n(x + 1) :- n(x)` is the usual reason);
- a "why" of one of the last rows, a few nodes deep.

A budget is the other choice, where going on is wanted.

## 8. For a model

`mdatalog --mcp`: a server with a machine in it, by the frame that `datascope` has. Its tools:

| Tool | |
|---|---|
| `declare`, `add_rules`, `remove_rules`, `check_rules` | text in, the notes and refusals out |
| `step` | events, states, a time; the actions, and whether something waits |
| `query` | a relation's rows by a pattern, or a question of section 6 |
| `why`, `why_not` | the trees, as text or as rows |
| `program`, `notes` | the rules there are, by relation, with their numbers; what is senseless now |

A tree is given as rows too, `(node, parent, rule, relation, row, kind)`, so that a program can read it. SQL over the
relations comes with SQL's part.

## 9. Laws

- **W1 (L6).** The checker takes each "why", on random programs with recursions, negations, aggregates.
- **W2.** Each row that is there has a "why"; each that is not has none, and its "why not" is not empty or says there are no rules.
- **W3.** A question changes nothing: the sizes of the tables, the next step's changes and its work are as without it.
- **W4.** What a question of section 6 gives is what is there for those values when the relation is kept whole.
- **W5.** After a refused step the machine equals one that was never given it.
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
- **K6c.** Limits and diagnoses. W5.
- **K6d.** Demand. W4.
- **K6e.** The MCP server.
