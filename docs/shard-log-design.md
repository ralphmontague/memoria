# A shard's log

Status: 2026-12-28, draft (RP3 of [replication-design.md](replication-design.md)). SL-a is built: a turn does the same each time. SL-b is built: the group of one server. SL-c is built: the shard with its log. SL-d is built and measured: a directory of such shards. The questions are in section 11.

A shard of actors ([actors-shard-design.md](actors-shard-design.md)) gets a log: what came in is written there first, and the shard's store makes its points rarely. This is a group of one server. RP4 adds the others, and the shard should not have to change for them.

## 1. In short

- **An entry is one turn**: what came in since the last one, and the time. It is on the disk before the turn runs.
- **A turn is a function** of the shard's state and the entry. Today it is not, and most of the work is there (section 3).
- **What a turn refused is an entry too.** A step may be refused because it took too long, and that depends on the machine.
- **Every commit of the store could be its last point.** Only few of them are.
- **A shard can still be opened without a log.** It then works as today. The tests compare the two.

## 2. A turn

| Today | With a log |
|---|---|
| what came in is given to the actors | the same, and it is noted down |
| | **the entry is written, one flush** |
| actors take their entries | the same |
| | if something was refused: a second entry, one flush |
| a commit, a point: one flush, or two ([oltp-single-flush-design.md](oltp-single-flush-design.md)) | a commit without a point, nothing is written |
| what went out is handed on | the same |

A turn with nothing new, no timer that is due and nobody who waits writes no entry.

One batch is under way at a time. What comes meanwhile waits for the next turn, as it waits for the commit today. So a leader in RP4 never runs ahead of the confirmation.

**An entry has** the version of the code of a turn, the time, the settings that a turn depends on (`turn`, `follow`, `refused_kept`, `shards`), and the calls in their order: an actor made or unmade, numbers reserved, a message, a message of another shard with its number, a type that is told, a message handed on, what was taken of what went out, a refused message of the host's, and that the shard was opened.

A call that is refused at once (no such actor, too many messages wait) is not in the entry. The leader has decided that, and the caller knows. A message of another shard whose actor can't be made is in the entry as one that was refused, with the reason.

**Another version of a turn's code** may do something else with the same entry. A program that finds entries of another version after the state's says UNSUPPORTED and leaves them. A shard that was closed has a point at its end, so there are none.

**Version 2** of an entry (RP4) also has a checksum of what the turn before it made: what went out, what was refused, the timers. A run that gives something else stops the shard, and is not stored if the next turn is in the log ([shard-copies-design.md](shard-copies-design.md), 3 and SC-d). Directories with logs are not made by default, and one that was closed has no entries to run, so nothing has to be converted.

**That the shard was opened** is a call like the others, and the first of its entry. Whoever runs it makes its memory anew from the rows, as the one that was opened did. An entry of its own for it is not needed: it waits for the next one.

**`keep()`** writes the states of all actors, which nobody sees, so it has no entry. Its commit is a point. If something was made or sent since the last turn it says CONFLICT: its commit would have what no entry has.

## 3. The same turn twice

After a crash the store is at a point, and the entries after it run again. Clients have seen what the first run did, so the second must do the same. Today a shard commits each turn, so it only has to take an actor's entries in their order (B2). The order between actors may differ after an open, and so do these:

| What differs today | What is done |
|---|---|
| Actors that wait are taken in the order in which they got their entries; after an open, by their numbers | The order is written with a commit that leaves some waiting |
| After an open the entries behind `done` are taken again in turns, among the new ones | An actor's row says how far it got (`reached`). When it is loaded it takes the entries up to there at once, outside of any turn |
| A timer is not known until those entries are taken | The row has the time to wake as of `reached` |
| The shard's time begins anew | It is in the shard's row |
| An actor that `asks()` gets its entry at an open | The open is a call in an entry. Later in RP4: a new leader is one |
| A tour that gives a new type to idle actors reads rows of the last commit | It asks the actor in memory if there is one |
| Which types are former ones is known only until the shard is closed | They are rows |
| A step that failed counts twice against the turn's number | It counts once |

Two more that the test found:

- how many refused entries are to be forgotten was known only until the shard is closed. It is in the shard's row;
- a turn that had nothing to do moved the time on, but only in memory. Now the time goes on with what is done.

**An entry that was taken once and fails when it is taken again** stops its actor until the next open. It was refused before, which would make a second run differ from the first.

**An actor that stops** takes nothing from then on, and what it would have sent is missing among what goes out. So this is a part of what the turn did (section 4), and its row says so until the shard is opened again. `look()` stops nobody: it is no part of a turn.

