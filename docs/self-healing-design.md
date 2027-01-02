# msqld that heals itself

Status: 2027-01-01, approved; the proposals of section 11 are accepted (user, 2027-01-01). SH-a to SH-d are built: sections 13 to 16.

What msqld does when a disk fails for a while, when it is full, and when a file is damaged: today, and what it could do without somebody who starts it again. It is for a server alone and for one of a group ([msqld-copies-design.md](msqld-copies-design.md)). Shards of actors do most of this already ([shard-copies-design.md](shard-copies-design.md)) and are the model.

## 1. In short

- **A failed write is no reason for a restart.** msqld opens the database again by itself, as soon as the disk can be written. In a group it goes on with its own file and the entries of the log that it lacks.
- **A whole copy from another server is the last means**, for a file that is damaged or differs. Today it is the only one: one failed write costs the whole database over the network, and that again and again while the disk is bad.
- **A server whose file is damaged does not lead**, if another one can. Today it leads on, and clients get errors for rows that the other servers have.
- **One damaged file does not keep the other databases from being served.**
- **What a server promised to the group is never made up.** If that is lost the server is replaced by one with a new number.

## 2. What happens today

*Tried on 2027-01-01: three servers in a group and one alone, files in memory, a library under msqld that stands for the disk and lets its calls fail for about three seconds. The database has 36 MB.*

| | a server alone | one of a group |
|---|---|---|
| a write or a flush of a database fails | no writes till msqld is started again, 58030; reads go on, and so do other databases | the lead goes to another server in about 2 s. The database stops here and comes **whole** from the leader. While the disk was bad for 3 s it came three times. Well again 0.3 to 0.6 s after the disk was |
| the same of the system database | the same for roles and databases | the same by the code; not tried, since nothing wrote to it meanwhile |
| a write or a flush of `group.log` fails | | the group is opened again each second till it works, and well 1 s after the disk is. A line in the log each second |
| the disk is full | 53100 for what needs room, smaller writes go on; well as soon as there is room | `group.log`: as a failed write, tried. A database: by the code a follower stops and asks for a whole copy, for which there is even less room |
| blocks of a database are damaged, and read | XX001 for each query that needs them, for good | a follower that applies to them stops and gets the database whole, in 1.5 s. **The leader leads on, and its clients get XX001 for good** |
| a database's file is damaged at a start | **msqld does not start, for any database** | the database comes whole |
| `global/catalog.mdb` is damaged | msqld does not start | **msqld does not start** |
| `global/catalog.mdb` is gone | **a new one is made and nothing is said**: roles, passwords, owners and settings are gone | msqld does not start |
| `group.log`, `group.state` or `group.id` is gone or damaged | | msqld does not start. There is no way back but a new group |
| files that came from another server can't be put in their places | | **nobody logs in** till msqld is started again; by the code |

So the part for a group that [msqld-copies-design.md](msqld-copies-design.md), 13 left to a restart has been done since MC-d by a whole copy. That is right for a small database. One of 100 GB takes 80 s at the 1.2 GB/s that a connection gives at most ([group-links-design.md](group-links-design.md)), and the room for a second one on both servers; and a disk that fails once a minute would keep the leader copying for ever.

## 3. Three means

| | what it costs | what it is for |
|---|---|---|
| **Open again**: the database's file, and in a group the entries after its last point | its sessions end; less than a second, and what it missed | the disk failed and works again |
| **A copy** of the database from the server that leads | the whole file, and the room for it twice | the file is damaged, or differs from the leader's, or the log does not have any more what it lacks |
| **Another server** in place of this one | all databases, and an operator | the promises to the group are lost, or the machine is |

Each is taken when the one before can't help, and no one is taken while the disk can't be written. That is asked first: a small file is written beside the database, flushed, and removed. Nobody is disturbed for a try that can't succeed.

## 4. Opening again

**When.** The store takes no writers (`IOLTPStore::writers_refused()`), or a commit could not be written. The session that meets this says so, and a fiber of the server does the rest. Nothing is asked on the way of a good commit. In a group `Copy` looks twice a second, as today.

