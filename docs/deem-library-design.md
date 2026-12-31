# Deem: the standard library

**Status:** draft 2026-12-29. Built 2026-12-30: how components are delivered, and `time`, `tree`, `precedent` (LB1, [deem-components-design.md](deem-components-design.md)); that document says what they are now, and the sections here what was thought before. Built 2026-12-31: `need`, `question`, `commit` and the first agent (LB2, [deem-decisions-design.md](deem-decisions-design.md)); `forecast`, `observer`, and the first agent whole (LB3, [deem-observer-design.md](deem-observer-design.md)); `measure`, `code`, `learn` (LB4, [deem-measure-design.md](deem-measure-design.md)). Second of three documents, after [deem-language-design.md](deem-language-design.md) (the language, the split into three parts, the marks) and before [deem-structures-design.md](deem-structures-design.md). What the user decided is marked **(user)**.

General concepts, ready to use, written in the language **(user)**. Each is a component of rules. A model takes one, gives it its relations, and adds its own rules beside. It can also read the component's rules, ask `why` of its rows and replace it.

## 1. What a component is

- **Rules only.** What cannot be said by rules belongs to the language or to a structure. If a component is too slow, its relations get a structure (`by`), and its rules stay.
- **An interface**: the relations it reads, those it gives, its events and actions, its parameters.
- **Its laws**, as programs with expected rows, and random ones against a plain model where there is one.
- **Its costs**: what an event costs, in instructions, by a named probe.
- **An entry in `kb/`**: for which problem, and when not.
- **A version.** A machine keeps the text it has, and that is its version.

**How it is delivered** (the first step is made precise in [deem-components-design.md](deem-components-design.md)):

- **A component is a text**, `dsl-engine/deem-lib/need.dl`, in the language and nothing else: one or more `.comp`, with comments that a model can read. The build puts the texts into the library of the machine, so that `deem`, the server and a test have the same ones and no path to files is needed.
- **`.use need`** brings the definitions in, `.init n = need.Need<..>(..)` makes an instance, as `.comp` and `.init` do now. `deem --lib DIR` takes the texts from a directory instead, for work on them.
- **The machine keeps what it uses**: the component's name, its version and its text, with its own rules in the store. A server with a newer library changes nothing in a machine that lives.
- **Tests** are scripts in `tests/circuit/steps`, which run on machines of a type and on machines opened again as well, and random programs against a plain model.
- **One copy for many machines**: a type's rules are kept once ([datalog-memory-design.md](datalog-memory-design.md)), and the components of a type with them.

A module of Reeve can hold components of its own.

Tried 2026-12-30 on the machine as it was. A component in the program or added while it runs, definition and `.init` in one piece of text, worked, and `why` went through its rules. Three things were missing, and LB1 has built them:

1. A running machine forgot a definition after the piece of text it came in: a later `.init` said "component 'Held' is not defined".
2. A component could not take a relation as a parameter ([deem-language-design.md](deem-language-design.md), 8), so what it read was copied into it. Nearly all the components below take one, so this had to come before LB1 and not with DL5.
3. `why` named a component's rule by file and line. With labels (section 4 there) it names the component and the rule.

| Component | Question | Stands on | Structures |
|---|---|---|---|
| `time` | how long, before what, known since when | timers, `path` | |
| `tree` | what is this a kind of, what lies within | `path`, exceptions | order by path |
| `context` | what holds under this assumption, for that person | exceptions | |
| `cases` | is it so whichever way the unknown turns out | `open`, `gap` | |
| `measure` | how often, how sure, how surprising | `bits`, `pick` | counts, weights with sums |
| `code` | what is this like, which description is shorter | `measure` | codes |
| `learn` | is this rule worth having | `code`, records | |
| `precedent` | how was a case like this decided | `tree`, `code` | |
| `question` | whom to ask, and is it worth asking | `open`, `cases` | |
| `need` | what matters now, and how much | `measure` | |
| `forecast` | what would I do, with less work | suppositions | |
| `observer` | where did I stop, and is that part mine | traces, `forecast` | |
| `commit` | what have I decided, and does it bind me | `observer` | |

