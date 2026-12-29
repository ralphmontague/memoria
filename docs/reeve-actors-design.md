# Actors of Reeve: how they run

**Status:** 2026-12-28, RA1 to RA5 built: actors run in a module's tests and in msqld, messages go with the transaction, tries of actions outlive the server, and a new version of a module comes to its living actors. ML5 of [reeve-design.md](reeve-design.md), whose section 8 tells what an actor means; the shards are in [actors-shard-design.md](actors-shard-design.md); rules, timers and phases in [datalog-events-design.md](datalog-events-design.md). This document tells how a module's `actor` becomes a `Body` of a shard, and how a test runs the same thing without one.

## 1. Two hosts, one body

An actor runs in two places: in a test, inside one transaction with a clock of the test's own, and in a shard of msqld. Law S2 says that they agree. So all that an actor means is in one class, and a host only carries messages, runs actions and tells the time.

| | does |
|---|---|
| **kind** (`actor_kind`) | what a module's version makes of an `actor`: the machine's type (relations, rules), the columns' types, handlers and functions by their names, the modules they use |
| **body** (`actor_body`), an `actors::Body` | one actor: takes an entry, gives messages, tells when it wants to be woken, keeps its state on a shelf |
| **bench** | a database in memory where handlers' SQL runs, one for a kind and a thread |
| **host** | the test's (`actor_world`), or msqld's over `actors::Shards` |

## 2. What is true

**The truth is a `circuit::Machine`**, of an actor without rules too: its states and timers are the machine's, and `MachineState` keeps it on the shelf as an image and a record. What else an actor has to remember is in the machine's relations that no program sees: the next number of `next_id()`, and the ledger of its actions (section 5). An error takes all of it back at once.

**The bench is a copy.** A handler's SQL needs a planner, indexes and all of SQL, so each state and timer is also a table in a database in memory. A table has the rows of all the kind's actors that are awake in the thread, with a column that tells whose; the state's own name is an updatable view of the current actor's rows. An index on the actor and the state's first column makes `where id = $id` cheap (unless that column is a document or an array). Rows come from the machine when an actor is opened and go when it is put away.

Measured in a release build: a database takes 0.4 MB, a query of the view 11 µs among 100,000 rows of other actors, `INSERT` or `DELETE` 25 µs, a transaction 7 µs. One open transaction for all entries, with a savepoint each, was tried first: it grew by 743 MB in 10,000 entries. So an entry is a transaction of the bench, and an error is its rollback.

**A state is a set.** A row that is there already is taken out again after the statement that put it there. A numeric is kept without trailing zeros, since `10.5` and `10.50` are one value to a rule and would be two texts to a reader. A query without ORDER BY gives the rows in an order that means nothing and is always the same: each stands on the bench under a key made of a hash of what is in it. The order of their coming was tried, and a replay did not know it (section 3).

## 3. An entry

1. The machine begins a supposition, the bench a transaction.
2. The event's row is given; the timers that are due are taken out of the bench.
3. Handlers run: of the timers, in the order of their times, then of the message. What they change is told by the storage (`ChangeListener`) and given to the machine after each statement.
4. The machine makes a step. What its rules changed (`differs`) goes to the bench, the actions they order to the ledger.
5. Steps go on while something is due or waits at this time; after 1000 the entry is refused.
6. All is kept, or on any error dropped: the machine, the bench, the ledger, what was to be sent. The body is good for the next entry.

A timer that a handler sets for a time that is not after `now` fires in the next step of the same entry, not in this one: its handler has not run.

### What a step may not ask

After a crash, and after an entry that was refused, a body is made from its last state and takes the entries since then once more (law S1). It has to come to what it came to before: others have had its answers. So nothing that a step can see may depend on what the process went through.

