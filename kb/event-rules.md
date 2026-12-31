```writ
{
  id: "event-rules",
  title: "Rules over events and state, kept up to date, that say why",
  status: "works",
  reviewed: "2026-12-31",

  problem: "Facts and events come over time, and rules say what follows from them and what is to be done: what has been so for how long, what holds for a kind of thing, what was decided in a like case. Each action is to be explained afterwards, and rules come and go while the program runs.",
  forces: ["a step costs by what changed, not by how many facts and rules there are", "the same events give the same actions", "every row and action has its reasons, by rule and fact", "what is not known is told apart from what is false", "rules are data: given, taken out and tried by a program or a model"],

  use_when: [
    "a program or a language model hands a part of its reasoning to rules, and wants it repeatable, cheap and open to questions",
    "alarms and workflows need time (so for ten minutes), exceptions, defaults by kind, or decisions by precedent",
    "the rules change at run time, and a change is to be tried first (what if) or taken back"
  ],
  avoid_when: [
    { if: "a handful of fixed conditions decides",
      instead: "code in the program's own language",
      because: "a machine takes 2 to 3 KB a rule, and an event some hundred thousands of instructions" },
    { if: "the question is one large query over stored data",
      instead: "SQL or a Datalog view (kb/embedded-sql.md), or Souffle for a program run once",
      because: "a machine keeps in memory what it derives, to have it when the next change comes" },
    { if: "the answer needs a search: a plan, a schedule, an assignment",
      instead: "a SAT, SMT or constraint solver, asked by an action of the machine",
      because: "rules derive all that follows; they do not try alternatives against a goal" },
    { if: "a production system needs it today",
      instead: "Drools, or Esper for patterns of events",
      because: "the language and the library are new (December 2026) and change" }
  ],
  alternatives: [
    { name: "Drools", try_first_if: "business rules on the JVM, with tools for those who write them",
      fails_when: "actions have to be explained by their facts, or suppositions made and taken back" },
    { name: "Souffle", try_first_if: "a large program over a fixed set of facts",
      fails_when: "facts change and the result is to follow" }
  ],

  anchors: {
    "circuit.machine.add": "963e5420e2da3683",
    "circuit.machine.step": "2972b2a3a5c866a1",
    "circuit.machine.why": "0decccd5b0595a63",
    "deem.library": "69633b07d6bc77f9",
    "docs.deem.library": "ca582d9ceb22326c"
  },
  stamped_at: "9ea5e7a23",
  docs: ["docs/deem-language-design.md", "docs/deem-components-design.md", "docs/deem-decisions-design.md", "docs/datalog-events-design.md", "docs/datalog-why-design.md", "docs/datalog-state-design.md"],
  examples: ["kb/examples/event-rules/house.cpp"],
  related: ["embedded-sql"]
}
```

# Rules over events and state

Deem is Memoria's dialect of Datalog, Souffle's with events, states, timers and actions.
`circuit::Machine` runs it in steps. Between two steps it is given facts, events, rules; a
step derives what follows and hands out actions. What was derived stays and is changed by
what changes.

## How

The example `kb/examples/event-rules/house.cpp` runs as a test. It is a house whose rules
switch off what has been hot for too long:

```cpp
circuit::Machine m;
const auto library = deem::library();
const auto program = *sql::parse_datalog(text, "house.dl", &m.declared(), &library);
m.declare(program);
for (const auto& rule: program.rules) m.add(rule, program.file_of(rule.loc));   // facts too: they wait for the step
m.step(time);
m.actions([&](size_t relation, auto row) { ... });
while (m.waiting()) m.step(time);                                               // what the step itself brought about
m.wake();                                                                       // the time that a timer waits for
```

Without C++: `deem rules.dl --steps script` runs a script of steps, and `deem --mcp` is a
machine for a model, with the same as tools.

**The library.** `.use NAME` brings a text of components in, `.init h = time.Held<symbol>(hot)`
makes an instance over a relation of one's own. `deem --library` lists them.

