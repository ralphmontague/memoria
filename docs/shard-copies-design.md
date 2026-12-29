# Shards on several servers

Status: 2026-12-28, draft (RP4 of [replication-design.md](replication-design.md)). Nothing of it is built. Q1 to Q3 of section 11 are decided (user, 2026-12-28).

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

SL3 holds for one program on one machine. Between machines there are two more dangers.

- **Another program or another CPU.** Floating numbers may differ in the last bit (Q5 of [replication-design.md](replication-design.md)). A server says at the beginning of a connection which build it is, the hash of its program and the CPU features it was compiled for. Servers that differ do not form a group. How a group takes a new version is Q3 here.
- **What nobody has thought of.** So each entry has 8 bytes more, a checksum of what the turn before it made: what went out, what was refused, the timers. A follower compares. If it has something else it stops, says which entry it was, and takes a state from the leader.

## 4. Messages between servers

**One connection for a pair of servers and each direction**, for all groups. A thread of its own has the connections; the shards' threads give it messages and get them as they get other tasks.

- All messages for one server that wait at that moment go in one write. So heartbeats of 24 groups are one packet, and need nothing of their own.
- It is a call of HRPC that never returns, with a channel each way. A message is a Writ document: the group's number, the fields of `replication::Message`, the entries' bytes.
- A message has at most 1 MiB of entries (`Params::fit`), unless one entry is larger.
- **Nothing is certain.** A message may be lost, come twice or late; the core is made for that. If a connection's queue is longer than 64 MiB, messages are thrown away, those with entries first.
- The first message says: the directory's number, made by chance when it was made; who this is; the build. A server of another directory is refused, so a copied configuration can't mix two of them.
- **Who may connect:** over QUIC the certificate's name is the server's name. Over TCP anybody can, which is for a closed network; it takes a setting to say so.

**Time** comes in ticks of 100 ms from the shards' thread. A server waits for its leader for 1 to 2 s. A point holds up a thread for up to 0.16 s, as measured, which is far from that.

## 5. Who is called

**Any server takes a call.** `Shards::send()` for a shard whose leader is elsewhere goes there over the same connection, and the answer comes back. The caller does not have to know who leads.

**A call that comes twice.** The way there may break after the call has been done. So a caller has a number, and it numbers its calls:

- the number is given by the shard, in an entry;
- the shard keeps for each caller the last number and its answer, as rows, so all servers have them;
- a call with that number again gets the same answer, and is not done again;
- a caller that was silent for a day is forgotten, by the time of the entries. Its next call is refused, and it has to ask for a new number.

A server that passes on the calls of its programs is one caller for each of the shards. The table then has a few rows, and not one for each program.

**Between shards** this is there already: a message has its shard and its number, and is passed over if it was taken. Only the way changes, since the receiver's leader may be another server.

**What goes outside** (`Shards::Out`) is given on the shard's leader. After a change of leaders the last ones come again with their numbers, as after a crash. Actions that run at that moment are lost with their server, and their time limits say what happens, as today.

**Looking at an actor** goes to the leader. It asks a round of heartbeats whether it still leads (`Core::read()`); all that wait at that moment share one round.

## 6. Where the leaders are

A server that starts first would lead all shards, and do all the work twice: it runs the turns and talks to everybody. So a shard has a preferred server, `shard mod servers`. If that one is there and has everything, the leader hands over to it: it takes nothing new, waits until the other one has its log, and tells it to begin an election at once. The core lacks this message (`TIMEOUT_NOW` in Raft's thesis).

The same is done when a server is stopped on purpose. Then nobody waits for a timeout.

## 7. A state for another server

A server that is new, or that needs entries which the log no longer has, gets the shard's store.

1. The leader makes a point and writes a copy of the store to a file beside it (`copy_to()` without compaction: blocks that are in use, as they are). The shard waits meanwhile. *To be measured; if it is too long, the copy is made from a snapshot in another thread.*
2. The file goes over the connection, in pieces of 1 MiB with a checksum, after the messages that wait.
3. The other server writes it to a file, `shards.state-N`, and flushes it.
4. The part of `shards.data` is made invalid, the file is copied into it, and the log begins after the state. If the power goes in between, the file is still there and step 4 is done again.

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
- **SC6. A server that is wrong is not silent.** A turn that gives something else on one server is found with the next entry.

They are tested in two ways. First three shards in one process, with the time, the network and the disks of the test: power cuts, lost, doubled and late messages, parted networks, from a seed. Then three processes on one machine, killed and stopped at random. SC3 also compares all rows at the end.

## 10. Steps

1. **SC-a.** The group with others, a turn in two halves, followers, a new leader, in one process and a simulated network. SC1, SC3, SC4, SC6. A group of one goes the same way, and may cost no more instructions than now.
2. **SC-b.** The connections, and `Shards` with several servers, in three processes. SC5.
3. **SC-c.** Calls that are passed on, the table of callers, messages between shards on different servers. SC2.
4. **SC-d.** The state for another server.
5. **SC-e.** Servers that come and go, preferred leaders, handing over.

**To measure**, with 3 servers on one machine and a disk for each, if there are so many: answers a second and p99 with 1 and 24 shards, 64 and 512 clients, against a group of one; the time without a leader after a server is killed; what a follower costs the CPU.

## 11. Questions

- **Q1. Is any server called, or only the leader?** Any, and it passes the call on (user, 2026-12-28). It costs a way more for two thirds of the calls. A program that wants to save it can ask who leads.
- **Q2. What if a follower gets a different result?** It stops, says so loudly, and takes the leader's state (user, 2026-12-28). The leader could be the one that is wrong. With three servers the majority could be asked, but that doubles what has to be sent.
- **Q3. How does a group take a new program?** For now all servers are stopped and started with the new one (user, 2026-12-28). Each closes its shards with a point, so there are no old entries to run. Without a stop it needs both versions of the code of a turn side by side; that is a step of its own.
- **Q4. What uses it before msqld has copies (RP6)?** Actors of a database belong with the database, so in msqld they come with RP6. *Recommended: programs that use the library, topics and queues.*