- **The order of rows** is that of their keys on the bench, the first 43 bits of a hash of the row. An index gives them in the same order. `limit 1`, `string_agg`, a loop with a `break` and equal values under an ORDER BY go the same way each time, though the way means nothing.
- **Plans** do not depend on how many rows there are: the bench's tables are taken to have 10,000 each. How many there really are depends on which other actors are awake.
- **`random()`, `gen_random_uuid()` and the like** are errors in a handler's SQL too, at the module's definition and, in a text that is made while it runs, in the step. `clock_timestamp()` is the entry's time.
- **What reaches out of the step's transaction** is an error: `set_config`, `pg_sleep`, advisory locks, NOTIFY, sequences, `reeve_try`. A setting would stay for the other actors of the thread.
- **The bench's tables themselves** have no name for a statement. They hold the rows of other actors.
- `on upgrade` gets a former state's rows in the order of their keys.

### A step ends

All actors of a thread wait while one of them is in a step, and nothing else in the server can end it. So a step has a time, `--actor-step-limit` of msqld, 10 s; 0 is no limit. One that takes longer is refused as any other error, with `57014`; the caller hears of it, and `reeve_refused` has it. It is marked in the queue, so nothing depends on how fast the machine is the next time.

- An entry that is taken again gets ten times as long, since it ended once and is to end again.
- `ask` and `on upgrade` have the same time. Bringing the rows to the bench has none: it is as long as the state is large.
- The rules of an entry may put out 10,000,000 rows, and the machine may grow by 1 GB. A recursion that has no end is refused by that, in the program's terms, before it takes the memory.
- What a handler makes in the language itself, a list that grows in a loop, is bounded by the step's time only, as in a task. One text or array has 1 GB at most.
- When the server stops, a step that still runs one second after the stop began is ended. The sessions that wait for it end with it. Its entry is not refused: the turn comes to nothing, and what the store had waits for the next start.
- In a test a step ends when the test's statement does.
- A message is there when its entry's transaction is, and that has the step in it. So whoever sends to an actor in a long step waits for that, a cancel or not: the COMMIT has been given.

## 4. Rules

They are the module's text, checked at `CREATE MODULE` with the columns' types: a rule's error is an error of the definition, at its place.

- `$name` in an actor's rules is a constant of the module; its value stands there as a literal, an interval as microseconds. An interval with months or years is refused: it is not a number of microseconds.
- A column of a type that Datalog does not know (a document, an array, an interval, bytes), and one that may be null (`T?`), can be passed on and compared by `=` and `!=`, nothing else.
- `x.failed` and `x.unknown` are events. `-x(..)` in a head cancels an action.
- A rule derives no event. The machine could take one, but the handlers of the step have run by then.
- `to_string` takes a numeric and a uuid too. The machine has them as bytes that it only compares, so the text comes from a function of the engine's (`@text`, [outside.hpp](../dsl-engine/circuit/include/memoria/circuit/outside.hpp)).

## 5. Actions

The body has a ledger: number, action, arguments, tries made, when to try next, until when. All of it is decided by entries, so a replay decides the same. The executor makes one try and says how it ended.

- **`retry n`**: after an error up to n more tries, with pauses of 1, 2, 4 .. seconds, at most 10 minutes. Then `failed`.
- **`once`**: one try. `failed` if it surely did not happen: no statement of the action had been committed and no service had answered it with a result. Else `unknown`.
- **`within`**: no try begins or goes on after this time from the order; then `failed`, for a `once` that has begun `unknown`.
- An action that is ordered again with the same arguments while the first is under way is another one.
- **`cancel`** takes the action out of the ledger, and what its try says afterwards is not heard. A try that is under way is told; it meets an error at its next statement.
- `action.id` is the actor's identifier and the action's number.

An executor that dies says nothing. The one that comes after it is asked by the actor (section 8, Actions): a try that nobody makes any more has ended with an error of which it is not known how far it got. So a `retry` goes on and a `once` is `unknown`.

What an action sends goes when it is sent, not with its end. A server that is killed between the two leaves an event, `send self.done(k)`, and an end that nobody told: the actor gets `done` and then `unknown`. A handler of `unknown` looks first whether it has the event already.

