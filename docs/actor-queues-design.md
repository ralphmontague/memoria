# The actors' queues in order of arrival

Status: 2026-12-31, draft; measured, nothing is built. The idea is the user's: the queues of a shard of actors in the container of the replication log ([log-list-design.md](log-list-design.md)), a list of blocks, so that less is copied on write. The questions are in section 8.

## 1. In short

- A shard ([actors-shard-design.md](actors-shard-design.md)) keeps the entries of all its actors in one tree, by (actor, number). Messages to many actors go to as many leaves, and each is a block that is written anew. **This is 56 to 98 % of what a shard without a log writes, with 100 messages a turn or more.**
- **Entries are to lie in the order in which they came, all actors' together.** Then a turn writes its messages side by side. With 1,000 messages a turn that is 6 to 17 times less for the whole shard.
- It is the order that does this, not yet the container: a tree by order of arrival was measured, and has most of the gain. The list is better than that tree where turns are small, in instructions, and in cutting off the beginning, which reads nothing.
- One list for a shard, not one for an actor. That would be a block for each actor again.
- The queues of what goes out and of what was refused stay as they are: they are in the order of arrival already, and took less than 1 % in these runs.

## 2. Measured

`benchmarks/actors_bench one ACTORS MESSAGES TURN`, `build/release`, 2026-12-31, ext4, one run each. It says now how many bytes the process wrote to the disk. Messages of some 40 bytes to actors by chance; a turn is a commit that is on the disk. The columns come from a trial build, which is not kept, that left out a part of the writes:

- **no queues**: the actors' entries are not written, the least that any form of queue can reach;
- **no rows**: the actors' rows (`reached`, `said` and so on) are not written;
- **by arrival**: the entries are in the same tree, by one number that goes up, and cut off at the beginning past the last 100,000.

Each run has a quarter more messages before the measured ones. Without a log 60,000 messages were measured with 1,000 a turn, 12,000 with 100 and 1,500 with 10. These are too few for an actor to reach 256 entries, so no states were written and nothing was cut off, in any column. The line "states are written too" has 300,000 messages, and has both.

**Bytes written for a message, without a log:**

| Actors | Messages a turn | Today | No rows | No queues | By arrival | By arrival, no rows |
|---|---|---|---|---|---|---|
| 1,000 | 1,000 | 2,473 | 2,436 | 60 | 151 | 79 |
| 1,000, states are written too | 1,000 | 3,100 | 3,044 | 96 | 182 | 111 |
| 10,000 | 1,000 | 3,014 | 2,636 | 401 | 489 | 79 |
| 10,000 | 100 | 6,330 | 3,729 | 2,767 | 2,996 | 300 |
| 10,000 | 10 | 10,958 | 5,420 | 6,821 | 7,698 | 2,105 |

**With a log** ([shard-log-design.md](shard-log-design.md)), points after 16 MiB or 10 s:

| Actors | Messages a turn | Today | No queues | By arrival |
|---|---|---|---|---|
| 1,000, states are written too | 1,000 | 199 | 45 | 81 |
| 10,000 | 1,000 | 239 | 49 | 105 |

The run with 100 messages a turn was too short for a point, and says nothing about queues.

**Instructions a message**, 1,000 actors, 1,000 a turn: 282,800 today, 270,700 by arrival, 217,400 without queues. So the queues take 65,000 of them, and the order alone saves 12,000. Each entry is put into the tree by itself; `log_bench` has 2,500 for an entry of a batch appended to a tree and 1,000 for one in the list. The rest of the gain is to come from writing a turn at once.

**What follows:**

1. With large turns the queues are nearly all, and the order of arrival takes nearly all of that away.
2. With small turns to many actors the **rows** of the actors are as much as the queues. The list alone makes 6,330 to about 3,000 there, and no better. Section 6 has what would.
3. A log already saves 12 to 16 times, since the trees are written at points only. Both together are better than each.
4. A turn that writes fewer blocks fits into the header's list of new ones (88) more often, and then takes one flush and not two ([oltp-single-flush-design.md](oltp-single-flush-design.md)). This was not measured apart.

## 3. The list

A shard gets a fourth container, `EntryLog`. **An entry of it is a commit's messages**: for each the actor, its number, and what the queue has today (time, what it is, its bytes). So the head of 32 bytes is there once in a commit. Nothing is written for a message that is taken and covered by a state in the same turn, as today.

