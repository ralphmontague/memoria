# Deem in Reeve

**Status:** 2026-12-31, RD1 to RD5 built. Step 7 of [deem-language-design.md](deem-language-design.md). Reeve's rules are of [reeve-design.md](reeve-design.md), 4.6; its actors run as [reeve-actors-design.md](reeve-actors-design.md) says.

## 1. What there is

Reeve has rules in two places. An actor's `rules { .. }` are the rules of a `circuit::Machine`: they work in steps, and everything that Deem has got is a matter of words there. A module's `rules f(q: relation) { .. }` run once over the relations they are given, in the batch engine, which has no steps.

Tried in modules on 2026-12-31:

| In an actor's rules | |
|---|---|
| `.budget`, `may`, `gap`, `demand` | work |
| a state that the rules declare for themselves, `.decl own(x: number) state`, also `open` | works; no handler sees it |
| `key`, `.over`, labels | refused: `sys_over`, which comes with a key, is taken for a name of the program's |
| components of one's own over the actor's relations | refused: "there is no such relation" |
| `fact s(x)`, and with it traces and suppositions | refused: "relation 's' is not declared" |
| the machine's relations, `sys_unfinished` and the others | refused: "there is no relation" |
| `.use` | refused: there is no library |
| `+sys_program(..)` | taken, and each text is refused by the machine, which has no reader |
| an open or a dated state of the actor itself | no words for it |

Three of these have one cause. The rules' text is read by itself, and the actor's relations are brought in later.

## 2. Words for states and events

```
pub actor watcher {
    pub event told(room: text, v: bool) said;
    pub state hot(room: text) open dated;
    ..
}
```

- **`open`, `dated`** follow a state's columns, **`said`** an event's. They mean what they do in Deem ([deem-sides-design.md](deem-sides-design.md), 3; [deem-traces-design.md](deem-traces-design.md), 2 and 4).
- **`key`, `circular`, `least`, `greatest`, `demand`** are for what rules derive, and derived relations are declared in the rules, by `.decl`. So Reeve's own grammar has no words for them.
- A module's new version may add or drop `dated` and `said`, and a state may become `open`: its rows are then known to be so. From `open` to a plain state only what is known to be so comes over. If a former version has rows that are known not to be so, `on upgrade` has to name them.

**An open state in SQL.** A handler sees tables, and a table has the rows that are there. Of an open state two things can be known, so it is two of them: `hot`, what is known to be so, and `not_hot`, what is known not to be so. A row in neither is not known.

- An INSERT into the one takes the same row out of the other. So the three things that a rule can wish, `+hot`, `+!hot` and `-hot`, are an INSERT into `hot`, an INSERT into `not_hot` and a DELETE from the one that has it.
- What may be so, the bound, is derived. As with everything else that rules derive, a handler does not see it: it reads what the rules have put into a state.
- From outside, `pub state` gives `watcher_hot` and `watcher_not_hot` by the rules that there are for its name.
- An actor that has another relation called `not_hot` is refused, at the state's place.
- `not_hot` is a name for handlers. A rule says `!hot(r)` and `+!hot(r)`, and is told so if it uses the other.
- If a handler writes a row into both, the later statement counts, since each INSERT takes the row out of the other table.

**What rules have for themselves.** States and timers that the rules declare, a component's among them (`hots.since` of `time.Held`), are the machine's and no tables. The actor wakes for such a timer. In a new version one that is declared as before goes on with its rows. A timer that came due meanwhile fires as the new version begins. One that is declared otherwise begins anew, and `reeve_refused` says how many rows are gone (event `upgrade`): `on upgrade` has no name for them. What must not be lost belongs in a `state` of the actor.

**Dates** are for rules: `dated hot(r, t, by)`. The tables do not have them. What a handler wrote is from the "world", as for any machine that is written to from outside. In a new version of the module the dates begin anew, with the time at which the rows came over.

## 3. The rules know the actor

The rules' text is read with the actor's relations known, as a text of `sys_program` is read by a machine. Then components can be given them, facts can name them, and a key brings its `sys_over` as it does elsewhere.

- **The machine's relations** can be read: `sys_unfinished`, `sys_rounds`, `sys_tail`, `sys_fired`, `sys_changed`, `sys_rule`, `sys_step`, `sys_end`, `sys_would`, `sys_supposed`, `sys_supposing`, `sys_refused`, `sys_unanswered_E`, and wished: `sys_trace`, `sys_suppose`, `sys_would`, `sys_budget`, `sys_program`, `sys_over`. An actor still declares none with such a name.
- **What the actor has for itself**, `reeve_memo` and `reeve_ledger`, is not theirs: "there is no relation", as before. A trace or `sys_changed` that would name them leaves them out.
- **The type `fact`.** A column of a relation that the rules declare can have it, and so can an action's: `do explain(what: fact, why: text) once { .. }`. The action gets the fact as it is written, `hot("kitchen")`, a text. An event and a state of the actor cannot have such a column, since then a handler or a caller would have to make a fact out of a text; a rule can, by `fact hot(r)`.
- **SQL's types** in a fact, a component's parameters and a text are those of the relation's columns, as in a rule.