**How.**

1. The disk is asked. If it does not work: again after 1 s, 2 s, 4 s and so on, up to a minute.
2. No session gets in (57P03). Those that are there end with 57P01, "the database is opened again after an error of its disk".
3. The store is closed and opened, as at a start. In a group this is what a RENAME does already on a server that follows: `unhost_copy`, `host_copy`, `attach_new`.
4. Sessions get in.

**What is there then** is what a start would find, and the client of the COMMIT that failed can't know it: its transaction may be there. *Seen in the trial: it was.* So 58030 of a COMMIT gets a DETAIL that says this. Nothing else changes: whoever was told that a COMMIT is done finds it, since a point that is whole goes before.

**The kernel's memory.** After a failed flush Linux may hold blocks that are not on the disk, and take them for written. A store that read those at its opening would rest on them. Database files are opened with `O_DIRECT`, so the store reads the disk itself. Where the file system has no `O_DIRECT`, and is not one in memory, the server alone does not open again and waits for a restart, as today, and in a group a copy comes.

**In a group**: the database goes on from its own last point, and the log gives it the rest. For that two things change:

- A database that is *sick* is told apart from one that *stopped*. The state's file waits for a sick one as for a sound one, as long as the entries that it lacks are within `keep_bytes` (1 GiB). After that it has stopped and needs a copy.
- The server gives up the lead, as today, but asks for no state (`Group::want_state(false)`) while it only has sick databases.

**Sessions of readers end too.** That is the price of closing the store, and it is paid only when the disk works again. *Not taken: that the store begins anew under its readers.* Each has a snapshot and blocks in the cache, and which of those can be believed is just what is not known.

**The actors of a database** stop and start with it, as for a RENAME. Their shards have files of their own and mend themselves.

## 5. Copies, and how often

