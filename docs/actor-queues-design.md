# The actors' queues in order of arrival

Status: 2026-12-31, approved; AQ-a and AQ-b built. The idea is the user's: the queues of a shard of actors in the container of the replication log ([log-list-design.md](log-list-design.md)), a list of blocks, so that less is copied on write. The questions are in section 8.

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

A shard has a fourth container, `EntryLog`. **A record of it is some messages of one commit**, about 4 KiB, or one that is longer: for each the actor, its number, and what the queue has (time, what it is, its bytes). A commit adds as many records as it needs, in one append. The draft had one record for a commit; then whoever wants one message of it would read all before it. Nothing is written for a message that is taken and covered by a state in the same turn, as before.

- **In memory**, an entry of an actor that is loaded knows its record. Of the others the shard has the places, 16 bytes an entry. For each record it has how many of its entries are still needed. An entry is needed until its actor's `done` is at or past it, or the actor is gone.
- **The beginning is cut off** up to the first record of which something is needed (`drop_before`), when the commit has records to add. That is no write of its own, and reads the block where the list then begins, no other.
- **An open reads the list once**, from its beginning, and notes the places.
- **An actor that is loaded** reads its records by these places. They are not side by side as before, so it is a block for each in the worst case. This happens after an open only: an actor that leaves the memory has its state written, and nothing that waits.
- **An entry that failed** after it was written is written once more, where it was: in the list again, and the later one counts, or aside.
- **An actor that goes** leaves a mark in the list, since its number may be given to a new one. What is before the mark is not the new one's.

## 4. Who holds the beginning

The list can be cut off at the beginning only. An actor with one old message and no state after it keeps all that came later. So when the list is longer than `queue_bytes` (64 MiB), a commit goes over the records at its beginning:

- **An actor in memory that took the entry** has its state written, and with that all it took is free.
- **The others' entries are put aside**: into the tree by (actor, number), the container of before. These are entries not taken yet, of actors that stopped, and of actors that are not in memory. An entry is moved once at most. The draft loaded the last ones; to move an entry is less than to read a state and run its entries again.

So the tree stays, and is empty but for these. An entry is in one of the two places, never in both or none.

**No turn stands still for it.** A commit moves at most twice the bytes that it writes itself, and writes the states of at most one actor for 16 new entries, and 16 more. If that is not enough, the record stays and the list may grow by a half. Past that the entries that were taken go aside too, so the list gets shorter with each turn.

`queue_bytes` 0 is a shard without a list: all goes into the tree, and a list that is there gets empty.

## 5. What does not change

- **An actor's view**: B1 to B5 of [actors-shard-design.md](actors-shard-design.md). Numbers are an actor's own, and it takes its messages in their order.
- **The log of a shard, and other servers.** An entry of the log is a turn's calls, and has nothing of where messages lie. When states are written depends on a server's memory already, and is no part of what two servers compare (SL3).
- **Shards in format 4** are opened: all their entries are "aside". The first commit writes format 5, and the first that has entries makes the list. An older program refuses that.

With a log the list in the store has the same messages as the log, for a second time. They could be read from there instead. Then the log could not be cut off before the states are written, and a state for another server would need a part of the log. The gain is from 81 to 45 bytes, so this is not proposed.

**What does change beside the store: a state for another server** ([shard-copies-design.md](shard-copies-design.md), SC-d). It goes as the rows of the three containers in the order of their keys, in pieces. The list goes after them, record by record, and the receiver appends it to a list of its own. The containers of a shard are numbered by threes, one three for each state in the store, so the lists have numbers of their own. Servers of a group then have to be of one version while a state goes over, or the older one refuses the piece.

## 6. The rows

With 100 messages a turn to 10,000 actors, by arrival, 2,700 of the 3,000 bytes are the actors' rows. They change for each actor that took something. So they go the same way, in a shard **without a log**:

- **A commit's records have the new rows too**, before its messages. An open reads the list anyway, and the last row that it meets is the one that counts. The container of the rows may have an older one of that actor, or none.
- **The container gets a row** when its actor leaves the memory, when the shard is closed by `keep()`, and when the record of that row is at the beginning of a list that is too long (section 4). If the list still has an older row of it, a mark says that the container has a later one. The mark is not written when the beginning that is cut off in the same commit has all of these.
- **Who reads a row asks the memory first.** An actor that is loaded has its row. Of the others the shard keeps the bytes of the rows that are in the list. An actor that leaves the memory takes its row out of the list, so after some time these are only rows that were there at an open.
- **All rows in order** (an open, `actors()`, the walk after a new type) are the container's and the memory's, merged by number.
- **A record is needed** while it has the last row of an actor, as with messages.

**With a log the rows stay in their container.** It is written at points only, and has one row for an actor then. The list would have all that were in between. Measured both ways, three runs each: 94 to 117 bytes a message with the rows in the list and 70 to 84 without, for 10,000 actors and 1,000 a turn; 95 to 102 and 80 to 81 for 1,000 actors. The list saves 2 to 4 % of the instructions there, and that is not enough for it. A shard has a log or not since it was made, so it never goes from one to the other.

This is format 6. Shards in format 5 are opened: their rows are in the container. The first draft had the row written to the tree with each state; that is not needed, and would be a write to the tree for each.

## 7. Steps and laws

1. **AQ-a, built.** The list, what is put aside, format 5. Section 9 has the numbers.
2. **AQ-b, built.** The rows in the list, format 6. Section 10 has the numbers.

