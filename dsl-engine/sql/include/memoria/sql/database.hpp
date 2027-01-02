// Copyright 2026 Ralph Montague
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The SQL engine's API (docs/sql-engine-design.md, 6.1): a database over a
// Memoria store, prepared statements stepped row by row, as SQLite's.
//
//   auto db = *Database::open();
//   db.exec("CREATE TABLE t(a integer, b text)");
//   auto st = *db.prepare("SELECT a, b FROM t WHERE a > $1");
//   st.bind(1, Value::of_int(TypeId::int4, 10));
//   while (*st.step()) { ... st.column(0) ... }
//
// Errors are Expected's: the message is PostgreSQL's where it defines one,
// ending with "(SQLSTATE xxxxx)"; sqlstate() reads the code back.

#pragma once

#include <memoria/sql/plan_budget.hpp>
#include <memoria/sql/service_peer.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/statement_types.hpp>
#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>

#include <atomic>
#include <chrono>
#include <map>
#include <optional>
#include <span>
#include <memory>
#include <string>
#include <string_view>
#include <cstddef>
#include <functional>
#include <vector>

namespace memoria { class UUID; }

namespace memoria::sql {

class Engine;
struct Cursors;
struct NamedStatements;
struct TempSchema;
class ActorHost;
struct DatalogLibrary;
struct SessionEntry;
struct SessionRegistry;

}

namespace memoria::tables {
class Relation;
}

namespace memoria::sql {
struct Prepared;
class Database;

struct Stmt;
using StmtP = std::shared_ptr<Stmt>;   // a parsed statement (statement.hpp)

// kb-anchor: sql.database.statement
class Statement {
public:
    Statement() = default;

    // The parameters: $1.. (or ?), 1-based. A value is cast to the type the
    // statement infers for the parameter; strings are copied.
    Expected<void> bind(int index, const Value& v);
    void clear_bindings();
    // Its result's columns fixed from now (a server's prepared statement,
    // whose client holds their description): a re-plan after DDL that
    // changes their types fails with 0A000, as PostgreSQL's; a Statement
    // without it is re-planned to the new columns.
    void fix_result_shape();
    // A statement of another database (a session's checkout of a branch,
    // G-R2): planned again in d's catalog at its next use, as after DDL
    // (a changed result shape 0A000, a relation not there 42P01).
    void move_to(const Database& d);

    // The next row: true when there is one, false when done. A statement that
    // returns no rows runs on its first step.
    Expected<bool> step();
    // Back to before the first step; the bindings stay.
    void reset();

    // The session's writers become the calling fiber's (W3): an embedded
    // entry point's call runs in a fiber of its own (sql::embedded, SS6e).
    void adopt() noexcept;

    // Rows given to `sink` as the plan makes them (docs/sql-streaming-results.md):
    // a SELECT's, an EXPLAIN's, a SHOW's are not kept; another statement
    // runs as step() runs it and its rows (RETURNING, FETCH) go to `sink`
    // after. In the sink column(i) is the current row's value. After some
    // step()s: the rows left. The tag counts the rows given (S2).
    using RowSink = std::function<Expected<void>()>;
    Expected<void> stream(const RowSink& sink);

    // Held by a sink while it blocks (a socket's write): the engine's thread
    // state set aside, as at a statement's yield; the thread's other
    // statements run meanwhile. The row is not read after it (S6).
    class Suspension {
    public:
        Suspension() noexcept;
        ~Suspension() noexcept;
        Suspension(const Suspension&) = delete;
        Suspension& operator=(const Suspension&) = delete;
    private:
        alignas(16) std::byte state_[128];
    };

    size_t column_count() const;
    // Whether it gives rows (a RowDescription, PostgreSQL's), columns or none:
    // a query, a statement with RETURNING.
    bool returns_rows() const;
    // It is changes_of (docs/sql-changes-design.md): its rows do not end by themselves.
    bool listens() const;
    const std::string& column_name(size_t i) const;
    SqlType column_type(size_t i) const;
    ColumnOrigin column_origin(size_t i) const;
    // The notices of its last run, in order (after its first step).
    const std::vector<Notice>& notices() const;
    // The current row's value; valid until the next step.
    const Value& column(size_t i) const;

    // The rows a DML statement changed.
    int64_t changes() const;
    // Its parameters' types as the statement infers them (a protocol's
    // ParameterDescription); text where nothing says (a DML statement's
    // parameters before its first run).
    size_t param_count() const;
    // A statement of a simple query (no values come with it): one that
    // reads $n is PostgreSQL's 42P02 "there is no parameter $n" (Q-R12: it
    // read NULL).
    Expected<void> require_no_params() const;
    SqlType param_type(size_t i) const;
    // PostgreSQL's command tag of the last run ("SELECT 3", "INSERT 0 1",
    // "CREATE TABLE", ...): what psql prints and the protocol's CommandComplete.
    const std::string& tag() const;

