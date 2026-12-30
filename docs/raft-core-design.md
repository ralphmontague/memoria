# The core of a group

Status: 2026-12-28, built (RP2 of [replication-design.md](replication-design.md)).

`replication::Core` is one server's part in a Raft group: elections, confirming, members. It is a function of what it is told. It has no clock, no threads, no network, no disk and no entries' data. `replication::Log` does what the core asks of the disk (section 7). Both are in `dsl-engine/replication`.

## 1. In and out

The one who runs the core is its **driver**. It owns the log ([log-list-design.md](log-list-design.md)), the connections and the timer.

| In | |
|---|---|
| `tick()` | time passed. All timeouts are counted in ticks |
| `step(message)` | a message came |
| `written(n)` | the writes up to number `n` are on the disk |
| `propose(count, data)` | new entries, on the leader |
| `change(kind, server)` | a change of the members, on the leader |
| `read()` | someone wants to read what is confirmed, on the leader |
| `state_sent(to, ok)` | a server has got a copy of the state, or could not |
| `dropped(begin)` | the log now begins there |

| Out, by `take()` | |
|---|---|
| `writes` | numbered: what to cut, what to add, what to remember |
| `messages` | to be sent now |
| `states` | servers that need a copy of the state |
| `apply` | entries up to here are confirmed and on this disk |
| `reads` | reads that may be answered, each with the index that must be applied first |

**Data are handles.** The core knows an entry by its index and term. A message that came has its entries' data behind a pointer that the core passes on in the write. In a message that goes out the core says which entries, and the driver puts them in. So a piece of 200 MB costs the core as much as an empty one.

**How much goes into one message** the driver knows, since it knows the sizes. It gives the core a function `fit(from, to)`.

## 2. What is remembered

`Kept` is written with the log, in the same commit, when it changes:

- the term, and whom this server voted for in it;
- the first index of each term that has entries in the log. The core answers "which term has entry `i`" from it, without reading the log;
- the members, with the index of the entry that made them so. A change counts from its entry on, not from its confirmation. When the end of the log is cut, the members go back;
- whether this server is whole, or may have lost entries (section 5).

What is confirmed is not kept. A server learns it from the leader, and a leader from its first own entry.

## 3. Promises

**A message waits for the writes that were asked for before it.** The core holds it until `written()`. So a vote, a term and "I have it" are on the disk when they are said (RL4), and no message needs a rule of its own.

Two kinds don't wait: the leader's entries, which it sends while it writes them, and its heartbeats. The leader counts itself for an entry only when its own disk has it.

An answer that waited may be sent after the server has moved on to a later term. It is still true. Say a server had entry `e` of term 5, and then voted in term 6. Its vote went to a server whose log is as good as its own, so with `e`.

## 4. The rules

**Elections.** A server that hears no leader for a random time of one to two timeouts asks whether it could win (pre-vote). It is refused by those who hear a leader, and by those whose logs go further. With a majority of yes it raises the term, votes for itself and asks for votes. A group of one elects itself when it is opened.

**A leader's first entry** is an empty one of its term. Until it is confirmed the leader confirms nothing, changes no members and answers no reads.

**A leader without a majority** gives up. It counts the servers that answered in the last timeout.

**Confirmed** is an entry of the leader's own term that a majority of the voters has on disk, and all before it. While the leader's disk does not have a change of the members yet, a majority of the voters before the change is needed, too: after a crash the leader would go on with those.

**Sending.** The leader knows for each server the last entry it surely has (`match`) and the next to send. It does not wait for answers, up to a number of messages under way. A heartbeat names the entry before the next one. If the server does not have it, a message was lost, and its answer says where its log agrees at the latest. The leader finds the place by terms, not by entries one after another.

**Members.** A new server comes as a learner: it gets the entries and has no vote. When it has caught up it can be made a voter. A server is removed in one step. One change at a time, the next after the one before is confirmed. A leader that is removed stays until this is confirmed and then gives up. Until then it may also be elected again: its log can be the only one good enough to win.

**Reads.** `read()` begins a round. Each message of the leader has the round's number and each answer returns it. When a majority has answered the round, the leader was the leader after the read was asked for, and what was confirmed then is new enough.