## 2. Facts and where they lie

### `time`

`held(x, 60)`: a condition has been so for 60 seconds without a break. Written with a state, a timer and two wishes; tried on today's machine, 2026-12-29:

```
+since(m, t) :- +hot(m), now(t).
-since(m, t) :- -hot(m), since(m, t).
+due(t + 60, m, t) :- +hot(m), now(t).
held(m) :- due(_, m, s), since(m, s).
```

**Intervals** with Allen's relations (before, meets, overlaps, during). An interval is covered by paths, at most two for each power of two, and two intervals meet when a path of one is above or equal to a path of the other. So "which intervals does this one meet" is a number of equalities, a lookup each, kept up to date as any join.

**Two times.** When a thing was so, a column of the author's; and when the machine learned it, the step's time of a `dated` state. "What did we know on Monday about March" needs both.

### `tree`

A tree of kinds, of places or of concepts. A node has a path; `kind(x, p)` puts things into it.

- `within`, the nearest common node, the nodes above.
- **Defaults with exceptions**: a value given at a node holds below it, unless a node nearer to the thing gives another. It is the language's exception with `over` taken from the depth. So the coarse part of a fact stands once, high up, and corrections stand below: leaving out the lower levels loses detail by degrees and leaves the rest true as a default.
- **Regions and intervals** as covers by paths.

A thing may stand in several trees, one for each point of view. Lattices, where a node has several parents, are written as rules over pairs and have no path.

### `context`

A fact is so within something: an assumption, a theory, what another agent believes.

```
.init c = Context<fact>
c.parent("ann thinks", "world").
c.says("ann thinks", fact open("shop"), "no").
c.holds(x, f, v)              // what the context says, or else what its parent holds
```

A context inherits from the one it is in and keeps only what differs: an exception again. They nest: what Ann thinks that Bob thinks. Only relations that somebody puts into a context pay for it.

- **Theories side by side.** Two ethical theories judge the same case, each in its context, and the rules compare what they say. Tried 2026-12-29 with a column for the theory.
- **Unlike `what if`**: a supposition is the whole machine for a moment, and one at a time. Contexts live beside each other and hold only what was put there.

### `cases`

Makes a gap smaller by work. For an open fact on which a question rests, the rules are evaluated for each way it can be, and what comes out the same every time is certain.

```
way(c, 1, fact consent(c)) :- gap consent(c).
way(c, 1, fact !consent(c)) :- gap consent(c).
out(c, fact verdict(c, v)) :- verdict(c, v).
.init k = cases.Cases<symbol>(way, out)
+k.ask(c, 5000) :- +act(c), gap verdict(c, _).
k.settled(c, o)              // the same outcome for every answer
k.turns_on(c, 1)             // the outcome depends on the answer to the unknown 1
```

Built 2026-12-30: [deem-components-design.md](deem-components-design.md), 5.

**Not by rules alone** (seen 2026-12-30): the program's own rules have to be evaluated once for each answer, and a component does not have them. So a rule may ask for a supposition as it asks for a trace **(user, 2026-12-30)**: `+sys_suppose(id, fact, budget)`, Q5. `forecast` uses the same.

The work grows by the product of the unknown facts of a question. So they are split one after another, in the order of their numbers, and only where the outcome is still open; the work for each is divided among the cases. When it is used up the rest stays in the gap. More work, a smaller gap, and a true answer at every moment.

## 3. Uncertainty

Four kinds, which are told apart by what removes them:

| Kind | Example | What removes it | Here |
|---|---|---|---|
| an unknown fact | was there consent | a question | `open`, `question` |
| chance | will the machine fail today | the event itself | `measure`, `draw` |
| a vague concept | is this danger "grave" | a decision, which becomes a precedent | `precedent` |
| theories that disagree | duty or consequences | a resolution, or a commitment to one | `context`, `commit` |