- **Reeve's names of types** can be used in `.decl` and for a component's parameters: `text`, `int`, `bigint` and `bool` besides Datalog's own and SQL's. A boolean is written as a text, `told(r, "true")`.
- **The end of an action** that was given a fact, `explain.failed(what, ..)`, has the fact's text, as the action had it.
- What was not declared has no place among a component's arguments: `.decl` it first.

A rule's error keeps its place in the module's text. One within a component of the library is told at the `.init`, with its place in the library after it.

## 4. The library

`.use time` in a module's rules takes the text from the server's library when the module is defined, and **the text is kept with the module**. A server that has another library later runs the module as it was. CREATE OR REPLACE takes the texts anew.

- An actor's version is a hash of the module's text and of all that it uses. The library's texts belong to these, and to the file in `NAME.actors/modules`.
- They are the body of a function `m.library()` in the module's schema, which is there if the rules bring in a text: `select name, text from m.library()`. So pg_dump has them, and a restored module has the texts that it had, whatever library the server has where it is restored.
- `reeve_modules.library` has their names.
- What is wrong in a text of the library is told at the line of the module that brings it in, with the text's own place: `line 6:1: rules: .. (library/time.dl, line 4)`.
- The library's columns that are moments have the type `instant`: a number in `deem`, a `timestamptz` in an actor. Spans of time are in the units of `now`, which in an actor are microseconds: `hots.span($period)` with `const period = interval("1 minute")`.
- The server gives the library to the engine (`Database::set_library`); msqld and msql do. Without one `.use` is refused.
- An action of a component, `asks.put(q, n)` of `question`, is a relation in an actor, and a rule makes one of the actor's own actions of it: `ask(q, n) :- asks.put(q, n).` with `do ask(q: int, n: bigint) once { .. }`. `.decl f(..) action` at the top of an actor's rules is refused.
- What a component is given by facts, `.decl limit(seconds: number) input`, is given so here too.
- The rules of a module, `rules f(..)`, have the library too (section 7).

## 5. Why

The answers of a machine are in the rules by section 3. Whoever stands outside asks between two steps, as `ask` does, and changes nothing:

| | |
|---|---|
| `reeve_actor_why(a, 'hot("kitchen")')` | a text: the tree of reasons, as `reeve_why` writes it, or what is missing if the fact does not hold; `_` stands for any value |
| `reeve_actor_would(a, 'told("kitchen", "true"). -hot("hall").')` | a `jsonb`, what if: the facts come with one message, rows of states and timers with them, `-` before one that goes. The answer is what would be done and what would differ |

```
{"does": [{"action": "warn", "args": ["kitchen", "it is hot"]}], "sends": [{"to": "..", "event": "heard", "args": [1]}],
 "cancels": [], "came": ["hot(\"kitchen\")", "warm(\"kitchen\")"], "went": ["!hot(\"kitchen\")"]}
```

- Handlers run too, on the bench, and it goes back. A handler that refuses gives `{"refused": "which room?"}`. A step that is stopped, by its limit or by who asks, is an error.
- What is known not to be so is `!hot("hall")` in both, in the question and in the answer.
- `came` and `went` name events' consequences among states, timers and what the rules derive, a state of the machine that the rules wish (`sys_budget`) among them. They are sorted.
- `problems` has the reasons for which texts and budgets would be refused (section 6), so a text can be tried before it is sent.
- It is asked between two steps, for the present moment. What time alone would bring is not asked yet.
- The places are lines of the module, of the library, or of a text by its name: `by "house", line 2: warm(r) :- hot(r).`
- **Who may**: the owner of the module, as whoever may define it. The reasons show all of the actor's state, which `pub` does not give to others.
- In a test they work on the test's actors.
- A trace is for the program itself, and is the same in every replay. `reeve_actor_why` is for a person or a model that looks at the actor.

## 6. Rules as texts

`+sys_program("house", t) :- learned("house", t).` needs a reader. The body gives the machine one: it reads with the actor's relations known, looks at SQL's types as the definition does, and refuses what the definition refuses. A text may use the library's components that the module has in its version, and no others: a replay has to find what there was.

- **What a text can do** is what the module's rules can: wish changes of the actor's states and timers, order its actions, take orders back (`-warn(r, _) :- left(r).`, whatever arguments are given), read the events, declare relations, states and timers of its own. It cannot declare an action, or name what the body keeps for itself.
- **A refusal** is `sys_refused(fact sys_program(..), why)`, for the rules, and a row of `reeve_refused` for whoever looks after the actors: the event `sys_program`, the arguments the name and the text, and why, ``{house}:1:15: there is no relation `hott` (is `hot` meant?)``. So is a budget that a rule wishes and that cannot be. Several in one step come in the order of their facts, and a replay tells of the same.
- **A new version** gets the texts and the budgets with the other states, and reads the texts against its own relations. One that does not fit any more is refused as above, and the actor goes on without it.
- **What texts have declared** goes to the new version too, as it stays when a text goes: a text may rest on what another one brought that is not there any more. What the new module declares by the same name comes first. Rows that have no place then are told of, as those of the module's own rules (section 4).
- **Work.** A text that a model writes is as good as the model. A step has its limits (reeve-actors-design, 3), and an entry that goes past them is refused whole, so a bad text does not stay.

