# Adversarial testing of reads in a replicated group and of commits shown before their point

Status: done, 2026-12-31. After RP7 was built: [replica-reads-design.md](replica-reads-design.md) and [shown-commits-design.md](shown-commits-design.md). As [replication-review.md](replication-review.md): what breaks is fixed with a test, what held is logged.

## How

A group of three msqld on one machine. Each has a disk whose power can be cut: a library loaded before the others writes down what was written since the last flush, and at a cut some of the sectors go back to what they were, others stay, and so do names of files. msqld writes by io_uring, which such a library does not see, so the server is linked with a ring made of the C library's calls. Between each two servers and in each direction there is a proxy that delays, drops or resets.

Clients write to two databases, and read on all servers: old and fresh, by a place that the leader named, in transactions, by cursors, by views, functions and prepared statements. Each transaction adds its number to a row and writes it to a log, so a snapshot shows by itself whether it is of one commit. What anybody was told or has seen is the least that a read on the leader and a fresh read may show from then on. At the end all three servers are compared with each other and with what clients were told: nothing told is missing, nothing refused is there.

Meanwhile a server loses its power, or all three at once, dies at a chosen write, or while it starts, is stopped for up to 3 s, hears the others badly or in one direction only, is asked to end, has a disk with errors, loses the file of a database, or is away until the log lacks what it needs. Databases are made and dropped.

In the last rounds there are two kinds of clients more. One makes and changes tables, half of the time in one transaction with a role, and then looks from a second session and freshly on another server whether all of it is there. The other keeps plans of the extended protocol for as long as its connection lives, over changes of leaders and of the tables.

**Whether it would find anything** was tried with a server that is wrong on purpose: it told the group that a commit is on its disk when it was only shown (law SC4). Without statements on databases between the power cuts nothing was found in 8 runs, since the log keeps enough to make up for it. With them, and a log of 1 MiB, 5 runs of 8 found it. So such runs are the ones that count for SC4.

## Broken and fixed

**What a statement sees:**

- **`WAIT FOR LSN '..'; SELECT ..` sent together read what was there before the wait.** Statements of one message are a transaction, and it took its snapshot before its first statement, the wait. So the wait was in vain and nobody said so (law RL15). WAIT FOR begins no such transaction now. After other statements of the message it is refused, 25001, as within BEGIN.
- **`BEGIN; SET LOCAL follower_reads = fresh; SELECT ..` read old rows on a follower**, and so did `SET follower_reads = fresh; SELECT ..` sent together, for the same reason. That SET is refused now, 25001, with a hint to send it before the transaction. On the server that leads nothing is refused, since no snapshot is old there. The test of both is in `msqld.copies`.
- **`pg_is_in_recovery()` could say `f` beside a follower's rows.** A server that follows takes a snapshot, gets the lead, and the statement goes on: it said that it reads on the leader, and its rows were older than what others had seen there. The function speaks of the snapshot now, and so does `pg_current_wal_lsn()`, which could name a place that the snapshot lacks. Test: `copied: a snapshot of a follower is not one of the leader's, though it leads meanwhile`.

**What a client is told:**

- **58030 for a transaction that is committed.** The group had it, and the server that leads could not write to its own disk to show it. A client reads 58030 as "nothing is done", and does it again. It is 40003 now, "the transaction is committed, but this server can't write to its database", and a hint not to do it again. Where the group has not confirmed it the answer is the 40003 that nobody knows. Test: `copied: what is confirmed can't be written`.
- **A statement got 58030, "could not open the database's file for this thread's reads", from a database that was well.** A thread that reads a database for the first time opens its file: it looks how long that is, then reads the header. If the server made the file longer and a point in it between the two, the header told of more than had been seen, and that was taken for a file that was cut. It is no error of RP7: any msqld with several threads had it, whenever a file grows. Such an open begins at a point that the server names, so it does not need the comparison. Test: `oltp read context: the file grows while a context begins`.
- **A server that lost the file of a database said for some seconds that there is no such database**, 3D000, until it came from another server, and `msql_copies` had no row for it. A program that waits until all is well by `why IS NULL` saw a group that is whole. It answers 57P03 now, and `msql_copies` has the database with the state `stopped`, and why. The test is in `msqld.copies`.

- **A table made in one transaction with a role was not there for other sessions of the leader**, after the COMMIT had been answered: 42P01, or, if the transaction gave a table its first large value, "Container with name .. already exists" for the next one to write such a value. A transaction with both has two databases to confirm, its own and that of the roles, and waits for the second in the middle of its commit. Another fiber could show the first one meanwhile, and the new catalog was to be published by whoever shows the commit, which was noted only after that wait. So nobody published it, until the same session changed the catalog again. It is noted before the wait now. An error of RP6. In msqld it was there nearly every time: the runs until then wrote such transactions, and looked at the table in none, so that it showed once in 160 runs, by a large value. Runs that make tables, columns and indexes together with roles, and look at them from a second session and on another server, find it at once. Test: `copies: what a transaction with a role makes is seen by others at once`.

