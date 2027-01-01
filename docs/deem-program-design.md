# Deem: a program that its rules change, budgets that rules set (DL5)

**Status:** DL5a built 2026-12-31 (`+sys_program(name, text)`, `sys_refused`, `sys_noted`, `Machine::set_reader`, `[program]`, `tests/circuit/steps/program`); DL5b built the same day (`+sys_budget(relation, levels)`, the name of a text in `sys_rule` and in traces, `tests/circuit/steps/program_budget`); DL5c to come. Step DL5 of [deem-language-design.md](deem-language-design.md) (sections 6 and 8), on a program that changes from outside ([datalog-program-design.md](datalog-program-design.md)). The user left the decisions to the author; they can be changed.

A machine can take rules in and out between steps since K3, but only from outside. Here a rule does it: `learn` finds a rule worth having ([deem-measure-design.md](deem-measure-design.md)), and the program takes it.

## 1. The texts are a state

```
+sys_program("late", "late(i) :- order(i, d), now(t), t - d > 86400.") :- asked("late").
-sys_program(n, t) :- drop(n), sys_program(n, t).
```

`sys_program(name: symbol, text: symbol)` is a state of the machine. A row in it says that the rules of this text are in the program. A wish for a row brings them in, a wish against it takes them out, both from the next step on, as any state changes. A step's program does not change under it.

The first design had `+sys_rule(name, text)` and `-sys_rule(name)`, commands to the machine. As a state it needs nothing that states do not have:

- **What is in force** is asked for by reading it: `sys_program(n, t)`.
- **Since when, and who wrote it**: `dated sys_program(n, t, at, by)`.
- **What if** this rule were there: `+sys_suppose(id, fact sys_program("late", ".."), 5000)`. The supposition has the rule, tells what it would do, and the rule is gone.
- **Back over a step, a machine opened again, a copy**: a state is in the history, the image and the record already. The rules follow from it.
- **From outside** a row is given as any other, and says the same.

**A name has one text, and changes whole or not at all.** To replace a text, one wish takes the old one away and another puts the new one there, in one step. If the new one is refused, the old one stays in force. A second text for a name that keeps its first is refused.

**What a text may have**: what a program may, read after what the machine has declared: rules, labels, `.over`, `.phase`, `.decl`, `.type`, `.use` and `.init`. What was declared stays when the text goes, as it does from outside, and may be declared again in the same way. An instance (`.init h = ..`) is there while a rule fills what its own rules fill: till then no other text can make one of that name, and after it any can. A state that a text declared keeps its rows while the text is away. A text without rules is refused, and so is a fact of a state, an event or a timer: that is a wish.

**In what order.** At the beginning of a step the texts that go are taken out, then those that come are put in, in the order of their names. If a name keeps its old text because the new one was refused, all is done again with the old one there, since another text may have gone in only because it was away.

## 2. A refusal

A text that cannot be read, a rule that closes a circle through a negation, a type that does not fit: the name stays as it was, the row does not come into `sys_program`, and the step has an event

```
sys_refused(f: fact, why: symbol)
```

`f` is `fact sys_program(name, text)`, and `why` what somebody outside would have been told, with the place in the text: `{late}:1:23: relation 'ordr' is not declared; did you mean 'order'?` A rule can hand it to the model that wrote the text.

Notes (a relation that nothing fills, a product) come in the same way as `sys_noted(f, what)`. The text is in force.

**What it says rests on the rules alone.** The reason is a row: a rule can keep it in a state, and a machine that is opened again, or a copy, must come to the same one. The message about a circle did not have this property. A question to a relation on demand leaves rules in the circuit, and the circle was then found from another rule. A machine that knows only the rules that may lie on the circle, in the order of their places, now finds it, and the message begins with the rule that was refused.

**An error that is not the text's** is an error of the step: the file with the rules' texts could not be read, or a limit was met. All that was given waits, as with any step that is refused.

**What a refused text declared** can stay. What is wrong with its rules by themselves is looked for before anything is declared. If a rule is refused only beside the others (a circle, a phase), its relations are declared already, and they stay without rows.

**A step that is refused for a limit** takes back what it put in, with all else.

## 3. Whose a rule is

