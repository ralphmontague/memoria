# Databases compared between the servers of a group

Status: 2027-01-02, built (section 10); the choices of section 9 are made by their recommendations, as the user left them to me. Follows [msqld-copies-design.md](msqld-copies-design.md), 14.3, and [self-healing-design.md](self-healing-design.md), 7.

## 1. In short

- All servers of a group have the same rows, and compare them only where a transaction touches them. What differs elsewhere, or sits in a block that nobody reads, stays unseen until that server leads.
- From time to time, and when asked, each server adds up its whole database as it was after one and the same transaction, and tells the others the sums.
- A server whose sums are not those of the majority gets the database from another one, by the way that is there for a damaged block.
- It costs reading the database once on each server, in small steps beside the sessions' work.

## 2. What is there

| | |
|---|---|
| a transaction's commands have a number of the rows as they were (`check`) | finds a difference in rows that are changed or removed |
| `Follower::difference()` | compares two open databases, in tests and in the mirror |
| a damaged block that somebody reads | `damaged()`: who leads gives up the lead, and then the database comes from another server |
| a follower that can't apply a transaction | stops, and gets the database |

## 3. The same place on all servers

A sum is of use only if all take it of the same contents, and followers show transactions in groups, each at its own time. So a comparison is a transaction of the database itself:

1. On the leader a transaction writes the time into the database's document, `compared`. That is all it does, and a server that applies it knows by this what it is. It gets a number N as any other, and goes through the log.
2. Each server takes a snapshot of its database after transaction N and before N + 1. A follower shows N by itself and takes what it shows. The leader, where several commits are shown at once, shows N apart.
3. The snapshot stays while it is read. Writers and readers go on. The blocks that they free are kept till then, so the file may grow by what is written meanwhile.

Nothing is asked of the other servers, there is no new kind of entry, and a server that was away comes to N when it reads the log. One that gets the database as a file with N or a later transaction in it has no part in that comparison.

*Not taken: an entry of the group, as CREATE DATABASE is.* The leader has gone on by the time that it is confirmed, and a snapshot of what was then is not to be had.

*Not taken: each server at its own place, with the log's entries between.* One can't undo transactions.

## 4. What is added up

For each container a number of its entries in order, and how many there were: documents, names, dependencies, rows with their RIDs, large values, index keys, sequences, and a heap's next RID. That is what RD1 compares ([replication-ddl-design.md](replication-ddl-design.md)), by the same code. The mark of two phases is each server's own and is left out, and so is the state of the incremental views' circuit.

A sum has 64 bits. It is there to find errors, not forgers.

It is done in a fiber of the database's thread that works for 1 ms and then lets the others have the thread for as long as its share says: a fifth of the time if nobody says otherwise. It reads through the caches as any scan.

## 5. Who is right

Each server sends its sums to all others as a note, again every few seconds until it has those of all voters. Notes may be lost, so nobody waits for one.

| What a server finds | What it does |
|---|---|
| more than half of the voters have one sum, and it has that one too | nothing; `compared` shows it |
| more than half have one, and its own is another | its copy counts as damaged, and the message says in which tables. If it leads it gives up the lead first. Then it gets the database, with the pauses between copies that are there already |
| no sum has more than half | nothing but a message. It is for the administrator to say whose is right: `msql_group_replace()` |
| not all sums came | it judges by those that did, if they are more than half of the voters |

With two servers no one can tell which is right, so nothing is replaced. The rule of `check`, that the leader is right, stays as it is: there a transaction can't be applied otherwise. Here nothing is in a hurry, and a leader with a bad copy must not spread it.

A file of the copy that is replaced is not kept.

## 6. When

- **`msql_compare(database)`** on the leader, superusers only. Without a name it takes all, the system database too. It returns when the transactions are confirmed, and not when all have read their databases.
- **By itself**: the server that leads begins one for a database whose last was a week ago, one database at a time. `msqld --compare-every DAYS`, 0: never. A database that was never compared is one of those. The first one is an hour after the server began to lead.

`msql_copies` gets `compared`, when the last comparison was asked for, `compared_at`, its transaction, and `same` and `differ`, how many servers with a vote have a copy as the one here, itself too, and how many have another. They are this server's own, and are gone when it stops.

## 7. Laws

- **CD1. One place.** The sums that two servers compare are of the same transaction.
- **CD2. No false alarm.** Databases that RD1 finds equal have equal sums, whatever is written, shown, led or lost meanwhile.
- **CD3. Found.** One entry of a container that differs gives another sum, but for one chance in 2^64.
- **CD4. Most are right.** No copy is replaced unless more than half of the voters have a sum that is not its own. After that it is the same as theirs.

## 8. Steps

1. **CD-a.** The command, the snapshot and the sums in the storage. Tests: CD1 to CD3 with two storages and a random schedule.
2. **CD-b.** Notes, who is right, the copy counted as damaged. Tests in `[copies]`: a row changed behind the back of one server, of the leader, of two.
3. **CD-c.** `msql_compare()`, `--compare-every`, what one sees; msqld's tests, and comparisons in the storm of [group-review.md](group-review.md).

## 9. Questions

| | Recommended, and taken |
|---|---|
| Q1. Who is right | the majority of voters; not the leader |
| Q2. With no majority | a message, nothing replaced |
| Q3. By itself | once a week, a fifth of the database's thread |
| Q4. A server without a group | no comparison. A walk that only looks for damaged blocks could come later by the same code |

## 10. What is built

2027-01-02. The storage's part is `Storage::compare_copies()` and `Storage::sums()` ([follower.cpp](../dsl-engine/sql/lib/storage/follower.cpp)), the group's is `copies_impl::Compared` ([compared.cpp](../dsl-engine/sql/lib/copies/compared.cpp)), msqld's [compares.cpp](../dsl-engine/msqld/compares.cpp). Notes have the kind byte 4; a server that does not know it leaves them out, and counts as one that said nothing.

- A database of more than 4096 containers is told as one sum, so the message of a difference does not say in which tables.
- A new comparison of a database gives up the one that is not done. The results of each are in `msql_copies` from the moment that a server has its own sum; `same` grows as the others' come.
- Who leads and has a copy that differs gives up the lead and is then as any other. Its clients get what a lost lead gives them.
- `msql_compare()` inside a transaction block is refused (25001), on a server that does not lead 25006.

**What it costs.** 1 million rows of 75 bytes with two indexes, 170 MB, all in the caches: 0.95 thousand million user instructions, 0.84 s with a fifth of the thread. A SELECT that reads the whole table takes 1.42 thousand million. Ordinary commits do nothing more than look at one flag.

**How it was tried.**

- Two storages: one and the same transaction gives one and the same sums, while others write; one row that differs is found, its table and its index named.
- Three servers, where one that follows and then the one that leads has another row: it gets the database, and the next comparison finds all the same. Two servers: a message only.
- The random tests of groups with comparisons between all that happens there, and about 250 comparisons in storms over real servers ([group-review.md](group-review.md)), which end with one that must find all copies the same: no false alarm.
