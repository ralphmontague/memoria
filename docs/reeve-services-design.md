# Services for Reeve

**Status:** approved 2026-12-28, all seven questions of section 13 answered by the user as recommended; SV1 to SV6 built 2026-12-28. ML6 of [reeve-design.md](reeve-design.md), whose section 10 has the idea. The transport is [hrpc-transport.md](hrpc-transport.md); actions, which call most of the services, are in [reeve-actors-design.md](reeve-actors-design.md), section 8. What the user decided beforehand is marked **(user)**.

## 1. What is decided, and what there is

- **The language has no IO of its own (user).** What is outside is an object with an interface, and a call is a method.
- **Heavy computing is on hardware of its own, which comes to the database by HRPC (user).** An actor hands such work over.
- **Interfaces are described as Logos's ADR 0064 has it**, for services and for Memoria's own objects alike (user, 2026-12-28). Serving Memoria's objects is work of its own, section 10.
- **A function makes one call at a time** (user, 2026-12-28). Two services at once are two actions, and a rule joins the answers.

| Part | State |
|---|---|
| `use service mail;`, `mail.send(@{..})`, where a call is allowed | parsed and checked; at run time "services are not built yet" |
| `stub mail { fn send(m) { .. } }` in a test | built; six of the programs in `examples/reeve` have such tests |
| actions: `retry`, `once`, `within`, `failed`, `unknown`, `action.id` | built |
| HRPC: sessions, calls, streams with a window, cancel, a graceful end; TCP, HTTP/2, HTTP/3, QUIC with client certificates | built, in `runtimes`; msqld does not use it |
| ADR 0064: interfaces, commands, the description document, clients for C++ | built in Logos, over a channel in one process |
| the ADR's calls over an HRPC session, the description asked of a peer | nowhere; section 4 says how |

**Logos's HRPC and ours have grown apart** (found by reading both, 2026-12-28; not tried). Ours is protocol version 2, says so in the first message, and refuses a peer that does not; Logos's does not. Field 2 of SESSION_START is the features' bits here and a list of schemas there, field 3 a number of calls here and a refusal there. So a service is built on Memoria's HRPC, and Logos's is to follow it (Q6).

**Tried against each other, 2026-12-29**, over TCP, with Logos's programs `examples/idl_interop`: a server whose interface is Logos code, and a client. msqld as the client of the one, and a service on Memoria's HRPC for the other: values, sums, schemas, `Err`, streams of numbers and of bytes both ways, objects and their release, calls left in the middle, a peer that is silent or killed, 4096 levels and one more. What has no stream agreed at once; the codes of a channel's end were the other way round in Logos ([hrpc-transport.md](hrpc-transport.md), "Messages"), and since they were changed there (`ec1dc867c`, the same day) all of it agrees.

## 2. A service in the catalog

A service is a **foreign server** of PostgreSQL's, of the wrapper `hrpc`:

```sql
create server mail foreign data wrapper hrpc
    options (interface 'acme.Mailer', address 'quic://mail.internal:4433', timeout '30 s');
grant usage on foreign server mail to shop_owner;
create user mapping for shop_owner server mail options (certificate 'shop');
```

[reeve-design.md](reeve-design.md) had `CREATE SERVICE .. INTERFACE .. ADDRESS`. The foreign server says the same and needs nothing new around it: pg_dump writes it, psql lists it (`\des`), it has an owner and a right (`USAGE`), and its credentials are apart from it. An object of our own would be lost in a dump, as a module would be if it were not a schema with functions. `pg_foreign_server` and `pg_foreign_data_wrapper` are there as empty relations; the statements and the mappings are not there.

| Option of the server | |
|---|---|
| `interface` | the interface's name, as the description has it |
| `address` | `tcp://`, `h2c://`, `h2://`, `h3://`, `quic://`, a host and a port. `h2`, `h3` and `quic` check the server's certificate |
| `timeout` | how long a call waits for its answer, 60 s; in a stream, for its next message |
| `ca` | a name as `certificate` below; without it the system's list of authorities |

- **Who may make one.** Whoever names an address makes the server connect to it, also to machines that only the server can reach. So the wrapper `hrpc` is there from the start, belongs to the superuser, and `CREATE SERVER` needs `USAGE` on it, as in PostgreSQL. No other wrapper can be made.
- **Who may call.** The role that the code runs with needs `USAGE` on the server: for an action the owner of the module, for a task its caller. It is asked at each call, as a table's right is.
- **No secret is in the catalog.** `certificate 'shop'` names the files `shop.crt` and `shop.key` in the directory of `--service-keys`. A dump, a copy of the database and a model that reads the catalog do not have them. A mapping for `PUBLIC` holds for those who have none of their own.
- **A module does not depend on its services.** It may be defined before them, as the examples are. If there is no service of the name, a call is an error, and the definition has a note.

### SV1 in detail

The statements are PostgreSQL's, in full: `CREATE SERVER [IF NOT EXISTS] .. [TYPE ..] [VERSION ..]`, `ALTER SERVER .. OPTIONS (ADD, SET, DROP)`, `VERSION`, `OWNER TO`, `RENAME TO`, `DROP SERVER .. [CASCADE]`; `CREATE`, `ALTER` and `DROP USER MAPPING`; `GRANT` and `REVOKE USAGE ON FOREIGN SERVER` and `ON FOREIGN DATA WRAPPER`; `COMMENT ON SERVER` and `ON FOREIGN DATA WRAPPER`. What is ours:

- **The options are checked when they are given**, not at the first call: an unknown one, with those that there are; an address without a port or with a scheme we do not have; a time that is not one; a name of a certificate that would leave the directory. `interface` and `address` have to be there. Whether the files of a certificate exist is asked by the call, since they may come later.
- **Whoever names a certificate acts with its key.** So `certificate` needs a superuser or a role with the privileges of `pg_read_server_files`, who could read the key itself. All else of a mapping is as in PostgreSQL: the server's owner makes any, a role with `USAGE` its own.
- **The wrapper is a part of a built-in extension `hrpc`**, which is always on, as `plpgsql` is. pg_dump leaves out what belongs to a built-in extension, but not the rights given on it; without this a dump would begin with `CREATE FOREIGN DATA WRAPPER hrpc`.
- **A foreign table, a wrapper of one's own and `IMPORT FOREIGN SCHEMA`** are refused with a message that says what there is instead.
- The relations: `pg_foreign_data_wrapper`, `pg_foreign_server`, `pg_user_mapping`, `pg_user_mappings`; `has_server_privilege`, `has_foreign_data_wrapper_privilege`. `\des`, `\dew` and `\deu` of psql work.
- **`pg_user_mapping` is read by a superuser and by `pg_read_all_data`**, as in PostgreSQL; `pg_user_mappings` shows a mapping's options to those whom they concern. The same right holds now for `pg_authid`, which has the passwords' hashes and was open to every role.
- **A module says which of its services are not there**: a notice at its definition, and a row of `reeve_calls` for each call, of the kind `service`, with a `problem`. A call says which service is missing.
- When a file with roles of its own is joined to msqld's cluster, its mappings go with their roles.
- In the store a server and a mapping are objects as the others. The wrapper is one only after somebody has given a right on it or a comment. The catalog's format does not change.