## 6. Who may what

| | from the module | from elsewhere |
|---|---|---|
| `x.new(..)` | yes | `pub actor` |
| `send`, `call` of an event | yes | `pub event` |
| `ask` of a function | yes | `pub fn` |
| SELECT from `module.x_state` | `pub state` | `pub state` |

An actor's identifier is a uuid: 64 bits of its number and 64 bits that are random. Who does not have it cannot guess it, and a wrong one is "there is no such actor".

In a step names are the actor's own relations. DDL, a `call`, an `ask`, `random()` are errors there. A handler does not make actors yet: the new one's number would have to be the same in a replay.

## 7. The test's host

Everything of a test is gone with it. `call` delivers what was sent before it, then its own message, and gives the reply. `pass(d)` delivers, runs the actions that wait, moves the clock to the next time that somebody waits for, and so on until `d` has passed. An action's statements are the test's, and `stub x { .. }` is the service for as long as the test runs; a service without a stub is an error that says so. `now()` in the test is the clock.

What `error_of` or `try` undoes: messages sent and not delivered, and rows of tables. Steps that were made stay, as they would.

## 8. In msqld

Modules belong to a database, so actors do too: beside `NAME.mdb` is a directory `NAME.actors` with the shards' file ([actors-shard-design.md](actors-shard-design.md)) and the texts of modules. It is made when the first actor is, and a database without actors has neither files nor threads for them. One that has actors opens them at the server's start, so that timers and actions wait for no session. A copy made by CREATE DATABASE has the modules and no actors. A branch, a point of history, a database in memory or on a raw partition have none: `0A000`.

DROP DATABASE takes the directory away, RENAME renames it. While they do, it is called `NAME%gone.actors` or `NAME%to%TARGET.actors`, which no database's name gives, and after a crash the database's file decides which way it goes: the file is still there, or it is not. A directory whose database is not there is nobody's: CREATE DATABASE of that name is refused (58P02), and so is the start of `--db FILE` with a new file.

`--actor-shards N` is the number of shards of a new directory (0, one for each CPU), `--actor-actions N` how many actions of a database run at once, `--actor-waiting N` (1000) how many wait beside them for a service or for an actor ([reeve-services-design.md](reeve-services-design.md), 6), `--actor-step-limit MS` the time of a step (section 3). Each database with actors has threads of its own, one for each shard up to the number of CPUs.

**The memory** of a database's actors has two parts.

- **Those that are awake**: `--actor-memory` MiB (1024; 0: any), of all shards together. A body tells what it takes, about: its machine's tables and texts, and 600 bytes a row for the bench. When they take more, each shard that is over its equal part puts the actors to sleep that were idle longest. One does not go before it was idle for 64 us for each of its KB, ten times what it costs to bring it back: 2 ms for a small one, 20 s for one of 200,000 rows. So the bound is not a strict one. And no shard has more than 10,000 awake.
- **Benches**: 1.6 MB for each version of a module in each thread. A thread keeps those that its awake actors are on, and of the others the eight that were used last. A module defined a thousand times took 1.7 GB before that.

**ActorHost** (`actor_server`) is what stands between a database's sessions and its `actors::Shards`. It knows nothing of the reactor: msqld gives it fibers to run actions on, and a test runs them itself.

### Versions

A shard's type is `module.actor@version`. The version is a hash of the module's text and of the texts of all modules it uses, so the same text is the same version, whenever it is defined. The texts are one file in `NAME.actors/modules`, written and flushed before the first actor of that version is made. The shard's thread makes the kind and a bench from it and asks the main database for nothing. An actor that is made takes the version that the catalog has; section 9 tells how it takes another.

### An identifier

A uuid of the actor's number, 64 bits, and 64 bits that are a keyed hash of it (HMAC-SHA-256, cut). The key is random and lies in the directory. So nobody guesses an identifier, a wrong one is refused where it is used, without asking the shard, and nothing has to be kept for it.

