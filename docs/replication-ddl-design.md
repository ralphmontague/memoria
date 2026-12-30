# DDL on several servers

Status: 2026-12-30, approved; the questions of section 11 are decided; all steps are built, RD-c and RD-d as MC-a to MC-d of [msqld-copies-design.md](msqld-copies-design.md). The first part of RP6 of [replication-design.md](replication-design.md); it answers Q4 there: what each DDL statement of msqld writes, and which commands carry it to the other servers.

Decided before **(user)**: an entry of msqld's log has the changes of one transaction, rows as deltas and commands far below SQL, mixed; what is not deterministic is computed once, on the leader; all databases of a msqld are one group.

## 1. What was found

1. **Everything a statement writes goes through a few operations of `Storage`.** The objects' documents are written in four places, containers are made and dropped in some twenty, all of them in `lib/storage`. So the commands are taken there, and not from the statements. A new statement needs nothing of its own.
2. **No DDL statement needs an expression to be evaluated on another server.** Where a table is written anew, each new column is an old one, a constant, or values that the leader has computed anyway. So DDL does not wait for the answer about floating numbers (Q5).
3. **Statements on whole databases have to be confirmed first and done after.** They make, rename and remove files, and `go_back()` can't take that back.
4. **A follower has to read its catalog again after DDL.** That takes 26 ms with 1,000 tables, where the leader takes 4 ms for the whole statement.

## 2. What a database consists of

| In the store | Written by | Sent as |
|---|---|---|
| `Objects`: a document for each object, by RID | `add_object`, `obj_update`, `remove_object`, the OID counter in `assign_keys` | the document |
| `Names`, `Depends`: an object by its name, who refers to it | the same, and a few statements themselves | nothing: they follow from the documents (section 4) |
| the rows of a table: a heap, or a tree by the primary key | `put_row`, `append`, `remove`, `truncate`, `rebuild` | rows, or a command |
| a table's large values | the same, when a row is encoded | nothing: they are in the rows |
| indexes, GIN too | the same, and `index_fill` | nothing, or "fill this index"; the keys of one whose keys are computed |
| a sequence's state, a heap of one row | `seq_flush` | the state |
| the outbox of messages to actors | `put_outbox`, `forget_outbox` | the values |
| the state of the incremental views' circuit | `put_view_state` | nothing (section 7) |

The session's store has the temporary relations. It is another store and is not sent. Each operation knows already which of the two it writes.

Outside of the store there are the files of the databases, the directories of their actors, and the system database, which is a store of the same kind.

`ChangeListener` is not enough as a source, though replication-design.md said so. It is not told of rows that DDL writes anew, of documents, containers, sequences and the outbox, and a TRUNCATE tells it each row. So the source is a recorder of its own in `Storage::Impl`, called by the operations above. Without a group it is a null pointer.

## 3. The commands

| Command | What it has |
|---|---|
| **objects** | for each: the RID, and the document or that it is gone |
| **make container** | its number, its kind: heap, tree by key, index |
| **drop container** | its number |
| **put row** | the table's RID, the row's RID, the row |
| **change rows**, **drop rows** | the table's RID, the columns; RIDs and values |
| **append rows** | the table's RID, the first RID, the rows |
| **empty table** | the table's RID |
| **fill index** | the table's RID, the index's container |
| **index keys** | the index's container, the keys that come and go; of an index whose keys are computed (section 4) |
| **skip RIDs** | a heap's container, its next RID |
| **keep rows**, **rows anew**, **values** | "write table anew", below |
| **check** | a number of the rows as they were |
| **set sequence** | the sequence's container, the last value, whether it was given |
| **put value**, **drop values** | of the outbox: a number and the bytes, or up to which number |
| **make**, **drop**, **rename database** | section 6 |

### Rows by what changed (RD-e, 2026-12-30)

**Changed and removed rows come in runs.** Rows of one table that are changed one after another where they are, in the same columns, are one command: the table, the columns, then for each row the distance of its RID from the one before and the values of these columns. A row in which fewer of them changed goes with the run. Removed rows are one command likewise. The recorder finds the runs itself, so it does not matter which statement made them, and a single row is a run of one. "Changed" is of the bytes: 1.0 made 1.00 is a change. A row whose key moves it (a clustered table) is removed and put.

