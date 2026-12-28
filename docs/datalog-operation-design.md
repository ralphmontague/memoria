# Datalog in a DBMS: how it runs

**Status:** draft 2026-12-25, a record of a discussion with the user. Built since, in another form than section 8 has it: actors with durable queues, in msqld too ([actors-shard-design.md](actors-shard-design.md), [reeve-actors-design.md](reeve-actors-design.md), 2026-12-28); their state is a rule machine. The user likes the actor model
(section 3) and asked for it to be written down. The rest is proposed, and section 9 lists what is to be decided. It continues
[datalog-reasoning-design.md](datalog-reasoning-design.md) (D7, D8, D12, D14) and stands on
[datalog-events-design.md](datalog-events-design.md): `circuit::Machine`.

The first use of the incremental mode is another one, and is built before this (the user, 2026-12-25): Datalog programs as views,
[sql-datalog-views-design.md](sql-datalog-views-design.md). They follow in the writer's transaction and need no machine.

## 1. The question

`Machine` is a loop that somebody has to turn: give it events, call `step`, carry out its actions. In the tests a script
does it. This document is about who does it in a database, in which transaction, and what is there after a crash. The second
part (section 6) is about batch evaluation beside the incremental one.

## 2. What a DBMS has and what it lacks

A DBMS works when a client asks. Between requests nothing in it runs. It has no clock that starts something, and a `NOTIFY` is lost
if nobody listened.

It does have a stream of events: its commits. In PostgreSQL the stream is hard to use, as there are many writers and their
order is known only after the commit. Memoria has one writer a branch
([msqld-concurrency-design.md](msqld-concurrency-design.md)), so the order is total and there from the start.

| Needed | In msqld today |
|---|---|
| a total order of changes | yes: one writer a branch |
| consistent reads that wait for nobody | yes: snapshots |
| an atomic write of a step's outcome | yes: a transaction |
| many commits made durable at once | yes: group commit |
| a durable queue | no; `NOTIFY` lives in the process's memory |
| something that runs without a session | no |
| timers | no |
| delivery of actions | no |

## 3. The machine is an actor

A program is an object of the database. It has a queue of what comes in, a state, timers and a queue of what goes out. A fiber of the
server runs it, without a client.

    a client's transaction        the machine                      outside
    ----------------------        -----------                      -------
    rows into the queue  ------>  takes one entry
    COMMIT                        computes the step (no writer)
                                  one transaction: the place in
                                  the queue, the state, timers,
                                  actions               ------->   delivery, once durable
                          <------------------------------------    an answer is a new entry

1. **In.** A client's transaction puts events into the machine's queue. Changes of tables that the machine reads go there too,
   in the same transaction.
2. **The step.** The machine takes an entry and computes, without the branch's writer. It can, since what it reads is its own:
   its state is changed by nobody else, and others ask for a change through the queue.
3. **The step's commit.** The writer is taken for a short time. One transaction writes the place in the queue, the changes of
   the state, the timers and the actions.
4. **Out.** An action is delivered when its step is durable, at least once, with a key: the machine, the step, the number
   within it. The receiver knows a second delivery by the key. An answer comes as a new entry.

**Why the step is not in the client's transaction**, as a trigger is: the client would hold the branch's only writer for the
whole step, and an error in somebody's rule would undo the client's commit. This refines D14's "a step is a transaction":
it is one, but the machine's own.

What that gives up:
- **the machine lags** behind the commits;
- **it cannot refuse a transaction**. A rule that must do so is a constraint, and needs the synchronous way.

SQL's incremental views stay synchronous, at each statement's end, as the user decided
([sql-incremental-design.md](sql-incremental-design.md)). They are views and have no events or actions.

## 4. Load does not show

The rows that follow must not depend on how busy the server is. Three rules are needed:

- **An entry is a transaction.** What one transaction put into the queue is one step's events. Entries are not put together under
  load: two `tick` in one step would count once in `+c(n + 1) :- tick(), c(n)`.
- **The machine settles before it takes the next entry.** While `waiting()`, it makes steps without events, up to a bound.
  Otherwise an event that a rule raised would meet the next entry in one step on a busy server, and be alone in
  its step on an idle one.
- **A timer that is due before an entry's time has its step first.** An entry carries the time it was put in at.

The second rule has a price. The steps after an event cost as much as the event's own (`machine_bench`: 119,947 and 123,993
instructions among 1,000 rules), and on a busy server the next event's step would have done that work. Whether they can be left out where a program
cannot see the difference is open.

**Durability is grouped, steps are not.** A step costs 120,000 to 260,000 instructions with one or two phases, tens of
microseconds. A durable commit of one client took 4.6 ms ([msqld-parallelism-design.md](msqld-parallelism-design.md), P4). So many
steps, each of its own, share one flush. If the machine reads the branch's head and does not wait for it to be durable, an event and
its step can share one too: the step's commit is after the event's, so no crash keeps the step and loses the event.

## 5. The machine among the rest

- **Reading it from SQL.** The state and the outputs are tables, read in an ordinary snapshot. `why` and the `sys_*` relations
  are asked of the machine itself.
- **Waiting for a consequence.** A client that has written an event may need what follows from it: "wait for the step of my
  commit" is an operation, with a timeout.
- **Rules that write other tables.** The write is made in the step's transaction, under a savepoint. A constraint that refuses it
  undoes that write only, and the refusal comes to the machine as an event.
- **Threads.** A machine lives on one thread, better not the writer's: a large recursion takes it for hundreds of milliseconds.
  Several machines speak through queues. A machine is the unit of order and of parallelism until K9.
- **Without msqld.** All of it stands on D14's boundary: a source of changes, a sink of actions, a clock, a place for data. So a
  machine can run on an OLTPStore alone, and that is the first thing to build.