**What it costs** (`benchmarks/actors_bench one 1000`, `build/release`): a message in a turn of 1,000 takes 281,100 instructions, 276,500 before; in a turn of its own 344,600, 316,000 before. The rows are what is new.

**What may still differ:** which actors are in memory, when a state is written, the blocks. None of that is seen by an actor (B2).

## 4. Refusals

A step ends with an error if its message can't be read, if a rule makes too many rows, or if it took longer than its limit. The last one depends on the machine and its load. `--actor-step-limit` has 10 s, and a second run could take 9.

So **the leader decides about all errors alike**. When a turn has refused something, or an actor's state could not be read, an entry with the actors, the numbers and the reasons is written before the turn's commit: **the outcome**. Nobody has seen an effect of the turn before that.

**When an entry is run again**, the one after it is looked at first. The steps that an outcome names are passed over and not run, and the actors stop where it says. All others run with `Entry::again`, which gives them ten times the limit, as after a crash today. If one fails all the same, something else is different, and the shard does not open.

**If the log ends with the turn**, it may have stopped before its outcome was written, or it had nothing to say and others were told what it did. The log can't tell these apart. The steps run with `Entry::again`, and one that fails is refused, with an outcome. That is wrong only for a step that was done in the first run and now takes ten times its limit. So that this can't be:

- a turn that took longer than 100 ms writes an outcome in any case, also an empty one. That is one flush in 100 ms or more;
- so a last turn without an outcome took less than that, all its steps together, and has ten limits now.

**A last turn never stops an actor.** If the state of one can't be read then, the first run may have had it in memory and told others what it did. The shard does not open, and says which actor it is. In all other runs this is known. So an actor whose state is damaged for good keeps the shard closed only if the power went between its turn and the outcome. See Q4.

For RP4 this means that a server that follows runs a turn when it has the next entry, or when it becomes the leader.

## 5. Points

A commit has all that the next turn depends on: the rows of the actors that were touched, the order of those that wait, the time, and the last entry it has with its term and the members (`replication::State`). So any commit may be a point, also the one that a close makes.

**When.** After 16 MiB of the log or 10 s with changes, whichever is first (`Settings::point_bytes`, `point_time`). What an open has to run again is bounded by that. The first point of shard `i` of `n` comes `i/n` of the time earlier, so the shards of a directory do not all stop at once.

**The log's beginning.** A point with one flush can turn out not to be whole, and the store then opens at the one before. So the log keeps the entries after the last point but one. They go with the next entry that is written, in the same commit.

**What it costs.** At a point the thread waits until everything since the last one is written (section 10).

## 6. Where the log is

A directory has a second file, `shards.log`, in which each shard has its part, as in `shards.data`. The logs of all shards share their flushes, and so do the points of their stores ([shared-device-design.md](shared-device-design.md)). In one file with the stores a log's flush would also write what the stores have not flushed yet, and they are to do that rarely.

A shard in a file of its own has the log beside it, `NAME.log`.

The store says whether it has a log: its own row has the last entry, that entry's term and the members. The store is made first. If it has no entry yet and the log is not there, the maker stopped in between, and the log is made. If it has entries and the log is not there, the shard does not open.

**The log is made once.** The store has a mark that its log is made, in a commit after the log is durable. Without the mark an open makes the log anew. If the store left its last commit at the open ([oltp-single-flush-design.md](oltp-single-flush-design.md), 4), the mark may have been in it: then the log is opened as it is, and one that can't be read is an error.

**A new directory** says that it has shards when both files are whole, the logs first. A `shards.log` without that is of a making that was cut, and the next one removes it.

**A directory without logs** is opened as before, whatever the settings say, and one with logs has them. Two files with different numbers of shards, or a `shards.log` that is gone, are errors. See Q2.

## 7. When something fails

- **The entry can't be written**: whether it is on the disk is not known. The callers get an error, as they do now. The shard has to be opened again and says so (`Shard::broken()`); `Shards` does it by itself.
- **The turn fails after its entry was written**: it will be run, so the callers may not hear that it was not. The shard is opened again and runs it. The callers are told when it has.
- **In both cases** `Shards` asks the shard that it has opened whether it has the entry (`Shard::tried()`, `Shard::has()`), and tells the callers that. While the shard can't be opened it is tried every 50 ms. Calls that a client can repeat are refused then with CONFLICT, "the shard N is not open". What other shards and the database count on waits: messages under way, what was taken, a new type. A shard opened again is told once more what was taken of what it sent.
- **The log lost entries** (`Log::loss()`): a server alone has nobody to ask. It goes on with what is there, and says so in its statistics (`Shards::Stats::loss`). msqld does not write that to its log yet. After a write that failed in the living process the log looks the same as after a loss. The shard knows the last entry that its log had confirmed (`Shard::last()`), and if that is there, nothing is said to be lost.
- **A shard without a log** is not opened again. After an error in the middle of its file the store may take no writers until the program is started anew. That is as it was.
- **The log can't be read at all** (CORRUPT_DATA): the shard does not open. The state is that of its last point; whoever wants to go on with it says so.

