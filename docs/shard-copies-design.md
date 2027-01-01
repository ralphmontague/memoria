# Shards on several servers

Status: 2026-12-29, draft (RP4 of [replication-design.md](replication-design.md)). SC-a to SC-e are built: shards on several servers, connected by HRPC, any server takes a call, one that was away for too long or whose state is wrong gets the leader's, the lead is handed over, and servers come and go (section 10). The connections are QUIC with certificates, or plain TCP: [group-links-design.md](group-links-design.md). Q1 to Q3 of section 11 are decided (user, 2026-12-28).

A directory of shards ([actors-shard-design.md](actors-shard-design.md)) is kept by 3 or 5 servers. Each shard is a group of its own, with a leader. If a server is lost, its shards go on elsewhere with everything that anybody was told.

What is there already: the core of a group ([raft-core-design.md](raft-core-design.md)), its log on the disk, and a shard that does the same for the same entries, whatever its memory and its crashes ([shard-log-design.md](shard-log-design.md), SL3). This step connects them.

## 1. A turn with others

| | The leader | A follower |
|---|---|---|
| 1 | what came in becomes an entry | |
| 2 | writes it, one flush, and sends it at the same time | writes it, one flush, and says so |
| 3 | a majority has it: it is confirmed, and the turn runs | |
| 4 | if something was refused, the outcome is an entry too: 2 and 3 again | |
| 5 | the callers are told, and what went out is handed on | hears what is confirmed, and runs it |

**The order stays: confirm, then do.** One turn of a shard is under way at a time, so a shard never has anything that is not confirmed, and never goes back. What comes meanwhile is in the next entry.

**A thread does not wait for the network.** Today `Group::add()` returns when the entry is confirmed, and the thread waits for its disk. With others that would hold up all shards of the thread. So a turn has two halves: `Shard::turn()` ends with an entry that is proposed, and the shard goes on when the group says it is confirmed. In between the thread serves its other shards.

**A follower runs a turn when the entry after it is confirmed.** Until then it does not know what was refused. So a follower is one turn behind when nothing more comes in. Nobody sees that, since followers do not answer (RP7).

## 2. A new leader

1. It is elected, writes an entry of its own term, and waits until that is confirmed. Before that it does not know the end of the log.
2. It runs the turns that it has not run. If the last one has no outcome, it runs as after a crash: with ten times the limits, and what fails is refused by an outcome of the new leader ([shard-log-design.md](shard-log-design.md), 4).
3. Its first turn has the call "the shard was opened". All servers make the shard's memory anew from the rows then. Actors that ask at an open are asked.
4. What went out and was not taken is handed on once more, with the numbers that it had.

To the outside this is a crash of the shard and an open, a second or two later. Nothing new is promised and nothing is taken back.

**A leader that is deposed** may have a turn that was never confirmed. It has not run, and there is nothing to undo. If the entry was confirmed and its outcome was not, the turn has run in memory with refusals that nobody confirmed. Then the shard is opened again from its last point, as after a turn that failed.

**Its callers** wait until the new leader has confirmed something past the entry. The entry is in the log then, or it is not, and they are told which. If this server loses sight of the group, they are told after a time that it is not known.

## 3. The same on every server

SL3 of [shard-log-design.md](shard-log-design.md) holds for one program on one machine. Between machines there are two more dangers.

- **Another program or another CPU.** Floating numbers may differ in the last bit (Q5 of [replication-design.md](replication-design.md)). A server says at the beginning of a connection which build it is, the hash of its program and the CPU features it was compiled for. Servers that differ do not form a group. How a group takes a new version is Q3 here.
- **What nobody has thought of.** So each entry has 8 bytes more, a checksum of what the turn before it made: what went out, what was refused, the timers. A follower compares. If it has something else it stops, says which entry it was, and takes a state from the leader (SC-d). A turn is compared when the next one runs, and a follower hears that an entry is confirmed with the message after it. So a difference is found two or three turns later. When nothing more comes in, it is not found.

## 4. Messages between servers

**One connection for a pair of servers and each direction**, for all groups. A thread of its own has the connections; the shards' threads give it messages and get them as they get other tasks.

- All messages for one server that wait at that moment go in one write. So heartbeats of 24 groups are one packet, and need nothing of their own.
- It is a call of HRPC that never returns, with a channel each way. A message is a Writ document: the group's number, the fields of `replication::Message`, the entries' bytes.
- A message has at most 1 MiB of entries (`Params::fit`), unless one entry is larger. A message of more than 16 MiB goes in parts of 1 MiB, with other messages between them: HRPC takes 256 MiB at most, and a server that hears nothing of its leader elects another one.
- A turn takes calls till it has 8 MiB (`Others::turn_bytes`), and one call has at most 64 MiB (`Others::largest`): a server that writes and sends a large entry says nothing meanwhile ([msqld-disk-review.md](msqld-disk-review.md)).
- **Nothing is certain.** A message may be lost, come twice or late; the core is made for that. If a connection's queue is longer than 64 MiB, messages are thrown away, those with entries first. A message that is larger by itself goes when no other waits.
- The first message says: the directory's number, made by chance when it was made; who this is; the build. A server of another directory is refused, so a copied configuration can't mix two of them.
- **Who may connect:** over QUIC the certificate has to have the name that the list of servers gives to the number. Over TCP anybody can, which is for a closed network; it takes a setting to say so.

