# Adversarial testing of services

Status: done 2026-12-29. After services for Reeve came (ML6, SV1 to SV6, [reeve-services-design.md](reeve-services-design.md)) and the walks went onto a stack in the heap ([heap-stack-design.md](heap-stack-design.md)). The laws V1 to V8 are in the first of them. As [actors-review.md](actors-review.md): each round fixes what breaks, with a test, and logs what held. A commit a round.

## Plan

| round | focus |
|---|---|
| R1 | a hostile service and a hostile caller: spoilt frames, documents made by hand, descriptions, streams without an end, one `Ref` many times, connections and calls in thousands |
| R2 | rights and secrets: keys, options, user mappings, others' answers, forged `Ref`s, `pg_hba.conf`, logins |
| R3 | transactions and concurrent DDL: DROP SERVER and DROP MODULE during calls, the counts of V2 and V6 |
| R4 | crashes and the disk: kill -9 of either side at any point, a full disk, `once` |
| R5 | sizes, time, and a second way: random values and programs by HRPC, by SQL, in one process and by a stub (V1, V4, V6), many sessions |

## R1. A hostile service, and a hostile caller

**Broken and fixed**

- **A value that a query gives back as it is was read after its memory was given back.** `value(sql select $x)` with an array or a document in `x`: the server ended, waited for ever, or said that the document is damaged. The row of a simple expression refers to the parameters' bytes, and these went when the query was opened. Found by a document of a service, but no service is needed. Since ML1.
- **`select b, a into a, b` in PL/pgSQL read what `a` had before, after its memory was given back**: the new `b` had bytes of the server's memory in it, or the server ended. The old values stay till the last target has its own. Since F2.
- **A small message could take much memory.** A part of a document can stand in many places, and 8 bytes were counted for a value that takes 100 and more: 16 MiB of a message became 2 GB, 63 MiB would be 8. What is counted is the memory now, 32 times the message at most and 1 GiB (it was 320 MB for the same message). `rows(s)` of a stream counts it for all messages together.
- **A document that has a name twice** was taken: a field gave the first, its text and SQL the last. It is refused. This is of a service in the same process: over HRPC the document is copied first, and Writ's copy keeps one of the two, the last.
- **`a == b` of values whose parts stand in many places could not be cancelled**, and `x as Tree` of such a value took memory till there was none, as each place gets a value of its own. Both look at the statement's end now, and a value of a type has 1 GiB at most, `54000`.
- **Connections that only begin a session kept everybody out**: 100 of them, 128 bytes each, without a name, for ever. Where all places are taken, the one that has been there longest without a login goes; after 60 s (`--hrpc-login`) each of them does.

- **A description was walked as deep as its schemas go on the system's stack.** A megabyte has a chain of 3000 schemas and more, for which 128 KiB were too few; msqld's fibers have 16 MiB, so a server did not end by it, a program with a database in a small thread could. What is still to be looked at is in the heap now, `service::each_type`.

**Held**

- Frames spoilt on the way, both ways, between two msqld and a service made of `acme.logos`, under ASan and UBSan: bytes, types, numbers of calls and channels, frames lost, doubled, out of order, cut, with another's document. Six seeds of 50 to 60 s, 15,000 calls that were answered and 9,000 that ended with an error, up to 2300 connections. Each time both servers lived, a good service answered after it, and no call was left running.
- Documents made by hand: cycles of arrays and of maps, 4000 levels (read) and 5000 (refused), 2^25 values in 1300 bytes, names that are empty, no UTF-8 or have a zero byte.
- A service that sends without end: HRPC's window ends the call. One that keeps to it is read till 64 MiB; `break` and `statement_timeout` end it at once, and nothing goes on after it.
- 4000 silent connections, 300 heads of messages of 64 MiB, 10,000 calls at once over 20 connections, two starts of a session, a call before the start, one number for 50 calls: SQL and others' calls go on, and the memory comes back.
- One `Ref` in each of 9999 messages: one object to `==`, given back 9999 times. The 10,001st in a run is refused, and all are given back after it.
- An answer 4000 levels deep, compared, written as text and given to SQL under up to 10,000 calls of Reeve, and under calls through SQL till there is no stack: `54001`, and the server lives.

**Of the tools**: the first runs under ASan proved nothing, as the directory of its logs was removed by the server's start. The run begins now with a server that is made to fail, and its log has to be there.

**The price**, `instructions:u`, `build/release`, before and after: a call of a service 120.2 to 121.8 thousand, an answer of 100 documents sent there and back 8.06 to 8.08 million; of one of 100 documents in Reeve, `as Item` 8456 to 8614, `==` 1502 to 1558, as text 4865 to 4882, through SQL 44,869 to 44,883.

**Of the stores**: two tests of Reeve fail with `MEMORIA_SQL_STORE=oltp` and `swmr`, `a piece of code is tried and undone` and `the examples`, both before this round too: these stores do not roll back DDL to a savepoint ([sql-functions-design.md](sql-functions-design.md)).

## R2. Rights and secrets

**Broken and fixed**

