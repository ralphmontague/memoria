# Adversarial testing of a group of msqld

Status: 2027-01-02, done. After servers came to a group and went by SQL, and moved ([group-servers-design.md](group-servers-design.md), SE-a to SE-d). As [replica-reads-review.md](replica-reads-review.md): what breaks is fixed with a test, what held is logged.

## How

**A storm over real servers.** Two to five processes of msqld, each with a directory of its own, and a proxy before each one's port. Clients write on whoever leads: pairs of rows, tables and indexes that come, large transactions, sequences, `jsonb`, roles and databases. Others read on all servers. Meanwhile, about once a second, one of these, by dice:

- a server is killed, stopped, or stands still (`SIGSTOP`) for up to 4 s; several are killed at once;
- nothing gets to a server, or late, or with losses;
- servers come, go, are replaced and move, also while they are killed; all move at once by `--move`;
- a directory is lost, and its server replaced; the machine of a server that was removed comes back, at an address that is another's by now;
- another msqld is started in the directory of one that runs.

What is asked: whoever was told of a commit finds it, and a refused transaction left nothing; who reads on the server that leads, or asks for what is fresh, sees all that anybody has seen; nobody goes back on one server; the group comes to rest within two minutes; then all servers have the same rows, tables, sequences, roles and databases. At the end all are killed, and each directory is given up by `--make-group`: the one with the last entry has all that was told.

**Disks.** In some storms writes, flushes, reads or changes of names fail as well, for all files of a server or for one, for 50 ms to 5 s: no room, a bad disk, or the process ends there. And a server that was killed finds up to 400 places of one of its files overwritten.

**Each step the last one.** `--make-group`, `--move`, a first start, and a new server's start with `--join` are killed before each of their changes of a file, of a name, and flushes, and then run once more.

**ThreadSanitizer**, over the tests of replication, links and copies, and over storms.

## Broken and fixed

- **`--make-group` in the directory of a server that runs took it from its group.** The command was refused, as the databases' files were locked, but after it had written into `group.id` that the group is given up. The server went on, and did not start again: only `--make-group` was left.
- **`--move` in such a directory said that it was done.** The server wrote its state over it a moment later. Or the other way round: the state that the command had read went over a newer one.
- The same for any second start by mistake: before it came to the locks it took away what the running one was making, a `NAME.mdb.new` and the files of a copy on their way.

  A data directory is one process's now, `hold_directory()`, asked for before anything in it is changed. "another msqld works in DIR".
- **What a group had that was given up could be forgotten unsaid.** `--make-group` prints the other servers' addresses and the log's last entry. When that went into a file or a pipe it stayed in a buffer till the end, and a process killed just before had removed the group's files already.
- **Two of three servers were there and could not elect anybody, for ever.** Server 3 moved. The list with its new address was confirmed by 3 and 6, and 6 was lost. Server 5 had not heard of it: 3 reached 5, and 5 answered to the old address. A majority was there, and only `--move` in the directory of 5 would have helped. A server says now with each connection where it is to be called, and is tried there when its address of the list does not answer. Its certificate is to have the name of the list as before.

  The tests: `msqld.servers.moves`, `actors.links.addresses that change`.
- **A session that answered 25P02 to everything, also after ROLLBACK.** A statement failed in a transaction just as its server lost the lead. The transaction stays open then without a snapshot, as one that failed, and its ROLLBACK, which had nothing to end, did not take that mark away. Each later statement was refused, BEGIN as well, and only a new connection helped. In a storm it was one error in some hundred thousand statements. The test: `copied: who leads shows nothing without a proof`.

## Held

| What | How much |
|---|---|
| storms of 60 to 90 s, TCP and certificates | 37, after the corrections all as asked |
| storms with failing disks, 70 to 240 s | 15: about 150 failures, 19 ends in the middle of a write, 15 damaged files |
| `--make-group`, `--move`, a first start | 93, 4 and 52 places to be killed at |
| a new server's start with `--join` | 119 places, each time it came to the group with all rows at its next start |
| ThreadSanitizer: the tests of replication, links and copies, two storms of 60 s | no data race |


## Known, and left

- After a move whose answer was lost (40003), asking once more may say "nothing is to change" (22023): it is done, and `msql_group` shows it.
- Damage that nobody reads is not found, neither is a copy that differs from the others without any error. [copies-compared-design.md](copies-compared-design.md) is for that, built since.
- While the files of a copy from another server find no places on the disk, that server is out of its group, its other databases too.
- Under ThreadSanitizer `large calls to a shard with copies` does not end in its time with certificates, where QUIC is too slow. Over TCP it takes 59 s alone, and too long beside other tests. No race was seen till then.
- msqld and the tests of SQL don't link with AddressSanitizer, they are too large. Not run with it: copies, storms.
- A power cut was not made on a real disk, and the servers of a group were processes of one machine.