- **Not while the disk is bad** (section 3). Today that is the circle: the copy comes, the first write fails, the next copy is asked for.
- **With pauses**: the first at once, the next after 10 s, then twice as long each time, up to 10 minutes. After an hour without trouble it begins anew.
- **A database that differs** (an entry can't be applied, another term for a number) and has had a copy within the hour stays out till that hour is over, as shards do (`state_again`): then the program is the cause and not the disk, and copying does not help.
- **If there is no room** for the copy beside the old file, that is said and nothing is fetched. A file that can't be opened at all is of no use and makes room first.
- **Files that can't be put in their places** are tried again with the pauses of section 4, and not at the next start only. Databases that got no file are served meanwhile, unless the system database is among those that came.

## 6. Damage where the lead is

**The store says it**: a block whose bytes do not match its seal, or that can't be read, is read once more from the disk. If it is still bad the store notes the first such block, and `damaged()` has it beside `writers_refused()`. It is not taken from the session's SQLSTATE, since a user's function may raise XX001 too.

**The server that leads** then hands the lead to one that lacks nothing (`Group::lacks()`, `hand_over()`), stops its database and asks for a copy. **If no other can lead it goes on** and says so: a leader with a bad block is better than none.

**A server alone** has nothing to heal with. It says which block of which database it is, and serves the rest.

*Not taken: to fetch the one bad block.* The databases of two servers have the same rows, but each has written its own file, so there is no such block elsewhere. *Not taken: one table by itself.* It could be done later with the same commands that DDL uses.

Damage in a place that nobody reads is not found by this. A walk over whole databases is what the comparison between servers needs too ([msqld-copies-design.md](msqld-copies-design.md), 14.3), and belongs there.

## 7. A start with damaged files

**A database of a server alone.** The others are served. A login to this one ends with 58030 and the reason, also in the log and in `msql_health` (`damaged`). Its name is taken, so CREATE DATABASE refuses it. DROP DATABASE works, for a superuser: who owns it is not known, since its OID is in its file. An error of the disk is tried again as in section 4, damage is not: that is for the next start, when the operator has put a file there. If no database at all can be opened msqld does not start, as today, since nobody could log in.

**What the system database has for its OID stays**: its owner, its rights and settings. A new database gets an OID that the system database knows nothing of, so they are not given to another one. One that has no such entries may still share its OID with a database made meanwhile; the one that is opened later gets another one, as today.

**Roles.** What a closed database has of a role can't be looked up, so DROP ROLE is refused while there is one (55000), and its entries in the system database are not taken for those of a database that is gone.

**A commit in both.** A transaction that changes roles and a database has its decision in the database. If a crash left it in doubt in the system database, and the database that knows can't be opened, it is kept: a client may have been told that it is committed, and nobody was told that it is not (SH1).

**The system database of one of a group** is asked of the others like any database, if its file is damaged or missing. Until it is there nobody logs in, since nobody knows who may.

**The system database of a server alone**: msqld does not start, as today, but says what is wrong and what to do. Today it says "is not an OLTP store".

**No `catalog.mdb`, but `global/` and databases are there**: refused, with the way out: put the file back, or move `global/` away to begin without roles. A directory from the time before there was a system database has no `global/` and is taken as today. At the first start the directory gets its name when the database in it is whole (`global.new/` before that), so a crash in between does not look like this.

## 8. Lost promises

`group.state` and `group.log` have what this server promised: for whom it voted, and which entries it confirmed. A server that forgot this and goes on could vote twice in one term, and the group would have two leaders; or it is counted for a commit that it does not have. So nothing of it is made up, and msqld refuses such a directory, as today.

**The way out is another server**: the old number leaves the group, and a new one joins it with an empty directory and gets everything. The same is wanted when a machine is lost. The group's core can do it (`Group::Settings::joins`, built for shards, SC-e2). msqld can't: its servers are those of `--copies`. This needs a design of its own: who says it, where the list is kept, and what the command line means after that.

*Not taken: that it comes back with its old number.* It is possible if all other servers answer and say what they know of its votes. But that is a new rule of the core, and it does not help when a machine is lost.

## 9. What one sees

- `msql_health`, a row for each database, on a server alone too: its state (`well`, `sick`, `damaged`, `closed`), why, since when, how often it was tried, when the next try is, and how often it was healed since the start. In a group `msql_copies` has the state `sick` too.
- The log: a line at the first error, one a minute at most while it lasts, and one when it is over, with how long it took and by which means. Today a sick `group.log` writes a line a second.

## 10. Laws and tests

- **SH1. What a client was told is there** after each healing, as after a crash.
- **SH2. Healing never makes it worse**: a file that could be opened is replaced only when another is whole beside it.
- **SH3. A disk that is well ends every sickness** within a minute, without an operator.
- **SH4. A bad disk costs the other servers nothing** but the work of the one that is missing: no copy is made for it.
- **SH5. A database does not suffer from another one's file**, the system database excepted.
- **SH6. Votes and confirmed entries are never made up.**

Tests: a library under msqld that stands for the disk becomes part of the tree (`tests/msqld/disk_shim.cpp`, with errors and a full disk for chosen files). The stores write by io_uring, which such a library does not see, so a test needs a way to have them write by calls; the trials used a build that was linked otherwise. `tests/msqld/healing_test.py`: each row of section 2, alone and in a group, with clients that write meanwhile and note what they were told. In one process: `[copied]` with devices that fail, where the number of copies is counted (SH4). Costs: instructions of a COMMIT before and after, with the aim of no difference.

## 11. Questions

- **HQ1. May msqld end the sessions of a database to open it again?** *Proposed: yes, only after the disk was asked, and with 57P01, on which clients connect again.* The other way is as today: readers go on, and writers wait for an operator.
- **HQ2. Should it do so without an option?** *Proposed: yes, always, no option.* The pauses are fixed.
- **HQ3. A leader with a damaged block gives up the lead and gets the whole database anew, for one block?** *Proposed: yes, if another server can lead.*
- **HQ4. Should a server alone start when a database can't be opened?** *Proposed: yes, with the others, and say so.* PostgreSQL does the same: an error for that database alone.
- **HQ5. No `catalog.mdb` in a directory that had one: refuse the start?** *Proposed: yes.* Today all roles and passwords are gone and nobody is told.
- **HQ6. Another server in place of one that is lost**: here or apart? *Proposed: a document of its own after SH-d.*

## 12. Steps

- **SH-a** (built). Opening again, alone and in a group (section 4); the tests' disk; `msql_health`.
- **SH-b** (built). Copies with pauses, and none while the disk is bad; files that could not be put in their places (section 5).
- **SH-c** (built). `damaged()` of the store, and a leader that gives up the lead for it (section 6).
- **SH-d** (built). Starts with damaged files (section 7).
- **SH-e.** Another server in place of one (section 8), by its own document: [group-servers-design.md](group-servers-design.md) (built).

## 13. SH-a, as it is built

`dsl-engine/msqld/healing.cpp`. msqld's tick looks once a second at `writers_refused()` of each database, in a group at `Copy::Status::sick`, and one fiber opens what is sick, one database after another.

- **The disk is asked** by a block that is written beside the database with `O_DIRECT`, flushed, and removed. A partition has nothing beside it: there the opening itself is the question.
- **Nobody holds the lock of CREATE, DROP and RENAME while sessions end**: one of them may be waiting for it. It is taken afterwards, and it is looked whether the database is still the same.
- **The pauses** are 1, 2, 4 s and so on, up to a minute. A database that is sick again within a minute after it was healed waits 1 s before the first try, the next time 2 s, and so on.
- **A database that can't be opened** stays closed and is tried again. Logins get 57P03, and CREATE, DROP and RENAME of its name get 58030. A file that is not there is not made anew.
- **The system database**: all databases are closed and opened with it, in the order of a start. While it is sick a server alone goes on reading; one of a group lets nobody in, since its roles may be old, and only its log tells of it.
- **In a group** the part says whether its disk is the cause (`Copy::Status::sick`), and the group asks nobody for a state while only sick databases are there (`Copies::Settings::heals`). The database goes on with `attach_again()` and `opened_again()`: the entries after its last point come once more. A state is asked for when the log is not to keep what it lacks, when its file is damaged or has less than it had, and after three tries in a row that did not open it or did not last; but not for want of room, since a copy would need more.
- **What one sees**: `msql_health` has the states `well`, `sick` and `stopped` (another server is to give it). A database that is closed meanwhile is `sick`. `damaged` comes with SH-c.
- A store in memory with an image (`--store memory`) is not looked at: it keeps its rows when the image can't be written, and writes it again with the next checkpoint.

`MEMORIA_SWMR_RING=0` has the stores write by calls, for the tests' disk (`tests/msqld/disk_shim.cpp`).

**Measured and tried (2027-01-01).** A server alone, and three in a group, whose disks fail for 1.5 s or more while clients write and others make and drop databases: well 2 to 3 s after the error, within the pause that was running when the disk worked again. In the group the files stay the same ones, so nobody sent a copy (SH4). Nobody lost what was told to be committed (SH1), and sessions of other databases went on (SH5). A COMMIT of one row by a server alone takes 1.28 million instructions of the program before and after; the runs differ by 1.5%. Tests: `ctest -R msqld.healing` (`alone`, `swmr`, `group`), and in one process `copies: a database whose disk failed is opened again, and no server sends it`, `copies: a database that can't be opened again is asked of the server that leads`, and a disk that fails in `copies: whatever happens to servers and messages`; the same under ThreadSanitizer.

## 14. SH-b, as it is built

`dsl-engine/sql/lib/copies/asking.hpp` has the pauses, `Copies::Impl::may_ask()` decides, and the group's replication asks it each time before it asks another server (`replication::States::may_ask()`).

- **The pauses are a database's own**: at once, then 10 s, 20 s and so on up to 10 minutes, from the end of the last copy, whether it was taken or not. After an hour without one they begin anew. A copy whose sending broke off counts for nothing. They are in memory: a server that is started again asks at once.
- **The disk is asked before another server is**: a block beside the group's files, and room for as many bytes as the files had when a copy last began to come. The first time the sizes are not known. They are in the list with which a copy begins, and if there is no room for them it ends there. The log tells once why nobody is asked, and once when it goes on.
- **A damaged file makes room**: the file of a database that was given up because it can't be read is removed if there is no room for the copy beside it. Not that of the system database: it is small, and a directory without it would begin without roles.
- **A copy that can't be taken** (a write fails, no room) ends, and its files are removed. The group goes on with its log and its vote. Before this it was closed and opened again each time.
- **A database that differs** is known by its error, which begins with "the database differs from the one it follows". It had a copy and differs again: it stays out till an hour after that copy, and the log says that somebody should look at it. If the others' logs lose entries meanwhile that this server lacks, a copy comes all the same (`may_ask(lacks)`): no database would go on without.
- **Files that are here and can't be put in their places** are tried again after 1 s, 2 s and so on up to a minute, as long as the disk is the cause. The same for the system database that came and can't be opened. Any other database gets three tries, and then another copy. The databases that got no file are served meanwhile, but what this server shows is as old as the copy: it is not in its group till the files are in place. A stop does not wait for it, and the next start goes on.
- **What one sees**: a database that waits for a copy is `stopped` in `msql_health`, with the number of copies that were tried, when the next one may be asked for, and what keeps it: the disk, the room, or files without a place. `msql_copies` said `sick` of a closed one that was given up, and says `stopped` now.

An error was found on the way: the list of a copy whose files were all in their places was removed without a look at the result. If that failed the next start would have gone back to the group's state of that copy.

**Tried (2027-01-01).** `ctest -R msqld.healing.files`: three servers; a copy that meets a full disk, the next one after 10 s whose files find no places at the first step and then at the last one, the same with the system database, and a stop in the middle. In one process: `copies: how often a database is asked for`, `copies: no copy is asked for while the disk does not take it, and later after pauses`, `copies: a database that differs again after a copy stays out for a while`, `copies: a database that waits for its copy does not keep the others from theirs`; all of these under ThreadSanitizer too.

## 15. SH-c, as it is built

**The store.** `BlockCache::get()` reads a block that fails its validation once more from the device, past the domain's cache; one that was read ahead goes the way of any other. If it is still bad the load fails as before, and the store notes it (`store/device/block_damage.hpp`): the first one, of the store and of its read contexts on other threads. `damaged()` of the store, `Database::damaged()` and `Copy::Status::damaged` have it, with the block's number.

- Bytes that are not what was written are damage at once, and stay so till the store is opened again.
- A block that can't be read is damage only after 5 s in which it could not, and no more when it can: a disk that is gone for a while is section 4's.
- Not damage: a superblock that a read context reads while it is written, and a block that was freed while it was being read. An inspection of a store shows such blocks as before.
- A read context let a block that failed its check through to its reader with a note, as an inspection does. It fails the load now, as the store's own thread always did.

**In a group** (`Copies::Impl::mind_damage()`) a database with a bad block is not stopped. This is other than section 6 had it, and better by law SH2: it goes on with all but that block till the copy is here, and the copy takes its place as a database's that stopped does.

- The server that leads hands the lead to the one that lacks least. If that one does not take it, it is tried again after 100 ticks. If none can lead this server goes on, and the log says so once.
- A server that follows asks for the copy at once, with the pauses of section 14 and under the same conditions (disk, room). The others' databases are not copied.
- While it waits for a copy a server can't be elected. If no other server has led for 30 ticks it gives up waiting and may lead again: a leader with a bad block is better than none.
- The system database is healed in the same way.

**A server alone** tells its log once which block of which database it is. Who needs that block gets XX001, and the rest is served.

**What one sees**: the state `damaged` in `msql_health`, with the block, and in a group the number of copies that were tried, when the next one may be asked for and what keeps it.

**Left.** Damage that nobody reads is not found. *In a group it is, since 2027-01-02: [copies-compared-design.md](copies-compared-design.md).* The list of blocks is not kept, only the first. A store in memory and a shard of actors have no part in this.

**Tried (2027-01-01).** `ctest -R msqld.healing.damage`: a server alone, then three servers; blocks with a table's rows are overwritten in the file while the server runs, of the one that leads and of one that follows, and another database is written meanwhile. In one process: `copies: a server with a damaged block gives up the lead and gets the database anew` (also the system database), `copies: a server with a damaged block leads on if no other one can`, `damaged() tells of the first block that is bad on the disk`, `swmr read context: a damaged block is told of by the store`, `block cache: a block that fails its validation is read once more`. The same under ThreadSanitizer, but for the cache's and the store's own, which have one thread. Five errors made on purpose were all caught. `copies: whatever happens to servers and messages` has such blocks among its troubles now, and was run with eight other seeds for 20 s each.

**Costs.** A block that is found in the cache takes the path it took. One row's COMMIT and a read by key on msqld have the instructions they had (1.91 M and 1.91 M; 0.30 M and 0.30 M, `perf`, `build/release`, the reactor's waiting included).