    const std::string& text() const;
    // A SELECT that calls nextval or setval: it writes the snapshot (a
    // server runs it on the database's thread; docs/sql-sequences-design.md, W).
    bool writes_sequences() const;
    // A statement with a data-modifying CTE (WITH x AS (UPDATE ...) SELECT ...):
    // it writes, whatever its kind (a server runs it on the database's thread).
    bool writes_in_with() const;

    // COPY ... FROM STDIN | TO STDOUT (docs/sql-copy-design.md): its streams,
    // given before its step; its direction, its format binary or not, its
    // columns (json: one) as the protocol's CopyIn/OutResponse tells them.
    void copy_streams(CopyStreams s);
    CopyDir copy_direction() const;
    bool copy_binary() const;
    size_t copy_column_count() const;

private:
    friend class Database;
    friend struct DatabaseAccess;
    Statement(std::shared_ptr<Prepared> p, std::shared_ptr<Engine> owner): p_(std::move(p)), owner_(std::move(owner)) {}
    std::shared_ptr<Prepared> p_;
    // The session it runs in, kept while the statement is (a database ends
    // with its last Database and Statement). The statement's own state
    // points to it without owning it: the session keeps PREPARE's and a
    // server's named statements, and its cursors (they owned the session
    // they were kept by: neither ended).
    std::shared_ptr<Engine> owner_;
};

// P6 (docs/msqld-parallelism-design.md): a statement running longer than
// `slice` lets the other fibers of its thread run at its polls (every 1024
// rows), then goes on; 0 (the default): never. Process-wide; a server of
// many sessions on fibers sets it (msqld --statement-slice).
// `yield` (none: the fiber's yield) is what a statement calls to let the
// others run: msqld's polls the reactor's I/O on the way.
void set_statement_slice(std::chrono::microseconds slice, void (*yield)() = nullptr) noexcept;
std::chrono::microseconds statement_slice() noexcept;

// kb-anchor: sql.database.api
class Database {
public:
    // A database in a new memory store (MEMORIA_SQL_STORE=oltp or swmr: such
    // a store in a file of its own under TMPDIR, removed at its end; tests).
    static Expected<Database> open();
    // A database in a file: read when the file is there, made when it is not.
    // It is written by checkpoint() (and CHECKPOINT) and when the database is
    // closed (its last Database and Statement gone), not at each commit: a
    // process that dies loses the commits since (docs/sql-tables-design.md, T-i).
    static Expected<Database> open(std::string_view path);
    // A file made as `kind` when it is not there; an existing file is opened
    // as the kind it is (an OLTP store: each commit durable, the file is the
    // store, checkpoint() flushes).
    static Expected<Database> open(std::string_view path, StoreKind kind);
    // The store the database is in.
    StoreKind store_kind() const;
    // Why the open of its OLTP store left the last consistency point and took
    // the one before; empty: it did not. The point had not ended when the
    // process or the machine stopped, or it was damaged later, and then a
    // commit is lost that its client was told of.
    std::string dropped_point() const;
    // A write to its file failed, and nobody writes to the database until it is opened again: why. Empty: it is well. On its thread.
    std::string writers_refused() const;
    // The first block of its file that was found bad on the disk: whoever needs it gets XX001, the rest is as ever. Empty: none was. On its thread.
    std::string damaged() const;
    // A new session of the same database (P1, docs/msqld-parallelism-design.md):
    // its own transactions, settings, search path, temporary schema, prepared
    // statements and cursors, over the same store and committed catalog. It
    // sees the others' commits at its next statement outside a transaction.
    // One writer at a time (P0): a transaction that writes holds the database
    // from its first write to its end; another session's write waits for it
    // (lock_timeout: 55P03), or fails with 40P01 when that session is of the
    // same thread; it writes on the others' commits, 40001 when their DDL
    // changed the catalog its transaction read. The sessions are used from one
    // thread at a time.
    Database session() const;