**A state** is needed by a server when the log no longer has what it lacks. The copy's message has the index, the term and the members of its last entry. The receiver restarts its log after it.

## 5. A server that lost entries

After damage a log is shorter than it was, and the server may have said "I have it" of what is gone. If its vote counted as any other, a leader could be elected without a confirmed entry. So its driver opens it as **not whole**:

- Its votes say so. A leader is elected by a majority of whole servers, or by **all** voters. If a change of the members is not surely confirmed, these are the voters before it and after it. The answers to a vote say what is confirmed, so a server that has left tells that it need not be asked.
- It takes entries from a leader and confirms what it has on disk now. This is safe: the danger is in votes only.
- It is whole again when its log has everything that the leader's log had at some moment after the opening. To know that the message is not an old one, each opening has a number, which the server puts into its answers and the leader returns.

**All voters** are needed after a power failure of the whole group. With one flush a point, each server's last batch may be torn, and no server can tell whether it had been confirmed. If only whole servers could elect, such a group would never have a leader again. With all voters asked, the best log that is left wins. It lacks a confirmed entry only if the entry was really damaged on a majority.

Why "whole again" is right: all it ever confirmed was in the log of the leader it confirmed it to. If that leader still leads, its log has it. If there is a later leader, it was elected as above and has all that is confirmed.

"Not whole" is in `Kept`, in the first write after the opening, so another crash does not make it forgotten. If that write does not get to the disk, the next opening has to find the loss again: the driver writes nothing before it. A group whose only voter is this server goes on with what it has: all voters agree.

**The term, the vote and the members must not be lost with the last batch.** A log whose last batch did not get to the disk opens at the batch before (`dropped_point()`). If a vote was in it the server could vote twice, and being "not whole" would not help: it ends one day. If a change of the members was in it, a server that was the only voter once could take itself for the only one again. So the driver makes a second point after such a write (`Write::promise`), and calls `written()` after that. This happens in elections and changes only. For the same reason a server that is not whole keeps the members of the entries it lost, until a leader's log is seen to be without them.

*Not taken: asking the others what was promised to them*, as Viewstamped Replication does without disks. A server that was asked may itself have forgotten.

**What does not work.** If most voters are not whole and one of the voters does not come back, nobody can be elected. Someone has to decide that the logs that are there are good enough: their servers are opened as whole. See Q1.

## 6. Laws

- **RC1.** One leader in a term, at most.
- **RC2.** What one server gave out to be applied as entry `i`, every server gives out as entry `i`.
- **RC3.** A new leader has all entries that were confirmed before.
- **RC4.** A vote, a term and "I have it" are on the disk when they are said.
- **RC5.** A read is given an index not less than any that was confirmed when it was asked for.
- **RC6.** Once a majority of whole servers is connected and time passes, there is a leader, and what is proposed is confirmed.
- **RC7.** A server that was cut off does not depose the leader when it comes back.
- **RC8.** The same calls give the same outputs.

RC1 to RC5 are checked after each step of random schedules: a network that loses, doubles and reorders messages and falls apart; servers that crash with a part of their writes; damage that takes confirmed entries from one server at a time; changes of members; logs that lose their beginning. RC6 at the end of each schedule, with everything healed. What chance finds too rarely has tests of single steps: Figure 8 of the Raft paper, the changes of members by two leaders, a message from before a loss.

`tests/replication/core_test.cpp`, `ctest -L replication`; `MEMORIA_TEST_SEEDS="FROM TIMES"` runs others, `MEMORIA_TEST_SEED=N REPLICATION_TRACE=1` shows one. On 2026-12-28 455,000 schedules went through. 35 rules of the core were left out one at a time, and the tests found each.

What the schedules found in the first version, all of it corrected and in the text above:

- a removed server whose log was the only one good enough did not stand for election;
- entries were confirmed by the members after a change while the leader's disk did not have the change;
- "all voters" left out those before a change that was not confirmed;
- a server that had left was asked for a vote for ever;
- a server that was not whole kept members that had never been confirmed.

Later (2026-12-29, [replication-review.md](replication-review.md)):

- a server that was not whole and got a state forgot all members when a message from before that state came late;
- the answer of a server that had left was not heard if its term was an older one, so others asked for its vote for ever.