- **Two databases that ended transactions with roles at the same moment could mix them up.** The commands of such a transaction go to the group in one entry with those of the system database, and are handed to that database's part for it. After the commit there the first transaction looked whether they were still there, to send them alone then. But the system database was free by that time, and what it found could be the commands of another database's transaction. That one was sent in two entries, of which a crash can leave one, or the server crashed on a pointer that two threads changed. ThreadSanitizer saw it in one run of 13; no run saw what comes of it. It is known before the commit now whether the system database has an entry, and nothing is touched after it. There is no test for this one alone, since nothing can be put into so short a moment from outside.

**Copies of databases** (RP6, found here since the runs were longer and made and dropped more databases):

- **A server could have the contents of another database under a new one's name, and nobody noticed.** A new database got the highest OID that is in use, plus one, so after a DROP the next one got the OID of the dropped one. A server that was away meanwhile, and gets a state since the log of the others lacks what it needs, tells what it has: the OIDs, and the last transaction of each. Both databases were fresh ones without a transaction, so the leader took the old file for the new database, and the server put it under the new name. From then on reads on that server gave other rows than on the leader, and the next transactions would have been applied to them. The group keeps the highest OID that a database ever had, in its state's file (a line `oid`, optional) and in the states that servers give each other, and a new database gets a higher one. The test is in `msqld.copies`, where the server before the correction shows the table of the dropped database.
- **A server that needed a state waited for it for ever.** The leader has each database copied by the database's own thread, and waits for the copies. If a database was dropped meanwhile, and a new one got its OID, or if it was renamed, which opens it again, then nobody made the copy, and each question of the server that waited went on with the same waiting. The leader looks now whether the one that it waits for was asked at all, and else begins anew.
- **A server that got a database's file did not start after its next crash**: "database 16384 has the transactions up to 3165, and had those up to 3332". A leader that was just started does not know yet whether its last commit is confirmed. A copy made in that moment is of the commit before, and the list that goes with it named the last one. The receiver wrote that down as what is on its disk. If it applied the missing entries and made a point before the crash, nothing was to be seen. The list names what the file has. Test: `copies: a database whose last commit nobody has confirmed`, the section on the file. One run in 160 as well.

## Held

The numbers are of the last rounds, where nothing was found. The first three were run before the correction of the two databases that end their transactions at once, the last two after it. A run is 40 s, three servers, a log of 1 MiB; "faults" are power cuts, kills, stops and the rest of the list above.

| Round | Runs | Transactions | Reads that were checked | Faults |
|---|---|---|---|---|
| lost files, servers that were away, power, statements on databases | 100 | 1 307 000 | 340 000 | 1 508 |
| with the clients that change tables and keep plans | 80 | 520 000 | 240 000 | 1 325 |
| disks that give errors | 40 | 399 000 | 137 000 | 618 |
| again, after the last correction | 60 | 416 000 | 181 000 | 1 024 |
| the same clients on servers with ThreadSanitizer, 60 s, no power cuts | 10 | 14 000 | 26 000 | 162 |

In all of them:

- What a client was told is committed is on all three servers at the end, and what it was told is not, is on none. The three are equal: rows, indexes, roles, databases.
- No read on the leader and no fresh read elsewhere showed less than anybody had seen or been told before (RL13, RL16), and none after `WAIT FOR LSN` less than the place has (RL15).
- No session went back, no snapshot had half a transaction, and a transaction or a cursor kept its snapshot while points were made and blocks were freed.
- What a server said to be on its disk was there after its power was cut (SC4).
- Plans that were made before a change of the leader, of a table, or of the server's state gave rows of now, or an error that says to make them anew.

Of the 80 runs four ended with a complaint, and it was the client's that makes tables: it did not expect 40003 for one of its statements. Of the 40 with errors of disks one did not end, see below. ThreadSanitizer also reports a race within OpenSSL's hash table of algorithms (`ossl_ht_get`): the library is not built with it, so it does not see the atomics there. It is suppressed. AddressSanitizer reported nothing in 16 runs. The unit tests of confirmed and shown commits, of read contexts and of groups, 109, pass under ThreadSanitizer.

## Known, and left

- A server whose disk fails to read while a state from another server is put in its place stays out of the group till msqld is started again. It says so in its log, and all logins get 57P03 at once. The run that did not end was one of these: its program waited for that server longer than it was given. If only one database that came can't be opened, then the others go on, and `msql_copies` has that one as `stopped`.
- A server that lacks a database's file does not list the database in `pg_database`.
- No power was cut on a real disk, and all servers were on one machine, with one clock.
- A client gets 40003 when its server loses the lead during its COMMIT. It has to look for what it wrote; the server can't know.