**"Write table anew"** is three commands. The containers and the documents go as before, only the rows do not:

| Command | What it has | What a follower does |
|---|---|---|
| **keep rows** | the table's RID | reads the table's rows into memory, before their container goes, as the leader does |
| **rows anew** | the table's RID, how many rows, for each column of now the old column that it is, or that its values come | writes the rows, if no column has values |
| **values** | how many rows, at most 1,024; of each column with values whether it has one for all of these rows; that one, or one a row | writes these rows |

The leader finds out by itself where a column comes from: it compares the rows as they are with the rows as they were, so the code of an ALTER TABLE says nothing and can say nothing wrong. A column whose values all stayed comes from the old one, also under another type that is written alike (integer as bigint, varchar as text). A DEFAULT that is one value is a few bytes for each 1,024 rows. A table without rows has none of the three.

**What a copy had is compared.** Only changed columns come, so a copy that differs in another one would go on for ever. The leader makes a number of what the transaction read of the rows that it changed or removed, each row as it was, and in a table written anew of the RIDs and the columns that came from old ones. It goes last (**check**). A follower makes the same number of its own rows. If they differ its copy stops, and it gets the database from the leader ([msqld-copies-design.md](msqld-copies-design.md), section 16). Rows that nobody touches are not compared.

**Where the columns come from** in "write table anew":

| Source | For |
|---|---|
| an old column | what stays as it is: DROP COLUMN, a new or a dropped key, another order of the columns |
| a constant | ADD COLUMN with a DEFAULT that has one value for the statement |
| a column of values, in the order of the rows | a DEFAULT with `random()`, another type, a generated column, changed values of an enum or a composite type |

An expression as a fourth source would save the values of an ALTER COLUMN TYPE. It would need rule 3 of replication-design.md and the answer to Q5. So there is none, and the values are sent **(user, QD2)**.

**A command of a higher level silences those below it.** `rebuild` drops the old containers, makes new ones and writes the rows. The containers are told as anywhere; the rows it writes are not, "rows anew" says them.

**The order** is that of the leader, with two rules:

- A document that was changed is sent before the next command that needs it, and at the latest at the commit. A statement often writes one document several times, and only the last form is sent. All documents that wait are one command: the names that go are dropped first, since one object may take the name that another had.
- "Fill index" comes after the document that names the index. The leader does it the other way round, which makes no difference, since no row changes in between.

**ROLLBACK TO SAVEPOINT is sent as what it does.** An OLTP store undoes rows by writing them back, and a row that was deleted comes back with another RID. Cutting the end off what was recorded would miss that. Documents are never undone within a transaction: DDL after a savepoint can't be rolled back to it (0A000).

**Pieces.** A transaction is sent in pieces of a bounded size as it runs. A message of HRPC has at most 256 MiB, and an entry larger than that is never confirmed ([replication-review.md](replication-review.md)). The bound is in bytes: a row may be larger than a piece and then goes on in the next one.

*Built (RD-b).* `lib/storage/commands.hpp` has the commands' bytes, the recorder and `CommandSink`, who is given the pieces. A transaction is a run of commands, each with its length before it, and is cut into pieces at any byte. The recorder is made with the writer if the database has a sink (`Storage::tell`), and `Storage::Impl` calls it where it makes or drops a container and where it writes a document, a row, an index's computed keys, a sequence's state or the outbox. An error of the sink fails the transaction, also when a savepoint has caught it in between.

## 4. Applying them

A follower applies the pieces in one write transaction, and commits it with the last one.

**`Names` and `Depends` follow from the document**: the name with its schema and kind, the references and what the trees name. The follower takes out what the old document had and puts in what the new one has.

*Built (RD-a).* `Storage::Impl::put_derived` takes an object's old document and its new one and writes the difference to `Names` and `Depends`. Nothing else writes to them. `save()` reads the old document from the store itself, so it does not matter how the new one was made. A follower calls the same function.