## 3. The interface

A description is a Writ document (the ADR, D6.1): the interfaces, their methods, for each the command with its fields, codes and types, the inputs, the outputs, the result; and the schemas that these name. Types stand in it by their names, `logos.lang.option.Option<i64>`; the parser of names is ours, some 80 lines, since the one in `logos-idl` is no interface of Logos's.

**It is asked of the service itself**, by an ordinary call to an object that every server has: the interface `logos.idl.Describe`, `describe(name) -> Option<&[u8]>` and `interfaces() -> WSeq<&str>`. The ADR thought of the session's handshake. A call leaves the handshake as it is, and only those ask who want to know.

- The description is kept in the catalog beside the server, with its hash. It is not in a dump.
- It is fetched by the first call that finds none, and by `reeve_service('mail')`, which gives it as a `jsonb` for people and models. Never by a definition or a query: these are in a transaction, and nobody waits for a machine outside there.
- A new session asks for the hash. If it is another one, the description is fetched anew, and calls are checked against that. A client with generated code needs rules of what may change (ADR 0065, W6); this one does not, as it has no code to grow old.
- `reeve_methods(service, method, field, type, required, direction)` has it as rows. `explain` with `about: "mail"` shows it to a model.

**What is checked at a module's definition**, if the description is there: the method's name, with similar ones in the message, and the fields of a document that is written out in the call. The rest is checked before the call is sent. `reeve_calls.problem` tells which places do not fit a description that has changed since.

### SV2 in detail

*Written 2026-12-28, before the code; built the same day.* Code: `lib/catalog/interface.cpp` (the reader of a description), `lib/reeve/wire.cpp` (values both ways), `lib/reeve/services.cpp` (a call, a stub), `lib/reeve/service_text.cpp` (checks of a text, `reeve_methods`, `reeve_service`), `lib/session/servers.cpp`; tests: `tests/unit/sql_reeve_services_test.cpp`.

**The place of a service.** What is behind a call is a `ServicePeer`: it takes the interface's name and a command's document as bytes, and gives the reply's document as bytes, or one of the errors of section 6. A database is given a function that makes a peer for a server and a mapping (`Database::set_service_peers`, `memoria/sql/service_peer.hpp`). SV3 gives msqld one over HRPC. A program that has the database in itself gives one of its own; so do the tests. Without one a call says that this program calls no services. Nothing above a `ServicePeer` knows of sessions (section 10).

**The description in the catalog.** Its bytes and their SHA-256 stand in the server's object, beside the options, and are not among them: `srvoptions` and a dump do not show them. A description that comes from outside is checked before it is read, as an image (`writ_check_image`) and then as a description: version 1, each type named in it is a wire type or defined in it, 1 MiB at most. `ALTER SERVER` that changes `interface` or `address` forgets it.

- **Who sees it:** who has `USAGE` on the server. `reeve_methods` leaves the other servers out, `reeve_service` is an error for them.
- `reeve_service('mail')` gives what is kept, null if nothing is, and waits for nobody. `reeve_service('mail', true)` asks the service, keeps the answer and gives it. (Section 3 had one function that does both; so a query that only reads the catalog would sometimes wait for another machine.) The second form is a statement of its own, not in a transaction block, with its arguments written out: the service is asked before the statement's transaction begins, so the database's writer is not held while it is waited for.
- The first call that finds none asks for it in the same way, between the task's transactions, and keeps it in a transaction of its own. Where that cannot write, the description is used and asked for again by the next call.
- `logos.idl.Describe` needs a third method, `digest(name) -> Option<&[u8]>`, the SHA-256 of what `describe` would give: with it a new session learns whether the kept one is still right, for 32 bytes. SV3 uses it if it is there. Proposed to Logos 2026-12-28, not decided. That the same interface always gives the same bytes is no promise of Logos yet; another digest only means that the description is asked for again.

**Checks at a definition.** The checker keeps, for each call of a service, what the text says of the argument: a document's fields, and of each whether it is a text, a number, a boolean, a null, an array, a document, or not known. `CREATE MODULE` compares this with the description: a method that is not there (with the similar one), an argument that is no document, a field that is not there, one that is missing and has to be there, a literal of another kind, a whole number that does not fit. These are errors of the definition, at their places. The same comparison gives `reeve_calls.problem` later, when the description has changed. What is not known is checked before the call is sent.

**A stub answers as a service would.** Where the description is known, the document that a stub gets has gone through the interface's types and back, and so has its answer. So the program sees the same types with a stub as with the service, a `numeric` in a `&str` field is a text for both, and a stub that gives what the interface does not have is an error of the test, which names the field. This is V1 by construction. `fail("NoMoney", "..", @{..})` in a stub is the service's `Err`: if the description has a `schema enum` for it, its names and fields are checked too.

**In a piece that is undone** (`reeve_try`, `run`) a call of a service is an error, unless a `stub` takes its place (section 9).

**What is read back** is checked as strictly as what is sent: a value of another kind than the interface's, a missing field that has to be there, or a number out of its range is `bad_answer` with the path of the value. Logos's own readers give an empty value there (ADR 0065, V2); a program would go on with a sum of 0.

**A small document can say very much**, as a node of Writ can stand in many places. So what is made of one has a bound:

| | Bound |
|---|---|
| what is read of a description | 16 times its bytes and 64 KiB, then an error |
| the memory that a document takes when it is read | 32 times its bytes and 64 KiB, 1 GiB at most, then an error: parts of it may stand in many places |
| a name or a type in a description | 1000 bytes (Logos has no such limit, and knows of no case near it) |
| what a program sends | about 63 MiB, a little less than HRPC's `max_message_bytes`; `54000` above it |
| the rows of one method in `reeve_methods` | documents within documents are shown up to 1000 |

**V4** needs a client made by Logos. An interface of the tests, `tests/unit/data/services/acme.logos`, has every kind of type; the description and the client that `logos-idl` makes of it are kept beside it, as the IRs' views are in `lib/ir`, with a target that makes them anew (`services-update`) and a test that they are fresh (`sql.services.fresh_acme`). What was built is stronger than the law: the commands are the same byte for byte. The build needs no Logos compiler.

## 4. A call on the wire