`x.new(..)` gives the identifier at once, before the transaction ends. So numbers come from the shards in blocks: a block is durable before the first of it is given, and what is left of it at a stop is lost. They are taken from the shards' blocks in turn, so actors that are made one after another are not in one shard. The actor itself is made at the COMMIT, by the same write that has its first message.

### Its files

`NAME.actors` has three things, and each is looked at before it is believed.

| what | how it is checked | when it is damaged or gone |
|---|---|---|
| `key`, 32 bytes that the identifiers are made with | a seal of 8 bytes behind them, a hash | the actors are not opened: with another key every identifier would be nobody's |
| `shards.data` | the store's checksums, by block | an actor that cannot be read is an error of its own, the others go on. Gone or empty beside a `key`: the actors are not opened, since there were some |
| `modules/VERSION` | the name is a hash of what is in it | written again from the catalog, if that has the same version; else the actors of that version cannot be woken |

The key is written first, as `key.new`, and gets its name when the shards' file is there. So a crash between the two leaves a directory that is begun anew, and a directory with one of the two is known to have lost the other. A database whose actors cannot be opened is served without them, and each statement that wants them says why.

Texts of versions that no actor has any more are not removed. They are small, and one taken away too early costs an actor.

### Sending

- In a transaction `new` and `send` are kept by the session, as NOTIFYs are: they go at the COMMIT, ROLLBACK TO and a caught error take back what came after.
- The setting `actor_send` says how they go: `transactional`, which it is if nothing is said, or `async`. It can be set for a transaction, a session, a role or a database, as others can.
- A task's `send` outside of a transaction goes at once.
- `call` first ends the task's transaction, as each of its statements would. In a function or between BEGIN and COMMIT it is an error, since its step would come after a commit that waits for it. With the extended protocol a CALL that begins its batch is in no transaction, as PostgreSQL has it.
- `x.new(..)` in a task waits for its step, so an error of `on new` is raised there. Elsewhere the actor is made after the COMMIT.
- `ask` and a SELECT from a `pub state` see what the same session sent before them, if it was sent: they stand in the same line at the shard.
- Every `call` is answered: with the reply, with null, or with the error of the step, its kind and message as they were. A call whose actor's shard is closed meanwhile fails with `57P01`.

#### `transactional`

What a transaction sent is there if the transaction is, whatever crashes when, and once. An actor that is not there and a full queue are errors of the statement that sends. A queue is full with about 1,000,000 messages (`53400`).

The first message to an actor asks its shard how many more it takes. The host remembers that and counts down, and asks again when nothing is left; what other actors send in between is not counted. Asking each time was tried: a statement that wrote before has the database's writer, and the shard's thread may be in a flush, so 64 clients that wrote a row and sent a message made 550 transactions a second. They make 5,500 now.

**A transaction that wrote nothing in the database** gives all of its messages to one shard in one piece, that of its first actor, and the COMMIT waits for it. They are one write there. Those for actors of other shards go out of it as an actor's do, through its queue 0, and the COMMIT waits for them too, so what the session sends next cannot overtake them. After a crash in between they are carried on. The database's writer is not taken, so it can run on any thread.

**One that wrote** puts them into the same commit: a container of the database, the outbox, has a row for each, `number -> actor, type, message`. When the commit is durable they are given to the shards, and the COMMIT does not wait for those. The outbox is a link to the shards like that of another shard: its numbers only grow, a shard keeps the last one that it took, in the same write as the message, and passes over what comes again. The numbers are given under the database's writer, so their order is that of the commits, and whoever's commit is durable first carries all before it along.

- Rows that the shards have are deleted by the next transaction that has messages. So there is no write of its own for it, and the last rows stay.
- At the server's start the outbox is read before anybody gets the actors, and all of it given again.
- The outbox says whose it is, by a hash of the directory's key. A copy made by CREATE DATABASE has the rows of its template, and they are nobody's there.
- The next number is above the last one in the outbox and above the last one that a shard has taken. So a database in memory that a crash took back does not number new messages as old ones.