Before that `save()` brought `Depends` up to date for the names in the trees only, and each statement that changed a name or a reference wrote the keys itself. ATTACH and DETACH PARTITION did not. After an ATTACH `Depends` lacked the new parent, and after a DETACH it kept the old one.

A store written before RD-a may still have such keys. A change of the document does not heal them, since only the difference is written. A database that enters a group gets both containers written anew from its documents (RD-c).

**Containers have the leader's numbers.** They are in the documents. A server that becomes the leader counts on from the largest number in its catalog, as after an open.

**RIDs are the leader's.** The heap's counter is set forward where RIDs were skipped, as `rebuild` does today. It is a part of the contents: a new leader must not give a RID again that a client has seen.

**Nothing is checked again.** Unique keys, CHECKs, foreign keys, triggers, rights: the leader did that. Incremental views' keeper is not told; the rows of such views come as rows.

**An index on columns is computed on each server.** An index whose keys are computed gets them from the leader, by "index keys": one on an expression or with a WHERE, one with NULLS NOT DISTINCT, a GIN on an expression *(changed in RD-b)*. Before that it was to be computed as well, with each server's functions. But a function of a user has its session around it: its settings, its search path, temporary objects that it may use. A follower has none of them, and the function could give something else there or fail. So a follower runs no function of a user at all. The price is the bytes of these keys. It is highest for a full text search on `to_tsvector(..)`: all the row's words. A generated column of `tsvector` with an index on it costs less, since the column is in the row and the index is computed.

*Built (RD-b).* `lib/storage/follower.hpp`. The follower writes by the leader's functions, `put_row`, `append`, `remove`, `truncate`, `index_fill`, with a mark in the session that nothing is to be checked or told. It compares the RIDs that it gives with those that came. If a command is damaged, or does not fit the contents, the transaction is dropped and the follower takes no other one: the copy has to be made anew.

**The catalog.** Rows need the definition of their table, so a changed document has to be read before the next row of its table, and sessions on the follower need the new catalog after the commit. `load()` reads all of it:

| Tables | `load()` | a CREATE TABLE on the leader |
|---|---|---|
| 100 | 1 ms | 3 ms |
| 1,000 | 26 ms | 4 ms |
| 5,000 | 190 ms | 14 ms |

(msqld, release, `--no-sync`, files in memory; `load()` is the time of a start less that of a start with an empty database.)

A follower that takes entries as they come reads the catalog once for several of them. A migration of 200 statements on 1,000 tables is then 5 s of work at worst, and it delays that database only.

*Built (RD-f, 2026-12-30).* A follower reads again only what the changed documents have to do with, `load(only)`:

1. the objects whose documents changed;
2. what they are a part of in the catalog: the table (or view) of an index, a foreign key, a trigger or a policy, the tables with a column whose default is `nextval` of the sequence, and the other way round;
3. everything that `Depends` leads to from these, and from what was found so.

These are taken out of the catalog and read as at a start, the others stay as they are. A changed table brings its indexes, views, functions of its row and the tables that refer to it, but not the tables that it refers to. All is read when the objects are more than a quarter of the catalog and more than 64, and when something changed that others find by its name and not by `Depends`: a schema, a type or a collation that was there before, a role, an extension, a server. So is the first time after the server began to follow: the statements that it ran while it led left a catalog with other texts here and there.

A build with assertions reads all of it as well and compares the two as text, so all tests with a mirror check it.

What a statement costs (`benchmarks/commands_bench`, release, thousands of instructions for a statement; tables of few columns, one changes):

| | the leader | a follower that reads all | a follower now |
|---|---|---|---|
| 100 tables: CREATE TABLE | 2,399 | 13,880 | 1,425 |
| ALTER TABLE | 2,373 | 15,178 | 1,452 |
| DROP TABLE | 2,235 | 13,920 | 1,307 |
| 1,000 tables: CREATE TABLE | 16,059 | 168,705 | 8,983 |
| ALTER TABLE | 15,987 | 170,689 | 8,957 |
| DROP TABLE | 16,636 | 168,596 | 8,874 |

Both sides still grow with the number of tables; where that goes is not looked at yet.

## 5. The statements

"Documents" are "put object" and "drop object".