| ADR 0064 | HRPC |
|---|---|
| the interface's root object | the endpoint `endpoint_id_from_name(<the interface's name>)` |
| `Ref<I>`, 32 bytes | the endpoint, as it is |
| the command's document | the request's field 1, `parameters` |
| the reply | the response's field 1, `result` |
| `Out<T>` number k | the call's output stream k of the server, each message's `data` a `T` |
| `In<T>` number k | the call's input stream k of the server |
| no such command, no such object | an error of the response, with a code of its own |

The endpoint of the root is the ADR's own rule (D5). The rest is decided nowhere; the Logos side finds nothing against it (asked 2026-12-28). It needs no change of HRPC's protocol. An interface has one root object in a server; if there are more objects of it, a method gives them as `Ref`s. `metadata` of the request has two things that a service may use: `action.id`, if an action calls, and the time that is left till the caller gives up.

## 5. Values

**A call has one argument, a document with the command's fields**: `mail.send(@{to: $a, body: $b})`. So the brief has it, and all programs of the trials. Positions are not taken: a field that comes later would shift them.

| In the interface | Given | Got |
|---|---|---|
| `i8` .. `i64`, `u8` .. `u64` | a whole number that fits | `int`, `bigint`; a `u64` too large for that a `numeric` |
| `f32`, `f64` | any number | `float` |
| `&str`, `String` | a text; a `numeric`, a time or a `uuid` as its text | a text |
| `&[u8]` | `bytes`; a `uuid`, its 16 bytes | `bytes` |
| `Option<T>` | null, or the field is left out | null |
| `WSeq<T>`, `WDict<T>` | an array, a relation's rows (if `T` is a plain value, a relation of one column gives its values); a document | the same |
| a schema | a document with its fields, no others | a document |
| a `schema enum` | `@{Paid: @{ref: ..}}`, one field with the variant's name | the same, for `match` |
| `Result<T, E>` | | the `T`; an `E` is an error, below |
| `WAny` | any document | a document |
| `Ref<I>` | an actor (section 8), or an object that the same service gave | an object (section 10) |

- **Decimals, times and uuids have no type of their own in Logos's interfaces.** Until they have, an interface writes `&str` for a decimal, `i64` microseconds since 1970 for a time and `&[u8]` for a uuid. A `numeric` is never made a `float` silently. A time is not made a number silently either: the message says how to do it, by SQL's `extract(epoch from ..)`.
- In a `WAny` a `numeric` goes as Writ's decimal if its digits fit into 64 bits, and is an error if not.
- An `Err(e)` of the service is raised: `e.kind` is the variant's name if `E` is a `schema enum`, else `service_error`; `e.data` is the document, `e.message` has the service, the method and the document's `message`, if it has one.

## 6. What a call does

1. It looks for the server and the right to use it, checks the document, and makes the command.
2. It ends the transaction, as `call` of an actor does. **Nothing of the database is held while it waits**: not its writer, no snapshot, no place for actions (below). A `for` over a query has its rows already.
3. It takes this thread's session with the service, or opens one. A session belongs to its thread; there is one for each address and certificate, and all calls of the thread share it. After five minutes without a call it is closed.
4. It sends the request and waits. A cancel of the statement or of the action, `within`, `statement_timeout` and the server's `timeout` end the wait; the service is told by HRPC's cancel.
5. It checks the answer against the description and makes a value of it.

**Places for actions.** msqld runs `--actor-actions` (8) actions at a time, and each keeps its place to its end. That is right for work in the database and wrong for waiting: eight slow answers of a language model would stop every action of the database. So an action gives its place back while it waits for a service, or for an actor by `call`, and takes one again before it goes on. `--actor-waiting` (1000) bounds how many wait so. Each has a fiber and a session; what these take is in "SV3 in detail". The service itself bounds its calls by HRPC's own limit; who is above it waits.

### When it fails

For a `once` it matters whether the service may have done something.

| What happened | `e.kind` | Known not to have happened |
|---|---|---|
| no such service, no right, the document does not fit | that of the SQL error | yes |
| no connection; the service is closing and refused | `unavailable` | yes |
| the service answered with an error, or with `Err` | its own, `service_error` | yes: the service says so |
| the connection broke after the request had gone; the time was over; a cancel | `no_answer` | no |
| an answer that is not what the description says | `bad_answer` | no |

A `once` that ends by an error gives `failed` if it has committed nothing, no service has given it a good answer, and each call that went wrong has a "yes" here; else `unknown`. A call whose error a `try` has caught counts too. What it committed and good answers count today; a request without an answer will.

**Nothing is sent twice behind the program's back**, with one exception: a request that a service refused because it is closing goes once more, over a new session, since that one says it was not run. (A session that is found closed before the request has gone is just replaced.) All else is up to `retry`, and the service knows a repeated call by the `action.id` that the program gives it.

### SV3 in detail

*Written 2026-12-28, before the code; built the same day.* Code: `msqld/services.cpp`; `lib/reeve/services.cpp` (the call); `runtimes/hrpc_interface.cpp`; `Admission` and `ActionPlaces` in `msqld/server.cpp`. Tests: `tests/msqld/services_test.py`, `tests/hrpc/hrpc_interface_test.cpp`, `tests/unit/sql_reeve_services_test.cpp`.

**Where it is.** `dsl-engine/msqld/services.cpp`, a `ServicePeers` over HRPC. The SQL engine does not link HRPC: it knows `ServicePeer` only. That gets three things more than SV2 gave it:

| | |
|---|---|
| how long to wait | the statement's `Interrupt` and its deadline go into each call of a peer. The server's `timeout` (60 s) is the peer's own; the earlier one counts |
| `action.id` | goes to the service in the request's `metadata`, `{action: .., timeout_ms: ..}` |
| the SHA-256 of the description that is kept | goes with each command. If the service has another one by now, the peer sends nothing and says so; then the description is read again and the command is made and checked again, three times at most |

**Sessions.** Each thread has a table of them, by address, `ca` and `certificate`: two servers that name the same peer share one. A session is opened by the first call that needs it; others that come meanwhile wait for the same opening. A name is resolved in the thread pool, to IPv4, as the reactor has no other. An opening that takes longer than 10 s is given up. Five minutes without a call close a session. `ALTER SERVER` needs nothing: another address is another key, and the old session goes by its five minutes.

**Is the description still right?** A new session asks `digest` for each interface, once, before its first command goes out. If it is another one, `describe` is asked and the command is made and checked again; it may then be an error that nothing was sent for. A service without `digest` is asked for the whole description. The commands of `logos.idl.Describe` are made as all others are, from a description of it that is built in (`describe.logos`, by `services-update`), so its codes are Logos's.

A call that does not fit the description that is kept, or names a method that is not in it, is not sent, so the service cannot say that it has the method by now. Then the description is asked for once more, and only if it is the same the call is the program's error. A definition asks nobody; its error says how to ask.

**One call.** HRPC's `call()` itself waits when the service has as many calls of ours as it takes at once, and nothing ends that wait. So a fiber of its own opens the session, asks for the digest and sends; it ends when the request is out, and a waiting call has none besides the program's. The program's fiber waits for the answer, for the cancel, and for the time. HRPC asks right before it sends whether the request is still wanted (`call()`'s `go`), so it is known on which side of the sending a call was given up. When the program leaves first:

1. A request that has not gone is dropped, and nothing has happened.
2. One that has gone is cancelled by HRPC's cancel, and a fiber waits till the service has said so.
3. A service that does not even answer a cancel for 10 s is not to be trusted with a session: it gets no new call on it, and the session is cut when its other calls have ended. Else a hundred such calls would close it to everybody.

One fiber of a thread looks at all its waiting calls every 20 ms, for cancels and deadlines; not one for each call.

**What an error of HRPC is:**

| HRPC | `e.kind` | |
|---|---|---|
| the name is unknown, no connection, TLS refuses, another protocol version; no opening in time | `unavailable` | nothing has gone |
| the session was found closed before the request | | a new session, once |
| `REFUSED`, the service is closing | | a new session, once; then `unavailable` |
| the service has no such object (`INVALID_ENDPOINT`), or takes no such call (`LIMIT`) | `unavailable` | it was not run |
| any other error of the response | `service_error`, with the service's text: 2000 bytes of it at most, each byte that is no UTF-8 as U+FFFD | the service says so |
| an error of sending; `CLOSED` or anything else after it; the time is over | `no_answer` | it is not known |

A cancel is `57014`, as everywhere, and makes an action `unsure` if the request had gone.

**Places.** A session of the database gets a callback, `Database::set_waiting(std::function<void(bool)>)`, called with `true` when it begins to wait for something outside with nothing of the database held, and with `false` before it goes on. A call of a service and `call` of an actor use it. msqld gives back then:

- for an action, its place among the `--actor-actions`. It takes one again before it goes on, ahead of actions that have not begun: an answer that is there is not to wait for new work.
- for a client's statement, its place among those that a thread runs at once (`--max-active`).

If `--actor-waiting` (1000) actions wait so already, the next keeps its place and waits with it: slower, and no error.

**Keys.** `--service-keys DIR`: `certificate 'shop'` is `DIR/shop.crt` and `DIR/shop.key`, `ca 'lab'` is `DIR/lab.crt`. A key that others than its owner can read is refused, as PostgreSQL's server does (root's may be read by its group). They are read when a session is opened, so a new certificate needs no restart. Without the option a mapping that names a certificate is an error of the call, `unavailable`.

**What is seen.** `pg_stat_activity` shows `wait_event_type` `Extension` and as `wait_event` the service's name, as `postgres_fdw`'s waits are shown. `reeve_steps` has the kind `service`: the method, the document, the answer or the error, the time. Long documents are cut there as rows are.

**What HRPC got for this:** `Session::ready()`, which says that the peer speaks the protocol; `go` of `call()`; a limit for making a connection, for TCP and HTTP/2, which had none: a server that does not answer kept a fiber and a socket for two minutes, and one that accepts and is silent for ever.

**Options of msqld:** `--service-keys DIR`, `--actor-waiting N` (1000), `--service-idle S` (300).

**The service of the tests** is a program, `tests/msqld/service.cpp`, on Memoria's HRPC: the interfaces of `acme.logos`, served by the code that the tests of SV2 have, and by its options a bad one: it closes at a given message, answers late or never, answers nonsense, says another digest, drains. It stands on a small helper, `memoria/hrpc/interface.hpp`: a description and a function from command to reply, made into HRPC endpoints, `Describe` among them. That is what a service in C++ needs until there is more (Q4), and what SV5 begins with.

**Laws in tests:** V2 with a proxy that cuts the connection after any number of bytes, both ways, and with a service that cuts it itself; the service counts what it has done, and `failed` never stands beside a count of one. V3 with 100 waiting actions, a writer beside them, and the actions' throughput with and without them; V5 with the bad services; V7 as a time.

**Costs**, release build, 2026-12-28, over TCP on one machine:

| | |
|---|---|
| a call from a task, `bank.balance(@{account: "abc"})` in a loop | 25 to 30 us, of which HRPC's round trip is 7.5 us; about 30 thousand instructions of msqld's own code, the rest is its thread turning while it waits |
| an action that waits | 89 KB: its fiber, its session, its program. A thousand are 89 MB |
| 100 actions that wait, beside 8 actors whose actions work, `--actor-actions 4` | the working ones do 3000 to 3900 actions a second, without them 3100 to 3800 (seven runs) |
| a cancel | 18 ms, the look at waiting calls being each 20 ms; the slowest of ten 18 ms |
| a statement that calls nobody (a prepared `SELECT` by key) | 198 to 205 thousand instructions a round trip with the waiting for the next one, 203 to 209 thousand before |
| msqld that has started | 3.6 MB more: OpenSSL is made ready in any case now, not only for `--tls`, since any database may name a service behind TLS |

**What stays so:** a stop of msqld waits for a session that is being opened, 10 s at most. IPv6 is not there, as the reactor has none.

## 7. Streams

```
let s = llm.stream(@{prompt: $words});
for part in s { send self.part(n, part.text); }
let used = s.result();
```

- A method with an `Out<T>` gives a stream. `for` goes through it once; `rows(s)` takes it whole into an array; `s.result()` gives the method's result after the end. `for part in llm.stream(..)` without a name is enough if nobody wants the result.
- **A slow reader slows the service**: HRPC's window fills, and it waits. Nothing piles up in the server.
- Leaving the loop early cancels the call. So does the end of the function that has the stream. It cannot be stored or sent.
- A connection that breaks in the middle is an error in the loop, `no_answer`. What came before it is with the program.
- **An `In<T>`** is given in the document as a field of its name, an array or a relation: `speech.recognize(@{language: "de", audio: $pieces})`. Its rows go out while the answer is waited for, by a fiber of the runtime.
- A method with two outputs, or a talk in which what is sent depends on what came, cannot be written. For the second the service sends events to an actor.

### SV4 in detail

*Written 2026-12-28, before the code; what came out otherwise is put in.*

**The end of a stream is the service's answer, not its last message.** HRPC closes a call's streams when the handler ends, however it ends, so a closed stream alone says nothing. A loop is over when the stream is closed *and* the answer is there and is a good one. If the answer is an `Err` or an error, or if there is none, the loop ends with that error, after all the messages that came before it. So a program without `s.result()` learns of it too, and a part of an answer is never taken for the whole.

| | |
|---|---|
| `for x in s`, `for i, x in s`, `@[.. for x in s]` | the messages, as they come |
| `rows(s)` | all of them. 64 MiB at most, as much as one answer can have, and 1 GiB in memory; `54000` above it |
| `s.result()` | after the end: the result. Before it `55000`: read the stream first. After an error: that error again |
| a second `for` over `s`, or one after `break` | `55000`: a stream is read once |
| `s` to SQL, to an actor, to a service, into a document that goes there | an error; `rows(s)` is an array, and can go |

**When the call begins, and when it ends.** The request goes when the method is called, before the first message is asked for: `unavailable`, and a document that does not fit, are errors of that place. Whoever leaves the loop, by `break`, `return` or an error, ends the call; so does the last variable that has the stream, and the end of the run. The service is told by HRPC's cancel, and nobody waits for that. A call that stands alone, `llm.stream(..);`, would end at once: where the description is known this is an error of the definition.

**What is held.** Before a message is waited for, the program's transaction ends, and an action gives its place back, as with any call; so a stream is read where a service can be called: in a task or an action, not in `transaction { .. }`, and not in a function, whose caller may have a transaction. Whatever way leads there, the error is `25001`: a function without a name that a task made and calls inside `transaction { .. }`, a task called so, `error_of` outside of tests. (Before SV4 a call of a service by such a function ended the transaction in its middle, and what was written before it stayed.) If a message is there already, the place is kept. Other services may be called in the loop, and a second stream opened; the program still waits for one thing at a time.

**How long it waits.** The server's `timeout` counts from the last thing that has moved: the request, a message that came, a message of an `In<T>` that the service has taken. So a long upload is not cut while it goes on, and a stream may last for hours. What a service has taken is known by HRPC's credit, which comes for each half of the window of 64 KiB: a service that takes small items slowly has to take 32 KiB of them within `timeout`, and after the last of them it has `timeout` for its answer. A program that does something else longer than `timeout` loses nothing: the time counts while it waits. `statement_timeout` and `within` bound the whole. In the request's `metadata` a call with streams has `timeout_ms` only if one of these two is set, since the server's own is not a bound of the call.

**An `In<T>`** has to be given; an empty array is an empty stream. All its rows are read, checked and made into messages before the request goes, so what does not fit is found while nothing has happened. Together they have 1 GiB at most. If the service answers before it has taken all, the rest is not sent, and its answer counts. If the program leaves, the service sees a cancel, not the end of its input.

**What is known of a call that went wrong** is as in section 6: `Err` and the service's error say that nothing was done, however many messages came before. A stream that was left, or that broke off, is a call without an answer: a `once` that fails after it ends as `unknown`.

**A request that is refused** because the service closes goes once more over a new session, if no message has come; HRPC says of a refused call that it was not run.

**A stub** of such a method gives a stream too, made by `stream(rows, result)`, which only a test has:

```
stub llm { fn stream(p) { return stream(@[@{text: "a"}, @{text: "b"}], @{tokens: 2}); } }
```

`result` may be left out, and may be a function: it is called at the end, and its error is the stream's, so a test can break a stream in the middle: `stream(@[..], fn() { fail("no_answer", "the line is dead"); })`. An `In<T>` comes to a stub as an array in its document. If the description is known, both sides go through the interface's types, as with other stubs.

**A `ServicePeer` gets one method more**, `open(interface, digest, command, inputs, outputs, by)`, which gives a `ServiceStream`: `next(by)` waits for a message, `ready()` says whether it would wait, `reply()` is the answer after the last one, and its destructor leaves the call. A peer that does not have `open` says that it knows no streams.

**HRPC gets** `InputChannel::ready()`. In `memoria/hrpc/interface.hpp`: the number of streams in `interface_request`, a message as an image and back, and for services `put_out` and `take_in`.

**`reeve_steps`** has a row for the call and one for the end of its stream, with the number of messages, the result or the error, and the time from the call on. A stream that was left has no second row. `reeve_methods` has had the streams since SV2.

**Laws in tests:** V8 with the proxy that cuts the connection after any number of bytes, both ways; V1 with programs that read a stub's stream and the service's; V5 with a service that sends messages that are none, never ends, ends without an answer, or stalls; V7 in the middle of a stream. (One that answers and does not end cannot be: HRPC closes the streams with the answer.)

**Where it is.** `lib/reeve/streams.{hpp,cpp}`, the language's side; `lib/reeve/services.cpp`, a stream of a service and of a stub; `lib/reeve/wire.cpp`, the messages' values; `ServiceThread::open` and `next` in `msqld/services.cpp`. Tests: `tests/unit/sql_reeve_services_test.cpp`, the parts `streams`, `torn`, `paces` and `ends` of `tests/msqld/services_test.py`, "Interface: streams" of `tests/hrpc/hrpc_interface_test.cpp`; `examples/reeve/assistant.sql`.

**Costs**, release build, 2026-12-28, over TCP on one machine, the service beside:

| | |
|---|---|
| a small message read, `for p in talk.tell(..)` | 6 to 6.5 us, 160 thousand a second; 16 to 21 thousand instructions, 7 to 10 thousand of the kernel's: each message is a write and a read of its own |
| `rows(s)` of the same | 5.5 to 6.5 us a message |
| a message of 64 KiB | 35 to 42 us, 1.6 to 1.9 GB a second |
| a row of a query given to an `In<T>` | 6 to 7.5 us, 0.25 of it the query |
| a call with a stream of one message | 50 to 53 us; one without a stream 25 to 31 |
| an open stream that waits, in an action | 112 KB; a call that waits, of the same module, 111 KB |
| a cancel of a stream that waits | 18 ms at most, as a call's; 1 ms while messages come |
| a call without a stream | as before SV4: 28.2 us, and 27.4 (the means of 16 runs each, spread 25 to 31), 121 and 117 thousand instructions of msqld's own code, spread 101 to 130 |
| what calls nobody | as before: a turn of `for i in 0..n` 351 instructions, one over the rows of a query 1535 |

## 8. A module as a service

`msqld --hrpc-listen quic://0.0.0.0:4433` (or `tcp://..`) serves what the database's modules have open. Without it nobody listens.