**Time** comes in ticks of 100 ms from the shards' thread. A server waits for its leader for 1 to 2 s. A point holds up a thread for up to 0.16 s, as measured, which is far from that.

## 5. Who is called

**Any server takes a call.** `Shards::send()` for a shard whose leader is elsewhere goes there over the same connection, and the answer comes back. The caller does not have to know who leads.

**A call that comes twice.** The way there may break after the call has been done. So a caller has a number, and it numbers its calls:

- the number is given by the shard, in an entry;
- the shard keeps for each caller the last number and its answer, as rows, so all servers have them;
- a call with that number again gets the same answer, and is not done again;
- a caller that was silent for a day is forgotten, by the time of the entries. Its next call is refused, and it has to ask for a new number.

A server that passes on the calls of its programs is one caller for each of the shards. The table then has a few rows, and not one for each program.

**Between shards** a message has its shard and its number, and is passed over if it was taken. That is enough only where nothing is lost on the way: a receiver knows the last number it took, so one that was lost before it would never be taken. With others a message also has the number of the one before it, from the same shard to the same shard. The receiver takes it only if it has that one, and the sender sends again from the first one that is not taken (SC-b). The receiver's leader may be another server (SC-c).

**What goes outside** (`Shards::Out`) is given on the shard's leader. After a change of leaders the last ones come again with their numbers, as after a crash. Actions that run at that moment are lost with their server, and their time limits say what happens, as today.

**Looking at an actor** goes to the leader. It asks a round of heartbeats whether it still leads (`Core::read()`); all that wait at that moment share one round.

## 6. Where the leaders are