    // Branches (docs/sql-branches-design.md, BR2), a store of branches'
    // (StoreKind::swmr): the database of its branch `name` (a session of it:
    // its own catalog and sessions; the store, its writer and its durability
    // shared). 3D000: no such branch; 0A000: a store without branches.
    Expected<Database> branch(std::string_view name) const;
    // The branch this database is ("main" of a store without branches).
    std::string branch_name() const;
    bool has_branches() const;
    // History (BR3): the database of a point (`at`: a point's ID, a
    // branch's name, a time on this database's branch), read only (25006);
    // how long the points are kept (default 7 days; 0: no history).
    Expected<Database> at(std::string_view at) const;
    void set_history_retention(std::chrono::seconds s);
    bool pinned() const;
    // A point's database's point (its ID's text); empty: a branch's.
    std::string point_id() const;
    // A server's implicit transaction just begun (msqld's around an extended
    // protocol's batch): no block for a branch's operation until it writes.
    // BEGIN in it (false) makes it a block.
    void set_implicit_transaction(bool on = true);
    // A checkout (G-R2): from's named statements (PREPARE's, a server's
    // Parse's) become this session's, re-planned at their next use.
    void adopt_prepared(Database& from);
    // A server's session: the branch memoria_checkout asked for (its
    // ServerHooks::checkout accepted it), taken once; the server's session
    // continues on that branch's database with the settings it has.
    std::optional<std::string> take_checkout();
    // The database to its file, outside a transaction (none: an error).
    Expected<void> checkpoint();
    // The incremental views' clock (docs/sql-views-time-design.md, 4): the rows of those with now()
    // that come or go by `now` (a timestamptz: microseconds from 2000-01-01 UTC; none: the machine's
    // time) do so, in a transaction of its own, outside of this session's; when the next do, none: no
    // row ever will. Without such rows nothing is written and no writer waited for. A server's or a
    // program's call, on the database's thread, as often as its views are to follow.
    Expected<std::optional<int64_t>> tick(std::optional<int64_t> now = {});
    // Tests: the process's clock of these views in place of the machine's, for statements' steps too; null: the machine's.
    static void set_view_clock(int64_t (*clock)()) noexcept;
    // The end of the database's use: a file's database written if it changed
    // (an open transaction rolled back), its error returned; nothing is
    // written at destruction after. A program reporting a lost write calls
    // it (review Q-R15: msql exited 0 when its last write failed).
    Expected<void> close();

    // One statement (a trailing ';' allowed). `declared`: its parameters'
    // types, $1 first (a protocol's Parse; unknown: inferred from the
    // statement, as when none is given); a parameter's value is cast to it.
    Expected<Statement> prepare(std::string_view sql, std::span<const SqlType> declared = {});

    // parse_sql(), and prepare() of what it gave without a second parse
    // (docs/sql-plan-cache-design.md). `source`: the text `s` is the only statement of;
    // empty: `s` is one of a script, prepared as its own text would be.
    Expected<std::vector<StmtP>> parse(std::string_view sql);
    Expected<Statement> prepare(const StmtP& s, std::span<const SqlType> declared = {}, std::string_view source = {});

    // The session keeps the parse and the plan of at most `texts` statements it saw twice
    // (32 when not set; 0: none).
    void set_plan_cache(size_t texts);
    // The bytes of its kept plans taken of `b`, as those of the sessions made from it after
    // (docs/sql-plan-cache-design.md, M); null: not bounded.
    void set_plan_budget(std::shared_ptr<PlanBudget> b);
    // Its plans not used for a while given up when the budget is short of room: a server's
    // call, once a second, on the session's thread while no statement of it runs.
    void drop_unused_plans();
    // The statements that ran a kept plan.
    uint64_t plans_reused() const noexcept;

    // Every statement of the script, in order; stops at the first error.
    Expected<void> exec(std::string_view sql);

    // COPY ... FROM | TO 'file' allowed (docs/sql-copy-design.md): the process
    // is its user (an embedded program, msql); a server leaves it off, and a
    // file is PostgreSQL's 42501 for a role without pg_read_server_files.
    void allow_server_files(bool on);