**No statement makes such a service.** HRPC is a second way to the functions that SQL clients can call already, and the same rights decide. `CREATE SERVICE .. FROM MODULE` of the earlier design would be an object that says nothing that `pub` and `GRANT` have not said.

| In the module | In the interface `DATABASE.MODULE` |
|---|---|
| `pub fn f(a: int, b: Order) -> T` | `f(a: i32, b: Order) -> Result<T, reeve.Error>` |
| `pub fn f(..) -> [Schema]` | the rows as an `Out<Schema>`, streamed |
| `pub task t(..)` | the same; each of its statements is a transaction |
| `pub actor clerk`, `on new(..)` | `clerk_new(..) -> Ref<DATABASE.MODULE.clerk>` |
| its `pub event e(..)` | a method of `DATABASE.MODULE.clerk`; it waits for the step and gives its `reply`, as `call` does |
| its `pub fn f(..)` | a method that asks, as `ask` does |

- **An actor's reference is its uuid**, in the first 16 bytes of the 32, and a mark that it is one in the others. It has a keyed hash in it already, so nobody guesses one. Unlike the ADR's references it outlives the session, and its release does nothing.
- **Who calls** is told by the client's certificate: `hostssl shop robot 10.0.0.0/8 cert` in `pg_hba.conf`, the role is the certificate's CN, as in PostgreSQL. This needs QUIC, the only transport of HRPC's that hands the certificate over. `tcp://` is for `trust` lines, a machine's own programs. Passwords are not taken.
- `reeve.Error` has what an error of SQL has: `kind`, `message`, `sqlstate`, `detail`, `hint`, `data`.
- `describe` tells a role of what it may call, and of nothing else.
- A schema's fields get their codes in order. A field put between others gives those behind it new codes, and a client with generated code reads nonsense. So a definition that changes the codes of an open schema has a note: new fields go to the end.