### Documents only

| Statement | Whose documents |
|---|---|
| CREATE, ALTER, DROP of VIEW, FUNCTION, PROCEDURE, MODULE, TRIGGER, POLICY, COLLATION, EXTENSION, TEXT SEARCH .., SERVER, USER MAPPING, DOMAIN | its own; a VIEW with INSTEAD OF triggers theirs too |
| CREATE, DROP SCHEMA | its own; with elements or CASCADE those of the statements inside |
| CREATE TYPE, DROP TYPE, ALTER TYPE .. ADD VALUE | its own |
| ALTER .. RENAME; SET SCHEMA, where msqld has it (functions, collations, text search, extensions) | its own, and of all whose text names it: views, function bodies, indexes, policies, WHEN |
| ALTER .. OWNER, GRANT, REVOKE, COMMENT ON, ALTER DEFAULT PRIVILEGES | the object's; the database's for the defaults |
| CREATE, ALTER, DROP ROLE, GRANT role, ALTER DATABASE .. SET, OWNER | in the system database |
| REASSIGN OWNED, DROP OWNED | of all that the role has in this database, and in the system database |
| ALTER TABLE: DEFAULT, NOT NULL, CHECK, foreign keys, VALIDATE, ENABLE and DISABLE, options, RENAME COLUMN, ADD COLUMN without a value | the table's, and of what names the column. The rows are read on the leader and not written |
| ALTER TABLE .. ADD CONSTRAINT .. USING INDEX | the table's, the index's goes, its container stays; a table clustered by the new key is written anew |

### Containers and rows

| Statement | Commands besides the documents |
|---|---|
| CREATE TABLE | a container for the rows, one for each unique key, one for each sequence of a `serial` or an identity, with its state |
| CREATE TABLE AS, SELECT INTO, CREATE MATERIALIZED VIEW | the same, then append rows |
| CREATE SEQUENCE; ALTER SEQUENCE .. RESTART | a container; the state |
| CREATE INDEX | a container, fill index; for a partitioned table in each leaf |
| ALTER TABLE .. ADD COLUMN with a value, DROP COLUMN, ALTER COLUMN TYPE, SET EXPRESSION, ADD and DROP of PRIMARY KEY and UNIQUE | write table anew; its indexes are filled with it |
| ATTACH, DETACH PARTITION | containers for keys that come, fill index, drop containers of keys that go; write table anew if its columns have another order |
| ALTER TYPE .. RENAME VALUE; ADD, DROP, ALTER ATTRIBUTE | write table anew, for each table with values of the type |
| TRUNCATE | empty table; RESTART IDENTITY the sequences' states |
| REFRESH MATERIALIZED VIEW, CONCURRENTLY too | empty table, append rows; of an incremental view its changed rows |
| DROP TABLE, INDEX, SEQUENCE, MATERIALIZED VIEW | drop container |

With a new primary key of one integer column the table becomes a tree by that key, and the rows get other RIDs, their keys. The follower sees that from the document.

### Nothing

LOCK TABLE, VACUUM, ANALYZE, REINDEX, CHECKPOINT, SET, DISCARD, PREPARE, LISTEN: they write nothing in the store, or belong to the session. PREPARE TRANSACTION never prepares.

NOTIFY reaches the sessions of its own server. PostgreSQL does the same: a standby refuses LISTEN. A follower refuses it as well **(user, QD4)**, since a session there would wait for ever.

DO, CALL and functions are the statements inside them.

### What the leader decides

| What | Where it is |
|---|---|
| RIDs of objects and of rows, containers' numbers | in the commands |
| OIDs, of constraints and row types too, and their counter | in the documents |
| owner, rights by default, the password's salt, what a service said of its interface | in the documents |
| the results of queries, DEFAULT, `now()`, `random()` | in rows, constants and columns of values |

### What it is worth

A table of 1,000,000 rows of 60 bytes, msqld as above:

| Statement | Time, ms |
|---|---|
| ADD COLUMN .. DEFAULT 7 | 720 |
| ALTER COLUMN TYPE | 790 |
| DROP COLUMN | 550 |
| CREATE INDEX | 530 |
| CREATE TABLE AS | 670 |
| TRUNCATE | 60 |
| for comparison: UPDATE of all rows | 2,690 |