- **Its place** is `{name}:line:column`, and of a rule that the text has from the library `{name}/library/time.dl:line:column`. Whose it is follows from its place, so nothing else is kept.
- **`sys_rule`** has a column more, the last one: the `name`, and `""` for a rule from outside.
- **A trace goes on through it.** What was derived by a rule of a text rests on that text as well: `sys_step(f, g, rule, fact sys_program(name, text))`. The text is a row of a state, so its end is `lost`, `self` if a rule wrote it, and `world` or `unseen` if it came from outside. An agent that decided by a rule it gave itself finds that in the trace, and `observer` counts it as its own.
- **A rule that is there twice**, from outside and by a text or by two texts, is one rule with two places. The one from outside is told, if there is one, for the rule would be there without the text; of several texts the first by its name. The order in which they came does not count. Who takes the rule away takes the place that is named, and a text takes its own alone.

## 4. Budgets

```
+sys_budget("reach", 100) :- hurry(_).
```

`sys_budget(relation: symbol, levels: number)` is a state as well, and dated. A row holds for the recursion of this relation from the next step on; of several the least one does. As long as there is a row, the program's own `.budget` does not count; without one it does, if there is one. So a rule can give more than the program did as well as less.

What `.budget` refuses is refused here: a name that is no relation, a relation on demand, one that no rule derives, and a number below 1. It is told by `sys_refused(fact sys_budget(..), why)`, if the program names that relation, and the row does not come in. A relation without a recursion may have a budget. It counts when a rule closes the recursion.

In a step that brings both, the texts come first: a budget can be for a relation that a text declares.

A recursion that a smaller budget has cut goes on when the budget grows, in the step that has it. That more budget never widens a gap is law B4 already.

**What was spent** is told by what there is: `sys_rounds` and `sys_tail` for a recursion, `sys_end(.., "cost", ..)` for a trace, `sys_supposed(id, "cost")` for a supposition. The rows that the circuit put out in a step are not told to rules. They depend on how the machine came to its state, and two machines with one state would then go apart.

## 5. A budget in time

`.budget r 50 ms` and `sys_budget` in time cut where the clock says. The place of the cut then belongs to what a step was given: the machine's record has to keep it, and a copy has to be told. It is a step of its own (DL5c), since it touches the record, the shards' log and the copies. Its design, in which the clock is an input and the cut stays one by levels: [deem-time-budget-design.md](deem-time-budget-design.md).

## 6. How it is made

- **The reader.** The circuit knows no syntax. `Machine::set_reader(fn)` gives it one: a text, a name, what is declared, and back comes `ee::Program`, as `sql::parse_datalog` returns it. Without a reader every text is refused with this reason. The reader is not in the image: who opens a machine gives it again, before the record is played.
- **When.** What the rules wished of a state waits after the step, as what was given from outside does. `one_step` looks at what waits for `sys_program` and `sys_budget` first and makes the changes as calls from outside would, inside the step: a history takes them back with the step, and the record has the step alone, since playing it makes them again. What a text declares is in the record by itself, because it stays when the step is taken back.
- **Who does not use it** has no such relations: they are declared when a text names one, as `sys_trace` is.

## 7. Laws

- **S1. The program is its texts.** After any wishes, refusals, steps back and suppositions among them, the machine's rows are those of a machine that was given the texts in force from outside, at the same steps.
- **S2. A refusal changes nothing** but `sys_refused`, and what the text declared.
- **S3. Opened again**, of a type, from the record: the same.
- **S4. Budgets**: the same as `.budget` given before the step from outside; more never widens a gap.
- **S5. A trace names the text** for each row that a rule of a text made, and no other text.
- **Costs**: a program that does not use it pays nothing. A rule in and out costs what it costs from outside, and the reading of its text.

## 8. What DL5a showed

- **A name changes whole or not at all** was not in the first design. A replacement whose new text was refused left the name with neither, and one bad text from a model took a working rule away.
- **A refusal is a row**, so its words have to rest on the rules alone (section 2). Two machines with the same rules told of a circle differently, by what each had been asked before.
- **Declarations are in the record always.** What a text declares in a step that is taken back, or in a supposition that is dropped, stays in the machine. The record did not have it, and the machine that was opened again numbered its relations otherwise.
- **Who reads no texts yet**: modules of Reeve and their actors. Their machines have no reader, and refuse every text with that reason.

**Costs**, `benchmarks/library_bench` and `exceptions_bench`, `build/release`, median user instructions. A program that does not use it: `held` 256,483 (256,577 before), `cases` of three facts 23,716,755 (23,710,797), `observer` 1,302,607 (1,301,786), an order with keys 394,073 (393,698). The largest difference is 0.1 %, a look in each step at whether there are texts.