A server that starts first would lead all shards, and do all the work twice: it runs the turns and talks to everybody. So a shard has a preferred server, `shard mod servers`. If that one is there and has everything, the leader hands over to it: it takes nothing new, waits until the other one has its log, and tells it to begin an election at once. The core lacks this message (`TIMEOUT_NOW` in Raft's thesis).

The same is done when a server is stopped on purpose. Then nobody waits for a timeout.

## 7. A state for another server

A server that is new, or that needs entries which the log no longer has, gets the shard's store.

1. The leader takes a snapshot of its store's last commit. The shard goes on meanwhile.
2. The rows of the snapshot go over the connection in pieces of 1 MiB, in the order of their keys.
3. The other server writes them beside the rows that it has, in the same store.
4. When all are there, one commit puts them in the place of the old ones. If the power goes before that, the old ones are still there and what came is thrown away.

*(2026-12-29: this takes the place of a copy of the store's blocks in a file. Rows need no second place on the disk, no pause of the shard, and the same blocks on both sides no more than entries do.)* The details are in section 10, "SC-d in detail".

**How long the log waits.** A leader drops entries that a follower lacks only if the log is longer than a setting, 1 GiB for each shard at first. Beyond that it is cheaper to send the state.

## 8. Servers that come and go

The directory has a file `shards.group`: the directory's number, this server's name, all servers with their addresses. A new one is added by an administrator's call on any server:

1. Each group takes it as a learner. It gets the entries, or a state.
2. When it has nearly everything it gets a vote, group by group.
3. Another one is removed in the same way. One change at a time in a group.

**A directory without logs can't have copies.** `Settings::shard.log` stays off by default (user, 2026-12-28), and a directory that is made with several servers has logs in any case. One that has logs can be given servers later: it is a group of one already.

## 9. Laws

- **SC1. What was told stays.** If a caller was told that something is done, it is done on every later leader, with a majority of the disks.
- **SC2. Once.** Each message comes to its actor once and in its order, whoever leads and however often it was sent.
- **SC3. One state.** Two servers that ran the same entry have the same contents. The checksum of section 3 is right on all of them.
- **SC4. A group is a shard.** For the same calls it gives what one shard without a log gives (SL1).
- **SC5. A server that is lost** stops a shard for no longer than an election, if the others have a majority.
- **SC6. A server that is wrong is not silent.** A turn that gives something else on one server is found there before that server runs the next one.

They are tested in two ways. First three shards in one process, with the time, the network and the disks of the test: power cuts, lost, doubled and late messages, parted networks, from a seed. Then three processes on one machine, killed and stopped at random. SC3 also compares all rows at the end.

## 10. Steps

1. **SC-a**, built. The group with others, a turn in two halves, followers, a new leader, in one process and a simulated network. SC1, SC3, SC4, SC6. A group of one goes the same way, and may cost no more instructions than now.
2. **SC-b**, built. The connections, and `Shards` with several servers, in three processes. SC5. First over TCP, since 2027-01-01 also over QUIC with the servers' names in certificates.
3. **SC-c**, built. Calls that are passed on, the table of callers, messages between shards on different servers. SC2.
4. **SC-d**, built. The state for another server.
5. **SC-e**, built. SC-e1: handing over, preferred leaders. SC-e2: servers that come and go.

### What SC-a has

`replication::Group` has `hear()` and `tick()`, and `propose()` with `fate()`: an entry is open, there, or gone for ever. It sends before it writes, so the followers' disks work at the same time as its own. `actors::Shard` has `Settings::others`, `hear()`, `tick()`, `leads()`, `under_way()` and `fate()`. On a server that does not lead, all that changes something is REFUSED.

A server that was left alone notices that after 1 to 2 s, by its own count, and may take itself for the leader until then. It can't confirm anything in that time.

`tests/actors/shard_copies_test.cpp`:

- "a shard on three servers under cuts and a bad network": three or five servers, power cuts at any operation, messages lost, doubled and out of order, servers that hear nobody or that nobody hears. What goes out, what is refused, the timers and the types are compared for each entry on all servers, and the actors' states at the end. Each turn has a mark. If the server that began it was told that it is there, the mark goes out once, and if it was told that it is gone, never. In the end one shard without a log is given the turns that are in the log, as they were given to the servers that led, and refuses what they refused. It has the same after each turn (SC4).
- "a server that does something else with a turn stops", "a turn has the settings of the server that leads", "what a leader was given before it was deposed is gone", "a new leader that is deposed before it leads".

`tests/replication/group_test.cpp` has the group's part. The tests find each of 20 rules changed one at a time. More than 200 histories went through on 2026-12-28.

### SC-b in detail

**The way to the others is an interface**, `actors::Links`: `send(shard, message)` from a shard's thread, which never waits and may lose it, and a function that takes what comes. So `MemoriaActors` does not know of HRPC, and the tests have a way of their own that loses, doubles and parts. `actors::HrpcLinks` is the one over HRPC, in a library of its own, on a reactor thread that the program gives it.

**A shard's thread** has these things more to do:

- It ticks its shards every 100 ms. A thread that was held up ticks once, and does not make up for the rest. So one that stood still does not take the others for lost.
- While a turn waits for the others, only messages of the group are taken. All else waits in its order for the turn's end.
- `Shards::leader(shard)` says who leads a shard. Calls for one that is led elsewhere are passed on since SC-c. Before that they were REFUSED.
- When the lead is lost, those of the last turn wait until its fate is known. If it is not known after 10 s they are told CLOSED, which says that nobody knows. What becomes of the others is in SC-c.
- What was handed on and is not taken belongs to the leader. A new one hands it on once more, as after an open.
- A message for a shard that is not led here is dropped and stays with its sender, who sends it again.
- What is not taken goes again after 10 ticks, then after twice that, up to 160; at most 1000 messages at once, and the next ones as soon as those are taken. The first one that goes again says that nothing is before it: all that was before it has been taken.
- The same holds for `carry()`: a number that is not above the last one begins a new round, and its first one has nothing before it. So whoever gives again begins with the first that was not taken.
- A turn whose leader fails to write it is CLOSED for its callers, and not REFUSED: the others get an entry before the leader writes it, and may do it.

**A shard that breaks** is opened again, as with a log alone. If it breaks at each open, the time between two tries doubles up to 10 s, and the first error goes to the program's error stream. A server that does something else with a turn is in this state until it takes the leader's state (SC-d).

**Between two servers** each has a connection to the other, and sends its own messages over it: a call of HRPC that ends with the connection, with one channel. All that waits goes into one message of that channel, up to 1 MiB, packed as the log's entries are, in one field of a Writ document. A document for each message would cost more than the message.

**The first message** has the group's name, which the administrator gives to all servers of a directory, the sender's number, the number of shards, and the build: SHA-256 of what is loaded of the program's file, the version of a turn, glibc's version, and whether the CPU has AVX2, FMA and AVX-512, since mathematical functions choose by these. If something differs the call ends with REFUSED and both sides write why, once.

**`shards.group`** has the group's name and this server's number. It is there before the directory is said to be whole. An open with other ones is an error, so nobody starts a copy of a directory as another server by mistake.

**What it is made of.** `Shards::Settings::others`; `memoria/actors/links.hpp`; `memoria/actors/hrpc_links.hpp` in the library `MemoriaActorsLinks`, which needs a reactor. Over TCP whoever reaches a port is believed, so `HrpcLinks::Settings::plain` has to say that this is known.

**Tests.** `tests/actors/shards_copies_test.cpp`: three directories in one process, whose messages are lost and doubled, whose servers are closed, cut off and fail to write, under calls of every kind. Each call is answered once; what was done is there once, what was refused is not. Beside it a test for each rule that chance does not reach. `tests/actors/links_test.cpp`: the connections, and three processes that are killed and stopped. The tests find each of 33 rules of `Shards`, changed one at a time, and each of 23 of the connections (2026-12-29, with SC-c).

**Not tested:** what waits while a shard rests after its outbox could not be read. That needs a disk that fails to read.

**Measured** on 2026-12-29 with `benchmarks/copies_bench`: an actor that adds numbers, three servers in one process on one machine with 24 CPUs, connected over the loopback, a thread for each shard, 4 s each. All write to the same disk (Samsung 990 PRO, ext4). It gives 684 `fdatasync` a second to one file, 415 to each of three and 180 to each of six, so a good part of the difference is the disk's, and servers with a disk each should lose less.

| Shards | Clients | One server: answers a second | p50, ms | p99, ms | Three: answers a second | p50, ms | p99, ms |
|---|---|---|---|---|---|---|---|
| 1 | 64 | 14,980 to 21,660 | 2.0 to 3.4 | 7.8 to 14.1 | 8,620 to 8,690 | 6.0 | 17.1 to 17.6 |
| 24 | 64 | 12,340 to 12,420 | 4.7 | 13.1 | 4,450 to 4,480 | 14.1 | 26.5 |
| 24 | 512 | 69,260 to 69,430 | 6.4 | 17 | 29,750 to 29,900 | 16.8 | 31.5 |

- With 8 threads for 24 shards on each server the three give 1,710 to 1,740 answers with 64 clients, and one server 10,000 to 10,800. A thread waits for each flush of each of its shards, and a turn now waits for the threads of two servers. So servers with copies need a thread for each shard, at least while flushes take milliseconds.
- In memory (`/dev/shm`, 8 threads) one server gives 201,000 answers and three 49,800 with 64 clients, 286,000 and 95,200 with 512. The shards' threads took 37 µs of CPU for an answer on one server, and 67 to 84 µs on each of three; 27 µs and 46 to 57 µs with 512 clients. A follower costs about as much as a leader, since it runs the turns too.
- After a server is lost, its shards answer after 1.0 to 1.3 s (4 times), which is the time for which the others wait for it.

A shard that nobody else has costs what it did before SC-a (`actors_bench one 10000`, instructions for a message): 295,672 against 295,647 in turns of 1000 and 368,376 against 368,170 in turns of one; with a log 295,463 against 295,464, and 390,676 against 389,914, where the checksum is new (0.2 %).

### SC-c in detail

**A server is a caller.** For each shard that another server leads, this server's thread of that shard keeps the calls that were given here. They go to the leader in their order, and stay here until they are answered.

| | What | Its number |
|---|---|---|
| Changes something | `make`, `reserve`, `send`, `give`, `follow`, `lose` | the caller's next one: 1, 2, 3 and so on |
| Only asks, or may be done twice | `ask`, `types`, `room`, `taken` | none. It says the last number before it, and the leader answers when it has that one |
| Has a function in it | `look`, `inside` | can't travel. REFUSED, and the error says who leads |
| Belongs to its sender | `carry`, messages of other shards | they have their own numbers |

`Shards::ask(actor, question)` is new, for what a `look` was used for: `Body::answer(question)` gives bytes for bytes, and changes nothing. A body that has no such function says UNSUPPORTED.

**The shard's table.** A row for each caller: the last number that was taken, up to where the caller has its answers, the time of the last turn with a call of it, and the answers after that which say more than "done". The table is changed by the turn that has the call, so a call and its answer are in the log together.

- The next number is taken. If the call can't be done, for example because there is no such actor, that is its answer, and it is in the table too. Otherwise a call could fail, be sent again after a later one, and be done then.
- A number that was taken is answered from the table. If its turn is not over, nothing is said: the answer comes with the end of the turn.
- A number with a gap before it is dropped. It comes again after those before it.
- A caller sends with each call up to where it has the answers, and the row forgets those.

**A caller's number** is given by the shard, in an entry. A server asks for one before its first call that changes something, and for another one if it had nothing to say for an hour. The leader forgets callers that were silent for a day, by the time of the entries. It says so in an entry, so the setting is the leader's alone. A call of a forgotten caller is answered with that. Whoever waits for calls that were sent under the number is told CLOSED: they may have been done.

**What a program is told:**

- the answer, whoever leads meanwhile;
- REFUSED after 10 s (`Others::unknown`) if the call never went anywhere, because nobody led: nothing was done;
- CLOSED after 10 s if it went and no answer came: nobody knows. From then on the number goes with nothing in it. So once a later call to the same shard is answered, this one has been done or never will be;
- if this server led and lost the lead: calls that were in no turn go on to the new leader. Those of the last turn wait until its fate is known. If it is there they are told so, if it never will be they go on too, before all others, and after 10 s they are told CLOSED.

**Order.** Calls of one thread to one actor keep their order, also over a change of leaders. A server that becomes the leader first gives itself what it sent to the last one, under the same numbers, then what waited, then what is new.

**When it goes again.** At once if the leader is another one, and otherwise after 10 ticks without an answer, then every 20. At most 4096 calls or 8 MiB are under way from one server to one shard. A server that is elected and does not lead yet keeps what comes until it does.

**Reading.** A leader that was cut off does not know it for 1 to 2 s, and may be behind another one. So `look`, `ask`, `types` and `inside` wait for proof that this server led after they came: the end of a turn that began after them, a lease, as a rule ([replica-reads-design.md](replica-reads-design.md)), or a round of heartbeats (`Core::read()`), one for all that wait. `room` is a guess in any case and does not wait.

**Messages between shards** go to the server that leads the other shard, as far as this one knows, and the answer goes to the server that sent them. If either is wrong they are lost and go again (SC-b).

**A shard that is broken on a server** hears who leads from the messages that still come for it. So calls that are given there go on.

**On the wire** a note is bytes that `Links` does not look into: `Links::tell(server, shard, note)`. A shard's thread puts all it has to say to one shard of one server into one note, each time it goes over its shards. Notes for a thread that is held up wait up to 64 MiB, and more are lost.

**Tests.** `shards_copies_test.cpp`: the test of three directories sends its calls to any server now. It looks also at the order of what one client sends to one actor, and at whether an answer is older than one that somebody had before. Beside it there are tests for single rules: lost answers, calls that nobody answers, a server that was silent, a caller that becomes the leader, a leader that was replaced and does not know it. In some of them the test is one of the servers and writes the notes itself, so that they come twice, too late, or to a server that is elected and does not lead yet. `shard_test.cpp` and `shard_copies_test.cpp` have the table of callers, with power cuts. In `links_test.cpp` the clients of the three processes call any of them. The tests find each of 59 rules changed one at a time.

**What it costs, by design.** A call that is passed on goes two ways more. The leader writes one row more for each server in each turn. Calls on the leader itself take the short way: they have no number and no row, and are as before.

**Measured** on 2026-12-29, as in SC-b, with a thread for each shard, two runs of 4 s each. "Any": each call goes to one of the three servers by chance.

| Shards | Clients | The leader is called: answers a second | p50, ms | p99, ms | Any: answers a second | p50, ms | p99, ms |
|---|---|---|---|---|---|---|---|
| 1 | 64 | 8,290 to 8,320 | 6.4 | 19 to 22 | 4,650 to 4,800 | 10.8 | 38 to 41 |
| 24 | 64 | 4,310 to 4,460 | 14.3 | 27 to 31 | 3,140 to 3,260 | 17.6 | 54 to 56 |
| 24 | 512 | 29,850 to 31,090 | 16.6 | 30 | 16,280 to 16,650 | 29.3 | 75 to 84 |

In memory (8 threads, 24 shards, 64 clients) it is 65,300 and 51,800 answers, with 5 µs more of CPU on each server for an answer. So the notes are cheap, and most of the time on a disk is waiting. The thread that has the call and its answer is a follower of the same shard, and it writes its log in between: a note waits until that flush is done, on the way there and on the way back. A program that wants the time asks `Shards::leader()` and calls that server. Another thread for the notes would save it too, and is not built.

A shard that nobody else has costs the same as before SC-c (`actors_bench one 10000`, instructions for a message): 298,055 against 298,063 in turns of 1000, with a log 297,640 against 297,645, and in turns of one 368,333 and 390,655 against 368,376 and 390,676.

### SC-d in detail

**Who gets a state.** A server that needs entries which the leader's log no longer has: the core says so (`Output::states`). And a server whose own state is of no use: a turn gave something else there, or something can't be read. The second one asks for it.

**What the log keeps for others.** The last 2^20 entries, and of these no more than the last blocks that have 1 GiB together (`Others::keep`, `keep_bytes`).

**What goes.** The rows of the shard's three containers, and after them the records of its list ([actor-queues-design.md](actor-queues-design.md)), as a snapshot of the leader's last commit has them, with the last entry that they have, its term and the members after it. The leader's thread reads a piece when it is needed, about 1 MiB at a time. So the shard goes on, and so do the others of the thread. While somebody gets a state the log keeps all entries after it.

**A leader that is not sure of its own state.** One that was just elected has turns to run yet, and the first of them may say that the turn before went otherwise here. It can't simply wait: if one server is dead and the other lacks entries, no turn is confirmed until that one has a state. So it looks at the next turn in its log, confirmed or not. If the checksum there is not its own, it gives nothing, and is asked again. If it is, or if there is no such turn, it gives its state.

**Two more kinds of messages** go the way of the group's messages, and the core never sees them. `Group` has both ends of it, so that msqld can use the same (RP6), and asks whoever has the state for a copy, and to take one: `replication::States`.

| | Its fields |
|---|---|
| PIECE | the number of the copy, by chance; the number of the piece in it, from 1 on; the entry, the term and the members; the bytes; whether it is the last one |
| PIECE_ANSWER | the number of the copy, 0 if one is wanted; how many pieces are there; whether all are, and the state is in its place; the entry before the first one of its log |

- At most 8 pieces are under way. They are taken in their order, others are dropped. Those without an answer go again after 10 ticks.
- A state that is older than the beginning of the receiver's log is of no use there: neither is it given nor is it taken.
- A server that has answered no heartbeat for 10 ticks is given nothing. One that is being opened has a connection, but its shard does not take anything yet. The pieces would wait there while the leader forgets the copy and makes another, and the shard would take the first: a state after which it lacks entries once more. A test found it (`group: a server that does not answer gets no state until it does`).
- After 100 ticks in which no piece more arrived the leader forgets the copy. The next heartbeat's answer says what the other server lacks, and it begins anew.
- A receiver that was opened again has lost its place. It says so, and the copy begins anew.
- A receiver whose state is of no use asks every 10 ticks while nothing comes.

**In its place.** The receiver writes the rows into three containers beside its own, in commits that are not points. The shard's own row is held back. The last commit writes that row and is a point. The containers are numbered, and the shard's are the last ones that have the row. So the store has one state that counts at any time. A second point follows, since a store whose last point is not whole opens at the one before, and that one must have the new state too.

**What was there before** goes in parts, one with each tick, beginning when the shard is opened again. A part has 1000 entries at first, twice as many after one that took less than 15 ms, and half as many after one that took more than 30 ms. All at once would hold up every shard of the thread. A part that can't be read is no reason to stop: then the whole container goes, for which its leaves are not read, and what can't go even so stays until the next open. A state that did not come to its end goes the same way. `Shard::Stats::leftover` says how many containers are left.

Then the shard is opened again. Its log goes on if it has the state's last entry, and begins after it otherwise. That is no loss: whatever this server had confirmed is in the state. The row says that the state came from another server, so that the log knows this.

**A state that is of no use** is marked in the store by a commit of its own, before anything else, since the difference may be older than the last point. The checksum of the last turn is in the shard's own row, so a difference is also found by the turn after a restart.

**A turn that made something else is not stored** if the turn after it is in the log already, since that one says what it made (since SC-e2). Before, the wrong turn was in the store when the next one found it, and a server that is alone, with nobody to ask for a state, could not go on from there with the right program either. Now it can: an open with the wrong program is an error, and the store is where it was. What is left is a turn that refused something and has none after it when it runs.

**Such a server stays in the group.** Its log is sound, so it keeps entries and has its vote. Without that a group of three with one such server and one that is down would stand still for ever. But it can't lead: it can neither do turns nor give a state. It waits four times as long as others before it asks to lead. If it is elected all the same, its log has something that the others lack. It gives them that and steps down when its first entry is confirmed (`Core::yield()`). Its log grows until the state is there.

**What only the leader can't read.** An actor whose state can't be read stops, and that goes into the log as the turn's outcome, so it stops on every server. With others that is wrong if the cause is this server's store. The leader's state is of no use then, and another server leads. The caller who came upon it gets REFUSED and asks again. It is different if the store gives the bytes and the actor's own code does not understand them: then it is so on all servers, and the actor stops.

**If it differs again** within an hour after it got a state for that reason (`Others::state_again`), the program or the machine is the cause, and a state does not help. The shard stays as it is, says so (`Stats::useless`), and asks again when the hour is over. A restart of the process forgets the hour.

**A block that can't be read** in a transaction of the store was an exception that left the shard, and nobody caught it: the process would have ended. It is an error of the shard now, which is opened again. This was so before SC-d too.

**Tests.** `tests/replication/group_states_test.cpp`: groups whose log keeps little, on a network that loses, doubles and mixes messages, with servers that are closed at any time and lose their state; and a test for each rule. `tests/actors/shard_copies_test.cpp`: the random test has servers that lack entries and servers whose turns went otherwise, and power cuts. Beside it are damaged rows, bad sectors at each read of a turn, copies that do not come to their end, and what was there before. `shards_copies_test.cpp` has the same with directories and threads, `links_test.cpp` with processes. Every place that sends has a limit of messages in the tests (`tests/unit/message_limit.hpp`), since two servers that answer each other for ever take all memory. The tests find each of 122 rules changed one at a time.

**A drop in the store** no longer reads the leaves of a tree. They name no blocks, and the branch above them knows it from its level and its container's type (`IBlockOperations::children_name_no_blocks()`). Each leaf was a read of its own from the disk: the drop of 780 MB took 45 s, and takes 2.9 s. The place and the size of a block come from its ID, so nothing else is needed to free it (the store with logical IDs looks them up in its block map). The same holds for the removal of a range of keys, for both in LMDB's store, and for the log, which has no branches and frees its blocks by their IDs (`ICowStore::unref_end_block()`). The leaves of a store's directory hold the roots of its containers, and are read.

**Measured** on 2026-12-29 with `benchmarks/copies_bench 3 1 16 3 DIR 1 1 0 0 1000`: one shard with a state of 780 MB in rows of 1000 bytes, three servers in one process and on one disk (Samsung 990 PRO, ext4), 16 clients that send all the time. One server goes away until the log has no more what it lacks, and comes back.

| | Answers a second | p50, ms | p99, ms | At most, ms |
|---|---|---|---|---|
| All three are there | 2,300 to 2,670 | 5.2 to 6.2 | 13 to 15 | 127 to 165 |
| One is away | 3,520 to 3,710 | 4.2 | 12 to 13 | 17 to 78 |
| It gets the state, 8.3 to 9.1 s | 2,040 to 2,220 | 5.1 to 7.8 | 20 to 23 | 32 to 39 |
| It is there, and removes what it had | 2,540 to 2,730 | 5.9 to 6.1 | 10 | 13 to 27 |

- The state goes at 85 to 90 MB a second. The receiver's thread is busy for most of that time: it puts 1 MiB of rows into its store in 8 ms. The leader's clients wait a little longer, and nobody waits for the whole.
- The last commit with its two flushes takes 80 ms.
- A shard that nobody else has costs what it did (`actors_bench one 10000`): 298,011 instructions for a message against 298,055.

**What it does not do:**

- Repair a store that can't be opened, or whose own row can't be read. That server is to be removed and added as a new one (SC-e).
- Find a wrong state that says nothing wrong. The checksum is of what a turn sends and refuses, and of the timers. An actor whose memory differs is found when it sends something else.

### SC-e in detail

*2026-12-29. In two parts: SC-e1, handing over, and SC-e2, the servers that come and go.*

**Handing over (SC-e1).** `Core::hand_over(to)` on the leader. From then on it takes no new entries. When the other server has all entries of the log it gets LEAD_NOW, a new kind of message, and asks for votes at once, without a question before. It is sent again with each answer that comes. If the leader still leads after `election_ticks` it goes on as before.

- The one that is to lead must be able to. Its answers to entries say whether it can: a server whose state is of no use says no (`Core::yield()`), and so does one whose log lost its end. It is not asked.
- LEAD_NOW has the leader's term and the index of its last entry. A server whose log ends elsewhere does nothing, so one that comes too late does no harm.
- It begins between two turns of the shard: a turn may need a second entry, for what came of it. Calls that come meanwhile wait, and go to the new leader as after any change (SC-c).

**Who should lead.** The voters in the order of their numbers, `voters[shard % count]`. A leader that is not that one looks with each tick whether that one answers, can lead and lacks less than one message of entries, and whether nobody is getting a state, which would begin anew with another leader. If this has been so for 3 s (`Others::settled`), it hands over. After a try that failed it waits ten times as long. The same if the lead came back within that time, and then twice as long each time, up to an hour: else a server whose store breaks when it leads would get the shard again and again. `Shards::Stats::handed` says how often a server handed a shard over.

**A stop** (`Shards::stop()`) hands each shard over to a voter that can lead and lacks the fewest entries. The others would wait 1 to 2 s for a leader otherwise. It closes when they have one, after 1 s at the latest. If nobody else is there it closes at once.

Measured with `copies_bench 3 6 32 2 DIR 4 2 3 2`, on one disk, with 32 clients: from the moment that a server is gone without a word till one of its shards answers it is 980 to 1,180 ms. With a stop (`-4` for `3`) it is 170 to 410 ms from its begin, and the stop takes 150 to 400 ms of these, with the states that it writes. A message of a shard that nobody else has costs what it did (298,009 instructions, 298,011 before).

**A turn that changes nothing** used to be in the log only, and not in the store. A server that began to lead read the checksum of the last turn from its store, and so had that of an older one when the last turn was such a one. It sent that with its next turn. The others took it for a difference, and both were out of the group. SC-e1 brought this to light, since a quiet shard changes its leader more often now, but any election could do it. Each turn of the log is in the store now.

**Servers that come (SC-e2).** `Shards::set_servers(list)` on any server, for all shards. The leader of each shard makes one change at a time until its group has these servers, and answers then:

1. Learners that are not on the list go. They are left from an earlier list.
2. Each server that is new gets in as a learner. All of them do so at once, and get their states at the same time.
3. A learner gets a vote when it lacks no more than 1024 entries and could lead (`ENTRIES_ANSWER.whole`), so it has a state by then.
4. When all on the list have a vote, a leader that is not on it hands over to one that is. This comes before anybody is removed: the server that asked may be one of those that go, and it would not hear of the next leader any more. The shard takes nothing for ten ticks if the other one does not come to lead, so the tries are 30 ticks apart at first, then twice as many each time, up to 1000.
5. Those that are not on the list go, one after another. The ones that do not answer go first: with a dead server among the voters that are left, the last change could find no majority.

A change that gives or takes a vote is made only if a majority of the voters after it answers now (`Group::change()`, CONFLICT). Otherwise a group that works would wait for servers that are not there.

**Who asks, and how often.** The server that was called sends the list to each shard's leader (`Say::SERVERS`, with a number) at once, then with each tenth tick, and at once to a new leader. The leader says each time that it is done, that it goes on and what it waits for, or that another list has come (CONFLICT for the older one). It remembers what it has said for a while, so an older list that comes once more does not come back into force. A leader that is lost forgets the list, and the next one has it from the server that asks. If nobody has answered for `Others::unknown` the call ends: REFUSED if the list never went to a leader, else CLOSED. While a leader answers it has no end, since a state may take hours. Another list ends it. A server that was removed hears of no leader, and maybe not that the list is done: it asks the last one that it knew.

The call can be made again at any time, with the same list or another one, and goes on from where the group is. So nothing has to be remembered if the server that was asked is lost.

**While a list is in work** the lead stays where it is, also if another server should have it. Changes are made between two turns, as handing over is.

**The directory of a new server** is opened with `Others::joins`. Its groups have no members, so nobody there asks for votes. Its state is of no use from the beginning, with the reason written down as for any other such state (SC-d), and it asks the leader for one when it hears of a leader. Until then every call that comes there is passed on. It does not get the log from the first entry on, even if the leader has it: the program may have been another one then. It counts as one that may have lost entries (`Kept::whole`) until it has all that the leader had when it came. So a server that comes back with an empty directory and its old number, which it should not do, has no vote that counts before that.

**A server that is removed** hears of it from the leader, if it is there: the leader sends it entries until it has the one with its removal, or has not answered for an election time. It gets no state for that. When it has heard of no leader for 1 to 2 s its shards refuse all calls at once, and `Shards::Stats::out` says so. The program closes it and can delete the directory. One that was not there when it was removed asks for votes, and gets none.

**A group of one** is a directory opened with `servers = {self}`. It becomes a larger one in the same way, and a larger one can become one of one. A directory that was made without `others` has no log and can't become a group. With one voter and learners, a row that can't be read is an error, as it is for one server alone, since nobody else could lead.

**Addresses** are the program's, as now. `HrpcLinks::set_servers()` changes them while it runs. A new server is made known to the connections of all servers first, then `Shards::set_servers()` is called. For servers that go it is the other way round.

**A server that is gone for good**, or whose store can't be opened, is removed in the same way while the others have a majority. It comes back as a new one, with an empty directory and a new number. The old number is not to be used again: a message that the old server sent may still come, and would speak for the new one.

**What was found.** The first three were there before SC-e2:

- A message that somebody was told is done could be lost (since SC-c, one of a hundred runs of the random test). A server became the leader and gave its shard the calls that it had passed on before. It lost the lead before the first turn, by a message that had come together with the one that made it the leader. Then it took the fate of its last turn, an older one, for that of these calls. They are given to the shard now when all that has come is read, right before a turn.
- `HrpcLinks` did not notice that another server had refused the connection, and did not say why.
- A turn that made something else was stored, see SC-d above.
- One of ten servers that were removed never heard of it, when the leader was new and had no answer from it yet.
- That brought another one: the last server of a group took itself for alone and gave its log the caller's bytes without a copy, while they also went to the server that had just gone. `Group::alone()` is false now as long as somebody is told of entries (`Core::tells()`).

**Tests.** `core_test.cpp`, `group_states_test.cpp` and `shard_copies_test.cpp`: members change in the random tests, with power cuts in each change. `shards_copies_test.cpp`: "servers come and go while others are lost" has eight servers in turn, lists from any of them, clients at all of them, and servers that stop, are cut off or lose their directories. Beside it is a test for each rule of this section. `links_test.cpp` has addresses that change.

A message of a shard that nobody else has costs what it did (`actors_bench one 10000`, 298,009 instructions). How long a server takes to come with a large state is not measured apart: it is the state's transfer of SC-d.

## 11. Questions

- **Q1. Is any server called, or only the leader?** Any, and it passes the call on (user, 2026-12-28). It costs a way more for two thirds of the calls. A program that wants to save it can ask who leads.
- **Q2. What if a follower gets a different result?** It stops, says so loudly, and takes the leader's state (user, 2026-12-28). The leader could be the one that is wrong. With three servers the majority could be asked, but that doubles what has to be sent.
- **Q3. How does a group take a new program?** For now all servers are stopped and started with the new one (user, 2026-12-28). Each closes its shards with a point, so there are no old entries to run. Without a stop it needs both versions of the code of a turn side by side; that is a step of its own.
- **Q4. What uses it before msqld has copies (RP6)?** Actors of a database belong with the database, so in msqld they come with RP6. *Recommended: programs that use the library, topics and queues.*