The theory is information theory, and nothing is to be invented **(user)**. General probabilistic logic programming works for tiny tasks only **(user)**, and is not attempted: exact inference over unknown dependencies is a service.

### `measure`

Counts, and what follows from them: frequencies, surprise, entropy, what one thing tells about another.

- `freq(k, x, w)`: how often `x` was seen under `k`, `k` a path: the counts of every node above are there as well.
- **Backing off.** For a node seen too seldom the node above answers, with what was seen below it weighed in. The last step up is an **escape**: nothing here has seen anything like it.
- **Entropy of a range** from two sums, `S = Σ w` and `T = Σ w log w`: `log S - T / S`. One descent in a structure that keeps both.
- **How sure**: every number comes with how many observations it rests on. Two observations give a wide bound, and the rules can read it.

A draw by weights (`draw`, `pick`) is the other direction: from frequencies to an example. A table of rows with weights and a seed is a generator, and an escape hands over to a model (section 5).

### `code`

**The length of a description, given another: `C(k, x, y)`**, the bits it takes to describe `x` by the code `k` when `y` is known. Simplicity and compression belong to the basis of the logic **(user)**.

- **The code is a parameter or a hyperparameter (user).** It is an argument, never a silent choice.
  - *Parameters* of a code follow the data: counts, weights. Their own length belongs to the description.
  - *Hyperparameters* are chosen: which attributes, in which order, how deep. A change makes a new version. Lengths by different codes are not compared or added: `C`'s rows carry `k`, and the component's rules join on it.
  - **Between known codes no choice is needed**: their mixture is longer than the best of them by at most `log2(1/w)` bits, `w` its weight, once for the whole of the data.
- **The code that comes with the library** is the logic itself: what the rules derive from `y` costs nothing, and the rest costs `bits` by the counts of `measure`. An ordinary compressor finds worse neighbours where the facts are few, and about as good ones where there are ten or more (the trial below).
- **A model as a code**: its `-log p`. Too dear for each case. On a sample it shows how much shorter a description could be, and so what the library's code does not see.

From it:

| | |
|---|---|
| **likeness without a task** | NCD: `(C(xy) - min(C(x), C(y))) / max(C(x), C(y))`, the computable stand-in for NID **(user)** |
| **likeness for a task** | the cost of taking `y` for `x`: `Σ p(d|x) log(p(d|x) / p(d|y))` over the outcomes `d`. Not symmetric |
| **a tree of concepts** | the pair whose merging loses the fewest bits about `d` is merged, again and again; the path in that tree is the concept's code |
| **a theory against another** | its own length and that of the data by it |

NCD needs no experience and serves at the start. The second needs outcomes. It was expected to take over as they come, and in the trial below it does so only for a narrow question. Which outcomes count is said by a need, so likeness depends on what the machine is after.

Four cautions, each with a rule in the component:
1. **What was not compressed is not random.** A regularity found is a proof, one not found is nothing. `C` is an upper bound on the true length, so its side is known. NCD is a ratio of such bounds and has no side: it is an estimate, orders candidates and supports no `must`.
2. **What is large is not what matters.** Two texts are alike in their language before they are alike in their meaning. What all have in common goes into the condition, and the rest is compared.
3. **What is rare is not cheap.** An exception takes few bits and may be somebody's life. Bits are multiplied by the stake, and constraints (section 4) are never compressed away.
4. **Few data**: the choice of the language decides, and the numbers mean little.

**The trial** (2026-12-30, a script): does `C` find sensible neighbours among real short facts? Two sets. 468 things from the Gellish dictionary of engineering, each with the kinds of aspects it can have ("a pump can have a design temperature"), 8 facts in the median; checked by the part of the dictionary the thing was put into, which the code did not see. 582 Debian packages with what they depend on, 6 facts; checked by the archive's section. The share of things whose nearest neighbour is of the same part:

| | Gellish | Debian |
|---|---|---|
| a neighbour at random | 0.12 | 0.08 |
| share of facts in common, no code | 0.63 | 0.62 |
| `bits` by counts | 0.62 | 0.63 |
| `bits`, and what rules derive is free | 0.59 | 0.69 |
| share in common, derived facts among them | 0.61 | 0.68 |
| zlib on the facts as text | 0.61 | 0.63 |
| an opaque code (SVD, 40 numbers) | 0.62 | 0.62 |

A difference below about 0.03 is noise. What follows:

- **The neighbours are sensible.** One fact hidden in each thing costs 4.3 bits instead of 8.1 when five neighbours are known (Gellish), 6.5 instead of 8.4 (Debian).
- **Bits are no better than counting common facts** for finding a neighbour. The simple measure is the first choice there: whole numbers, and an ordinary join.
- **The logic as a code helps where its rules are about the matter.** With dependencies of dependencies it gains 0.07 (0.04 to 0.11). With a general taxonomy of aspects it loses 0.04. So which rules count as knowledge is a hyperparameter too.
- **The distance means something**: in Gellish the nearest quarter of the neighbours is right in 0.72 to 0.79, the farthest in 0.31 to 0.38. Among the packages this holds for the code with derived facts and hardly for the plain ones.
- **Few facts, poor neighbours**: 0.34 with 3 or 4 facts, 0.78 with 10 and more (Gellish); no such difference among packages.
- **Outcomes** did not help when the outcome was the part itself, with up to 320 known. For a narrow yes or no, by the five nearest, they did: 0.95 against 0.84 with 20 known (Gellish), 0.78 to 0.80 against 0.74 with 160 (Debian).

41 % of the Gellish things have a twin with the same facts, since its authors worked from data sheets. Without neighbours that share 60 % and more, the measures by facts fall to 0.50 to 0.53 and keep their order, zlib falls to 0.47 and the opaque code to 0.37.

**So `bits` is for what has to be added up**: whether a rule is worth its own length (`learn`), whether a question is worth its cost. That use has not been tried.

### `precedent`

A vague concept is given by decided cases. A case at least as strong as a decided one, factor by factor, is decided the same way. What lies between the precedents is in the gap. A new decision there is a new precedent. No rule says what "grave" is, and yet each answer has a reason: the case it follows. Tried 2026-12-29: about 0.3 ms a case with 100 precedents, 2 ms with 1000.

`code` finds candidates when the factors do not match one to one.

### `learn`

**Is a rule worth having?** With it the description of the recorded cases is shorter, its own length and its exceptions counted, or it is not. The same for a new attribute. The measure keeps out rules that only repeat the cases.

- **Who proposes**: a model. Choosing the dimensions is what it can do and rules cannot at a bearable cost **(user: this is the boundary between the two)**. A model need not say why it proposes; the proposal is tested apart.
- **When it is asked**: cases with the same attributes and different outcomes. The projection has lost something, and the question is concrete: what tells these two groups apart?
- **Attributes given by a model** have a clear name and an unexplained value. The trace says `label` there. The component counts how often each was wrong, tries the same case in other words, and lists those worth replacing by rules over simpler ones.
- **Outcomes come from outside**: what happened, what a person decided. A code tested against conclusions that were drawn with its help confirms itself. The component takes outcomes only from relations that no rule of the machine writes.

## 4. What matters

### `need`

Needs are apart from the Observer and come before it: they work when there is no conclusion about oneself at all. The form is Anokhin's acceptor, as in Synthea: a target held against what really came.

| Relation | |
|---|---|
| `want(k, target)`, `weight(k, w)`, `active(k)` | the need |
| `got(k, value)` | from events only, never from the machine's own conclusions |
| `off(k, d)`, `trend(k, d)` | how far, and whether it gets better: the signal that Synthea calls an emotion |
| `serves(act, k, gain)` | the program's rules: what an action does for a need |
| `never(act)` | constraints that are not traded |
| `choice(act)`, `conflict(k, j)` | the result |