    // A server's domains and threads, its databases' parts of the cache budget,
    // pg_hba.conf's lines, its workers (statement_types.hpp).
    using DomainRow = sql::DomainRow;
    using CacheRow = sql::CacheRow;
    using HbaRuleRow = sql::HbaRuleRow;
    using WorkerRow = sql::WorkerRow;
    // A server's database as pg_database and pg_stat_activity show it (D5):
    // `db` one of its sessions (its registry of sessions: their activity).
    struct DatabaseRow {
        std::string name;
        uint32_t oid{};
        std::shared_ptr<const Database> db;
        // A branch's or a point's database (`db/branch`, `db@at`): its
        // sessions are pg_stat_activity's, it is no pg_database row (G-R7).
        bool branch{};
    };
    struct ServerHooks {
        std::function<std::vector<DomainRow>()> list;
        std::function<std::vector<WorkerRow>()> workers;
        // The databases' parts of the cache budget (docs/msqld-cache-budget-design.md).
        std::function<std::vector<CacheRow>()> caches;
        // The group of servers that this one is of, and its databases there (docs/msqld-copies-design.md).
        std::function<std::vector<GroupRow>()> group;
        std::function<std::vector<CopyRow>()> copies;
        std::function<Expected<std::string>(std::optional<std::string> database)> compare_copies;      // msql_compare() (docs/copies-compared-design.md, 6)
        // msql_group_add(), _remove() and _replace() (docs/group-servers-design.md, 4): the server with the number `goes` is to go, one at the address `comes` to
        // come. Returns when the group has confirmed it, with what the new one is to be started with. `moves`, msql_group_move(): the server `goes` stays, and is
        // at `comes` from now on.
        std::function<Expected<std::string>(std::optional<int64_t> goes, std::optional<std::string> comes, bool moves)> change_group;
        std::function<std::vector<HealthRow>()> health;
        // Of the calling session's database and the system database together: what both show. None: the database is not one of a group.
        std::function<std::optional<LogPlace>()> place;
        // Returns when these two show all that was confirmed when it was called (docs/replica-reads-design.md, 7): Copies::fresh().
        std::function<Expected<bool>(std::chrono::steady_clock::time_point until, std::function<bool ()> gives_up)> fresh;
        // The thread the calling statement runs on (msql_backend_thread()).
        std::function<int()> thread;
        // The domains given ("numa", "l3" or "CORES@NODE; ..."): the ones in
        // force after, described; an error names what is wrong.
        std::function<Expected<std::string>(std::string_view)> set;
        // pg_cancel_backend (false) and pg_terminate_backend (true) of
        // another session (P-R10): false when the server has no session `pid`.
        std::function<bool(int32_t pid, bool terminate)> signal;

        // The databases' modules are services too (docs/reeve-services-design.md, 8): a definition says what their clients would misread.
        bool serves_modules{};

        // A server's databases (docs/msqld-databases-design.md, D3, D5).
        // `pid`: the calling session's. None set: the database is the only
        // one (pg_database lists it; CREATE, DROP, ALTER DATABASE: 0A000).
        // Every database the server serves, this one too.
        std::function<std::vector<DatabaseRow>()> databases;
        // Those that are not among them, since they can't be opened now, or not any more (docs/self-healing-design.md): what is in them is not known,
        // as who owns them.
        std::function<std::vector<std::string>()> closed_databases;
        // CREATE DATABASE: an empty database, or a copy of `templ`'s last commit;
        // `locale` (L1) "C" or "C.UTF-8", empty: the template's, or the server's default.
        // `own` is called on the calling session's thread when the database is made and before it has its name: its owner and attributes are
        // written then. So a database is never there without them, whatever fails or crashes. An error of `own`: no database.
        std::function<Expected<void>(int32_t pid, const std::string& name, const std::string& templ, const std::string& locale,
                                     const std::function<Expected<void>(uint32_t oid)>& own)>
            create_database;
        // DROP DATABASE: false when there is none of that name; `force`: its
        // sessions ended first (WITH (FORCE)).
        std::function<Expected<bool>(int32_t pid, const std::string& name, bool force)> drop_database;
        // ALTER DATABASE name RENAME TO target.
        std::function<Expected<void>(int32_t pid, const std::string& name, const std::string& target)> rename_database;
        // CL4 (docs/msqld-cluster-design.md, C3): the other databases'
        // references to a role (its RID in the cluster): (database's name,
        // objects that refer to it), the ones with some; DROP ROLE's check,
        // made holding the cluster's writer.
        std::function<std::vector<std::pair<std::string, size_t>>(uint64_t rid)> role_references;
        // CL6: pg_reload_conf() (pg_hba.conf read again: its rules taken if
        // it has no error, else the old ones kept); pg_hba_file_rules (the
        // file as it is now).
        std::function<bool()> reload_conf;
        std::function<std::vector<HbaRuleRow>()> hba_file_rules;
        // memoria_checkout (docs/sql-branches-design.md, BR2): the session
        // `pid`'s branch becomes `branch` after its statement. None set:
        // 0A000 (an embedded session's branch is its Database's).
        std::function<Expected<void>(int32_t pid, const std::string& branch)> checkout;
        // memoria_branch_delete, memoria_branch_reset: the server's database
        // of the branch closed, at once with finding that it has no sessions
        // (BR-L6); false when it has. The next session opens the branch anew.
        std::function<bool(const std::string& branch)> close_branch;
        // The database's actors (docs/reeve-actors-design.md, 8), opened, or made if `make` says so and there are none; else null.
        std::function<Expected<std::shared_ptr<ActorHost>>(bool make)> actors;
    };
    void set_server_hooks(ServerHooks hooks);
    // Who is behind the database's foreign servers, the services that Reeve's modules call (docs/reeve-services-design.md): asked for
    // each call. Before the sessions. None set: 0A000.
    void set_service_peers(ServicePeers peers);
    // The texts that rules of Reeve's modules may bring in by `.use`, as deem::library() has them. Before the sessions. A module keeps those that it
    // was defined with. None set: there is no library.
    void set_library(DatalogLibrary library);
    // Told by this session, on its fiber, that a program of it begins to wait for a service or an actor, or changes_of for a commit, with nothing of the database held
    // (true), and that it is to go on (false): who has a place for it among those that run gives it to another meanwhile.
    void set_waiting(std::function<void(bool waits)> fn);