- **In memory**, an actor that is loaded has its entries, as today. The shard has for each entry of the list how many of its messages are still needed. A message is needed until its actor's `done` is at or past it, or the actor is gone.
- **The beginning is cut off** up to the first entry of which something is needed (`drop_before`), in the transaction that writes the states. No block is read for that.
- **An open reads the list once**, from its beginning, and notes for each actor where its messages are. Today an open reads the rows only, 1 to 7 ms for 10,000 actors. `log_bench` reads 200 MB of a list in 99 ms, so the limit of section 4 is also one for the time of an open.
- **An actor that is loaded** after that reads its messages by these places. They are not side by side as now, so it is a block for each in the worst case. This happens after an open only: an actor that leaves the memory has its state written, and nothing that waits.

## 4. Who holds the beginning

The list can be cut off at the beginning only. An actor with one old message and no state after it keeps all that came later. Two kinds do that:

- **Actors in memory that take little.** At most `loaded` of them, 10,000. When the list is longer than `queue_bytes` (64 MiB is proposed), those at its beginning have their states written. In the measured runs a state is about 10 KB with all blocks. With 64 MiB and messages of 80 bytes an actor of 10,000 has taken 80 messages by then, so that is 130 bytes a message at most. Actors that reach `keep_entries` before cost nothing more.
- **Actors that can't write a state**: they stopped, or can't be read, or were not loaded since an open. The last are loaded, a few in each turn. Of the others the messages are **put aside**: into the tree by (actor, number), which is the container of today. So each message is moved once at most, and what is aside is read as now.

So the tree stays, and is empty but for these. A commit has a message in one of the two places, never in both or none.

A limit on moving is needed: a turn puts aside or writes states for at most as many bytes as it has written itself, and some more the longer the list is over its limit. So no turn stands still for it.

## 5. What does not change

- **An actor's view**: B1 to B5 of [actors-shard-design.md](actors-shard-design.md). Numbers are an actor's own, and it takes its messages in their order.
- **The log of a shard, and other servers.** An entry of the log is a turn's calls, and has nothing of where messages lie. When states are written depends on a server's memory already, and is no part of what two servers compare (SL3).
- **Shards in format 4** are opened: all their entries are "aside". The first commit makes the list and writes format 5. An older program refuses that.

With a log the list in the store has the same messages as the log, for a second time. They could be read from there instead. Then the log could not be cut off before the states are written, and a state for another server would need a part of the log. The gain is from 81 to 45 bytes, so this is not proposed.

**What does change beside the store: a state for another server** ([shard-copies-design.md](shard-copies-design.md), SC-d). It goes as the rows of the three containers in the order of their keys, in pieces. The list goes after them, entry by entry, and the receiver appends it to a list of its own. The containers of a shard are numbered by threes, one three for each state in the store, so the lists need numbers of their own. Servers of a group then have to be of one version while a state goes over, or the older one refuses the piece.

## 6. The rows

With 100 messages a turn to 10,000 actors, by arrival, 2,700 of the 3,000 bytes are the actors' rows. They change for each actor that took something. They could go the same way: the commit's entry in the list has the new rows too, and the tree gets a row only when the actor's state is written. An open reads the list anyway, and the last row that it meets is the one that counts. By the trial 300 bytes remain then, 20 times less than today.

This touches more of the shard: who reads a row has to ask the memory first, and that has rows of all actors that the list names. So it is a step of its own, after the list.

## 7. Steps and laws

1. **AQ-a.** The list, what is put aside, format 5. Measured as in section 2, and the time of an open with a full list.
2. **AQ-b.** The rows in the list. Only if the numbers after AQ-a are as expected.

- **AQ1.** A shard with a list and one without give the same for the same calls. The model test of today's shard runs with both.
- **AQ2.** A message is in the list or aside, once, until the state of its actor has it. After that it is in neither when the list's beginning has passed it. Checked after each commit in tests, against the rows.
- **AQ3.** After a crash at any write AQ1 and AQ2 hold.
- **AQ4.** The list is shorter than twice `queue_bytes` if no single turn is longer, whatever actors do: some idle, some stopped, some that can't be read.

## 8. Questions

- **Q1.** The list, or the tree by arrival? *Proposed:* the list. It has fewer blocks in small turns, appends in fewer instructions, and is cut off without reading. It is there and tested.
- **Q2.** `queue_bytes`: 64 MiB a shard? It bounds the file and the time of an open. *Proposed:* yes, a setting.
- **Q3.** AQ-b right after AQ-a? *Proposed:* yes, if small turns matter: shards with few messages in a flush gain nothing much without it.
- **Q4.** The log is off by default. What it saves with small turns is not known, since that run had no point. *Proposed:* it stays off; what is right without other servers can be asked again after AQ-b, with the two measured side by side.