The first design had the main database wait for the shards with its writer held, so that the messages were in the shard before the decision was made. Nobody could see the difference but by the time: transactions that write and send would have followed each other at one flush each. With the outbox their commits are grouped as others are.

#### `async`

They are in memory and go after the COMMIT, and nobody waits. A crash of the server at this moment loses them. What comes to nothing is in `reeve_refused`.

### Errors of a step

A step that fails has changed nothing, and its entry is spent. A `call` gets the error. Of a message that was only sent nobody is told; `reject` is silent, the others are kept by the actor's shard with the reason, in the same write as the entry's outcome, the last 1000 of each shard. The relation `reeve_refused` shows them: `at`, `module`, `actor`, `event`, `arguments`, `why`. A row is seen by the owner of its module and by superusers. A step that a time began and that fails would come again at once and for ever, so the timers that were due go with it, and that is told there too.

### Actions

The shard says that a try is ordered when that is durable. The host keeps a line of them, and msqld runs up to `--actor-actions` (8) at a time, each on a fiber of the database's home thread with a session of its own. The session has the role of the module's owner, as if the owner had logged in: `reset role` and `reset session authorization` lead back to the same role. The program is the actor's version, not the catalog's; its SQL sees the database as it is now.

**A try that has not begun stays in the shard's queue 0**, and is given again after the next start. It is taken out of it when it begins. A `once` waits till that is durable (a flush, shared with others), since it must not begin twice; a `retry` does not.

**A try that had begun when the server died** is in no queue any more. An actor with tries under way gets an entry after its shard was opened. It answers with a question for each of them, and that goes out through the same queue as the tries did. So the host has seen every try that it will get when it sees the question, and says of one that it does not have that it ended, and how far it got is not known. That is an entry as any other end of a try. The tries of an actor are found by a mark in its row, so others are not loaded.

There are no leases, and no time has to pass: the host is the only one who makes tries, and it is there as long as the shards are. Executors on other machines will need them.

At a stop in order, actions that run meet an error at their next statement and say so to their actors.

### From SQL

| | |
|---|---|
| `select m.x_new(..)` | makes an actor, gives its uuid |
| `select m.x_e(actor, ..)`, `insert into m.x_e (actor, ..) values ..` | sends a `pub event e`; a row is a message |
| `select m.x_f(actor, ..)` | asks a `pub fn f` |
| `select .. from m.x_s where actor = ..` | a `pub state s`; without the condition all shards are asked, and each loads all its actors of that kind |

The functions write nothing in the database, so they do not wait for its writer; an INSERT is a write, whatever its target. They are functions and views in the module's schema, so GRANT and REVOKE say who may. The views read by a function, `reeve_state('m.x.s')`; whoever calls it by itself needs SELECT on the view. Two that would have the same name are an error of the definition.

## 9. A new version comes to the actors

A module's text is changed by CREATE OR REPLACE MODULE, or that of a module it uses is. Its actors live on and take the new version one by one. (Built, 2026-12-28: by an entry of the actor's queue.)

### When

**A message that is sent after the COMMIT of the new version is taken by the new version.** So a session can define an event and send it. What was sent before is taken by the old one, in the queue's order.

- At the COMMIT the host tells all shards the actors' new type, and the COMMIT waits until that is durable in each: one flush, at the same time. A shard numbers what it is told and keeps the list.
- An actor's row has the number of the last one that it has had. Before a message goes into the queue of an actor that is behind, an entry "from here on this type" goes in, one for each version in between.
- A walk over the shard's actors gives the entry to those that nobody writes to, 64 in a turn. When it has been at all, the list is cut down to the last version of each kind. Till then an `ask` and a SELECT of one actor first give it the entry, and a SELECT of all waits for the walk.
- A crash between the COMMIT and the shards: at the server's start the host compares the types that the shards have with the catalog's, and tells them.
- `x.new(..)` of a transaction that began before the new version may make an actor of the old one. It is behind like the others.
- DROP MODULE leaves the actors as they are. A module of the same name that is created later is their new version. An actor that is no longer in its module's text is left alone in the same way.

