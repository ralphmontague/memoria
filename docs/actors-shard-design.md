# A shard of actors

**Status:** 2026-12-27, a library, without msqld, SQL and the network. The design of actors as a whole is a document of its own, still a draft. What the user decided is marked **(user)**. What is built, and what it costs, is in section 10.

## 1. What is decided

- **The first queue is the plain one**, without priorities, so that actors can run **(user, 2026-12-27)**: written at the tail, read from the head, one reader.
- **An actor's state is in a table that is written now and then**, one `Multimap` for all actors that live in the shard **(user)**.
- **Each actor is a database of its own (user).** A file for each makes no sense, so they are grouped in shards.
- **A shard or several for each core**, and how many is found out from the hardware **(user)**.
- **Actors do no heavy computing** beyond what a database does, Datalog and SQL. Work that needs much CPU (ML, HPC) is on hardware of its own, which comes to the database by HRPC; an actor hands such work over to it **(user)**.
- **Actors have a transaction domain of their own (user)**: they are asynchronous, so a common one with the data gives them little, and for throughput they have to be in databases apart. In the same database as the data, run by msqld, they may be as well, for simplicity's sake.

So a shard is a database of its own here, with its own writer. What makes a system simple can be had with that too: msqld runs the shards in its process, one program and one directory, and the writers stay apart. A shard's containers inside of the main database are not built; the shard touches its store in two places only, a
snapshot and a transaction, so it can be done if somebody needs it.

That actors do no heavy computing makes a part of the actors' design simpler. Steps were to be computed on worker CPUs, away from the shard's. Now they are computed where the shard is: a core has its shards, a shard its actors, and what an actor does needs no other thread.

## 2. The store

A shard is a file, an OLTP store with one writer. It has three containers, for all of its actors:

| Container | Key | Value |
|---|---|---|
| actors | actor | of its state: its type, `done`, the time of the last entry done; of the actor itself: `reached`, `said`, when it wants to be woken, its place among those that wait, the last type that it was given. Since format 6 a shard without a log has the newest rows in that list too, and those count ([actor-queues-design.md](actor-queues-design.md), section 6) |
| queues | (actor, number) | an entry: its time, what it is, its bytes. Since format 5 the actors' entries are in a list in the order in which they came, and here are only those that were put aside ([actor-queues-design.md](actor-queues-design.md)) |
| states | (actor, part) | a part of its state |

- **An actor's part of a container is a range of keys.** Through it the actor sees a store of its own (`circuit::Shelf`), and cannot name another's. What kinds of parts it has is its own matter: a machine's tables now, SQL's tables later.
- **An actor's number** has 64 bits, is given by the shard and never given again. The reference of 128 bits, which is good in all shards, comes with moving.
- Numbers below 16 are the shard's. **Queue 0 is what goes out**, read by whoever carries it further; **queue 1 has the refused entries.** They are plain queues like the others.

## 3. The queue is the record

An actor is a function of its state and its entries. So a step needs no write of its own: when the entry is in the queue, the step can be made again.

- **`done`**: the state in the store has the entries up to this number. They are cut off the queue in the transaction that writes the state.
- **`said`**: what the actor sent when it took the entries up to this number is in the queues of the receivers.

- **`reached`**: the actor took the entries up to this number.

A turn writes the rows of the actors that took something, and what they sent, in one transaction, and not their states. An actor whose body is made anew, after an open too, takes the entries from `done` to `reached` once more at that moment, and what those send is dropped, since it was sent. So a row says what the actor is, whether it is in memory or not ([shard-log-design.md](shard-log-design.md), section 3).

**The state is written** when the actor has taken so many entries or bytes since it last was, when it leaves the memory, and when the shard is closed. How a machine writes it, an image or the record of the entries since the last, is its own matter ([datalog-state-design.md](datalog-state-design.md)).

This rests on one law: **a body does the same with the same entries.** So time, too, is in the entry and not asked of a clock, and a timer that is due is an entry.

## 4. A turn

The shard has no thread. Who has it calls `turn(now)`:

1. What was sent since the last turn gets its numbers, and so do the timers that are due.
2. Actors with entries that wait are taken in turns, a few entries each, up to a number for the whole. What they send to actors of this shard is an entry there at once, and may be taken in the same turn.
3. One transaction writes it all: the new entries, what goes out, `said`, the states that are to be written, and the ends cut off. It is one flush for all of them.

When `turn` returns, what was sent before it is durable. If the transaction fails, nothing of the turn has happened: the actors are dropped from memory and are what the store has, and what was sent has to be sent again.

An entry that is taken and covered by a state in the same turn is not written at all.

## 5. In memory

An actor is loaded when it has an entry to take, and stays while there is room (`loaded`, a number of actors, and `memory`, the bytes that their bodies say they take). The one that has been idle longest goes, its state written first if there are entries behind it. An idle actor that is not loaded has no memory at all, but for its timer.

In memory are its body and the entries behind `done`: with them it can be made again at any moment from the last commit, which a refused entry needs.

## 6. When an entry fails

The body says an error: a message that it cannot read, a step that does not come to an end. In the middle of a step the body is of no use any more.

1. The body is made again from the last commit and the entries before the one that failed.
2. The entry stays in the queue marked as refused, so a later replay passes over it.
3. A copy with the reason goes into queue 1.

The actor goes on with the next entry, and nobody else notices. A body whose state cannot be read stops alone: its entries wait, and the shard says so. If it was the store that could not be read, a shard without a log tries that actor again, after 100 ms and then up to a minute apart. A shard that failed a turn and cannot read itself after it is broken, and has to be opened again.

An entry of a new type that could not be followed is marked too, though nothing has to be made again: a limit of time may have ended it, and a replay is not to have more luck than the first try.

`CLOSED` is no failure of the entry. A host that ends says it by the body, whose step may be a long one: the turn comes to nothing, as at a crash, and what was in the store waits there. `Entry::again` tells a body that it may have taken this one already, so that a limit of its own does not refuse what had been taken.

## 7. Bodies

What an actor is, the shard knows by an interface: open from a shelf, take an entry, say when to be woken, write to a shelf. `MachineBody` is the first: a `circuit::Machine` of a type, whose rules all actors of the type share.

- **A message** is the name of an event and rows. A value has its kind with it, so the sender needs neither the type's program nor the numbers of its symbols. Records are not taken yet.
- **An entry is one step**, and further steps at the same time until the machine has come to rest. How many is limited.
- **`self`**: an input relation of this name with one number gets the actor's own number before the first step, so that it can say who it is.
- **What it sends**: the type's settings name the actions that are messages, `answer = answered`: the rows of the action `answer(to, ..)` go to the actor `to` as its event `answered(..)`. All other actions go out through queue 0, by their names.

Reeve's `actor` (ML5) is a body as well, or this one with handlers.

## 8. Many shards

A directory has one file, `shards.data`, in which each shard has its part, and the commits of all share its flushes ([shared-device-design.md](shared-device-design.md)). With `Shard::Settings::log` there is a second one, `shards.log` ([shard-log-design.md](shard-log-design.md)). **How many**: as many as there are CPUs that the process may use, times a setting, 1 if not given. It is decided when the directory is made. Later all of them are opened, on a machine with fewer cores too: threads are as many as there are CPUs, but no more than shards,
and each thread has its shards in turn.

A thread sleeps when none of its shards has work, until something is sent or the next timer is due.

A store is of the thread that opened it, so each thread opens its shards itself. Its memory is best a CPU heap of its own ([memory-design.md](memory-design.md)): from the global heap 24 threads were no faster than one, 43 % of their time in the counters that all share. The program starts the heaps and says so in the settings.

