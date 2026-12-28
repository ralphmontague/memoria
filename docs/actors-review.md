# Series 15: adversarial testing of actors

Status: 2026-12-28, R1-R3 done, R4 and R5 to come (the user: «потестируй состязательно, 5 раундов»), after the actors came: `44cb4db4d` (Reeve: types of what is written), `db090c4b8` (the shard, the shared device), `aee2b9050` (actors of Reeve, msqld's shards, the outbox, versions).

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
