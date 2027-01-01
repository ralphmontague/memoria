# Adversarial testing of msqld on a bad disk, and of large calls to copies

Status: done 2026-12-30. What [confirmed-points-review.md](confirmed-points-review.md) and [replication-review.md](replication-review.md) had left: errors of the disk and power cuts under msqld itself, and a turn of a shard larger than a message. As there: what breaks is fixed with a test, what held is logged.

How: msqld runs over a library that is loaded before the others and stands for the disk. It remembers what was written since the last flush, and at a power cut it takes back any part of that, down to 512 bytes; names of files too, if their directory was not flushed. It also lets reads, writes, flushes and changes of names fail, once or for a while. Clients work meanwhile: transactions over several tables, roles, databases that are made, renamed and dropped, actors, temporary tables. Each start is compared with what the clients had been told.

## Broken and fixed

In the store:

- **A database could be lost whole**, by two failures: a flush or a write, and then the power. `flush_head()` makes the last commit durable beside an open transaction. If it fails, nobody knows which point the disk has, so the store takes no new writers. But the writer that was open already could still commit. Its point went over the last one that was whole for certain, and if the power went before that was on the disk, there was none left: "The store's consistency point is not whole, and there is no point before it". The open writer is refused too now (HS8 of [store-spec.md](store-spec.md)). Test: `single flush: a writer that was open when a point of the head failed`; without the correction it loses the store in hundreds of its states.
- **A header of which only the first sectors were written** was called a store of another version. It is a torn write, and the message says so. The other header is taken, as before. Test: `single flush: a header of which the first sector is there`.

In msqld:

- **One read error could stop all writers for good**, and the server's stop too. The error came at the start of a write, after the store's writer had been taken. The session ended its statement and kept the writer. Six of eight random runs met it.
- **A session could go on with half a catalog.** A commit failed, and the read of the catalog after it failed too. The session said "relation does not exist" of tables that are there, and its next DDL could have written that down for everybody. What was published last is taken now, and nothing is read for it.
- **Statements on databases and roles from several databases at once failed with 40001**, and a new database could be left with `postgres` as its owner. They wait for one another now, and the owner is written before the database has its name.
- **DROP DATABASE said that it was done when the file could not be removed**, and the database was back after the next start. It is an error now, 58030, and the database goes on. The same for the directory of its actors.
- **A new database could get the actors of a dropped one of the same name**, if the server had not been able to remove them. And after a RENAME that failed at its last step, actors were made anew beside the old ones. What is left of names is cleared up before the next CREATE, DROP or RENAME of that name, and not only at a start.
- **A store that takes no writers gave XX000, and the log said nothing.** It is 58030 now, and errors of the disk are in msqld's log, a line a second at most.

In the shards of actors:

- **An actor whose state could not be read once stood still till the next start**, and nobody told its callers. It is tried again, after 100 ms and then more and more rarely, up to a minute.
- **A shard that failed a turn and then could not read itself went on with empty queues.** Callers were not answered, and numbers of actors could have been given twice. Such a shard is broken now and is opened again.

Between servers with copies:

- **A turn of more than 256 MiB was never confirmed**, as had been suspected: HRPC takes no larger message. It was worse than that, since nothing said so: the connection counted as good and nothing as lost, and the shard stood still. What is larger than 16 MiB goes in parts now, with other messages between them.
- **That was not enough.** A server that reads, writes and sends such an entry says nothing meanwhile, and the others elect another leader, which then does the same. With ticks of 30 ms no leader was found in a minute; with the 100 ms that are the default it worked, but a disk three times slower would have been enough. So a turn takes calls till it has 8 MiB, `Others::turn_bytes`, and the rest wait for the next turn. A single call of more than 64 MiB, `Others::largest`, is refused. Tests: `an entry larger than a message of HRPC`, `large calls to a shard with copies`; the random tests of directories take turns of a few bytes with half of their seeds.
- **A message between servers was copied byte by byte** into its document, 17 instructions a byte. It is one copy now. Instructions of user code to make and read a message, before and after: 3,551 and 1,821 for 100 bytes, 18,903 and 1,924 for 1,000, 17.9 million and 0.1 million for 1 MiB. Found because the test of large calls did not end under ASan.

## Held

- **Power cuts under msqld.** Some two thousand, about half of them while it started, with caches of 64 KB and of the usual size. What was answered was there, what was refused was not, a transaction was there whole or not at all, and so were databases and roles.
- **Errors of the disk under msqld**: reads, writes, flushes, names, alone and mixed, with power cuts between them. After the corrections 40 runs of 45 s and more ended as they should.
- **Copies of shards**: all their tests, and 84 more seeds of the two random ones, which lose messages, cut servers off, close them and exchange them.

## Known, and left

- **A database whose store takes no writers stays so till msqld is started again.** Readers go on. msqld could open the store again by itself; that is not done. In a group it comes whole from the leader. The design of both is [self-healing-design.md](self-healing-design.md).
- If the flush of a directory fails after a DROP or a RENAME, a power cut may bring the old name back. msqld's log says so.
- What an actor sends to an actor of another shard is not limited, so a turn can be larger than 8 MiB by it. It goes in parts.
- A power cut was not made on a real disk.
