# Questions and explanations

**Status:** draft, 2026-12-25. Step K6 of [datalog-reasoning-design.md](datalog-reasoning-design.md) (D7, D9, law L6),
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
- If no index serves, the relation is read through. The answer says how many rows were looked at, and there is a limit
  (`Limits::rows`); a search that meets it says "not looked at further", which is not "no".
- It changes nothing in the circuit, and may be asked between any two steps.

So an explanation does not depend on memories that a rule may have been told not to keep (D8), and the code that
explains is not the code that derived.

## 3. Why

`why(relation, row)` gives **one** derivation a row, the first found, and `more` to ask for the others.

- In a recursion a row has a level, and only matches whose rows of the same group have lower levels are taken. There is always one:
  that is what holds the row up. So the tree ends, though the graph has circles.
- An aggregate's value is explained by its rows: how many, and the first few, with the witness of a min or a max first.
- A negation is a leaf: "no row of `r` matches". It may be asked further as a "why not".
- A row that is met again in the tree is shown once and referred to afterwards. The tree is cut at a depth and a size, and says where.

**In a machine** the leaves are of more kinds, and each says which:

| Leaf | What is said |
|---|---|
| given from outside | an event, a timer, an input, a state's row |
| `now(t)` | the step's time |
| a state's row, an event's that a rule wished | the wish's phase, and that it was made in an earlier phase or step |

A wish made in this step is explained further, by the phase that made it. One of an earlier step is the end of the
tree: what that step looked like is gone. Going back through the steps needs replays (K7), and this tree is where they join on.

## 4. Why not

`why_not(relation, pattern)`, where a column may be left open. For each rule whose head could give such a row:

- **the head does not fit**: a constant in it is another. Such rules are counted, not listed.
- otherwise **the longest beginning of a match**: the conditions that hold together, with their values, and the first that then
  fails, in the order the search took them. Of several the one with the most conditions met, then the first found.
- what fails is said by its kind: no row of `r` with these values (and the nearest rows, those that differ in one column, a few);
  a test that is false, with both sides' values; a row that is there and is negated (which can be asked "why").

If the row is there, the answer is that it is, with the "why".

It is honest about three more reasons, all known to the circuit: the relation has no rules; the rule is on something
unfinished, a cut recursion (section 6 of the events' design); the search met its limit.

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
- **W6. Costs**: a "why" of a row whose rules are found by an index costs the same among a thousand rows and a million.

## 10. Steps

- **K6a.** The search, `why`, the checker, `? why r(..)` in scripts. W1, W2, W3, W6.
- **K6b.** `why_not`.
- **K6c.** Limits and diagnoses. W5.
- **K6d.** Demand. W4.
- **K6e.** The MCP server.