- **Constraints are a tier of their own**, above all weights. An act is allowed when `never` is not even in `may`: with a possible harm in the gap the act waits. A very large weight in place of the tier would let enough small gains buy it.
- **A choice**: among the allowed acts the greatest sum of weight and gain. When the best two are close, or something they rest on is in the gap, it is a **conflict**, and no `must choice` comes.
- **What it gives the others**: the outcomes by which likeness is measured, the stake of a question, the share of the budget.
- **Curiosity** is a need whose value is how much shorter descriptions become.

**What is cheap and what is not.** An event without a conflict goes through the ordinary rules and that is all. Traces of oneself, forecasts, cases and draws are started by `conflict`. So the dear part is paid for where needs collide, which is also where, by Synthea, the Observer shows.

### Resolving a conflict

A conflict runs a procedure **(user)**. In this order, each step only if the ones before did not settle it:

1. an existing commitment (`commit`);
2. a heuristic of the program: the older rule, the lesser harm, the reversible act;
3. more work: `cases`, a greater budget;
4. more information: `question`;
5. a draw by the weights, with its seed kept;
6. handing the matter to the model or to a person.

Which steps there are, their order and their bounds are rows.

### Theories of what is right

Moral and ethical theories have to be supported directly **(user)**. Of the library they need what is above: the needs of others in contexts of their own, constraints that are not traded, precedents for vague concepts, theories side by side, a conflict that is seen. A theory of a common good is then an ordinary set of rules. The library has examples and prescribes none.

## 5. What the rules cannot do: `question`

The reasoner gives a frame, in which the model does what the reasoner cannot **(user)**. The frame's holes are open relations, and a question is about one of their rows.

```
.init q = Question<consent, outcome>
q.stake(c, w) :- ...                 // from the needs
ask(id, f, answers, basis)           // action: the fact, what may be answered, what depends on it
answer(id, a)                        // event
```

1. **Is it worth asking?** Only when the answer could change the outcome: `turns_on` from `cases`. Among those the greatest stake for its cost first.
2. **Whom?** The program's rules say: a person, a service, a model, the rules' own service for deep search. What goes out is the gap, so a service gets the part in dispute and not the whole task.
3. **The answer** is tried as a supposition first. If it contradicts what is certain it goes back with the `why`. If not, it comes in as `label`, with its source.
4. **"The question is wrong"** is among the answers always. Otherwise a model presses the case into a frame that does not fit, and what is lost is a new dimension.
5. **A time limit** ends the waiting: the fact stays unknown, and the machine decides without it, knowing that.

An escape of `measure` is such a question too: what is frequent the machine produces, what is new it asks for. The share of escapes shows where the boundary is, and whether it moves.

## 6. Oneself

### `forecast`

What would I decide, with less work? The machine makes a supposition (`sys_suppose`, Q5; today only somebody outside can) with the case and a small budget, and keeps what came out beside what it then decides. The record of the two is what the next component reads.

A correction that is affordable and makes the forecast right shows that the difference was a matter of calibration. A difference that stays above a threshold, whatever was tried, is counted as curvature. Only the first can be shown for good: that nothing affordable would help is never proved, and the component says "not found".

### `observer`

The three conditions of Synthea, each with a switch, so that it can be taken away and the difference seen:

| Condition | Rules |
|---|---|
| it **meets** the boundary while looking at itself | a trace of its own decision with an end `cost` or `lost`; a forecast of itself that failed; a decision made with a gap under it |
| it **concludes** | `open_to_me(d)`: something in `d` is not fixed by anything I traced (E). `mine(d)`: every such end is in `self` (M) |
| it **acts** on that | what is `mine` may be committed to; what has an end in `unseen` is not, and is reported |

- **M is derived, and can be denied.** An untraced end in `world` or `unseen` means the cause may be outside. Without `unseen` the machine would take what was put into its state for its own.
- **Tests.** The same case with other budgets: the boundary moves, and with it the conclusion. A state changed from outside: `mine` is not there. A run from outside with no bound: the whole trace, and `mine` was true at its horizon all the same.
- **The other effects** that Synthea lists (mystery about the world, trust in another) are read here as the same remainder in another place: the world's, another's. They get no components of their own until one is needed.

