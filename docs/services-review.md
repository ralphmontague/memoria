# Adversarial testing of services

Status: R1 done 2026-12-29, R2 to R5 to come. After services for Reeve came (ML6, SV1 to SV6, [reeve-services-design.md](reeve-services-design.md)) and the walks went onto a stack in the heap ([heap-stack-design.md](heap-stack-design.md)). The laws V1 to V8 are in the first of them. As [actors-review.md](actors-review.md): each round fixes what breaks, with a test, and logs what held. A commit a round.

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

## Known, and left

- Before a login a connection may send a message of up to 64 MiB, so `--max-connections` of them can take 6.4 GB. A lower limit would refuse a first call with a large argument.
- One role can fill the places of `--hrpc-calls` with slow calls; others wait as long as their timeouts say. So it is with PostgreSQL's connections.
- Answers that a caller does not read are kept, 64 MiB for each connection at most.
- Writ's `check_image` takes a buffer that is not aligned, which UBSan reports and x86 does not mind, and a hash map without a free slot, in which a search for a name that is not there never ends. Memoria searches in no map that came from outside. Told to Logos.