    // A server's database (docs/msqld-databases-design.md, D2): the name
    // current_database() and pg_database give (none set: the file's without
    // its extension), every session's; its OID among the server's
    // databases (pg_database.oid; 5, PostgreSQL's postgres's, until one is
    // written), set outside a transaction, written to its store.
    void set_name(std::string name);
    std::string name() const;
    uint32_t database_oid() const;
    Expected<void> set_database_oid(uint32_t oid);
    // L1 (docs/sql-fts-extensions-design.md): the database's locale, "C" (ASCII's
    // classes and case, a new database's here) or "C.UTF-8" (PostgreSQL's
    // builtin: Unicode's classes and simple case mappings; the same order);
    // set outside a transaction, written to its store.
    std::string locale() const;
    Expected<void> set_locale(std::string_view locale);

    // CL3 (docs/msqld-cluster-design.md, C2, C3): a cluster's system database
    // (an OLTP store at `path`, made when there is none): the roles of the
    // databases joined to it. A head left in doubt by a crash (between a
    // two-phase commit's prepare and its decision) is kept when
    // `decided(mark)` (a database's decided()), else dropped.
    static Expected<Database> open_cluster(std::string_view path, std::function<bool (const UUID&)> decided);
    // This database's roles read and written in `cluster`'s system database
    // (a database in a file; set outside a transaction, before its sessions
    // are made). A transaction that writes both commits in two phases.
    Expected<void> set_cluster(const Database& cluster);
    // Whether this database's last commit recorded `mark` as a two-phase
    // decision (a cluster's resolver's question; the mark's high half is the
    // database's OID).
    bool decided(const UUID& mark) const;
    // CL4: the cluster's operations on its store run by `run` (a server's:
    // on the thread that opened it, the store's writer's); none: on the
    // calling thread. Set on the cluster's Database before databases join.
    void set_cluster_runner(std::function<void (const std::function<void ()>&)> run);
    // CL4: the cluster's bootstrap superuser's name (RID 0, OID 10; msqld
    // --superuser), written to the cluster's store; "postgres" when none was.
    Expected<void> set_cluster_superuser(std::string name);
    std::string cluster_superuser() const;
    // The OIDs of the databases that it knows something of.
    std::vector<uint32_t> cluster_databases() const;
    // CL4: the objects of this database's last commit that refer to the
    // role `rid` (owners, ACL items, default privileges, policies).
    size_t role_references(uint64_t rid) const;
    // Tests: called at a two-phase commit's points, 1 after the cluster's
    // prepare, 2 after this database's decision (the files copied there are
    // a crash's image); none: nothing called.
    static void set_two_phase_hook(std::function<void (int step)> fn);

    bool in_transaction() const;


    // P3.2 (docs/msqld-parallelism-design.md): a database in an OLTP store is
    // read by sessions of other threads than the one that opened it (its home:
    // the writer's, the store's). A session made on such a thread
    // (session() called there) reads the last durable commit through the
    // thread's read context, with the catalog that goes with it; a statement
    // there that writes fails (0A000): a server runs it on the home thread.
    // portable(): the session's next statement may run on either thread (it
    // has no transaction open and no temporary schema: no state of a thread).
    bool portable() const;
    // A view of the committed catalog calls nextval or setval (by its text):
    // a server runs a session's reads on the database's thread then
    // (docs/sql-sequences-design.md, W).
    bool views_write_sequences() const;
    // The text calls a user function that may write (docs/sql-functions-design.md, F-L10).
    bool calls_writing_function(std::string_view text) const;
    // A CALL's or a DO's text: a procedure that may COMMIT, a task of Reeve. A server begins no implicit transaction for it.
    bool ends_transactions(std::string_view text) const;
    // The store changed since its file was written (a memory store's commits
    // since its last checkpoint; S-R14: a SELECT nextval commits too).
    bool dirty() const;
    // CC8 (docs/msqld-concurrency-design.md): the store's sessions are fibers
    // of one thread (a server's memory store, at its home): they wait for a
    // branch's writer as fibers, as an OLTP store's do. Set before a session
    // writes; a durable store's sessions wait so already.
    void set_fiber_sessions();
    // A session holds or waits for a branch's writer (a memory store's image
    // is written when none does: CC8).
    bool writing() const;
    // The calling thread's read contexts: release lets the writer reuse the
    // blocks of heads no session of the thread reads (an idle thread's
    // call); close closes them (before the thread's runtime ends; a thread's
    // end closes them too).
    static void release_thread_reads() noexcept;
    // The session's committed snapshot let go (it is kept between statements
    // while nothing commits): on the thread that read it, by a server that
    // ran this session's statement on another thread than its own (P-R2).
    // Outside a transaction only; none open: nothing.
    void release_view() noexcept;
    // The session's suspended query (docs/session-store-design.md 7.3.3: its
    // rows made by a fiber of this thread as they are taken) settled before
    // the session's statements run on another thread: a cursor's drained (its
    // rows kept for its FETCHes), another statement's stopped (a server with
    // no portal open: nothing reads its rows; its step() then ends) or, with
    // `keep`, drained too (a portal open: read on this thread later).
    void settle_rows(bool keep = false) noexcept;