`library_bench program N`, with N texts in force, the wish and the step after it:

| | N = 0 | 100 | 1000 |
|---|---|---|---|
| a text of one rule comes | 341,404 | 341,499 | 354,624 |
| another takes its place | 589,851 | 589,349 | 605,728 |
| the same rule from outside: read, added, a step | 225,080 | 227,896 | 227,171 |
| a text is refused for a circle | 12,815,773 | 24,723,328 | 132,416,563 |

The last row grows since every one of the N rules lies on that circle, with some hundreds that the run itself puts in: each is read again and put into the machine that finds it. Of rules with one head that read the same relations the first by its place would do, if this ever matters.

## 9. What DL5b showed

- **A rule can have more places than one.** It was taken for the text that brought it first, and went when that text did, though another text still said it. Now it has all its places, and goes with the last of them.
- **An instance outlived its text.** A text with `.init` could not go: it is read again to find what its rules are, and the reader refused the instance as there already. A text that is read again is now told what it says once more, and the machine decides by the rules in force whether that is allowed.
- **A machine of a type** begins with the budgets of the type. One that its rules changed later was lost when the machine was opened again.
- **A wish that stands** and was refused is told of once. One that somebody had unsaid from outside, and then not, was looked at again and refused again.
- **The first budget changes the circuit for good**: each negation has a copy of what it asks from then on. The image did not say so, and a machine that had no budget any more was derived again when it was opened. It is in the image now (format 4).
- **The message about a circle** said that a state had a key where several phases write it, and gave the machine's own rules the place `:0:0`. Both are gone.
- **A step that changes the program** said of itself that something was given since it, though nothing was, and a machine that had gone back over it differed in this from one that had not.
- **A text of the store that cannot be read** in the middle of a replacement left the machine without the old rule. The whole step is taken back now, and a machine that cannot take it back is of no use and says so.
- **A budget cut what was no recursion any more.** A rule went, its relation stopped being recursive, and the rows it had by level were to go. The budget put that off, and an image made then could not be opened. They go at once now.
- **`.budget` does not go back.** `Machine::back` takes back rows and rules; a budget declared from outside stays, and steps made again are made with it. A row of `sys_budget` goes back as any other.
- **A rule that came and went between two steps** could change where a budget cut the next one. It joined relations into one recursion and parted them again, and all their rules were put in anew. Only a machine with a history knew their edges by the numbers they had, and in every other the step took the rows out and put them back. A budget cut it between the two. Now every machine keeps the numbers till the next step, so what comes and goes before it is no change. This was older than budgets of rows (K3 with K5c), and mattered to copies of an actor.

What is told here from the wish that stands to the budget that cut was found by stories with other seeds than the tests run by default.

**Costs**, as in section 8, before DL5a and now. A program that uses neither texts nor budgets of rows:

| | before | now |
|---|---|---|
| `held`: a thing begins to be so | 256,577 | 257,193 |
| `cases` of three open facts | 23,273,230 | 23,288,131 |
| `need`: a matter comes | 2,280,064 | 2,280,640 |
| `observer`: a decision that is looked at | 1,297,138 | 1,298,088 |
| an order with keys (`exceptions_bench key`) | 393,698 | 394,096 |

A step costs 0.3 % more at most. A rule that is added costs 3 to 5 % more, since it keeps its places.

With 0, 100 and 1000 texts in force a text of one rule comes for 340,565, 340,856 and 348,588 instructions, and another takes its place for 596,212, 596,536 and 610,524. The rule from outside costs 232,741, 234,794 and 235,461, which is 3 % more than in DL5a. A rule that goes costs some 18,000 more since its numbers are kept till the next step: another text in its place is then 615,438, and 628,049 among 1000.

`library_bench budget`: a row that sets another budget, with the rule that takes the old row away, costs 181,356; `.budget` from outside, read, and a step 31,876. The row is a wish of a dated state, and a second step looks at it.

## 10. Steps

1. **DL5a** (built). `sys_program`, `sys_refused`, `sys_noted`, the reader. S1 to S3.
2. **DL5b** (built). `sys_budget`; whose a rule is, in `sys_rule` and in traces. S4, S5.
3. **DL5c.** Budgets in time, with a design of their own.