### What comes over

The entry makes a body of the new kind beside the old one, and the new one takes over:

- **A state or a timer fits** if the new kind has one of that name, with all of its columns by name and type, and any other column there may be null (`T?`), which it then is. A column that was not null and now may be fits too. Its rows come over.
- **What does not fit** needs a word of the module: `on upgrade(balance) { .. }`. Its arguments are the names of former states and timers, each a list of documents, null if the actor's former version had none or it fits. The handler runs when at least one does not fit. It is a handler as others are: it writes states, orders actions, sends messages, may `reject`.
- A state that is new is empty. A former one that is not in the new version and is not named in `on upgrade` would be lost, and that is not done.
- `next_id()` goes on, `self` is the same.
- **Actions under way** come over if the new version has an action of that name with the same arguments; what it says of `retry` and `within` holds from then on. A try of another one goes on to its end, by the text that it began with, and there is no other after it. If it fails, that is told in `reeve_refused`; of one that was waiting for another try it is told at once.
- **The rules begin with the rows as they are.** They are no news: `+s` is not true of them, so no action, event or timer comes of the change alone. What the rules wish of the states (`-s(x) :- ..`) is done, by rules that are new too. A timer that is due at that time is there in the same step, once.

`on upgrade` can stay in the text for as long as there may be actors with the old form. Of one whose states fit it is not asked.

### When it does not go

- CREATE MODULE, with OR REPLACE or after a DROP, is refused (55000) if there are actors of the module, something of their states would be lost, and `on upgrade` does not name it. What they have is looked up in the versions that they run, also of those that a later version did not reach. Before it refuses, the statement waits until none is on its way to the last one. Without actors nothing is asked for. A handler with nothing in it gives the rows up.
- An error of `on upgrade` leaves the actor as it was: it goes on with its old version, and `reeve_refused` has the reason, `upgrade` as the event. The next version is tried from there. The same text defined once more is tried once more; a start of the server tries nothing.
- An actor that stayed on an old version still takes messages, and a SELECT of one of its states finds the columns by name and type. If it has not got one of them, the SELECT is an error (55000) that names the actor. A SELECT of all actors' rows is then an error too, until the actor has gone over.
- **A change of a used module is not checked at its definition**: a state whose column has a type of that module (a schema) may stop fitting. Its actors then stay on their old version, and `reeve_refused` says so.

### A test

`let a = account.upgraded(@{balance: @[@{amount: 10}]});` makes an actor whose former version had these rows of states that do not fit. Without such a word the handler could be tried only on actors that live.

## 10. Costs

`benchmarks/reeve_actor_bench`, a release build, one thread, without a shard and its disk (2026-12-27):

| An entry | us |
|---|---|
| an event that nobody handles | 9 |
| rules: a row out, a row in | 29 |
| a handler of two statements, `DELETE` and `INSERT` | 73 |
| a handler of four statements over 10 rows, among 2,000 actors, with a reply | 175 |
| the same over 100 rows | 253 |

An actor awake with ten rows takes 28 KB. Opening it takes 66 us, putting it away 95 us, and it is 400 bytes on the shelf. A kind is made in 0.8 ms, a bench in 2.3 ms.

Most of an entry with a handler is SQL. So a thread makes 4,000 to 14,000 such steps a second; a shard's flush to a disk (3 ms, shared by all who wait) is dearer for one client and cheaper for many.

**In msqld**, `scripts/reeve-actors-load.py build/release DIR`: pgbench on the same machine, one thread of sessions, 24 shards, an NVMe disk whose flush takes 3 ms (2026-12-27):