    // The session's writers become the calling fiber's (W3), as Statement::adopt().
    void adopt() noexcept;
    static void close_thread_reads() noexcept;
    // The calling thread's read context of this database's store closed (a
    // server's database dropped; docs/msqld-databases-design.md).
    void close_thread_reads_of() const noexcept;
    // The last commit copied to a new file (a store of the same kind) at
    // `path` (CREATE DATABASE ... TEMPLATE); on the database's thread,
    // outside a transaction.
    Expected<void> copy_to(const std::string& path);

    // Its caches' bounds, in bytes (docs/msqld-cache-budget-design.md): the
    // store's block cache, each domain's second level of the read contexts,
    // each read context's first level. 0: unchanged.
    struct CacheBounds {
        uint64_t writer{};
        uint64_t domain{};
        uint64_t reader{};
        friend bool operator==(const CacheBounds&, const CacheBounds&) = default;
    };
    // An OLTP store's bounds now (its own process's defaults and
    // environment: MEMORIA_SWMR_CACHE_BOUND, MEMORIA_SQL_DOMAIN_CACHE,
    // MEMORIA_SQL_READER_CACHE).
    static CacheBounds default_cache_bounds() noexcept;
    // msqld --no-sync: the OLTP and SWMR stores opened after it without
    // fdatasync and FUA writes (SWMRParams::no_sync); a commit of rows only
    // is published to the readers in memory, with no group commit's wait,
    // its heads written by the next consistency point (the server's
    // checkpoint). `points`: each commit a consistency point (no device
    // flush), for readers of other threads, which open the points only. A
    // commit is not durable: PostgreSQL's fsync = off. For measurements.
    static void set_no_sync(bool on, bool points = false) noexcept;
    // How many flushes of the disk a commit takes in the OLTP stores opened
    // after it (docs/oltp-single-flush-design.md, 4): 1, SWMRParams's default,
    // or 2, with which damage of the last commit is always an error, and the
    // open never goes back (dropped_point()). 0: the default again.
    static void set_commit_flushes(int n) noexcept;
    // Set on the database's thread, outside a statement; false: the store has
    // no caches (a memory store: its image is the database).
    Expected<bool> set_cache_bounds(const CacheBounds& bounds);
    // The blocks its store and read contexts read from the device; none for
    // a memory store. On the database's thread.
    std::optional<uint64_t> device_reads() const;
    // The bytes its caches hold (the store's, its domains', its read
    // contexts' as each last reported); none for a memory store.
    std::optional<uint64_t> cache_resident_bytes() const;