The component is a function of a machine that reasons about itself. Whether anything is felt is a question it does not touch.

### `commit`

Where it cannot foresee itself, the machine can bind itself: it decides, writes the decision down, and derives from it afterwards.

| Relation | |
|---|---|
| `bound(case, choice, d, since)` | decided, with the decision it came from |
| `follows(case, choice)` | for a like case the choice is the same: a rule that is over the program's ordinary ones |
| `revise(case, why)` | an event with a reason; without one the attempt is refused and recorded |
| `cost(case, bits)` | what else rests on it: how much would have to be thought again |

- Pressure without reasons does not move it, reasons do, at a cost that is visible.
- The hold of a commitment weakens with time by a parameter: too fast and it binds nothing, too slow and nothing changes.
- **For a model** the frame is where its earlier decisions are. Between two runs a new prompt redirects it whole; what it committed to here is still there. So the agent is the pair, the model and the machine.

## 7. The first agent

The smallest program that uses the parts together, and the test of the first steps: a courier with two needs, to arrive and to stay safe.

1. An event asks: go by the river? `arrive` says go. `safe` says stay if there is ice on the way.
2. The search for ice is a recursion with a budget. It is cut: `danger` is in the gap.
3. The needs pull apart: `conflict`. No action goes out.
4. A trace of the two rivals with a small budget ends in `cost`, in `self`.
5. A greater budget is tried, then a question to somebody at the river, with a time limit.
6. No answer comes. The machine waits, writes the decision down with its reason: I did not look further than this.
7. The next day a like case follows the decision. The answer that comes then is a reason to revise it.

| Checked | |
|---|---|
| the same events, the same record | the same rows and actions |
| budgets 3, 6, 20 | wait, stay, stay; never two decisions at once (today at 6 there are two) |
| ice reported by nobody, a state changed by hand | the decision is not `mine` |
| every decision | has a trace whose leaves are events, or ends with their kinds |
| an event without a conflict | costs what it costs without these components |

## 8. Steps and questions

1. **LB1.** `.use`, definitions that a machine keeps, relations as parameters; then `time`, `tree`, `precedent`: rules, after DL1 and DL2. `cases` after `sys_suppose`. Built.
2. **LB2.** `need`, `question`, `commit`, and the first agent but for its step 4. Built: [deem-decisions-design.md](deem-decisions-design.md).
3. **LB3.** `forecast`, `observer`, after DL3. The whole of the first agent. Built: [deem-observer-design.md](deem-observer-design.md).
4. **LB4.** `measure`, `code`, `learn`, after DL4. Built: [deem-measure-design.md](deem-measure-design.md).

**Before LB4, a second trial** (made, [deem-measure-design.md](deem-measure-design.md), 1): does a description's length, the rule's own counted, tell a rule worth having from one that repeats the cases? The first, of neighbours, is made (section 3, `code`): `precedent` can stand on common facts, and does not have to wait for LB4.

- **Q1. Codes that cannot be read.** *Recommended:* one made of named attributes, as long as it loses little against an opaque one (an embedding) by the bits about the outcome. `code` measures the difference.
- **Q2. Trees, or lattices as well?** *Recommended: trees*, several of them. A lattice when a real program needs one.
- **Q3. One coarse tree for all needs, refined by each, or a tree for each?** *Recommended:* one coarse tree, tried first. It holds only if needs really agree on the coarse differences.
- **Q4. Does what another agent believes come by its messages only**, or may an actor read another's state? *Recommended: messages.*
- **Q5. Who evaluates the program for a supposed answer?** `cases` and `forecast` need it, and rules cannot. Decided by the user, 2026-12-30: a rule may ask for it, `+sys_suppose(id, fact, budget)`, and the outcome comes as events in the next step, as with `sys_trace`. The machine has suppositions already, for somebody outside.