**A long job** is why the other direction matters. A training of an hour is not a call of an hour:

```
do start(job: int) retry 3 { gpu.submit(@{key: ${action.id}, job: $job, tell: ${self}}); }
on done(job, result) { .. }          // pub event done: the machine with the GPU sends it
```

`self` goes as a `Ref`, and the service calls `done` on it when it has finished. Between the two nobody waits, and either side may be started anew.

### SV5 in detail

*Written 2026-12-28, before the code; brought up to it the same day.*

**Two parts.** The SQL engine says what a module is as an interface, and answers a command with a reply, as documents; it knows no network (`memoria/sql/module_service.hpp`, `lib/reeve/served.cpp`). It is the mirror of `ServicePeer`, so a test puts the two together in one process, and a module of one database is called by another without HRPC. msqld puts HRPC and the logins on it (`msqld/served.cpp`).

**A call is what an action's try is**: a statement of a session, in which the machine of Reeve runs the function with the values of the command. It is not made into a text of SQL and back. So a task's value is not lost, as `CALL` loses it, and a time or bytes within an `any` stay what they are. The rights are those of the SQL function of the same name, asked by the same code: `USAGE` of the schema, `EXECUTE` of the function. What V6 says is kept by its test, not by the way it goes.

**The interface.** Its name is `DATABASE.MODULE`; bytes of a database's name that are not `A-Z a-z 0-9 _ -` are written `%XX`, a dot too. All else in the description is named by the module alone, `shop.Order`, and the commands' codes are of `shop::order`: the commands and replies of a module are the same documents in each database that has it.