| Component | Says | Not for |
|---|---|---|
| `time.Held(on)` | since when a row has been there without a break; when so many seconds are over | something that may flicker: a step without the row begins it anew |
| `time.Spans(span)`, `time.Allen(span, meet)` | which of many intervals have a moment in common; how they lie, by Allen's relations | up to some thousands of intervals, or such as share a room or a person: the condition `a < d, c < b` is cheaper |
| `tree.Tree(up)`, `tree.Default(within, depth, given)` | what lies within what, the nearest common node; a value given high up holds below, unless a nearer one is given | deep chains: `within` has a row for each node and each of its ancestors |
| `precedent.Precedent(level, favours, decided, asked)` | a case is decided as an earlier one was, if it is at least as strong in all that spoke for that outcome; if none fits, or two disagree, all outcomes are possible and none is certain | weighing one factor against another: that is `need`, or somebody's decision |
| `cases.Cases(way, outcome)` | whether something comes out whichever way the unknown facts turn out, and which of them it turns on | many unknowns at once: each doubles the cases that are still open |
| `need.Choice(weight, serves, never)` | the act that serves the needs best among those allowed; a conflict, if that is not known or the lead is small | needs that cannot be measured by numbers against each other: a rule with labels |
| `question.Question(way, worth, wrong)` | which question goes out next, how long it waits, which answers are taken | the asking itself: an action goes out, and somebody answers |
| `commit.Commit(like, reason)` | a decision binds it and like cases, until there is a reason that was not known then | what is to be weighed anew each time |
| `forecast.Forecast(model, under, outcome)` | what the program would decide with less work; how often that was so, and whether a miss was the machine's own | what others will do: it is the program itself that is run, under a supposition |
| `observer.Observer(own, mark, blind)` | where the trace of a decision ended, whether what is not traced is the machine's own, and whether it can stand by the decision | decisions of which no trace was asked for as they were made |
| `measure.Tally(came)`, `measure.Counts(of)`, `measure.Places(of, asked)` | how often something was seen, and how many bits it takes to say it again; at a place where little was seen the places above answer | the chance of what nobody has seen: `level` is -1, and somebody else has to say |
| `code.Alike(has, asked)`, `code.Distance(alone, both)` | what has most in common with something; how much one description tells of another, by a compressor of one's own | what is to be certain: both are estimates, and put candidates in order |
| `learn.Worth(covers, says, outcome, price)`, `learn.Clash(has, outcome)` | whether a proposed rule is worth having or repeats the cases; two cases that look the same and came out differently | finding the rules: a model or a person proposes them |

**Lengths, draws, places.** `bits(w, s)` is the length of a code for what was seen `w` times of
`s`, in 1/65536 bit. `n = lot(w, seed, y)` with `min n` draws a `y` by its weight, the same for the
same seed, and keeps its winner when others come and go. `_ = pick w by seed : { offer(y, w) }`
draws by one search, for a group that is large ([deem-pick-design.md](../docs/deem-pick-design.md)). A `path` is a place in a tree in one cell: `path("0110")`, `up(p, n)`, `common(p, q)`
([deem-values-design.md](../docs/deem-values-design.md)).

**What is not known.** A relation with `key` has one value a key. Where rules disagree and
no label is over the other, no value is certain, and the candidates are in the relation's
gap: `gap j.outcome(m, _)` asks for them, an action rests on what is certain. A state
declared `open` tells what is not known from what is known not to be so.

**Why.** `why(relation, row)` is the tree of rules and facts under a row, `why_not` the
conditions that failed for a row that is not there. They look at the last step.

**Keeping it.** `deem --store FILE` and `dsl-engine/machine` keep a machine in a store; an
actor of Reeve has one as its state (docs/reeve-actors-design.md).

## What it costs

Median user instructions for a change and the steps it leads to, `build/release`:
`benchmarks/library_bench` for the components, `benchmarks/exceptions_bench` for three rules
without them.

| | with 100 rows there before | with 10,000 |
|---|---|---|
| three rules of one's own | 171,715 | 177,888 |
| `time.Held`: something begins to be so | 244,752 | 263,458 |
| `time.Spans`: an interval comes, 24 meet it | 944,594 | 964,011 (with 5,000) |
| `tree`: a leaf comes, with its inherited value | 625,597 | 795,747 |
| `precedent`: a case is asked about | 2,970,600 | 167,252,281 |
| `need`: a matter with three acts comes | 2,269,065 | 2,444,830 |
| `question`: an answer is tried and taken | 3,406,716 | 3,521,542 |
| `forecast`: a matter is foreseen by two models | 4,386,060 | 4,501,419 |
| `observer`: a decision is traced and looked at | 1,301,607 | 1,318,770 |
| `measure`: something is seen at a place in a tree | 2,401,686 | 1,213,943 |
| `learn`: a case comes, and eight rules are tested by it | 1,516,885 | 1,748,796 |
| `commit`: a decision that rests on another | 1,753,841 | 1,820,923 |

So an event costs some tens to some hundreds of microseconds, whatever is there already. `precedent` compares a
case with each decided one: with many thousands of them give it a relation of those that
matter. A rule takes 2 to 3 KB (docs/datalog-memory-design.md).