## 16. SH-d, as it is built

`Server::open()` and `open_cluster()` in `dsl-engine/msqld/server.cpp`, the rest in `healing.cpp`.

- **A database that can't be opened at the start of a server alone** is among the sick ones of section 13, closed from the beginning. The state in `msql_health` says which of two it is:
  - `sick`: the disk failed. It is tried again after 1 s, 2 s and so on, and a login gets 57P03.
  - `damaged`: the file is there, and is no database, or none that this msqld reads (an older format). It is not tried again, `next_try` is NULL, and a login gets 58030 with the reason in its DETAIL. That is told after the password was right.
- A database that is found damaged when it is opened again after an error of its disk is `damaged` from then on too. Until this step it was tried once a minute for ever. One whose file is gone is still waited for.
- **Its OID** is not known, as it is in the file. It is known when the database is opened, and if another one has got it meanwhile the one that comes later gets a new one, as at a start.
- **CREATE DATABASE** of its name, as a template or for a RENAME: 58030. **DROP DATABASE** removes the file and the directory of its actors, of a `damaged` one only, and for a superuser only (42501).
- **A new database's OID** is above all that the system database has an owner or settings for, whether that database is there or not.
- **DROP ROLE** is refused with 55000 while a database is closed, in a group too while one has not come.
- **A commit in both** whose database is closed is kept (`open_cluster()`, `decided`), and the log says which database that may be.
- **The system database of one of a group**: the server goes into its group without it, as with a database that it lacks, and the others give it. All databases are opened with it, so they come with it too. Not at the very first start of a server in its group, and not in a group of one.
- **The system database of a server alone**: the three messages of section 7. `--make-group` refuses the same.
- **The first start** makes `global.new/`, and `global/` has its name when the system database in it is whole and on the disk. What a start that was cut short left is made anew.

DROP DATABASE and RENAME by a role that is no superuser looked for the owner first and asked the server then. A database that came in between was dropped without a look at its owner. The server is not asked any more if there was no owner to look for.

**Left.** `pg_database` does not list a closed database, `msql_health` does. A file that somebody copied into the directory with the OID of another gets a new one before the system database is opened, and that may be the OID of a closed one, whose owner it has then. Damage inside a file that can be opened is found when it is read, section 15.

**Tried (2027-01-01).** `ctest -R msqld.healing.starts`: a first start that ends at three points; a database's file with noise in its first megabyte, an empty one and one with text, each put back afterwards; DROP of one; a disk that fails at the start and works later, with the file whole and damaged; a commit in both that the server does not survive, with the database there and with its file damaged; the system database damaged and gone, `global/` gone; all files damaged; three servers, of which one has its system database damaged, gone and empty, and then a database with it. The disk of the tests can end the process at a chosen call (`Dies`). Five errors made on purpose were all caught. The same under ThreadSanitizer.
