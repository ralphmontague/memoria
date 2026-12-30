# Adversarial testing of one flush, the shard's log and copies

Status: done 2026-12-29. After one flush a commit, the log as a list of blocks, the shard's log and shards on several servers came (RP1 to RP4 of [replication-design.md](replication-design.md)). As [actors-review.md](actors-review.md): what breaks is fixed with a test, what held is logged.

## What is used, and what is not yet

| Part | Who runs it |
|---|---|
| One flush a commit ([oltp-single-flush-design.md](oltp-single-flush-design.md)) | every OLTP store: msqld's databases, the system database, its shards of actors |
| The shard's log, `replication::Group` | programs that set `Shard::Settings::log`. msqld does not |
| Shards on several servers, `HrpcLinks` | tests and `benchmarks/copies_bench`. msqld has no option for it |

So the weight is on the first row. The others were tried within their model of failures: servers that stop, networks that lose, disks that are damaged. Servers that lie are out of scope there, and forged messages were not tried.

## Broken and fixed

- **A new database could be lost with everything committed in it.** CREATE DATABASE makes `NAME.mdb.new` and renames it, and the directory was not flushed after that. A flush of the file does not have to save its name. After a power cut the old name could be there, and the start of msqld removes a `NAME.mdb.new` as a CREATE that was cut short. ALTER DATABASE .. RENAME could go back to the old name, and a dropped database could come back. Since DB1, found by the trace of a statement's system calls.
- **The order of two names of one statement was not kept either**: the actors' directory goes aside, then the database's file goes or gets its new name. `Server::recover_actors()` counts on that order after a crash. Each change is flushed before the next one now.
- The directories `global` and `NAME.actors`, and the data directory itself, are flushed into the directory above when they are made.

`store::flush_directory()` does it. The price is one to three flushes a statement of these. The test is `msqld.names`: a library that is loaded before the others writes down each change of a name and each flush of a directory. The old msqld fails it. It also kills msqld after each change of a RENAME and a DROP: the statement is done as a whole or not at all, and the database's actor goes on.

**In the core of a group:**

- **A server forgot who the members are, and read an empty list.** It had lost entries, or was new, and got a state. Then a message came that the leader had sent before. From the last entry which that message knew of, the server concluded that all later members were of lost entries, those of the state too. The next look at the members read what is not there: the process ended, or worse. Members that are confirmed stay now. About one random schedule in 9,000 did it; the test of single steps is `core: a message from before a state`. Shards on several servers can't run into it, as far as the code says: they take a state in pieces and open the group again, with a new number, which an old message does not have.

- **A group could stay without a leader for ever.** Server 1 of three was removed. Then 2 and 3 lost entries that had been confirmed or could have been, so nobody can lead without a yes of all voters, and they did not know any more that the removal was confirmed. Server 1 says so in each answer to a pre-vote. But nobody had told it of a later term, and answers of an older term were thrown away whole. What such an answer says to be confirmed is taken now: it stays true in any term. One schedule in some 400,000 did it; the test is `core: a server that was removed, and is asked for its vote in a later term`.

**Between servers:**

- **An entry larger than 64 MiB never got to another server.** `HrpcLinks` throws away what is more than may wait for a server, `Settings::waiting`, and did so with a single message when nothing else waited. It was sent again and thrown away again, so the turn was never confirmed and the shard stood still. Found by reading the code. Such a message goes now when no other waits; the test is `an entry larger than all that may wait`.

## Held

- **Points of every kind in any order**, a new test, `single flush: points of every kind in any order`: commits with a point and without, full ones, prepared and rolled back, two-phase ones left in doubt, the head made durable under an open writer, readers, closes, a write that fails, with a large cache, a small one and none. The power goes at any operation, any of the writes since the last flush are lost, and the store is opened and goes on, twelve times in a row. SF1, SF2 and SF4 held in 3,700 seeds, the decisions on a head in doubt in 1,900 of them.
- **Two-phase commits of msqld** with one flush (read, not run anew): the mark of a decided commit is cleared by a point of its own before DROP DATABASE could take the record of the decision away, and an open that leaves this point asks about the mark again and finds the record.
- **The outbox of messages to actors** (read): the numbers go on from what the shards have seen, so a database that left its last commit gives no number twice.
- **The random tests with seeds that were not run before.** The core with both corrections: a million schedules. The group with states on a bad network: 15,000. The log of three servers under power cuts: 480. A shard on three servers: 9,000. A shard with a log: 6,000. Another 400 of all kinds under ASan, before the corrections. No law failed but for the two above. Two of the runs of a shard on three servers ended red all the same: the test also counts how often rare cases came up, and with those seeds two of the cases were too few.

## Known, and left

- Whoever reaches a port of `HrpcLinks` is believed. The program has to say that it knows, `Settings::plain`, until there is QUIC.
- A power cut was not made on a real disk. What is flushed, and in which order, was looked at instead.
- **A turn of more than 256 MiB.** That is the limit of one message of HRPC, and an entry of the log goes in one message. Nothing refuses such a turn when a shard has copies: by the code, it can't be confirmed. What is given to one turn has to be limited, or an entry has to go in pieces, before a program uses copies. Not tried.