### After a crash

What is written: the rules, the inputs, the state, events that wait, timers, the time, and what each phase saw last (`+s` in a body
asks for it, and so do the `sys_*` relations).

Two things were missing in `Machine`, and are there now:
- **Saving and restoring** (K8, built 2026-12-26, [datalog-state-design.md](datalog-state-design.md)): what a commit writes is what was given and that a step was made, so it can be in the
  transaction that takes the event off its queue. What was derived is not computed again at the start.
- **A step undone (K6c, built).** After an error of the circuit the machine is of no use, so one bad event would stop it for good:
  after a restart it is the next entry again. The step has to be undone and the entry put into a queue of refused ones. The same is needed when the
  store's commit fails after the step was computed. So K6c should come before K6b.

**A crash while a recursion is cut** by its budget is solved with it: what the negations over it ask, and the rows that wait for the next levels, are in the image.

## 6. Batch and incremental evaluation

By meaning they are one language already: `batch(D + changes) = step(batch(D), changes)` is checked over the corpus. What
differs is two choices that do not depend on each other:

| | what is between is kept | it is thrown away |
|---|---|---|
| **little has changed** | the circuit's step | a step that joins again (D8) |
| **all has changed** | the circuit filled: a load, a new rule, a restart | a batch query |

So the way is **a property of a derived relation**, and a program has both kinds:

- **kept**: its rows and partial matches live from step to step;
- **computed**: there are its rules, and no rows until somebody asks.

### Where they meet

- **A computed relation reads kept ones.** The question takes the state after step n as its input. To run beside the
  steps it needs a snapshot of the circuit's tables, which is not there yet: the runs of an `Arrangement` are valid until its next
  change, the newest rows are changed in place, and numbers of symbols are freed. The runs have to be held, up to 1,024 newest rows a table copied, and
  the symbols kept while the question lasts.
- **A kept relation reads a computed one.** Not directly: it would be computed again at each change, against R1. It goes by an event.
  A rule asks for the computation, it runs over the state after step n, and the answer comes as an event of a later step, with n in
  it. The rules can see how old it is. It is an action with an answer, as a call to the outside is.
- **A batch fills the circuit.** The sizes and rows of the circuit's tables follow from the program and the facts (C1), so queries can make them, and a row's
  level can be the round it was found in. This is a hypothesis. The batch engine is 2 to 6 times cheaper
  from nothing, and how much of the difference is the keeping itself has not been measured.

### What stands in the way

| | The batch engine | The circuit |
|---|---|---|
| plans | from L4 | from the rule's tree, by a planner of its own |
| symbols and records | its own numbers | its own numbers; `Steps` translates, and rows are kept twice |
| an aggregate's witness among equals | its own choice | the least for `min`, the greatest for `max` |
| choice-domains, `autoinc()` | yes | no: only for computed relations |

The witness has to be one rule for both, or an answer depends on the way.

### The order

1. **Two executors under one model**: common symbols and records, one rule for witnesses, the way said for each relation.
2. **Common operators.** `flow`'s nodes work on batches of columns already. The circuit runs all rules through them
   at once, by the table `net`. A batch query would run one rule by a fixed chain and keep nothing. This may be the beginning of M6's
   columnar engine.

The circuit alone for both is not proposed: a question asked once would pay for tables that are thrown away at once.

**A change to K6d.** Its draft ([datalog-why-design.md](datalog-why-design.md), section 6) makes each question a fact of the circuit. A question
asked once is better run as a batch over the kept relations, by the same rewrite (magic sets). The circuit takes those that
stay.

## 7. Laws

- **O1. Load does not show.** The state and the actions, with their keys, depend on the queue's entries, their order and times, and on nothing
  else.
- **O2. A crash does not show.** Cut at any write and started again, the machine ends as one that ran through. An action may be
  delivered twice, with one key, and is never lost.
- **O3. Nothing leaves early.** An action that was delivered belongs to a durable step, and that step's entry is durable.
- **O4. A refused step changes nothing** but the queue of refused entries.
- **O5. The way does not show.** With any choice of kept and computed relations the rows are the same.

O1 cannot hold for a recursion with a budget in time, which D13 records with the step. Today's budgets are in levels.

## 8. Steps

Proposed; each leaves the suite green.

1. **OP1.** `Machine` saved and restored; a step undone (K6c).
2. **OP2.** A machine on an OLTPStore without msqld: its queues, timers and the loop. O1 to O4, with crashes at every write.
3. **OP3.** msqld runs machines: a program as an object of the database, events by SQL, the state and outputs as tables, waiting for a step.
4. **OP4.** Changes of tables as input; writes to tables under a savepoint.
5. **OP5.** Computed relations. O5.

## 9. Questions

- **Q1. The step in a transaction of its own, after the client's commit?** *Recommended: yes.* All the rest stands on it.
- **Q2. Only the machine changes its state, others ask through its queue?** *Recommended: yes.* Otherwise a step has to be computed
  under the writer.
- **Q3. Tables that a machine reads: copied into its memory?** *Recommended: yes, at first.* Large ones will not fit, and then have to be read
  by their indexes in a snapshot.
- **Q4. Does the machine settle before the next entry**, at up to twice the work under load? *Recommended: yes.* Without it O1
  does not hold.
- **Q5. Who says whether a relation is kept or computed?** For views answered by the user, 2026-12-25: the author, by materializing the view or
  not. For a machine's relations *recommended: the author* too, and by default what actions, states and outputs read
  is kept. The engine may advise by what it measured, and does not change it by itself, as the memory and a step's cost
  depend on it.
- **Q6. What of a recursion that was cut, after a crash** (section 5)?
- **Q7. How long are taken entries kept?** They are the record of steps that replays (K7) need.