An actor's address is then its shard and its number. A message to an actor of another shard goes out through queue 0 of the sender's, is taken by the receiver together with the last number taken from there, and is removed at the sender when that is durable. What was under way when the shards closed is handed on after the next open, without waiting for other work. So it comes once (actors' design, section 5, "From actors: the outbox").

**For a host of a database** ([reeve-actors-design.md](reeve-actors-design.md), 8) the shards have, since RA4:

- `give`: many messages in one turn, all or none, new actors among them. The first one's shard has the commit; what is for others goes out through its queue 0.
- `carry`: messages from a store that keeps them until they are taken. It is a link as that of another shard, with the number 65535 among the links.
- What goes out to nobody can be left in queue 0 until `taken`, so it comes again after a crash until then.
- `Body::asks()`: an actor that wants an entry after an open. Its row says so, and the entry is in its queue like others. One that has entries to take again gets it after those.
- `LOST`: what is sent there is a copy in queue 1. How many copies stay is a setting (`refused_kept`).
- `room`: how many more messages `send` takes for an actor.

And since RA5, for types that change (`kind@version`):

- `follow(type)`: from now on this is the type of the kind's actors. The shard numbers what it is told and keeps the list, without such actors too, so that all shards say the same after a start; an actor's row has the number of the last one it was given. One that is behind gets an entry TYPE for each version in between, before the next message that it is sent; a turn goes over 64 others. When all have been asked, the list is cut down to the last type of each kind.
- `Body::follow(before, ..)` makes the new body out of the old one, or says no, and the old one stays. Taken again after a crash the entry gives the same.
- `bring` gives it to one actor now, `types` and `told` say what the shard has. The format of a shard was 2 then, and one of format 1 is refused.

Format 3 has `reached`, the place and the shard's time. A shard of format 2 opens, and is of format 3 after its first turn; the rows change when their actors do.

## 9. Laws

- **B1. Once and in order.** What `turn` accepted is taken by its actor once, in the order of the sending; what an actor sent is taken once by its receiver, in the order it was sent; with crashes at any commit and transactions that fail.
- **B2. Memory does not show.** With any number of loaded actors, any size of a turn and states written at any moments, each actor does the same with the same entries.
- **B3. A refused entry leaves nothing** but its copy in queue 1, once.
- **B4. Alone.** An actor's shelf shows its own parts and nothing else.
- **B5. An idle actor costs its rows** and no memory.
- **B6. A turn is a function** of what the shard was given (SL3 of [shard-log-design.md](shard-log-design.md)).

B1 to B4 are tested with random histories (`ctest -L actors`), copies of the file after a commit among them; a crash in the middle of a commit is the store's law and is not tested again here.

## 10. What is built, and what it costs

`dsl-engine/actors`, 2026-12-27: `Body` (section 7), `Shard` (2 to 6), `MachineBody` (7), `Shards` (8). Not built: Reeve's actors, a place in msqld, moving, the reference of 128 bits, `pub` states readable from outside, limits between shards (what waits for another shard waits in memory without a limit).

`benchmarks/actors_bench`, `build/release`, a Ryzen AI 9 HX PRO 370 (12 cores, 24 threads), actors with five rules, messages to an actor by chance:

| One shard, by hand, in memory | |
|---|---|
| an actor made | 36,000 instructions, 14.4 KB in memory |
| a message, 1,000 in a turn | 287,000 instructions, 31 us |
| a message, a turn for each | 325,000 instructions, 39 us |
| 100,000 actors, 10,000 of them in memory: a message | 821,000 instructions, 110 us, nine of ten load an actor and write another's state |
| an open after a crash with 155,651 entries behind | 2.2 s; since format 3 each actor's part is taken when it is needed, and the open is below 1 ms |
| an open after `keep()` | 0.5 ms; with 100,000 actors 7 ms |

Of a turn with 1,000 messages the machines' steps take 71 % of the time, and what is written to the store and committed takes 24 %.

| Shards and threads, senders that do not wait, each message durable | On ext4, an NVMe disk | In memory |
|---|---|---|
| 1 | 65,000 messages a second | 86,000 |
| 4 | 189,000 | |
| 24 | 297,000 | 346,000 |

**Clients that wait for each message** get a flush of the disk with it, two for a commit. One client gets 280 to 340 answers a second, 3 ms each, whatever the shards. 64 clients get about 8,000 a second from 1 shard and from 24. 512 clients get 18,600 from 1 and 46,300 from 24.

So a shard for each core is the default, and it costs next to nothing where clients are few. It was not so at first: with a file and flushes for each shard, 64 clients got 7,800 answers a second from one shard and 1,130 from 24. How the flush is shared is in [shared-device-design.md](shared-device-design.md).