Appending the rows takes a follower as long as computing them anew. So "write table anew" does not save time, it saves some 60 MB in the log and to each server. The statement can begin as append rows, which has to be there for CREATE TABLE AS anyway, and get its command later. "Empty table" and "fill index" are needed from the start: without them a TRUNCATE sends each row, and there is no other way for an index.

## 6. Statements on databases

A leader of msqld commits first and gets the confirmation after. For CREATE, DROP and ALTER DATABASE .. RENAME that is wrong: a leader that is deposed has made or removed a file, and its store can't take that back. For DROP the data would be gone.

**These statements are confirmed first and done after, on every server, the leader too (user, QD1).** They can't run in a transaction block, so nothing else is in their transaction.

| Command | What it has | What a server does |
|---|---|---|
| make database | its OID, its name, its locale; the template and the last entry of it; the owner and the other attributes | makes the file aside, or copies its own template when that has come to the entry; gives it the OID; renames it in |
| drop database | its OID | ends the sessions there, removes the file and the actors' directory |
| rename database | its OID, the new name | the same with both names |

- The leader checks before it writes the entry: the name is free, the template has no sessions, the rights. It holds `ddl_` until the statement is done.
- Doing it twice gives the same, since a server may stop in the middle. `NAME.mdb.new` and `recover_actors()` are there for this.
- If a server can't do it, because its disk is full, that database stops on this server and is taken from the leader later. The statement has succeeded when the leader has done it.
- The locale is in the command, because `--locale` may differ from server to server.
- On a follower the sessions of a dropped database are ended also without FORCE: the leader could not know of them.

**Actors.** The directory `NAME.actors` has groups of its own, one a shard. They begin and end with the database. How msqld makes them is not in RP6.

## 7. A follower besides the store

- **A transaction of two databases**, the system database and another one, is one entry. Today it commits in two phases, and the database's document keeps the mark. With the log that is not needed: each store keeps the place of its last transaction, and what one of them lacks after a crash comes from the log. A store in a group commits without the two phases **(user, QD5)**. The mark is of one server and is left out of the document that is sent.
- **How far a store is** goes with each commit, in the superblock, which each commit writes. A document would cost a leaf and the path to it, for each commit. It is the transaction's place, the term of its leader and its number in the database. The index of its entry would not do, since the leader commits before there is one. [msqld-copies-design.md](msqld-copies-design.md), section 2.
- **Incremental views.** Their rows come as rows, and `tick()` runs on the leader only. The state of the circuit is not sent. It would not be accepted: it has marks of the tables' root blocks, which are other blocks on each server. The first write after a change of the leader fills the circuit from the tables **(user, QD3)**. For the views in [sql-datalog-views-design.md](sql-datalog-views-design.md), section 17, with 100,000 rows that is 140 M to 730 M instructions, for the largest 13,600 M. A mark of the contents would avoid it. That is a step of its own.
- **Plans** are bound to the version of the catalog and are made again after it changes, as today.
- **`changes_of`** on a follower could be told by the same rows. Not in RP6.
- **The kind of store.** Databases with `--store swmr` or `memory` can't be in a group; msqld refuses to start.

## 8. Same build, same libraries

Catalog documents and rows are the same bytes for the same build of msqld. Two libraries come from the system: ICU gives the order of texts in a collation, and `libm` the values of functions. Indexes have ICU's keys. An index that is computed where it is used is right in any case, but a state taken from another server is a copy of blocks, with that server's keys.

*Recommended:* servers of a group tell each other the version of Memoria, the format of the catalog and the version of ICU, and one that differs is not taken into the group. How a group takes a new version is Q6 of replication-design.md.

- **The clock of the views** is a server's own. "Time does not go back" (T2 in [sql-views-time-design.md](sql-views-time-design.md)) holds on one server. After a change of the leader the views' time may go back by the difference of two clocks. The views are right for the time that they say.

## 9. Laws