| Reeve | In the interface |
|---|---|
| `bool`, `int`, `bigint`, `float`, `text`, `bytes` | `bool`, `i32`, `i64`, `f64`, `&str`, `&[u8]` |
| `numeric`, `date`, `time`, `timestamp`, `timestamptz`, `interval`, `uuid` | `&str`, SQL's text of it, read as SQL reads it |
| `T?`, `[T]` | `Option<T>`, `WSeq<T>` |
| a schema | the same; its code is the FNV hash of `shop::Order` under a category of ours, its fields' keys their places |
| an open schema (`..`), a schema of more than 52 fields, `any`, no type given, a `relation` that is returned | `WAny` |
| `actor` | `Ref<dyn reeve.Actor>` |
| `-> [Schema]`, the schema closed | `rows: Out<Schema>` (`out`, if a parameter is called `rows`), and the result has nothing |

The interface has also what SQL has for the module's actors: `clerk_new`, which gives a `Ref<dyn shop.clerk>`, `clerk_go(actor, ..)`, which sends an event and waits for nothing, and `clerk_sum(actor, ..)`. An actor's own events and functions are an interface of its own in the same description, `shop.clerk`, with the codes of `shop::clerk::go`: there an event waits for the actor's step and gives what it replied with, and a function asks its state. This interface is left out where its name would be the module's own, a module `x` with an actor `y` in a database `x` that has a module `y`. A schema `Error` of a module that is called `reeve` is an `any`, since `reeve.Error` is taken.

The description is made for a role: it has the functions that this role may `EXECUTE`, and there is none, `DENIED`, if the schema is closed to it.

What SQL has no function for, a function with a `relation` or a `fn` as a parameter, is not in the interface either, nor is one of more than 52 parameters. A time as `&str` is not what section 5 advises for an interface that is written by hand: here both ends are SQL's, the text is exact, and a program gives a `timestamptz` where a `&str` is wanted as it is. When Logos has types for these (Q7), they take their place.

**The answer** of each method is `Result<T, reeve.Error>`, `Error` a schema with `kind`, `message`, `sqlstate`, `detail`, `hint`, `data`, and `partly`: it is true if the call has failed and something of it stays, a task's earlier transaction or an answer that a service gave it. Reeve on the other side raises this error with the kind, the message and the data that it had, and `failed` of a `once` depends on `partly`. For a client of SQL it is a `P0001` whatever its kind, as nothing of this database went wrong. The kinds `unavailable`, `no_answer` and `bad_answer` speak of the caller's own way to a service; such an error of the other side comes as `service_error`, with the whole in its `data`.

**Rows** are read to the end, made into messages, and the transaction is ended, before the first goes out. So nothing of the database is held for a slow reader, and whoever got a row got one that is committed. They have 1 GiB at most, as an `In<T>` has.

**Does the caller know the interface that there is?** A module changes while sessions with it are open, which a service of SV3 does not. So a call's `metadata` has the digest of the description that its command was made by. If the server has another one for this role, it answers `CHANGED`, a new error of HRPC's, and has done nothing; the calling msqld asks for the description and makes the command again, as it does for a new session; the same for a method that sends rows, which hears of it instead of the first one. A module that changes at each question is `unavailable` after four. Clients made by `logos-idl` send no digest: for them a schema's note has to do (below), and a command that is not what the interface says is an error, `22023`.

**Actors.** The 32 bytes of a `Ref` are the uuid, 8 bytes that are the mark of the database's actors, and 8 that say that it is an actor of Reeve. The mark is made of their key, so a copy of a database with its actors' files answers for the same actors, as it does over SQL, and no name of a database is in it. `clerk_new` gives one. A call goes to these 32 bytes as its endpoint; its command says which event or function it is. The event is given to an actor of that kind only.

An actor that a program gives where a `Ref` is wanted, `self` first of all, goes as such 32 bytes. A `Ref` that comes back to the same database, as an argument of type `actor` or in an answer, is the actor again. One of another database or of another service is refused as before, `0A000`: a value that can be called is SV6.

**Who calls.** The first of these that there is:

1. the CN of the certificate that TLS has checked (`--tls-ca FILE`, whose clients all have to have one);
2. the `user` in the call's `metadata`. A user mapping has the option `user` for it, as `postgres_fdw`'s has. If there is a certificate too, they have to be equal.

A login is one of a session of HRPC with a database: `pg_hba.conf` is asked once, with the address, the role and the database; then a place in the `CONNECTION LIMIT`s is taken till the session ends. `cert` means that the CN is the role; `trust` and `reject` are what they are; a line that wants a password refuses, and says that HRPC takes none. A certificate whose subject has not one CN is nobody's. Without a file a checked certificate is enough, and so is what is enough over PostgreSQL's port, where no password is set for the role. That the role is there, may log in and may connect is asked at each call. A refusal is `DENIED`, a new error of HRPC's, `unavailable` for the caller: nothing was done.

`cert` is a method of `pg_hba.conf` now, if `--tls-ca` is given; it takes no `map`, as the CN is the role and no other name for it is made. On PostgreSQL's port nobody is asked for a certificate yet, and such a line refuses, as PostgreSQL does with a client that has none.

**Sessions of the database.** To make one takes 11 thousand instructions, but it compiles each module that it uses: 10 million for one of a hundred functions. So sessions stay, by database and role, on the database's thread, and take one call after another, each in a fiber of its own. What a call leaves in one, a setting, a prepared statement, a cursor, a lock of the session, a sequence's `currval`, is taken away after it (`Database::begin_anew`). One with a temporary table or a `LISTEN`, or whose call was cancelled, is thrown away; so is one whose role or database has other settings (`ALTER ROLE .. SET`) by now. Five minutes without a call end it.