    // PostgreSQL's transaction status: 'I' idle, 'T' in a transaction, 'E' in
    // a failed one (its statements refused until ROLLBACK).
    char transaction_status() const;
    // A failed transaction holding nothing (CC2): its writes rolled back at
    // the error and no savepoint to go back to, only its end left; a server
    // serializing transactions lets the others go on (PostgreSQL releases a
    // failed transaction's locks at the error).
    bool transaction_released() const;
    // An error found outside the engine (a statement the caller could not
    // parse) in a transaction: aborts it, as the engine's own errors do
    // (PostgreSQL's 25P02 until ROLLBACK; review Q-R5). Outside one: nothing.
    void fail_transaction();
    // The session's store (docs/session-store-design.md, SS-1): its temporary
    // relations and its file gone, outside a transaction (a server's session's
    // end; close() calls it).
    void drop_session_store();
    // The session's spills (docs/session-store-design.md, SS6): made so far,
    // and alive now (SS-L6: none between statements).
    uint64_t spills_made() const noexcept;
    uint64_t spills_alive() const noexcept;
    // SS6d: the heap tables of the session's results stores alive (a SCROLL
    // cursor's rows, a drained query's past work_mem).
    uint64_t row_tables_alive() const noexcept;
    // SS7 (docs/session-store-design.md 8.3): the calling thread's results
    // store closed, when nothing of it is alive (a server's session's end, on
    // each thread its statements ran on: a store is closed on its thread).
    void close_thread_results() noexcept;
    // The directory of the sessions' stores' files (msqld's --temp-dir; by
    // default TMPDIR, else /tmp), set before the sessions run; the files in
    // `dir` of processes that are gone removed, their number.
    static void set_temp_dir(std::string dir);
    static std::string temp_dir();
    static size_t remove_dead_session_files(const std::string& dir);
    // FTS3b (docs/sql-fts-extensions-design.md): the directory a text search
    // dictionary's files (DictFile, AffFile, Synonyms, StopWords: NAME.dict,
    // .affix, .syn, .ths, .stop) are read from before the built-in ones
    // (msqld's --tsearch-data; none by default), set before the sessions run.
    static void set_tsearch_data(std::string dir);
    // A server's implicit transaction block of statements run without its
    // transaction lock (a Query's or an extended batch's settings-only statements):
    // SET LOCAL and set_config(..., true) last to its end, as PostgreSQL's
    // implicit block (Q-R27): on while its statements run; its end puts
    // their settings back.
    // `warn`: an extended batch's (PostgreSQL's SET LOCAL there warns, and
    // lasts to the Sync).
    void set_implicit_block(bool on, bool warn = false);
    void end_implicit_block();

    // The session's settings (SET, RESET, SHOW: PostgreSQL's parameters the
    // engine knows). A server gives each connection a session of its own
    // (session(); msqld: docs/msqld-parallelism-design.md, P1).
    struct Settings {
        std::vector<std::string> search_path{"$user", "public"};
        std::map<std::string, std::string> values;   // the ones set, by lower-case name
        // The session's SQL cursors (DECLARE; docs/sql-session-messages-design.md,
        // S3): none until the first DECLARE; a copy shares them.
        std::shared_ptr<Cursors> cursors;
        // Its prepared statements (PREPARE's, and a server's named ones it
        // adds): none until the first; a copy shares them.
        std::shared_ptr<NamedStatements> prepared;
        // Its temporary relations' schema (docs/sql-temp-tables-design.md):
        // none until the first temporary relation; a copy shares it.
        std::shared_ptr<TempSchema> temp;
        // A temporary schema made (its relations to drop at the session's end).
        bool has_temp() const;
        // Its entry in the engine's registry of sessions (docs/sql-notify-design.md):
        // its process ID, channels, notifications; made by Database::set_session or
        // on the first need; a copy shares it.
        std::shared_ptr<SessionEntry> session;
        // SET LOCAL's bookkeeping: the settings it changed as before it
        // (nullopt: unset) and the search path, put back at the transaction's
        // (or the implicit block's) end; the session's own (Q-R27: another
        // session's SET LOCAL was put back into the holder's settings).
        std::map<std::string, std::optional<std::string>> local_saved;
        std::optional<std::vector<std::string>> local_search_path;
        // Its notifications received, taken (whichever session's settings the
        // database holds now).
        std::vector<Notification> take_notifications() const;
        // Some received and not taken (no lock).
        bool has_notifications() const noexcept;
        // The session ended: it leaves the registry's deliveries (its wake not called again).
        void end_session() const;
        // The text pg_stat_activity shows for the statements run next: the
        // client's (a Query's, an Execute's statement's), not each statement's.
        void set_client_query(std::string text) const;
        // Waiting for the database (a server's lock): pg_stat_activity shows the
        // session active, its query, wait_event Lock; after, the wait ended
        // (not `acquired`: the statement failed, the session idle). `holder`:
        // the session holding it, the edge of the waits-for graph (CC2,
        // docs/msqld-concurrency-design.md); called again when it changes.
        void set_waiting(bool on, bool acquired = true, const Settings* holder = nullptr) const;
        // The session waits for a lock (the database's, the store's writer).
        bool waiting() const;
        // CC2: the cycle of waits through this session's (PostgreSQL's 40P01
        // DETAIL lines); empty: none.
        std::string deadlock_cycle() const;
        // The engine's registry of the database's sessions, and its OID.
        std::shared_ptr<SessionRegistry> registry;
        uint32_t database_oid{};
    };
    Settings settings() const;
    void set_settings(Settings s);
    // For a server that gives a session to one caller after another: what the last one left is taken away, and the settings are `first`'s, once
    // more. What a session has learned, the modules compiled, stays. False: it left more than that (temporary relations, LISTEN), and
    // the session is good for nobody else. Not in a transaction.
    bool begin_anew(const Settings& first);
    // SET name = 'value', as the statement (a startup message's parameters).
    Expected<void> set(std::string_view name, std::string_view value);
    // A startup's parameter: set, and the session's value for RESET, SET ...
    // TO DEFAULT and RESET ALL (PostgreSQL's reset value).
    Expected<void> set_startup(std::string_view name, std::string_view value);
    // A read-only parameter's value for every session of the process (msqld's
    // max_connections, X-R7): before the sessions run.
    static void set_server_parameter(std::string_view name, std::string value);
    // SHOW name.
    Expected<std::string> show(std::string_view name) const;