## 7. A module's rules

`rules f(q: relation)` with a word that needs a sequence of steps was refused at its run: "'v' has a key: it needs steps, and this is a run". For some of these words the steps do not matter: `key` with labels and `.over`, `circular`, `least` and `greatest`, and `may` and `gap` of what rests on them, have a meaning over relations that are simply given. Such rules run in a machine instead, made for the call and gone after it: the relations it is given are inputs, and it makes one step.

- **Which engine** is decided by the text, at the definition: the batch engine takes all that it can. One of these words, or a fact as a value, and it is the machine.
- **Still relations.** `f(q).v` is a relation as before: it can be a part of a query, and its rows are computed when it is used, each time anew.
- `v` gives the rows that are certain. What is in the gap is asked for by a rule: `perhaps(x) :- gap v(x).`
- **The library.** `.use` works as in an actor's rules, and the texts stay with the module (section 4).
- **Refused, at the definition now**: states, events, timers, actions, phases, budgets, `now`, `+r` and `-r`, traces, suppositions, texts. There is nothing for them to last over.
- `reeve_why` runs the rules in a circuit already, and does it in the same machine then.
- **An interrupt** ends a run, `statement_timeout` too, between rows and between the levels of a recursion.
- **What they are is made once.** The rules as a machine's type are kept by the session, by the rules, the relation asked for and the types of what is given. A call makes a machine of that type.

Costs, one call of three sets of rules (a join, a recursion, a count) over two relations, by `benchmarks/reeve_rules_bench`, instructions:

| Rows in each | Batch engine | Machine |
|---|---|---|
| 10 | 1.16 to 1.18 M | 0.68 to 0.71 M |
| 1,000 | 13.8 to 14.6 M | 17.4 to 19.0 M |
| 100,000 | 977 to 994 M | 1,440 to 1,477 M |

Most of it is the rows that come in, so the three sets cost the same. The two engines stay what they are: the batch engine for what is computed once, and it answers a condition from outside by magic sets; the machine for rules with the words that only it has.

Views, `CREATE VIEW .. AS DATALOG`, are not touched: whether a kept view may have a key or a least column is a question for the circuit under them.

## 8. Laws

- **R1. The same machine.** A program as `deem --steps` runs it and the same as an actor, with the same events at the same times: the same states, gaps and actions. By the random stories of `tests/circuit`, put into the words of Reeve.
- **R2. The bench is the machine** (S4 of the actors) for open states: `hot`, `not_hot`, after each entry, whoever wrote them, a rule or a handler.
- **R3. Replay** (S1, S5) with texts, budgets, traces and suppositions among the rules.
- **R4. A module is its texts.** With another library in the server a module that was defined does what it did; a new definition takes the new texts, and is another version.
- **R5. A module's rules** in a machine give what the batch engine does, for programs that both take.
- **Costs**: section 7 for a module's rules. An actor that uses nothing of this pays nothing, by `benchmarks/reeve_actor_bench`.

Measured for RD1, instructions for an entry before and after (`reeve_actor_bench N 1 EVENT`, the difference of two lengths):

| Entry | Before | After |
|---|---|---|
| `nothing` | 116,273 | 115,178 |
| `ruled`, one rule | 372,730 | 373,649 |
| `handled`, one statement of SQL | 810,532 | 810,731 |
| `both` | 2,078,356 | 2,078,478 |

An awake actor with ten rows has 30.3 KB as before, and 355 bytes on the shelf. After RD4 the four are 115,160, 374,000, 810,352 and 2,078,500.

With rules that came as texts (`taught`, `learnt` of the same benchmark): an entry that two rules of a text work on takes 380,708, and one that brings another text of two rules in the place of the last 1,255,350, which is 0.12 ms.

## 9. Steps

1. **RD1.** Built. Sections 2 and 3. R1, R2, R3 without texts: `memoria_unit_tests "[deem]"`.
2. **RD2.** Built. Section 4. R4: `memoria_unit_tests "[kept]"`, `msqld.pg_dump`.
3. **RD3.** Built. Section 5: `memoria_unit_tests "[looks]"`. `circuit::Telling` writes the tree for `deem`, `reeve_why` and this.
4. **RD4.** Built. Section 6: `memoria_unit_tests "[texts]"`. R1 and R3 by chance, half of the programs with rules that come, change and are refused while they run, budgets, traces and suppositions among them.
5. **RD5.** Built. Section 7: `memoria_unit_tests "[called]"`. R5 by 60 programs made by chance.

After them, built: [reeve-brief.md](reeve-brief.md), what a model is given to write Reeve by, has a section on this, "Exceptions, and what is not known", and a seventh program, [house.sql](../examples/reeve/house.sql): an actor that watches a house, with an open state, exceptions between its rules, `time.Held`, and an answer to why.