- **AQ1.** A shard with a list and one without give the same for the same calls. The random tests of a shard run with lists of 0, 1, 300 and 5000 bytes and of 64 MiB, and compare shards with different ones.
- **AQ2.** A message is in the list or aside, once, until the state of its actor has it. After that it is in neither when the list's beginning has passed it. The last row of an actor is in the list or in its container, and the memory knows in which. `Shard::check()` reads the store and compares; the random tests call it after each turn.
- **AQ3.** After a crash at any write AQ1 and AQ2 hold.
- **AQ4.** The list is shorter than twice `queue_bytes` if no single turn is longer, whatever actors do: some idle, some stopped, some that can't be read.

## 8. Questions

- **Q1.** The list, or the tree by arrival? *Proposed:* the list. It has fewer blocks in small turns, appends in fewer instructions, and is cut off without reading. It is there and tested.
- **Q2.** `queue_bytes`: 64 MiB a shard? It bounds the file and the time of an open. *Proposed:* yes, a setting.
- **Q3.** AQ-b right after AQ-a? *Proposed:* yes, if small turns matter: shards with few messages in a flush gain nothing much without it.
- **Q4.** The log is off by default. What it saves with small turns is not known, since that run had no point. *Proposed:* it stays off; what is right without other servers can be asked again after AQ-b, with the two measured side by side.

All four were accepted as proposed on 2026-12-31.

## 9. What AQ-a gives

`actors_bench` as in section 2, 2026-12-31, the same machine and disk (`/var/tmp`, Samsung 860 EVO), one run each, 14 at once. "Tree" is `queue_bytes` 0 (`ACTORS_BENCH_LIST=0`).

| Actors | Messages a turn | Log | Bytes a message: tree, list | Instructions a message: tree, list |
|---|---|---|---|---|
| 1,000 | 1,000 | no | 2,473, **92** | 284,200, 219,400 |
| 1,000, states are written too | 1,000 | no | 3,100, **129** | 297,000, 224,600 |
| 10,000 | 1,000 | no | 3,014, **434** | 295,300, 227,700 |
| 10,000 | 100 | no | 6,330, **2,809** | 296,300, 233,000 |
| 10,000 | 10 | no | 10,958, **7,231** | 260,900, 204,700 |
| 1,000, states are written too | 1,000 | yes | 128, **77** | 297,200, 224,800 |
| 10,000 | 1,000 | yes | 276, **70** | 300,600, 226,000 |

What is left without a log is near to the trial without queues (60, 96, 401, 2,767, 6,821), so the rest are the actors' rows: AQ-b.

**At its limit**, 10,000 actors, 400,000 messages, 1,000 a turn, no log:

| `queue_bytes` | Bytes a message | States a message | Entries put aside | Instructions |
|---|---|---|---|---|
| 0 | 5,303 | 0 | | 304,800 |
| 1 MiB | 2,436 | 0.078 | 235,432 | 279,900 |
| 4 MiB | 1,110 | 0.062 | 5,990 | 243,300 |
| 16 MiB, not reached | 438 | 0 | 0 | 226,700 |

**Many shards**, `many 10000 5 4 256 DIR 2`, two runs each in turn: 12,055 and 11,736 messages a second with the tree, 19,863 and 17,555 with the list. A commit asked for two flushes before (190 commits and 370 requests a second) and asks for one now (310 and 300): its new blocks fit into the header's list. The file has 18 MB and not 85.

**An open** has to read the list. Alone on that disk: 104 ms with a list of 7.6 MB, 388 and 500 ms with one of 58 MB. In memory 28 ms with 7.6 MB. Without a list it is some milliseconds. Of a shard that is closed by `keep()` after an open the list stays as it is, since actors that are not in memory write no states.

## 10. What AQ-b gives

As in section 9, 2026-12-31, the same benchmark, machine and disk. "List" is AQ-a, from section 9. "Trial" is the last column of section 2.

| Actors | Messages a turn | Bytes a message: tree, list, rows too | Trial | Instructions a message: list, rows too |
|---|---|---|---|---|
| 1,000 | 1,000 | 2,473, 92, **72** | 79 | 219,400, 215,900 |
| 1,000, states are written too | 1,000 | 3,100, 129, **91** | 111 | 224,600, 220,100 |
| 10,000 | 1,000 | 3,014, 434, **88** | 79 | 227,700, 219,400 |
| 10,000 | 100 | 6,330, 2,809, **247** | 300 | 233,000, 219,600 |
| 10,000 | 10 | 10,958, 7,231, **1,693** | 2,105 | 204,700, 188,800 |

With a log nothing changes, as section 6 says.

**At its limit**, 10,000 actors, 400,000 messages, 1,000 a turn, no log:

| `queue_bytes` | Bytes a message: list, rows too | States a message | Put aside, rows too | Instructions |
|---|---|---|---|---|
| 1 MiB | 2,436, 2,372 | 0.078 | 353,978 | 284,500 |
| 4 MiB | 1,110, 795 | 0.078 | 34,574 | 237,900 |
| 16 MiB | 438, 244 | 0.025 | 0 | 227,600 |

The rows make the list longer, so a limit is reached sooner. With 1 MiB for 10,000 actors there is little gain, and 1.6 % more instructions than before.

**Many shards**, `many 10000 5 4 256 DIR 2`, two runs each in turn: 19,907 and 22,132 messages a second, 11,231 and 10,951 with the tree. With AQ-a it was 17,555 to 19,863; the runs differ by as much, so a gain over AQ-a is not shown here.

**An open** with a list of 51 MB took 286 and 337 ms, alone on the disk. After 300,000 messages to 1,000 actors the list has 7.7 MB and not 5.1.