## 7. The log on the disk

`replication::Log` (`memoria/replication/log.hpp`) is an OLTP store with two containers of the kind `EntryLog` ([log-list-design.md](log-list-design.md)): the entries, and `Kept` as a log of one entry. `perform()` puts all writes of one `take()` into one commit, which is a point. After it the driver calls `written()`. A write with `promise` gets a second point. After an error the log writes nothing more, CONFLICT, until it is opened again: the store may be well, as when the disk is full, but the core counts on writes that are not there.

**The state says what it is.** With each point of its own the shard's store keeps a `State`: the last entry it has, that entry's term, and the members after it. `Core::state_at()` gives it. The log is opened with it.

| Found at an open | Done |
|---|---|
| the store left its last point, or can't read a slot of its header | the server is not whole |
| an entry after the state's can't be read | the log is cut before it, the server is not whole |
| no way to the blocks from the newest one | another log is begun after the state, the server is not whole. The old blocks stay where they are, nothing knows them any more |
| the log ends before the state's entry | the log begins after the state, the server is not whole |
| the log has an entry of another term at the state's place | the log begins after the state. Nothing is lost |
| `Kept` can't be read | CORRUPT_DATA. What the server promised is not known, so it can't be in the group. It is added as another server |

What was found goes to the disk in one commit, before `open()` returns. If the power fails before that commit is whole, the next open finds the loss again: the store keeps its bad slot until a commit takes it ([oltp-single-flush-design.md](oltp-single-flush-design.md), section 4).

**The fifth row** is a state from the leader whose copy was complete when the power failed, with the log not begun anew yet. The entries of the old log at that place were never confirmed, since others were. Its members would be old too, so the state brings its own.

**The fourth row** may be the same, with a shorter log. It counts as a loss all the same, since a disk that lied about a flush looks like this.

**Entries before the state's are not read at an open.** If another server wants one that is damaged, `read()` says CORRUPT_DATA, and the driver sends the state.

**A leader's entries go out before they are written.** `read(from, to, asked)` takes them from the writes that are still to be performed.

**What is left to the driver:** a state may be sent only if no transaction in pieces is open in it. Otherwise the pieces that come after it have no beginning in the new log.

Laws, for a power cut at any operation, with one flush and with two:

- **RD1.** The log is as after the last `perform()` that returned, or as after the one under way.
- **RD2.** If what a `perform()` had written may be gone, the server is not whole, and stays so over further crashes.
- **RD3.** The term, the vote and the members of a `promise` that was performed are never older than that, also when one block is damaged.
- **RD4.** One damaged block leaves the entries before it, or none after the state. Or `open()` fails.

`tests/replication/log_test.cpp` checks them, and runs three servers, each a core over a log of its own, with power cuts at random operations. 8,000 schedules went through on 2026-12-28. Of the log 18 rules were left out or changed one at a time, and the tests find each. Three of them went unseen at first. The test of the cuts had no state from a leader in it, so nobody saw a log begun anew without its term; an open would have thrown away the entries after it. An old `Kept` that stays before the new one is now an error at an open.

What these tests found:

- the store made its bad slot invalid at the open and forgot why, so a crash before the first commit made a loss forgotten. Corrected in the store;
- the state from the leader and the old log could stay together, as above;
- `EntryLog::read_pieces()` gave an entry twice when a block had room for its head only. Corrected, with a check in the list's own tests.

## 8. Questions

- **Q1. Is a torn last batch a loss?** After a power failure nobody can tell a batch that was never confirmed from one that was, and got damaged since. *Built: the driver may say either (`Opening::lost`).* Said to be a loss, nothing confirmed is ever forgotten, but a group of three that lost its power needs all three back. Said to be the log's end, as etcd does, two are enough, and a confirmed entry is lost if the disk did not keep what it had flushed. *Recommended: a loss, and a command for the administrator to go on without the third server.*

## 9. Not in it

- Reading from followers. Leases came with RP7: [replica-reads-design.md](replica-reads-design.md).
- Handing the lead over to a named server. A leader that stops is replaced after a timeout.
- Changing several members at once.
- One message of heartbeats for many groups. That is the driver's work.