    // G7c: a server's login. The role of the name in this database (none: the
    // bootstrap superuser, not a role), its LOGIN, password (a SCRAM-SHA-256
    // verifier's text), VALID UNTIL past or not, CONNECTION LIMIT (-1: none).
    struct LoginRole {
        bool login{}, super{}, expired{};
        std::optional<std::string> password;
        int32_t connlimit{-1};
    };
    std::optional<LoginRole> login_role(std::string_view user) const;
    // What others have committed is seen from now on, as from the beginning of a statement: these questions are none. Not in a transaction.
    Expected<void> refresh();
    // CL4: the user (a role) has the database's CONNECT privilege.
    Expected<bool> may_connect(std::string_view user);
    // The database's other live sessions of the user (CONNECTION LIMIT's count).
    size_t sessions_of(std::string_view user) const;
    // CL5 (docs/msqld-cluster-design.md): the database's attributes a login
    // checks (ALLOW_CONNECTIONS, CONNECTION LIMIT) and its other live sessions.
    struct LoginDatabase {
        bool allow{true};
        int32_t connlimit{-1};
        size_t sessions{};
    };
    LoginDatabase login_database() const;
    // CL6: pg_hba.conf's +role and samerole: `user` a member of `role`
    // (directly or not, a superuser not implicitly); false: either no role.
    bool role_member(std::string_view user, std::string_view role) const;
    // The settings a login of `user` starts with, PostgreSQL's order (a later
    // one wins): ALTER ROLE ALL SET's, ALTER DATABASE SET's, ALTER ROLE SET's,
    // ALTER ROLE ... IN DATABASE SET's; the client's own parameters after them.
    std::vector<std::pair<std::string, std::string>> login_settings(std::string_view user) const;

    // The session's prepared statements by name: PREPARE's, and the ones a
    // server adds for its protocol's named statements (Parse), one namespace
    // as PostgreSQL's: EXECUTE runs either, a name is taken once (42P05).
    Expected<void> add_prepared(std::string_view name, const Statement& st);
    std::optional<Statement> find_prepared(std::string_view name) const;
    // Dropped (empty name: all); false when there was none of the name.
    bool drop_prepared(std::string_view name);
    // The interrupt of the database's statements (docs/sql-interrupt.md):
    // shared with any thread that may stop them.
    std::shared_ptr<Interrupt> interrupt() const;

    // The current session's entry in the registry: its process ID (NOTIFY's
    // sender, NotificationResponse's), and a function called when a notification
    // arrives for it from another session's commit (on the committing fiber).
    void set_session(int32_t pid, std::function<void()> wake = {});
    // The current session's notifications received, taken.
    std::vector<Notification> take_notifications();

    // The parameters a server reports (PostgreSQL's ParameterStatus): names as
    // PostgreSQL spells them, the current values.
    std::vector<std::pair<std::string, std::string>> reported() const;
    // The same of a session's settings not in the database now (a server's
    // idle session; no swap of them in).
    static std::vector<std::pair<std::string, std::string>> reported(const Settings& s);
    // Calls fn(name, value) for each reported parameter (none made).
    static void each_reported(const Settings& s, const std::function<void(std::string_view, std::string_view)>& fn);
    void each_reported(const std::function<void(std::string_view, std::string_view)>& fn) const;

    // A relation of the table model read by queries as a table of this name
    // (docs/sql-engine-design.md 6.5, R3): read-only, its access patterns chosen by
    // the equalities of its columns. Not stored: the database's for its life.
    Expected<void> attach(std::string name, std::shared_ptr<const tables::Relation> rel);

private:
    friend struct DatabaseAccess;
    friend class Statement;
    explicit Database(std::shared_ptr<Engine> e): e_(std::move(e)) {}
    std::shared_ptr<Engine> e_;
};

}
