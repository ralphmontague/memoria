# Deem: a program that its rules change, budgets that rules set (DL5)

**Status:** DL5a built 2026-12-31 (`+sys_program(name, text)`, `sys_refused`, `sys_noted`, `Machine::set_reader`, `[program]`, `tests/circuit/steps/program`), DL5b and DL5c to come. Step DL5 of [deem-language-design.md](deem-language-design.md) (sections 6 and 8), on a program that changes from outside ([datalog-program-design.md](datalog-program-design.md)). The user left the decisions to the author; they can be changed.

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

**What a text may have**: what a program may, read after what the machine has declared: rules, labels, `.over`, `.phase`, `.decl`, `.type`, `.use` and `.init`. What was declared stays when the text goes, as it does from outside, and may be declared again in the same way. A text without rules is refused, and so is a fact of a state, an event or a timer: that is a wish.

**In what order.** At the beginning of a step the texts that go are taken out, then those that come are put in, in the order of their names. If a name keeps its old text because the new one was refused, all is done again with the old one there, since another text may have gone in only because it was away.

## 2. A refusal

A text that cannot be read, a rule that closes a circle through a negation, a type that does not fit: the name stays as it was, the row does not come into `sys_program`, and the step has an event

```
sys_refused(f: fact, why: symbol)
```

`f` is `fact sys_program(name, text)`, and `why` what somebody outside would have been told, with the place in the text: `<late>:1:23: relation 'ordr' is not declared; did you mean 'order'?` A rule can hand it to the model that wrote the text.

Notes (a relation that nothing fills, a product) come in the same way as `sys_noted(f, what)`. The text is in force.

**What it says rests on the rules alone.** The reason is a row: a rule can keep it in a state, and a machine that is opened again, or a copy, must come to the same one. The message about a circle did not have this property. A question to a relation on demand leaves rules in the circuit, and the circle was then found from another rule. A machine that knows only the rules that may lie on the circle, in the order of their places, now finds it, and the message begins with the rule that was refused.

**An error that is not the text's** is an error of the step: the file with the rules' texts could not be read, or a limit was met. All that was given waits, as with any step that is refused.

**What a refused text declared** can stay. What is wrong with its rules by themselves is looked for before anything is declared. If a rule is refused only beside the others (a circle, a phase), its relations are declared already, and they stay without rows.

**A step that is refused for a limit** takes back what it put in, with all else.

## 3. Whose a rule is

- **Its place** is `<name>:line:column`.
- **`sys_rule`** has a column more, the last one: the `name`, and `""` for a rule from outside.
- **A trace goes on through it.** What was derived by a rule of a text rests on that text as well: `sys_step(f, g, rule, fact sys_program(name, text))`. The text is a row of a state, so its end is `lost`, `self` if a rule wrote it, and `world` or `unseen` if it came from outside. An agent that decided by a rule it gave itself finds that in the trace, and `observer` counts it as its own.
- **A rule that is there twice**, from outside and by a text, is one rule, and whose it is follows from who gave it first.

## 4. Budgets

```
+sys_budget("reach", 100) :- hurry(_).
```

`sys_budget(relation: symbol, levels: number)` is a state as well. A row holds for the recursion of this relation from the next step on; of several the least one does. Without a row the program's own `.budget` holds, or none. A name that is no relation, a number below 1 and a relation without a recursion that can have a budget are refused as above, with `fact sys_budget(..)`.

A recursion that a smaller budget has cut goes on when the budget grows, in the step that has it. That more budget never widens a gap is law B4 already.

**What was spent** is told by what there is: `sys_rounds` and `sys_tail` for a recursion, `sys_end(.., "cost", ..)` for a trace, `sys_supposed(id, "cost")` for a supposition. The rows that the circuit put out in a step are not told to rules. They depend on how the machine came to its state, and two machines with one state would then go apart.

## 5. A budget in time

`.budget r 50 ms` and `sys_budget` in time cut where the clock says. The place of the cut then belongs to what a step was given: the machine's record has to keep it, and a copy has to be told. It is a step of its own (DL5c), since it touches the record, the shards' log and the copies.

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

## 9. Steps

1. **DL5a.** `sys_program`, `sys_refused`, `sys_noted`, the reader. S1 to S3.
2. **DL5b.** `sys_budget`; whose a rule is, in `sys_rule` and in traces. S4, S5.
3. **DL5c.** Budgets in time, with a design of their own.