- **A function called over HRPC had not its owner's rights**: `SECURITY DEFINER` and `ALTER FUNCTION .. SET` were not looked at, and the function ran as the caller. One that was written to run as its owner failed, and one with a `SET search_path` ran without it.
- **A call from another module asked nobody.** `m.f(..)` in Reeve ran `f` whatever the rights to it: neither `USAGE` on `m` nor `EXECUTE` on `f` was wanted, and `SECURITY DEFINER` and `SET` did not hold. By SQL and over HRPC the same call was refused. A function is the same now whoever calls it ([reeve-design.md](reeve-design.md)); a task with settings of its own is refused, `2D000`, as its commits would end them.

**Held**

- What a call leaves for the next one of its session: `set role`, `set local role`, `set session authorization` in a call are gone after it.
- A role renamed, its name given to another, dropped and made anew, made a superuser and not, while its session waits for calls.
- `Ref`s of actors with a byte changed; actors called without `USAGE` or `EXECUTE`.
- `pg_stat_activity` hides others' calls, `pg_cancel_backend` of them is refused; servers, user mappings, `pg_user_mappings`, `reeve_service` and `reeve_methods` for a role without rights.
- Names of certificates and users with paths, quotes, line ends, SQL, no letters or 70,000 of them.

**The price**, `instructions:u`, `build/release`: a call of another module's function 2676 to 2964 where there are no roles, 2659 to 3238 as an ordinary role (17,273 before the answer was remembered till the catalog or the role changes); of one's own module 1250, by SQL 21.6 thousand, as before.

## R3. Transactions and concurrent DDL

**Held.** Four seeds of 40 s: 70,000 calls of tasks and 13,000 actions beside random `DROP` and `CREATE` of the server, the user mapping, the module and its functions on both sides. What was answered `ok` had written its rows once, what was refused had written none. A task of two transactions that ends after the first of them says so, an action of this kind that is `once` is `unknown`. No call hung, and both servers stopped when told to.

## R4. Crashes and the disk

**Held**

- `kill -9` of either side at any time, 100 of them in four seeds: 22,000 actions, and none was lost. Each ended once, but for a few that were killed between their last `send` and their end, and got `done` and `unknown` both. That is right, and was said nowhere ([reeve-actors-design.md](reeve-actors-design.md), section 5). `done` had its rows, `failed` had none, `unknown` none, one or two. The servers were back in 0.3 s at most.
- A disk that is full, by a limit on the size of the files that comes and goes, with a `kill -9` between: 27,000 actions in four seeds, the same counts. A call says `58030` and what could not grow, and with room again all goes on. What the caller may see is `58030` for a call whose rows are there, if it is the caller's own disk that was full.

## R5. Sizes, time, and a second way

**Broken and fixed**

- **A statement with `@[]` in it that failed was run once more.** An empty array says nothing of its elements, and was given to SQL without a type; if the statement failed for this it was run again with an array of texts. For a statement that writes any error counted as this one: `sql insert into t select f(g), $x ..` whose trigger raised an exception ran again, the error was gone, and what the first run had written stayed. Since ML1. The statement is asked for its parameters' types before it runs now, `Session::nested_param_types`, and runs once.
- **`@[]` was a text or an object where no array was looked for**: `to_jsonb($x)` gave `"{}"`, `jsonb_build_object('a', $x)` gave `{"a": "{}"}`, and a column of `jsonb` got `{}`. It is as an array with something in it now: `[]`, `{"a": []}`, and `42804` for the column. Found by values sent to a service and back.
- **A loop over a stream that was left kept its call for ever**, and the call its connection: they had each other. After a stream of objects the session ends, as nobody read what was still on its way, and its socket stayed open: one for each `break`, till the server had no descriptors. Since SV4.
- **What a fiber's function held was destroyed on another fiber's stack**, of whoever ran next. The last reference to a QUIC connection went so in the connection's own writer, for which it waited: `a fiber can't join itself`, and the server ended. The leak above had hidden it. It goes at the end of its own fiber now ([fibers-design.md](fibers-design.md)).
- `NaN` and the infinities in a document of any form were refused as numbers with too many digits.

**Held**

- Values of 18 types at random, at their ends and beyond, 16,000 of them in three seeds: a module of the same database and one called over HRPC give the same, but for what the design says of numbers of more than 64 bits in a document of any form ([reeve-services-design.md](reeve-services-design.md)).
- 80 sessions for a minute, 18,000 runs: objects kept, dropped and left in a loop, documents, streams, errors, cancels, sessions that go without a word. No answer was wrong, all objects were given back, the server's memory went from 139 to 142 MB and its descriptors stayed at 105.
- R2 to R5 once more under ASan and UBSan, 40 to 50 s each, and R1's spoilt frames with a new seed: nothing but Writ's alignment (below).

**The price**, `instructions:u`, `build/release`: a statement with an array of one 6737 to 6742; with `@[]` where an array is looked for 5590 to 7764, in `unnest` 97 to 15 thousand, as it failed first at each turn. A fiber made, run and joined costs 2 instructions more (`fibers_bench`).

## Known, and left

- Before a login a connection may send a message of up to 64 MiB, so `--max-connections` of them can take 6.4 GB. A lower limit would refuse a first call with a large argument.
- One role can fill the places of `--hrpc-calls` with slow calls; others wait as long as their timeouts say. So it is with PostgreSQL's connections.
- Answers that a caller does not read are kept, 64 MiB for each connection at most.
- Writ's `check_image` takes a buffer that is not aligned, which UBSan reports and x86 does not mind, and a hash map without a free slot, in which a search for a name that is not there never ends. Memoria searches in no map that came from outside. Told to Logos.