## 8. The code

`replication::Group` is the driver: a core and its log, and what it says to other servers ([shard-copies-design.md](shard-copies-design.md)). For a shard alone it is:

- `open(device, fresh, State)`: the log is read, the server elects itself;
- `next()`: the entries after the state, one after another, until there are no more; `peek()`: the one that comes then;
- `propose(kind, bytes)`: an entry; without others it is confirmed when it returns, and `has()` says that the state has it. `add()` is both. It is refused while the state lacks entries. After an error the group is opened again with the state's last point, and the entry may be there or not;
- `state()`: what the store writes into its commit; `point(State)`: a point has it, and what is before the last point but one goes in the same commit as the next entry.

After each commit the driver compares where the log begins with what the core says, and terminates if they differ.

`tests/replication/group_test.cpp` cuts the power at random operations, loses the store's last point now and then, and wants each confirmed entry once and in order. Of 12 rules changed one at a time the tests find each.

`actors::Shard` notes the calls down, and has one function that does what an entry says. A turn that is new and one that is run again go through the same function.

## 9. Laws

- **SL1.** A shard with a log and one without give the same contents for the same calls (RL10).
- **SL2.** With a crash at any operation, a shard has after its open all turns that returned, and what they sent and refused is the same as before the crash, in the same order.
- **SL3.** Two shards that run the same entries have the same contents after each, whatever their memory, their points and the crashes of either.
- **SL4.** A step that was refused is refused in each run, and one that was not is not. An actor that stopped stops at the same entry.
- SL2 holds in a directory too, for errors of writes and for a process that is killed.
- B1 to B5 of [actors-shard-design.md](actors-shard-design.md) hold.

"The same contents" are the rows but `done` and `reached`, the entries that wait, the two queues, and the states of the actors after what they took.

SL3 is the one that RP4 stands on. `tests/actors/shard_test.cpp`, "a turn does the same in each shard": two shards are given the same, one of them has little memory and is opened again all the time, and each entry that is taken tells the outside. What goes out, what is refused, the timers and the types are compared after each turn. 12,800 histories went through on 2026-12-28.

SL1, SL2 and SL4 are checked by `tests/actors/shard_log_test.cpp`:

- "a shard with a log does what one without does": two disks, the store's and the log's, lose their power together at any operation, also while the shard is opened. A shard without a log is given the same calls. All that goes out, all that is refused, the timers and the types are compared after each turn. Steps are refused by chance, as those that take too long.
- "what a shard with a log has told stays": states of actors can't be read now and then. What others have seen is compared with each later run, and with copies of the disks that are opened with another memory.

3,000 histories went through on 2026-12-28. The tests find each of 42 rules changed one at a time: what is in the entry, what is in the rows, which settings another run has, what is said of a turn. They found two mistakes in this design (the last turn, the actors that stop) and one in the code (what is to be forgotten depended on the settings at the open).

One more mistake was found by reading, in RP4: a turn that had no entry, and whose thread was held up for more than 100 ms, wrote an outcome all the same. The shard did not open again after that. No test does this, since it takes a thread that stands still at one place.

`tests/actors/shards_test.cpp` has the directory's part, and runs its older tests with logs and without:

- "a shard whose turn fails says what became of it": states can't be written now and then, the disk is full, or a write in the middle of either file fails. Six clients send again what they were told is not there. Each message comes once and in order.
- "a directory whose process is killed": 40 times with SIGKILL, also while it is opened.
- "a shard that cannot be opened for a while", "a log that goes back while its shard is open", "the logs of a directory".

They find each of 20 rules changed one at a time. They found a mistake: a shard that was opened again did not hear what was taken of what it had sent, and whoever took it was told too early that this is durable.

## 10. What it costs

**Instructions** (`benchmarks/actors_bench one 1000`, `build/release`): a message in a turn of 1,000 takes 292,200 without a log and 292,100 with one; in a turn of its own 345,100 and 367,000. The build before SL-a takes 286,800 and 315,800 on the same day.

**Answers a second** (`many 10000 8 SHARDS CLIENTS DIR 3`, with ACTORS_BENCH_LOG for a log), the same disk as below, the middle one of three runs, the modes in turn; each run has a point. The disk was slower that day than in the table below, so only the numbers of one row can be compared. p99 and p99.9 in ms:

| Shards | Clients | Two flushes | p99 | One flush | p99 | A log | p99 | p99.9: one flush | a log |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 64 | 4,380 | 30.5 | 4,830 | 30.8 | 6,580 | 21.2 | 35.8 | 25.6 |
| 1 | 512 | 15,630 | 50.2 | 15,680 | 55.7 | 18,190 | 51.3 | 64.3 | 87.7 |
| 24 | 64 | 3,840 | 38.7 | 6,080 | 24.2 | 5,330 | 31.9 | 31.3 | 47.4 |
| 24 | 512 | 24,230 | 43.2 | 32,070 | 32.1 | 27,240 | 35.7 | 38.6 | 56.3 |

With 24 shards the log is slower than one flush here, because it still writes blocks that its file never had written, and on ext4 a flush after such a write is dearer. After 32 s its blocks are used again. Two runs each of 10 s then:

| Shards | Clients | One flush | p99 | p99.9 | A log | p99 | p99.9 |
|---|---|---|---|---|---|---|---|
| 24 | 64 | 6,330 and 6,530 | 23, 22 | 30, 27 | 7,420 and 7,000 | 25, 24 | 35, 56 |
| 24 | 512 | 33,000 and 34,800 | 32, 30 | 37, 33 | 42,000 and 40,500 | 33, 33 | 79, 111 |

**A point** holds up its shard. In these runs all shards of a directory made theirs at about the same time. That is seen in p99.9 and in the longest answers: 130 to 157 ms with 512 clients, 42 to 44 ms without a log.

With the points at different times (section 5), again after 32 s, two runs each, later that day, when the disk was faster:

| Shards | Clients | One flush | p99 | p99.9 | longest | A log | p99 | p99.9 | longest |
|---|---|---|---|---|---|---|---|---|---|
| 24 | 64 | 11,900 and 11,860 | 13, 12 | 17, 16 | 30, 22 | 13,410 and 14,950 | 15, 12 | 20, 17 | 52, 34 |
| 24 | 512 | 53,280 and 53,970 | 20, 19 | 26, 23 | 33, 32 | 65,300 and 68,230 | 19, 18 | 28, 29 | 63, 49 |

One client that waits for each answer gets 660 a second with a log, 620 with one flush, 350 with two (4 s, one run).

### Before the log

`benchmarks/actors_bench many 10000`, ext4 on a Samsung 990 PRO, 3 s after 2 s of warming up, one run each. p50 and p99 in ms:

| Shards | Clients | Two flushes: answers a second | p50 | p99 | One flush: answers a second | p50 | p99 |
|---|---|---|---|---|---|---|---|
| 1 | 1 | 358 | 2.9 | 6.7 | 691 | 1.2 | 5.4 |
| 1 | 64 | 7,890 | 8.0 | 16.8 | 8,270 | 7.4 | 13.4 |
| 1 | 512 | 18,500 | 27.6 | 33.7 | 18,500 | 27.2 | 37.8 |
| 24 | 1 | 299 | 3.1 | 8.0 | 475 | 1.5 | 6.4 |
| 24 | 64 | 7,710 | 7.3 | 18.6 | 10,970 | 5.5 | 13.1 |
| 24 | 512 | 42,800 | 9.7 | 25.5 | 49,700 | 8.6 | 21.1 |

With one shard and 64 clients or more, one flush changes nothing: there are still nearly two flushes a commit. A turn of so many messages makes more new blocks than a header can list (88), as it seems, and then the point takes two. A log's entry has no such limit.

## 11. Questions

- **Q1. Is the log the default?** No, it stays off for now (user, 2026-12-28); to be asked again with RP4. In the long run it gives 13 to 36 % more answers than one flush, and the longest wait is up to twice as long. One flush, the default since F3 of [oltp-single-flush-design.md](oltp-single-flush-design.md), gives most of the gain over today with 24 shards, and needs no second file.
- **Q2. What about directories that are there?** *Recommended: they stay without logs*, until somebody needs to move one. `SharedDevice` can't add parts today.
- **Q3. May a point hold up the shard's thread?** *Recommended: at first, yes.* The shards of a directory make their points at different times, and then p99.9 is 8 to 25 % above that of one flush (section 10). If that is not enough, the store writes the blocks of old commits between the turns, so that little is left for the point.
- **Q4. Who opens a shard whose last turn had an actor that can't be read any more?** Section 4 keeps it closed. *Recommended: an administrator's option that lets the actor stop*, with the warning that others may have been told something else. Not built.

## 12. Steps

1. **SL-a**, built. The turn as a function: section 3, without a log. SL3.
2. **SL-b**, built. `replication::Group` for one server, over `Core` and `Log`.
3. **SL-c**, built. The shard with its log: entries, refusals, points, opening. SL1, SL2, SL4.
4. **SL-d.** `Shards`: the logs' file, opening again after a failure, `benchmarks/actors_bench` against one and two flushes: built.