- **RD1. All of it.** After each transaction the contents of the follower's containers are equal to the leader's: documents (without the mark of two phases), names, dependencies, rows with their RIDs, large values, indexes, sequences, the outbox, the heaps' counters. This is RL3 for msqld. The circuit's state is not compared.
- **RD2. Names and dependencies follow from the documents**, on the leader too, and a document refers to objects that are there. Builds with assertions check it before each commit that changed the catalog and end the process where it is broken (`derived_diff`; a catalog of more than 500 objects not each time). So all SQL tests check it.
- **RD3. Another way, the same contents.** "Write table anew" and append rows leave the same. This is RL11 for DDL.
- **RD4. Nothing goes past the recorder.** A write to a container of the database outside of a recorded operation ends the process in builds with assertions.
- **RD5. A new leader goes on.** After a change of the leader each statement of the SQL tests gives what it gives on one server: OIDs, RIDs and containers' numbers do not come twice.
- **RD6. A statement on a database is done or not**, with a crash of any server between any two changes of a name.

RD4 needs no check of its own: what goes past the recorder is a difference that RD1 finds.

RD1, RD2 and RD5 are checked by running all of msqld's SQL tests with a recorder and a second store in the same process, comparing after each transaction. No network is needed for that. RD5 is the same tests with the two stores changing places in between.

*Built (RD-b).* `lib/storage/mirror.cpp`, in builds with assertions. With `MEMORIA_SQL_MIRROR=1` each OLTP database gets a second store in the same process, which follows it by pieces of 1,009 bytes and is compared with it before the commits; a large one not before each. The process ends where the two differ and says at which container and entry. With `swap` the two also change places after every third commit. `ctest -L mirror` runs so: the SQL unit tests, all inputs of `tests/pgdiff`, and `changes_of` in msqld with several writers. The tests of incremental views do not run with `swap`: they look at the circuit's state and at the clock, which are a server's own. `tests/unit/sql_follower_test.cpp` has the rest: damage at each byte, transactions that end otherwise, a refused piece.

What the mirror found: five old errors in the catalog, three of which left a database that could not be opened again; and one in the order of a commit. A commit got its number only after the session's temporary store had committed too. If another session ran in between, its consistency point showed the commit under the number before, and `changes_of` told of the same rows once more. The number is given at once now.

## 10. Steps

1. **RD-a.** *Built.* `Names` and `Depends` are written in one place, and RD2 is checked (`tests/unit/sql_catalog_keys_test.cpp`). The check also found that DROP SCHEMA left the collations of the schema in the catalog; they go with it now.
2. **RD-b.** *Built.* The recorder, all commands but "write table anew" and those of databases, their bytes; applying them to a second store in the same process. RD1, RD4, RD5. `load()` for the catalog.
3. **RD-c.** `Names` and `Depends` written anew when a database enters a group. The log and the group in msqld with one follower: the leader ahead of the confirmation (RP5), pieces, the index of the last entry, databases side by side (RL12), a follower's sessions read only.
4. **RD-d.** Statements on databases, the system database, a state for another server. RD6.
5. **RD-e.** *Built.* "Write table anew", changed and removed rows by what changed, what a copy had compared (section 3, "Rows by what changed"). RD3: `tests/unit/sql_follower_test.cpp`, "a table written anew", and all of `ctest -L mirror`.
6. **RD-f.** *Built.* Single objects of the catalog read again in place of `load()` (section 4).

To measure: a commit of one row with and without the recorder, in instructions; the bytes of an entry against those of its rows; a migration of 200 statements on 1,000 tables, on the leader and until the follower has it.

## 11. Decided

All on 2026-12-29 **(user)**.

- **QD1. Statements on databases are confirmed first and done after**, on every server (section 6).
- **QD2. An expression is not a source of a column; values are sent** (section 3). The price is the bytes of the changed columns in an ALTER COLUMN TYPE.
- **QD3. The state of the incremental views' circuit is not sent; a new leader fills it** (section 7). The price is a slow first write after a change of the leader.
- **QD4. LISTEN on a follower is refused**, as in PostgreSQL (section 5).
- **QD5. A database and the system database do not commit in two phases in a group; the log takes their place** (section 7).
