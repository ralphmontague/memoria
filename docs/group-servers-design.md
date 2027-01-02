# Servers that come to a group of msqld and go

Status: 2027-01-01, approved by the user, with the proposals of section 12. All of it is built: SE-a to SE-d, sections 14 to 17. It is step SH-e of [self-healing-design.md](self-healing-design.md) (section 8 there).

A machine of a group is lost, or what its server promised to the others is. Another one has to take its place while the group works. This says who asks for it, where the list of servers is kept, and what the command line means after that.

## 1. In short

- **Another server takes the place, with a new number and an empty directory.** It gets the databases over the network. The old number is never used again.
- **The group itself keeps the list of its servers**, with their addresses, as an entry of its log. All servers take it at once, and nobody is restarted.
- **An administrator says it once, in SQL, on the server that leads**: `SELECT msql_group_replace(3, 'db4.lab@10.0.0.8:6000')`. The group does the rest, also if its leader changes meanwhile.
- **The command line counts for the first start only.** After that a server knows its group from its directory.
- The same makes a group larger or smaller, and a server alone to a group.

## 2. What happens today

*Tried on 2027-01-01 with three servers, and read in the code.*

| | |
|---|---|
| server 3 comes back with an empty directory | it does not start: "is no group's" |
| it comes back with a copy of the directory that `--make-group` made, and its old number | **it starts, gets all rows, and nobody says a word.** See below |
| it comes back with a copy of another server's directory | it does not start: the directory says whose it is |
| a server 4 is to take its place | all three lists of `--copies` would have to be changed and the servers restarted. By the code that is not enough: the voters are in the group's state, from the first start on, and nothing in msqld changes them |
| two of three are lost | `--make-group` in the directory of the one that is left begins a new group with what it has. 20,000 of 20,000 rows were there |

**The second row can lose commits** (by the code; the loss itself was not tried). A commit is confirmed by servers 1 and 3, while 2 is slow. Server 3 loses its directory and begins again with the old copy. It believes that it has never confirmed or voted for anything. Now 1 fails. Servers 2 and 3 are a majority, 2 leads, and the commit is gone. This is what section 8 of [self-healing-design.md](self-healing-design.md) is against, and today only the administrator's care prevents it.

**What is there already:**

- The group's core changes its members one at a time and takes learners, which get the entries and have no vote ([raft-core-design.md](raft-core-design.md), 4).
- Shards of actors have the whole way from a list to a changed group ([shard-copies-design.md](shard-copies-design.md), SC-e2), and a server that begins without members (`Group::Settings::joins`).
- `HrpcLinks::set_servers()` changes the addresses while it runs.
- A server of msqld that lacks databases gets them from the leader, the system database too (MC-d, and SH-d).

So what is missing is msqld's part: the list, the command, and the start of a server that has nothing.

## 3. The list

**An entry of a kind of its own**, `KIND_SERVERS`, beside that of the statements on databases. It has all of the list:

- each server's number, address and certificate's name;
- of each whether it stays or goes;
- the highest number that the group ever gave.

It counts on a server when it is confirmed. It is in `group.state`, and in the state that a server gets from another one, with the number of its entry. That may be a later entry than the last one of the state, since a list takes the place of the one before as a whole; older ones that come again are passed over.

**Whoever has a number up to the highest one and is not in the list was removed.** So no list of the dead is needed.

**The links follow the list.** When it changes, each server gives `HrpcLinks::set_servers()` all servers of it, those that go too: they are in it as long as they are members. Left out is one that goes and whose address or certificate's name a new one has (`GroupServers::connected()`): the links can't tell the two apart, and the old one is dead. A server that has not heard of the new one yet refuses it, and the new one tries again within 2 s, as today.

**The list is the goal, and the group's members are what is.** Whoever leads compares the two and makes the next change. So nobody has to ask again when a leader is lost, and no second place says how far it is. When a server that goes is no member any more, the leader gives the group the list without it.

*Not taken: the list of `--copies`, changed on all servers, which are restarted one after another.* While that lasts the servers have different lists, and it is not said which one counts. Each replaced machine costs two restarts of servers that are well.

*Not taken: that the administrator calls each server.* Who forgets one has a group whose servers disagree about who is in it.

## 4. The command