- `--hrpc-calls N` (32) run at once in a database. One that waits for a service or an actor gives its place back, as an action does. Others wait for a place, as long as their callers do.
- As many connections as `--max-connections`, counted apart from those of PostgreSQL's port. Where all places are taken, the connection that has been there longest without a login goes, and if all have logged in the new one is refused. After `--hrpc-login S` (60, PostgreSQL's `authentication_timeout`) one without a login is closed. A caller that begins a session and calls much later has to begin it again.
- The caller's cancel, its `timeout_ms` and the end of its session cancel the statement. The limit is watched 100 ms longer here than there, so that a caller that watches it too says that its time is over in its own words.
- `pg_stat_activity` shows a call as the session of its role, with `call of shop.order` as its query and `hrpc` as its `application_name`; a session that waits for the next one is `idle`. `pg_cancel_backend` and `pg_terminate_backend` end a call, and `DROP DATABASE .. WITH (FORCE)` those of its database.
- A stop of msqld takes no more calls, ends those that run, as it does with clients, and closes. One that has left nothing is refused, `REFUSED`, and may be made elsewhere. One of which something stays gets no answer, since none would be true: its connection breaks, and a `once` of the caller is `unknown`. Rows that a caller does not read are waited for one second, and then its connection is cut.

**`--hrpc-listen ADDRESS`**, `tcp://HOST:PORT` or `quic://HOST:PORT`, may be given more than once. `quic://` needs `--tls-cert` and `--tls-key`. As with `--listen`, an address that is not the machine's own needs a `pg_hba.conf` or `--trust`, or, for `quic://`, `--tls-ca`.

**What a definition says.** `CREATE OR REPLACE MODULE` has a notice if a schema of an open function has changed so that a client that knows the old one reads nonsense: a field's place, or its type, is another one. And `reeve_interface('shop')` gives the interface as a text, as `reeve_service` does for a service.

**Two things of SQL's that a service would suffer from**, found while this was written:

- `select shop.a_go(b, 5)`, `b` being an actor of another kind that has an event `go` too, gave it to `b`: the right on the function of one actor was enough for another. The message has the kind of actor now, and another one refuses it, `42809`.
- `select shop.total()`, which only reads, waited for a transaction of somebody else that writes, since each function of Reeve counted as one that may write. It is found out now which of them cannot, and one that cannot waits for nobody.

**How deep.** A document for a service, or of one, has 4096 arrays and documents in one another at most, HRPC's rule, and is refused above that, `54001`. (It was 1000 while the walks were on the system's stack: [heap-stack-design.md](heap-stack-design.md).) Before this limit a program that gave a service an array of 4095 arrays in one another ended its msqld: HRPC took a document that Writ does not copy for a mistake of its own. There it is an error now too.