| | 1 client: a second, ms | 64 clients: a second, ms |
|---|---|---|
| `select` of a row by its key | 98,900, 0.010 | 152,800, 0.42 |
| `insert` of a row, committed | 331, 3.0 | 10,000, 6.4 |
| `call` of a handler with an UPDATE and a reply | 322, 3.1 | 3,800 to 5,000, 13 to 17 |
| `ask` | 28,000, 0.036 | 47,500, 1.3 |
| `select` of a `pub state` of one actor | 51,900, 0.019 | 59,600, 1.1 |
| `send`, `transactional` | 342, 2.9 | 4,100 to 5,100, 13 to 15 |
| `send`, `async` | 67,000, 0.015 | 54,000 to 77,000, 0.8 to 1.2 |
| `insert` of a row and a `send` in one statement, `transactional` | 232, 4.3 | 5,600, 11.5 |
| the same, `async` | 243, 4.1 | 5,900, 10.9 |

(The rows of `send` are of RA4, measured the same way for three seconds each; the others had not changed by then.) A `call` and a `transactional` send cost one client what a COMMIT does. With a row written the outbox costs next to nothing beyond what the messages cost their actors, whose shards flush the same disk. Nothing holds back an `async` sender: after six seconds of it the 64 actors needed 9 s more to take it all.

**A new version**, the same script, 10,000 actors with ten rows each (2026-12-28). The first number is the whole of CREATE OR REPLACE MODULE with its COMMIT, the second what a SELECT of all actors waits after it, till all have gone over:

| | the statement, ms | all actors, s |
|---|---|---|
| states that fit | 130 to 140 | 0.5 |
| by `on upgrade`, an INSERT for each row | 320 to 350 | 1.3 |

With 40 actors on a disk in memory the statement takes 3 to 6 ms. Under two `async` senders that nothing holds back it takes 1 to 2.3 s, and a `transactional` send as long: both wait for a turn of shards that have a long queue.

A task holds the database's writer only from its first statement that writes to that transaction's end, or from the first statement of a `transaction { }` or of a function. While it waits for an actor, reads, or sleeps, others write.

## 11. Laws

- **S1.** Two bodies that take the same entries at the same times have the same state and send the same messages.
- **S2.** A program gives the same in the test's host and in a shard.
- **S3.** After an entry that was refused a body is as before it.
- **S4.** After each entry the bench has the machine's rows, neither more nor less.
- **S5.** A body written to a shelf and opened again goes on as one that was not.
- **S6.** After a crash at any time an actor has a `transactional` message once if the transaction is there, and not at all if it is not.
- **S7.** An action that is `once` never begins twice, and each try that began ends for its actor.
- **S8.** A message that was sent after the COMMIT of a new version is taken by it, or by the old one if the actor could not go over.
- **S9.** An actor that takes a new version with the same `actor` in it has the state, the timers and the actions that it had, and orders nothing.
- **S10.** Whatever a program does, its step ends, and the other actors of the thread go on.

## 12. Steps

1. **RA1**, built. Kind, bench, body; S1, S3, S4, S5.
2. **RA2**, built. The test's host: `new`, `send`, `call`, `ask`, `pass`, `stub`, actions; `pub state` as a view; the programs in `examples/reeve` run.
3. **RA3**, built. Shards in msqld, sending, asking and reading from SQL; `tests/unit/sql_reeve_shards_test.cpp`, `ctest -R msqld.actors`.
4. **RA4**, built. `actor_send`, the outbox, tries that outlive the server, `reeve_refused`; `tests/actors/shards_test.cpp`, `ctest -R msqld.actors`, which kills the server under load.
5. **RA5**, built. A new version of a module comes to its actors: `on upgrade`, `upgraded` in a test; `[versions]` in `tests/actors` and `tests/unit`, S9 by random stories, S8 by `ctest -R msqld.actors`, which kills the server while versions and messages come.