Three functions, for superusers, on the server that leads (25006 elsewhere, with the leader's name as for any write):

| | |
|---|---|
| `msql_group_add(address)` | a new server comes |
| `msql_group_remove(number)` | a server goes |
| `msql_group_replace(number, address)` | both, in one list |

`address` is as in `--copies`, without the number: `HOST:PORT` or `NAME@HOST:PORT`.

- **They return when the list is confirmed**, not when everything is done: that may take an hour. `msql_group` shows how far it is (section 8).
- **The group gives the number**, one above the highest. An administrator can't use an old one by mistake.
- **The two that bring a server return what it is to be started with**: `--join 3f2a...-... --copy 4 --copies "1=...,2=...,4=..."`. `--join` has the group's UUID, so it can't come into another group.
- **One list at a time.** While servers come or go another call is refused (55000), but `msql_group_remove()` of a server that is coming is taken: that is how one takes it back. A server that was to go for it stays then, if it still has its vote: what is taken back is the whole call.
- **Refused at once** are: an address or a name that a server that stays has; the last server; a removal after which no majority of the servers that answer would be left (section 6).
- A group of one server needs the ways of a group too, `--copies-cert` and the others or `--copies-plain`. Without them `msql_group_add()` says so.

*Not taken: `ALTER SYSTEM` or statements of our own.* PostgreSQL has none for this, and a function needs no grammar.

## 5. A server that comes

`msqld --data NEW --join GROUP --copy 4 --copies LIST` and the three files of the certificates.

1. The directory is new or empty. It gets `global/group.id` with the group, the number and the word `joins`, before anything else. A directory with databases is refused.
2. Its part of the group opens with `joins`: no members, so it never asks for votes. The links use the addresses of the command line until it has the group's list.
3. The leader makes it a learner. It asks for a state, since it has nothing, and gets the list, all databases and the system database, by the way of MC-d. They are put in their places and opened as in SH-d, where the system database comes later than the server starts.
4. It gets the entries after the state. When it lacks no more than 1024 of them and could lead, the leader makes it a voter. The word `joins` goes from `group.id` when its state's file is there.
5. Until the databases are there nobody logs in: 57P03, "this server gets its databases from another one of the group", as today.

**A crash on the way** is no matter: it starts with the same command, or without `--join`, and goes on.

**It begins with nothing only while it has no vote.** If a directory is lost before that, the same command in an empty one is right: a learner's word was never counted. After that it takes no part (section 15), and its log says: "server 4 has had a vote, so an empty directory can't take its place: `SELECT msql_group_replace(4, ...)`".

**The room**: the leader makes a copy of each database before it sends it, as for any state. So it needs the room for the largest ones for that time.

## 6. A server that goes

**In which order.** The leader looks who answers.

- **One that does not answer goes first**, before the new one comes. It is of no use to a majority, and without it the majority is not larger than before. So the group stands no failure less than it did: of 1, 2 and a lost 3 both must be there before and after.
- **One that answers goes last**, when the new one has a vote. Until then it counts.
- If one that answers has the address or the certificate's name of the new one, the call is refused: it is to be stopped first. One machine that lost its disk has its old address and its old certificate, and only the number is new.
- **The leader itself** hands the lead over first, as at a stop, and the next one removes it.

**What keeps a majority**: `Group::change()` makes a change of votes only if a majority of those who vote after it answers now. The leader waits otherwise, and `msql_group` says for whom.

**The one that was removed** must not go on as if nothing had happened: its sessions would read old data for ever.

- It does not get the entry with the list without it: it is no member any more by then. So it hears of it from the others' links. When they take that list they end its connections, it comes again, and they refuse it: "server 3 was removed from the group". The same happens to one that was away and comes back.
- It takes the word of a server that has a certificate of the group. It ends its sessions (57P01), lets nobody in (57P03, "this server was removed from its group"), and writes `removed` into `group.state`. It does not start from that directory again. The files stay: they are the administrator's. With `--copies-plain` whoever reaches the port is believed, as in everything else.
- If it reaches nobody, it is as any server that is cut off: no lead, no writes, reads of what it has. `SET follower_reads = fresh` is there for who can't bear that.

## 7. The command line

| Start | `--copies`, `--copy`, `--join` |
|---|---|
| the first one in a directory of `--make-group` | `--copies "1=ADDRESS" --copy 1`: the group's first list |
| the first one of a server that joins | as the function said |
| any later one | not needed. If they are given, the group's list counts, and the log has a line for each address that differs. Another number or another group is refused. Before the group has confirmed a list, what `--copies` says counts (section 16) |

So what a service file says goes on working after servers were replaced, without a change. The files of the certificates and `--copies-listen` are of the machine and not of the group: they are given at each start.

**A group of older servers** has no list in `group.state`. It takes that of `--copies` at the next start, as until now.

**An address that changes** while its server stays. With names of hosts nothing has to be done (GL-c). Else `msql_group_move(number, address)` on the leader gives the group the new list, and the server is stopped and started at its new place.

**All addresses change at once**, or a majority of them, so that nobody can lead: `msqld --data DIR --move "1=...,2=..."` in each directory, while the servers are stopped. It changes the addresses only, no number, and ends.

**A group begins with one server.** Today its directory is copied to the others before the first start, and that is the hole of section 2. *Proposed: no copies any more.* `--make-group`, the first server starts, and the others come by `msql_group_add()`. Then there is one way to become a server of a group, and none to become one twice. It costs the first copy over the network, 1.2 GB/s at most ([group-links-design.md](group-links-design.md)). A group that was made before goes on.

## 8. What one sees

`msql_group` gets two columns:

- `role`: `votes`, `comes`, `goes`;
- `waits`: what the next step waits for, on the server that leads. "server 4 (10.0.0.8) does not answer: it may not have been started yet", "server 4 (10.0.0.8) gets the databases", "server 4 has the entries up to 120, confirmed are 9000", "of the 2 servers that would vote then, 1 answer".

Servers that were removed are not in it. The log of each server has a line for each change of the list, and the leader's one for each change of the votes.

## 9. Two of three are lost

The group has no majority, so nobody can confirm a new list. The way out stays what it is: `--make-group` in the directory of the server that is left, then new servers come to it.

**What its log has comes first.** A commit is durable in the group's log, and in a database's file within a second. Found on 2027-01-01, with three servers that were killed while a client wrote: `--make-group` on the one that had led dropped the log, and with it 964 to 1613 of about 5000 commits that the client had been told of. Section 17 says what it does now.

What it has may lack the last commits, and may have some that nobody was told of. That is a decision of an administrator and not of msqld, and so it remains a command on a stopped server. The message of `--make-group` in a directory that is of a group should say this: up to which entry this one knew everything to be confirmed.

## 10. Laws and tests

- **SE1. No confirmed commit is lost by a change of servers**, whoever fails meanwhile, if a majority of the members is there.
- **SE2. Nobody has two memories.** A number that had a vote never begins with an empty directory.
- **SE3. All servers go by one list**, that of the last confirmed entry, and never by a command line once there is one.
- **SE4. A list that was confirmed is carried out**, whoever leads, without being said again, as soon as the servers that it needs are there.
- **SE5. A server that was removed serves nobody** from the moment on that it can know it.
- **SE6. While servers come and go clients write**, without an error that they would not see at any change of the lead.

Tests:

- **In one process** the random test `copies: whatever happens to servers and messages` gets lists among its troubles: servers that come, go and are replaced, leaders lost at each step, directories lost before and after the vote. It counts SE1 to SE4.
- **With three servers and a fourth** `tests/msqld/copies_test.py servers`: a machine that is lost and replaced at a new address and at the old one, while clients write; the leader itself replaced; a new server killed while it gets its files; a removed one that comes back; a group from one server to five and back to one; each refusal.
- **The hole of section 2** as a test that fails today.

**Costs.** A COMMIT does nothing new. Instructions before and after, by `perf` as in the steps before, are to show it.

## 11. Steps

- **SE-a.** The list: the entry, `group.state`, the state for others, the links that follow, "was removed" in the answer to a hello. In one process.
- **SE-b.** The leader's part: who comes and goes, in which order, and the server that begins with nothing. The random test.
- **SE-c.** msqld: the functions, `--join`, `group.id`, `msql_group`, a server that was removed. The test with servers.
- **SE-d.** One beginning: no copied directories, `msql_group_move()` and `--move`, what `--make-group` says of a group that is given up.

## 12. Questions

*All proposals were accepted by the user on 2027-01-01.*

- **EQ1. Who says it: functions in SQL on the leader?** *Proposed: yes, `msql_group_add`, `_remove`, `_replace`, `_move`, for superusers.*
- **EQ2. Does the group give the numbers?** *Proposed: yes, each one once.* The number is then no name of a machine; the address is.
- **EQ3. Does the group's list count, and not `--copies`, after the first start?** *Proposed: yes, with a line in the log if they differ.* The other way, that the command line wins, would bring back an old address with each old service file.
- **EQ4. Should a group begin with one server only, and copied directories go?** *Proposed: yes.* It closes the hole of section 2. Who has a very large database waits for the network once.
- **EQ5. Should msqld replace a lost server by itself**, from a list of spare ones? *Proposed: no.* It can't know whether a machine is lost or only cut off, and a whole copy is dear. An administrator says it with one call.

## 13. Not in it

- A group whose servers are of different versions of msqld.
- Servers that only read and never vote. A learner that stays one would be that, and the list has room for it.
- Databases with actors in a group.
- Who tells the clients of a new server: their lists of hosts are their own.

## 14. SE-a in detail

**The list** is `sql::GroupServers` (`memoria/sql/copies.hpp`): numbers with their addresses, certificates' names and whether they go, and the highest number. `Copies::servers()` gives it, for any thread. An entry of `KIND_SERVERS` has the term and all of it. `group.state` has a line `servers ENTRY HIGHEST` and a line `at NUMBER stays|goes PORT HOST [NAME]` for each.

**`Copies::change_servers({comes, goes})`** on the server that leads makes the next list of the last one, and returns when it is confirmed there. Two that are asked for at once come one after the other: a list is made only when all that is confirmed was looked at and no other list of this leader is under way. What it refuses is in section 4. Whoever goes and was never a member is out of the list at once.

**Who follows the list says so**: `Copies::Settings::follows` gets it at the start and after each change, on the group's thread. Without it the list is that of `servers` at each start, as until now, and can't be changed. msqld gives none before SE-c, so nothing is different there yet.

**A server that was removed**: `HrpcLinks::Settings::removed` and `highest`, `Copies::was_removed()`. The links' answer to such a server is HRPC's `DENIED`, and `REFUSED` to any other one that they do not know. Its databases stop (`Copy::Status::stopped`), its group is not opened again, and `Copies::open()` refuses the directory.

`HrpcLinks::set_servers()` ends the connections from a server that is not in the list any more, too, and not only those to it: else one that has nothing to say would not hear that it was removed.

**Found on the way**: a server that leads could give another one a state up to an entry that was confirmed in the same step, and that it had not looked at. A statement on databases in that entry would never have been done there. It gives one up to the last entry that it looked at now. That was seen in the code, and no test meets it.

**Tests**: `ctest -R "copies: (the group has one list|two lists|a list whose leader|a state from another server has|a server that was removed|who can't follow|who of a list)"`, `links_test.cpp` "addresses that change". Seven deliberate faults were found by them, and TSan reports nothing.

**Costs**: with those of SE-b, section 15.

## 15. SE-b in detail

**What the leader does** is `Copies::Impl::mind_servers()`, with each tick, and one change at a time: the next one only when the last one is confirmed, the last list was looked at, and no other list is under way. It takes the first of these that is to be done:

1. A learner that is not to stay goes: one that was taken back.
2. A voter that is to go and does not answer goes. A server counts as one that does not answer when the leader has heard nothing of it for 20 ticks, 2 s. Till then nothing else is done, since a new leader has heard of nobody yet.
3. Who is to stay and is no member becomes a learner.
4. A learner gets its vote, when it could lead and lacks no more than 1024 entries. Nothing after this is done before all have one.
5. A voter that is to go and answers goes.
6. If the leader itself is to go it hands over to the one of those that stay which lacks least. That one removes it, by 2 or 5.
7. The list without those that are no members any more.

`Copies::Status::waits_for` says on the leader what this waits for.

**Only by a list that the group confirmed.** The list with which a group began, or that an older server took from its command line, is each server's own word. Nothing is carried out by it, and the first call makes the group's of it. That one is refused if a member has no address in it.

**What else `change_servers()` refuses**: the address or the name of a server that goes and answered within the last 20 ticks (42710, it is to be stopped first), and a server that goes without another one, if of those that vote then no majority answers (55000).

**A server that begins with nothing**: `Copies::Settings::joins`, for a directory without a group's state. `group.state` has the line `begins 1` until the files of the first state are in their places. Till then the server takes no part (`replication::Group::Settings::begins`): its core is told nothing. It answers each message of a leader with "I have nothing", and asks it for a state. So it promises nothing that could be counted, no entries go to it before the state, and it can't get a vote. It goes by the addresses of its command line, and tells nobody that he was removed: what it was told at its start may be old.

**A server that had a vote and begins with nothing** (SE2) finds it out by itself. A leader says with its messages whether the one that they go to has a vote, and only who has one is asked for it. If either comes to a server that has nothing, the number had a vote in an earlier life. From then on it answers nobody, and its log and `Status::trouble` say that its number is to be replaced. For the others it is a server that does not answer, so it can be replaced at its own address without being stopped. *Section 5 had it otherwise: that the leader refuses the state, and both logs say so.* That came too late: such a server would already have answered with entries or a vote. It may have voted in a term before its directory was lost, and being "not whole" does not help against a second vote or against entries of an older term ([raft-core-design.md](raft-core-design.md), section 5).

`Copies::Status::begins` says that a server has nothing yet, and `votes` who has a vote.

**Found on the way**, by the random test, and older than this step: a server that was elected gave no state before its first entry was confirmed. If one of three is lost while another one is so far behind that the log has no more what it lacks, the one that is elected needs just that other one for its first entry, and nobody could go on. It gives its state now as soon as it is elected: what is in it is confirmed in any case. Shards did so already.

**Left for shards**: a shard that joins (`Others::joins`) with a number that had a vote answers and votes as before, so a second vote in one term is possible there ([shard-copies-design.md](shard-copies-design.md) says that it should not be done). `Group::Settings::begins` would close that too.

**A removal counts more than files that came**: `Copies::put_incoming()` puts nothing into a directory that says `removed`, where it would have overwritten that word.

**Tests.** `ctest -R "group: a server that begins with nothing"`; `copies: a server comes to a group, and gets all from it`, `a new server that is told of one other tells nobody that he was removed`, `a server that is lost is replaced, at its own address`, `a server that answers stays till the new one has its vote`, `a server that comes is taken back, and who was to go for it stays`, `a new server that is killed on its way`, `a server that had a vote does not begin with an empty directory`, `one server becomes five, and one again`, `a server that was away for too long is the only other one that is left`, `what a server that comes or goes is refused`. In `copies: whatever happens to servers and messages` three of six seeds have servers that come, go, are replaced, taken back, and lose their machines or directories, beside all the other troubles; at the end the last list is carried out, and every server that runs is in it (SE1 to SE4). Fifteen deliberate faults were found by them.

**Costs.** *2027-01-01, `build/release`, three servers on one machine, one client that inserts one row a transaction, `perf stat --per-thread` on the server that leads, before SE-a and after SE-b.* The group's thread takes 88.8 to 90.2 thousand instructions of the program for a COMMIT before, and 91.3 to 92.8 after: 2.6 thousand more, for the status that says more and the entries that it remembers. The whole server takes about 1.3 million and more for it, with the reactors' waiting, which differs by more than that from run to run. What the leader does for the list it does with a tick, and nothing at all when all is as the list says.

## 16. SE-c in detail

**The functions** are `Fn::change_group` and `ServerHooks::change_group`. They return text: the two that bring a server what it is to be started with, `msql_group_remove()` "server 3 goes". A null argument makes a null, and nothing is done. What was asked for is not undone by a ROLLBACK, as with PostgreSQL's functions that act on a server. Errors: 22023 for an address that is none, 42501 for who is no superuser, 55000 on a server that is of no group or was started without a way to others, and those of sections 4 and 15.

**What a directory says** is read before anything in it is opened: `begins_in_group()` in `dsl-engine/msqld/group.cpp`, with `Copies::at()`. It gives the number, the list, whether the server has nothing yet, and whether it was removed. So `--copies` and `--copy` are needed only for the first start, and for one that joins till it has its first state. The ways, `--copies-cert` and its kin or `--copies-plain`, are of the machine, and are given each time.

**The list and the command line.** Till the group has confirmed a list each server has only its own word for one, and the command line counts, as before this document. A group that was made with `--copies` on all servers can so still be given other addresses by it. From the first `msql_group_add()`, `_remove()` or `_replace()` on the group's list counts (EQ3).

**`global/group.id`** has the line `joins 1` from before the new server's first start till its `group.state` is there. Without that line a directory whose `group.state` is gone does not start, as until now. An empty directory may have files of the administrator's, as `pg_hba.conf`; one with databases or with anything in `global` is refused.

**A group of one server** has connections too if it was told of a way to others, so it listens at its own address. Else it can't be given a second one.

**The links follow** by `HrpcLinks::set_servers_soon()`, which does not wait: the group's thread would stand still, and lose the lead, while the reactor's thread does something long.

**Who logs in** to a server that has nothing yet, or was removed, gets 57P03 with the reason, whatever database is asked for and before who it is. The sessions of a server that is removed end with 57P01, "this server was removed from its group".

**A server that is replaced at its own address** may have answered a moment ago. For 2 s after that the call is refused with 42710, "is to be stopped first".

**Tests**: `ctest -R msqld.servers`, `tests/msqld/group_servers_test.py`. `replaced` and `certificates`: while a client writes, a machine is lost and replaced elsewhere, one that lost its directory is replaced at its own address, the leader is replaced while it works, a new server is killed three times on its way, and one comes back after it was removed. At the end every server has each row that the client was told of, and all start again by what their directories say. It was here that the copy of a cold store turned out slow ([io-stack-design.md](io-stack-design.md), Q7). `grows`: one server becomes five and one again, each time by removing the one that leads; two of five are lost; and what is refused. Seven deliberate faults in `group.cpp` were found by them.

## 17. SE-d in detail

*2027-01-01, built.*

**One beginning.** The first start in a directory of `--make-group` takes one server in `--copies`, this one. With more it is refused, and the message says that the others come by `msql_group_add()`. The group's UUID is made at that first start and not by `--make-group`. So a directory that was copied before it is another group, whose servers refuse those of this one. A server of a group that was made before, and that has a state, goes on as it is.

**`msql_group_move(number, address)`** is `ServersChange::moves` with the new address in `comes`. It is refused as the others while servers come or go, for an address or a name that another server has, and for a number that is not in the list. It returns "server 3 moves to ADDRESS: when msql_group shows it there, stop it and start it at its new place".

- **The links keep a connection that works.** `HrpcLinks::set_servers()` ended the connection to a server whose address is another one now. Then the server that moves would never hear that the list with its new address is confirmed, and would start at the old one. A connection to an address that changed stays till it breaks, and the next one goes to the new address. Not so if the certificate is to have another name then: that connection ends at once, as the key of the old name may be stolen (GL2 of [group-links-design.md](group-links-design.md)). A server without a name of its own in the list goes by its host, so one that goes to another host and keeps its certificate is moved to `OLDHOST@NEWHOST:PORT`; else it is stopped and gets `--move`.
- **The server that moves** has the new address in its state, and listens there from its next start on. Its own links go on with the one that they were made with.
- **It says itself where it is**, in the hello of each connection that it makes (2027-01-02). Who has an older list, and gets no answer at the address there, tries that one in turn. Without it a group could stay without a leader though a majority was there: the one server that had confirmed the new address was lost, and the other one answered to the old one ([group-review.md](group-review.md)). The list stays what counts: its address is tried first, and the name of the certificate is the list's. So behind a port that is forwarded all is as before.

**`msqld --data DIR --move "1=ADDRESS,2=ADDRESS"`** on a stopped server changes addresses in `group.state`, and ends. It takes only numbers that the list has.

- Each is kept as a pair, from and to, and counts as long as the list that the group has confirmed has the old address. An entry of the log that is read again can't bring that back, and a later list wins.
- Who leads and has such pairs gives the group the list with the new addresses. Then all have confirmed it, and the pairs go.
- It is also the way for one server that was stopped before it heard of `msql_group_move()`.

**A directory is one process's** (2027-01-02): a start, `--move` and `--make-group` hold it from before their first change till they end, and another one is refused with "another msqld works in DIR".

**`--make-group` in a directory of a group** gives that group up.

1. `group.id` gets the word `ends`, and from then on no other start takes the directory: this server may confirm alone what the others do not have.
2. The databases are opened as those of a group whose only voter is this server (`Copies::Settings::alone`), also in the changes of members that its log remembers: a server that lost entries asks all that ever had a vote. It leads, all entries of its log go into the databases, and it stops as ever. Nobody can log in meanwhile, and no connections are made.
3. It writes what it has given up: the group, its number, the other servers with their addresses, the term and the number of the last entry of its log, and up to which entry it knew that all is confirmed. Of several directories that are left the one with the highest term, and then the highest entry, has the most. `--make-group` changes no other directory, so it can be asked of each.
4. Then a group is begun as from any other directory.

A log that can't be read is no reason to give up: that is said, and the databases are taken as their files are. A directory of a server that was removed, or that has no databases yet, is refused with the reason.

**Laws.** SE7: a commit that a client was told of, and that the log of this server has, is there after `--make-group`. SE8: no two groups have one UUID, whatever was copied.
