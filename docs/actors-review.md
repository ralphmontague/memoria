# Series 15: adversarial testing of actors

Status: done 2026-12-28 (the user: «потестируй состязательно, 5 раундов»), after the actors came: `44cb4db4d` (Reeve: types of what is written), `db090c4b8` (the shard, the shared device), `aee2b9050` (actors of Reeve, msqld's shards, the outbox, versions).

What is tried: hostile programs, rights, transactions, crashes and damaged files, sizes, and a second way to the same answer. Each round fixes what breaks, with a test, and logs what held. A commit a round.

The laws B1-B5 are in [actors-shard-design.md](actors-shard-design.md), SD1-SD7 in [shared-device-design.md](shared-device-design.md), S1-S10 in [reeve-actors-design.md](reeve-actors-design.md).

## Plan

| round | focus |
|---|---|
| R1 | programs that do harm to their host: steps without an end, rules without an end, texts of gigabytes, timers at the ends of time, values at the ends of their types; the same answer after a replay (S1) |
| R2 | rights and isolation: whose rows a handler sees, whose rights an action has, who sees refused messages, owners that change |
| R3 | transactions: sends from savepoints, triggers, procedures, cascades, COPY, with a client that goes away in its COMMIT; very many messages |
| R4 | crashes and the disk: kill -9 under every load at once, a full disk, damaged and lost files, ASan, TSan |
| R5 | sizes and time: many versions, large states, many actors, everything at once; the test's host against the shard by random programs (S2) |

## R1. Programs that do harm to their host

**Broken and fixed**

- **A step without an end stopped its shard for good.** `while true { }` in a handler, a cross join in its SQL, a rule that derives from its own rows: all actors of the thread waited, the memory grew till the system ran out of it, and SIGTERM did not end the server. A step has a time now, `--actor-step-limit` (10 s): then it is refused like any other error, and marked, so that a replay passes over it. The rules of an entry may make 10,000,000 rows. A stop ends a step that still runs after a second, and its entry waits for the next start (S10). The first form of this counted the second from where the shards are stopped, and that came after the sessions had ended, one of which waited for the step: with `--actor-step-limit 0` the server did not stop at all.
- **After a crash an actor could have another state than the one that it had told of** (S1). The entries since the last written state are taken once more, and `select .. limit 1`, `string_agg` or a loop with a `break` met the rows in the order of their coming, which was another one: 12 of 12 such actors differed. A row stands on the bench under a hash of its contents now, the planner's estimates for these tables are fixed, and `on upgrade` gets its rows in an order.
- **`random()` and `gen_random_uuid()` in a handler's SQL were taken**, though `random()` of the language was refused for the same reason. Refused at the definition, and in texts that are made while they run.
- **The entry of a new type whose `on upgrade` failed was not marked**, so a replay could have had more luck than the first try, and went on from there with another state.
- **A timer at `infinity` was due at once, for ever**: 0.68 s of processor a second for each. It does not come.
- **A value of the kind `any` could not be put into a state of that kind** unless it was a document: "column is of type jsonb but expression is of type integer". The hint names `to_jsonb($x)`.
- **A row whose first column is long** was refused with the size of an index row of a table nobody knows of. The message is about the state now.

**Held**: recursion of functions (54001), a timer for the time that it is, for ever (54000), `repeat` of two gigabytes, results of ten million rows, `pg_sleep` in a step; numbers, texts, dates and documents at the ends of their types, which survive a kill; nulls in arrays, arrays of several dimensions and very deep documents are refused with a reason; `clock_timestamp()` is the entry's time.

**Of the tools**: `scripts/mt` never ran the tests of a target that had not been built yet, so none of the shard's own tests had run by it. It builds such targets now. One of these tests had been wrong from the beginning.

## R2. Rights and isolation

**Broken and fixed**

- **An action could become a superuser.** Its session had the right role, but had been opened by the server: `set session authorization`, `reset session authorization` or `set_config('session_authorization', ..)` in the action of anybody's module led to the server's own user. The session is now as if the owner had logged in.
- **A handler could reach the rows of other actors**: they stand in the same tables, and `reeve_own.s` was a name like any other; `set_config('reeve.actor', ..)` made it somebody else. The name is not known in a step, and what reaches out of a step is refused: `set_config`, advisory locks, sequences, NOTIFY, `pg_sleep`, `reeve_try`.
- **`reeve_state('m.a.s')` gave every state to everybody.** The views that read by it are granted, and the function asked for nothing. It wants the same right as its view.
- **`reeve_refused` asked for the owner of the schema, an action's rights are of the owner of the module.** After ALTER SCHEMA .. OWNER they are two, and the new one read the arguments of messages to programs that were not theirs. The module's owner in both places.

**Held**: without USAGE or EXECUTE no message, no `new`, no `ask`, by function, by INSERT and from `do`; an identifier of another actor, of another database, a changed digit; REVOKE at once; `security definer`; an owner that is a group; a role renamed, one that owns actors dropped (refused); what an action leaves behind in its session, temporary tables, settings, locks, is not there for the next one of another owner; after ALTER SCHEMA .. OWNER neither the old nor the new one can change the module's text.

## R3. Transactions

**Nothing broke.** What was tried, each time counting the messages that came against the rows of the same transaction:

- Messages sent under savepoints, some of them rolled back; from triggers for each row, also those of a cascade and of a COPY that fails at its last line; beside ON CONFLICT DO NOTHING; from procedures with COMMIT and ROLLBACK in them; `async` and `transactional`.
- A module made, or dropped, in the transaction that sends to its actors.
- Clients that are gone in the middle of their COMMIT: 30 rows and 30 messages.
- 100,000 messages of one statement: 23 to 29 s, no message lost.
- Databases made and dropped 488 times while others send, act and define: no hang, 175 MB.

**Known**: an INSERT .. SELECT of 100,000 messages holds the database's writer all that time, like any long write. MERGE into a state is refused as "MERGE into view .. is not supported", which says nothing of actors.

## R4. Crashes and the disk

**Broken and fixed** (these came with the commit of R1-R3)

- **With `shards.data` gone or empty the server began anew.** Actors that were there, with all their states, were there no more, and nobody was told; the next `new` gave numbers that had been given before. It is an error now, by the `key` beside it.
- **A damaged `key` made all actors nobody's.** Each identifier was refused as a wrong one. The key has a seal.
- **A module's text was believed as it was read.** Changed bytes gave another program under the same version. The file's name is a hash of the text, and is compared.

**Held**

- SIGKILL 58 times under messages, calls, transactions, timers and actions at once: of 22,000 that were answered none was lost, came twice or out of order. A `once` never began twice.
- Some hundreds of tries with bytes changed, zeroed or cut off, in every file: an error of what is damaged, and the other actors go on. The numbers in these errors are the actors' own, not their identifiers.
- A disk that is full (a limit on the file's size): what was answered is there, what was not has an error, and with room again it goes on, also after a SIGKILL in between.
- ASan and UBSan: the shard's tests, the circuit's, msqld's actors test and random programs with kills; TSan: the shard's tests and those of Reeve's actors in shards (`sql_reeve_shards_test.cpp`). No finding.

## R5. Sizes, time, and a second way

**Broken and fixed**

- **A recursion took 24 KB for each level.** An operator puts out a whole frame, whatever is in it, and the rows that a level gave were kept in theirs to the step's end: 5 GB for 200,000 levels of one row each. Few rows are put to the others now. That is in the circuit, so it was so for every rule machine. The endless rule of R1 ends at its 10,000,000 rows with 380 MB. `recursion_bench` and `machine_bench` take the same instructions as before, or 0.5 % less.
- **Each version of a module stayed in memory, 1.6 MB in each thread**: 1.7 GB after a thousand. Eight stay beyond those that awake actors are on.
- **Actors that are awake had a bound in number only**, 10,000 for each shard, 28 KB each and 1.1 KB a row: a server of 24 shards could come to 7 GB with small ones, and to anything with large ones. `--actor-memory` bounds them together, 1 GB. The first form gave each shard its own part, and an actor of 200,000 rows went to sleep and woke for each message of a neighbour, 4 s each. Now the parts matter only when all together are over, and an actor does not go before it was idle for ten times as long as its coming back takes.
- **`t || t` in a loop** made a text of any size. 1 GB is the largest, as in SQL.

**The same by a second way** (S2): some 550 programs made at random, states of several types, handlers with SQL, `try`, loops, rules and timers, each run by a module's test and by a shard, 200 of the shards killed in the middle. No difference but the known one: an error of a message that was only sent ends a test, and in a shard nobody hears of it. Programs with actions are compared by their replies only, since when an action ends is not the same.

**Held**

- One actor with 200,000 rows: a step of an UPDATE by the key 0.5 to 1.3 ms, 330 MB; a message that is refused, by `reject` or by an error of SQL, costs no more. Its first reading takes 2.1 s, a stop in order 4.2 s.
- 40,000 actors: a `select` from the view of all of them 8 s if they sleep.
- Everything at once, with modules defined anew and databases made and dropped: no hang, 175 MB.

**What it costs**: `reeve_actor_bench`, instructions of an entry before and after all of the series: without a handler 111,300 and 112,700; two statements 775,500 and 816,200; by rules 363,800 and 372,000; four statements over ten rows 2,113,000 and 2,100,000.

**Beside it**: in the full run, on a busy machine, `msqld.branches` failed once: `memoria_branch_reset` gave 22023, which the test does not expect. The error's text was not kept, so the cause is not known for certain. By the code, a reset of a branch that another session is resetting could be told that there is no such branch (22023), for two of the reset's commits; it is told that the branch is in use (55006) now, as at any other moment. That this was the failure is likely, not shown: without load the test passed before the change too (4 of 4; after it 6 of 6). If it fails again, look at the other 22023 of `resolve_at`: a point past the history's retention, no point at or before a time.

## Known, and left

- A step that is ended for its time makes the shard read its actor again: 5 s for one of 200,000 rows, and the thread's others wait. It is one refused message, not each.
- A sender waits for the step that its message begins, up to the limit, and a cancel does not end that: the COMMIT has been given.
- What a handler builds in the language, a list that grows in a loop, is bounded by the step's time only: some gigabytes in 10 s, as in a task or in a function of PL/pgSQL.
- 100,000 messages of one statement take 23 to 29 s.
- Texts of versions that no actor has stay in `NAME.actors/modules`.
- `reeve_refused` is empty, not an error, when the actors cannot be opened. "The actor 131074 cannot be read" has the number, not the identifier.
- An action that fails for good, of an actor that has no `on x.failed`, tells nobody.
- MERGE into a state says "MERGE into view .. is not supported".