**What it costs** (build/release, `instructions:u` of the whole process by `perf stat`, one client that asks one thing after another, so that the reactor's looking for events between the calls is in it): a call of `add(a: int, b: int)` over HRPC on TCP 316 thousand, of which about 40 thousand are the call's own by `perf record`, the rest is that looking; with a row that is written 1.53 million, as a commit takes 1.2; a thousand rows of two fields 19 million, 19 thousand a row. `select 1` over PostgreSQL's port is 141 thousand in the same way. `select shop.add(1, 2)` was 1.27 million and is 147 thousand, as a function that only reads takes no writer any more; one that writes costs what it did.

**Laws in tests** (`tests/unit/sql_reeve_served_test.cpp`; `ctest -R msqld.modules`, two msqld and `tests/msqld/client.cpp`): V6, each function of a module called by SQL and by its interface, results, errors, rights and what is in the tables compared; V1 to V5 with a module of another msqld as the service; a client in C++ that has nothing but the description that msqld gives, and that calls an actor by its `Ref` after both servers were started anew.

## 9. Tests and tools

- **`stub`** stays what it is. If the service's description is known, a test's calls are checked against it too, and the stub's answer: a test that passes because the stub is wrong is worse than none.
- **`reeve_try` and `run` undo what a piece did.** A letter cannot be undone, so a call of a service is an error there: "a call of `mail.send` cannot be undone, and there is no stub of it here". `stub` is allowed in a piece for this.
- **`reeve_steps`** has a kind `service`: the method, the request, the answer, the time.
- **`pg_stat_activity`** shows who waits for which service.
- **A replay** was left for this stage (reeve-design.md, 11.4). `reeve_steps` with the answers, and `stub`, give what it was for. It is not built (Q5).

## 10. Objects

A store, a snapshot and a container are to be objects of the same kind (user, 2026-12-28). In the VM a call goes to an `Object` that takes a command and gives a reply; one that is behind a session is the first, a module's stub the second, and one in the process can be the third. For it the containers have to serve commands, which is the ADR's row I8 on our side. It is not in ML6. What ML6 has to do for it is not to assume a session anywhere above that interface.

### SV6 in detail

*Written 2026-12-28, before the code; built the same day.* Code: `lib/reeve/objects.cpp` (how long one lives), `services.cpp` (`OfService`, `OfStub`), `wire.cpp`, `service_text.cpp` (chains); `msqld/services.cpp` (`Hold`, `give_back`); `release_command()` of `memoria/hrpc/interface.hpp`. Tests: `[objects]` of `tests/unit/sql_reeve_services_test.cpp`, the part `objects` of `services_test.py`, `ends` of `modules_test.py`.

**What a program sees.** A method whose result has a `Ref<dyn I>` gives an object there, a value with the methods of `I`:

```
task names(at: int) {
    let users = store.snapshot(@{at: $at}).users();
    for u in users.scan(@{from: 1}) { sql insert into seen values (${u.name}); }
    return users.find(@{id: 1});
}
```

A method of an object is called as one of the service is: one document, the same checks, errors, streams, `within`, `once`, and `reeve_steps`, where it is `store.Snapshot.users`. The transaction ends before it, and it can stand where a call of a service can, in a task or an action. A `Ref` may be anywhere in an answer, in an array, a document, a message of a stream, an `Err`.

An object is of the run that got it. It can be given to functions, kept in variables and documents, compared (`==`: the same object of the same service), and given back to the service that it is of, where a `Ref` of its interface is wanted. It cannot be stored, nor sent to an actor or to another service: `0A000`, with what can be done instead; and it is no value of SQL, `42804`. So an actor that works with an object over many steps keeps what it needs to ask for it again.

**Where an object lives.** By the ADR its 32 bytes are good in one session of HRPC, and the session's end releases it. SV3 hides sessions: a thread has one with a service, closes it after five minutes, and takes a new one when it breaks. So an object keeps hold of the session that it came by. Calls of it go there and nowhere else, and that session is not closed for idleness while a program has an object of it. If it breaks, or the service closes, the object is gone: `unavailable`, nothing was done, and `retry` begins the action anew, with a new object. A `ServicePeer` gives that hold with an answer and takes it with a call, without saying what it is; one in the same process has no use for it.

An actor of another msqld is a `Ref` too (SV5), and outlives sessions. Its last 8 bytes say what it is, so a call of it goes by whichever session there is. `shop.clerk_new(@{..})` gives an object now, with the events and functions of `shop.clerk`. An actor of the same database stays an actor. A module that gets the `Ref` of an actor of another database as an argument refuses it as before: 32 bytes do not say where that database is.

**Release.** The ADR's: `Release { count }`, code `0x0009000000000000`, sent to the object itself; the count is how often the `Ref` was received, since a service that gives the same object twice gives the same bytes and counts two. Here each `Ref` received is a value of its own and sends its own `Release`, so the count is always 1. It goes when the last value that has the object is gone, at the latest at the run's end, however that ends. A variable of a block that is over keeps its value till another one takes its place or its function ends; `s = null` lets go at once. A call that has gone keeps the objects in it till its answer, or its stream's end: over QUIC a `Release` could overtake it. Nobody waits for its answer, nor reads it. What is lost with a session needs none. A run has 10 000 objects at a time at most, `54000`. An actor of Memoria's is not released; msqld answers a `Release` of one with nothing done, as clients made by `logos-idl` send it.

In msqld (`services.cpp`) a session with objects that somebody has stays open past `--service-idle`, and is closed as any other when they are given back. Releases go one after another from a fiber of the session, 32 on the way at most. If none of them is answered for 10 s, the session is not trusted any more, as with a cancel. Some `Ref`s nobody can give back, since nobody has read them: the answer of a call that was cancelled, the rest of a stream that a loop has left, a document that does not fit the description. Then the session gets no new calls and is closed when its last object is given back, and the service lets go of all that it gave there.

**Which interface.** The description of the service has every interface that a `Ref` of it leads to (ADR, I2). An object's methods are looked for there, under the name in the type. If the service says `CHANGED`, the description is asked for again and the command made again, as in SV5. The check at a definition goes along a chain, `store.snapshot(..).users()`; an object in a variable is checked when it is called.

**Stubs.** A stub gives a document of functions where the method gives a `Ref`:

```
stub store { fn snapshot(q) { return @{users: fn() { return @{find: fn(k) { return "ann"; }}; }}; } }
```

If the description is known, the program gets an object: each call of it is checked against the interface and goes to the function of that name; a name that the interface does not have is the test's error, at once, and one that is missing is one when it is called. If not, the document is what it is, and `d.users()` calls its function already. So the program under test is the same (V1).

**Costs**, release build, 2026-12-28, instructions of the calling msqld over TCP on one machine, its thread's turning while it waits among them, the least of five runs:

| | |
|---|---|
| `bank.balance(@{account: "abc"})`, whose description has no object | 123 thousand, before SV6 120 thousand; runs differ by up to 29 thousand |
| `talk.tell(..)`, a stream of 100 messages | 1.87 million, before 1.97 |
| `s.at()` of an object that is kept | 115 thousand |
| `store.snapshot(@{at: 5})`, given back at once | 141 thousand |
| `store.snapshot(@{at: 5}).users().find(@{id: 1})`: three calls, two objects given back | 421 thousand |

**What stays so:** a method that is called `push` cannot be called on an object in a variable, `x.push(..)` being the language's own.

**Not here:** the ADR's pipelines (I7), a chain in one round trip. Each call of a chain is a request of its own. A chain could become a pipeline without a change of the language, but its steps that ran keep their effects and the reply does not say which failed, so that a `once` would know less than it does now.

**Laws in tests:** V1 with objects, by stubs and by the service of the tests, whose interface `Store` counts what it has given and what was released. And a new one:

- **V9.** When a run has ended, in any way, the service has as many releases as it gave `Ref`s, or the session is gone. No call goes to an object after its release.

## 11. Laws

- **V1.** A program does the same with a service as with a stub that gives the same answers.
- **V2.** `failed` means that no service was asked to do it, or that it said no. Tried by a service that breaks off at each message of the protocol.
- **V3.** While a call waits, others write to the database, and as many actions run as before.
- **V4.** The command that Reeve sends is the one that a client made by `logos-idl --cxx` sends, equal as a document.
- **V5.** Whatever a service answers, too much, too little, damaged, never or for ever, its caller gets an error or waits to its limit, and nobody else notices.
- **V6.** A module's function gives by HRPC what it gives by SQL: the result, the rights, the errors, and what is committed.
- **V7.** A cancel ends a wait at once (within 50 ms), and the service is told.
- **V8.** What a loop gets is the beginning of what the service sent, in its order, and a loop that ends without an error got all of it. The same holds for a service that reads an `In<T>`.
- **V9.** An object is released as often as it was given, and not used after that (SV6).

**Costs to be stated:** a call from a task to a service on the same machine (HRPC's own round trip is 7.5 us over TCP); the memory of an action that waits, and 1000 of them; statements that call no service have to cost what they did, as the call's path is apart.

## 12. Steps

Each leaves the suite green and brings its part of the documents and of `examples/reeve`.

1. **SV1. The catalog**, built. `CREATE`, `ALTER`, `DROP SERVER` and `USER MAPPING`, `GRANT .. ON FOREIGN SERVER` and on the wrapper, the relations, pg_dump and back.
2. **SV2. Descriptions and values**, built. The reader of a description, the checks at a definition and before a call, values both ways, `reeve_methods`; calls to a service in the same process; `explain(about: "mail")` of `msql --mcp`. V1, V4.
3. **SV3. Calls**, built. Sessions of a thread, waiting with a limit and a cancel, errors, `once`; places for actions; the kind `service` of `reeve_steps`; `ctest -R msqld.services` with a service program of the tests. V2, V3, V5, V7.
4. **SV4. Streams**, out and in, built. V8, and V1, V5, V7 with streams.
5. **SV5. A module as a service**, built. `--hrpc-listen`, certificates in `pg_hba.conf`, descriptions of modules, actors as references. Two msqld that call each other. V6.
6. **SV6. Objects**, built: a `Ref` that a service gives is a value with methods, `store.snapshot(..).users().find(1)`; it lives as long as the run, and is released with it.

After SV3 services can be used; SV4 to SV6 do not depend on each other. Then rounds of hostile testing, as with the actors.

## 13. Questions, and the answers

The user took all recommendations (2026-12-28).

- **Q1.** A service is a foreign server; there is no `CREATE SERVICE`.
- **Q2.** A module is served without a statement of its own, once `--hrpc-listen` is given and the rights allow it.
- **Q3.** Certificates only, for those who call us, and in files for those whom we call. Tokens can be added as an option of the mapping when a service wants them.
- **Q4.** A small Python library for those who write services, over our C++ library: after SV3, apart from ML6. Until then a service is a C++ program, or a module of another msqld after SV5.
- **Q5.** No replay (section 9).
- **Q6.** Memoria's HRPC, version 2, is the right one, since it has the transports, the flow control and the graceful end; Logos's follows it, and moves its schemas in SESSION_START to a field of their own.
- **Q7.** Logos is asked for types for decimals, times and uuids, as money and time are in every second service. ML6 does not wait for them.
