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

// The internals of the session (docs/sql-architecture-design.md, M1): the types and
// declarations the files of lib/session share. Not a public header.

#pragma once

#include "copy.hpp"
#include <memoria/sql/array.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/json.hpp>
#include <memoria/sql/binary_codec.hpp>
#include "session.hpp"
#include "plan_cache.hpp"
#include "../front/plpgsql.hpp"
#include "../exec/pg_tsearch.hpp"
#include "../exec/gin.hpp"
#include "../exec/json_ops.hpp"
#include "../types/settings.hpp"
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/parser.hpp>
#include "../ir/ast.hpp"   // B6e3b: the AST, the writer's input
#include <memoria/sql/dense_key.hpp>
#include <bit>
#include <cctype>
#include <filesystem>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <unistd.h>
#include <sys/stat.h>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include "../exec/spill.hpp"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <ranges>
#include <unordered_set>
#include <charconv>
#include <map>
#include <set>
#include <sys/random.h>
#include "memoria/core/tools/sha256.hpp"

namespace memoria::sql {

// ---- common.cpp

// The session's helpers live in a named namespace, not an anonymous one, so that the
// files of lib/session share them (M1); lookup is as an anonymous namespace's.
}   // namespace memoria::sql

#include "../analyze/table_def.hpp"
#include "../analyze/stored_names.hpp"
#include "../exec/compile.hpp"
#include "../reeve/reeve.hpp"

namespace memoria::sql {

namespace session_impl {}
using namespace session_impl;


using namespace ast;

// The database's core, shared by its sessions (docs/msqld-parallelism-design.md,
// P1): the store and catalog, the registry of the live sessions, the
// server-wide switches. Written to its file when the last session lets it go.
struct Core {
    std::unique_ptr<Storage> st;
    // The engine's live sessions (docs/sql-notify-design.md N-1): every session's.
    std::shared_ptr<SessionRegistry> registry = std::make_shared<SessionRegistry>();
    // COPY ... 'file' allowed (Database::allow_server_files).
    bool server_files{};
    // A server's domains (Database::set_server_hooks), set before the sessions.
    std::shared_ptr<const Database::ServerHooks> domains;
    ServicePeers service_peers;           // Database::set_service_peers, likewise
    std::shared_ptr<const DatalogLibrary> library;         // Database::set_library, likewise
    // A database in a file is written when it closes (its transaction, if
    // one is open, rolled back): an error then cannot be reported.
    bool closed{};   // Database::close() wrote it (or reported why not)

    ~Core()
    {
        if (closed || !st || st->path().empty() || !st->dirty()) return;
        if (st->in_transaction()) (void)st->rollback();
        if (auto r = st->save(); !r) {
            std::fprintf(stderr, "memoria sql: %s not written: %s\n", st->path().c_str(), to_string(r.error()).c_str());
        }
    }
};

// A session of the database: its own state over the shared core (P1).
struct Prepared;

struct FnBody;

// G7c: a call's settings to put back (FnSettings).
struct FnFrame {
    virtual void forget(const std::string& key) = 0;
    // H-R5: whether the call puts the setting back at its end (its SET
    // clause's, SECURITY DEFINER's role).
    virtual bool holds(const std::string& key) const = 0;

protected:
    ~FnFrame() = default;
};

class Engine {
public:
    explicit Engine(std::shared_ptr<Core> c, std::unique_ptr<Storage> own = {})
        : core(std::move(c)), own_st(std::move(own)), st(own_st ? own_st : core->st) {}

    std::shared_ptr<Core> core;
    // The session's storage: the core's for the database's first session,
    // its own (Storage::session(), over the same store) for the others.
    std::unique_ptr<Storage> own_st;
    std::unique_ptr<Storage>& st;
    std::map<std::string, std::string> settings;   // SET's, by lower-case name (settings.hpp)
    int definer_depth{};   // G7c: SECURITY DEFINER calls running (SET ROLE refused)
    std::vector<FnFrame*> fn_frames;   // G7c: the calls' settings to put back
    // The functions of other modules that `who` may call, by module and name (EngineSession::open_function), as the catalog's
    // version has them: a call in a loop asks for its rights once.
    struct {
        uint64_t version{};
        std::string who;
        std::map<std::pair<std::string, std::string>, FunctionP, std::less<>> all;
    } opened;
    // `settings` changed since the session's entry took its user and
    // application_name from them (pg_stat_activity; kept off each statement's cost).
    bool identity_stale{true};
    std::shared_ptr<Cursors> cursors;              // the session's (S3): null until a DECLARE
    // SS6c (docs/session-store-design.md 7.3.2): the statement whose rows a
    // fiber makes as step() takes them; none: no producer alive.
    Prepared* lazy{};
    // A DECLAREd cursor's query, its producer started when the DECLARE ends.
    std::shared_ptr<Prepared> pending;
    std::shared_ptr<NamedStatements> prepared;     // the session's: null until a PREPARE
    std::shared_ptr<SessionEntry> session;         // the session's entry in `registry` (null: none yet)
    // memoria_checkout's branch (BR2): the server's to take after the statement.
    std::optional<std::string> checkout_to;
    std::shared_ptr<SessionRegistry>& registry{core->registry};
    // The transaction's NOTIFYs (deduplicated) and LISTEN ('l') / UNLISTEN ('u';
    // channel empty: *) operations, and their counts at each savepoint (N-2).
    std::vector<std::pair<std::string, std::string>> notes;
    std::set<std::pair<std::string, std::string>> note_set;
    std::vector<std::pair<char, std::string>> listens;
    struct AtSavepoint {
        size_t notes{}, listens{};
        uint64_t at_commits{};
    };
    std::vector<AtSavepoint> sp_notify;
    // The transaction's messages to actors; `at_commits`: how many there ever were, less those forgotten. One that is to go with the commit takes the
    // others along. `actor_sent`: how many of them each actor has; one that is made there takes all. `outbox_to`: the commit has rows of the outbox up to here.
    std::vector<ToActor> at_commit;
    uint64_t at_commits{};
    std::shared_ptr<ActorHost> at_commit_to;
    bool at_commit_surely{};
    std::unordered_map<uint64_t, uint64_t> actor_sent;
    uint64_t outbox_to{};
    // The modules that the transaction has defined; as it commits, the types that their actors are to have, and its number among those with such.
    std::set<std::string> modules_changed;
    std::map<std::string, std::string, std::less<>> actor_types;
    uint64_t actor_types_number{};
    std::shared_ptr<ActorHost> actor_types_to;
    // Each savepoint's first cursor number: ROLLBACK TO closes the cursors
    // declared after it (PostgreSQL's).
    std::vector<uint64_t> sp_cursors;
    // COPY FREEZE's rule (copyfrom.c): the subtransactions' numbers, the
    // transaction's own (`top_sub`) and each savepoint's, unique; the tables
    // (by OID) created or truncated in the transaction, with the number of the
    // subtransaction that did it, kept apart as PostgreSQL's rd_createSubid
    // and rd_newRelfilelocatorSubid (a released one's work is its parent's).
    uint64_t sub_seq{1};
    uint64_t top_sub{1};
    std::vector<uint64_t> sp_sub;
    std::map<uint64_t, uint64_t> created_in, truncated_in;
    FkDeferred fk_defer;   // FK3: the transaction's deferred foreign key checks
    std::vector<uint64_t> busy;   // F5: the tables whose statements' triggers run (CheckTableNotInUse's)
    // docs/sql-functions-design.md: the functions' bodies prepared (by RID),
    // the calls' depth, a nested statement's write (the statement wrote).
    // (F7: a polymorphic function's by its specializations' keys.)
    struct FnBodies {
        std::shared_ptr<FnBody> plain;
        std::map<std::string, std::shared_ptr<FnBody>> poly;
    };
    std::unordered_map<uint64_t, FnBodies> fn_bodies;
    // PL/pgSQL's compiled functions (plpgsql_exec.cpp's), by their code.
    std::unordered_map<const void*, std::shared_ptr<void>> pl_caches;
    std::vector<const void*> pl_frames;   // PL/pgSQL's calls running (pg_context's)
    uint64_t pl_subs{};   // PL/pgSQL's subtransactions made (their savepoints' names)
    uint64_t unnamed_portals{};   // F6: PL/pgSQL's unnamed cursors made ("<unnamed portal N>")
    // F6: transaction control. The running procedure may COMMIT (a CALL's or a
    // DO's outside a transaction block, called by such or by the client); the
    // CALL's procedure that will be such; the EXCEPTION blocks open; the
    // statement took the writer at its start.
    bool pl_nonatomic{};
    const Function* nonatomic_call{};
    int pl_subs_active{};
    bool stmt_write{};
    int fn_depth{};
    const std::function<Expected<void>(Ctx&, Storage&)>* inner{};   // a bench's: what its DO runs (bench.cpp)
    // How it is run: as a statement that writes; as one that does not, and takes no writer; as a task, whose transactions are its own.
    enum class InnerAs : uint8_t { writes, reads, task } inner_as{};
    // The running statement is a task of Reeve: each of its transactions is begun by the first statement in it (pl_begin), and takes the
    // writer when that writes. A task waits for actors and services, and nobody is to wait for the writer meanwhile.
    bool stmt_task{};
    bool relation_reads{};   // a relation of Reeve is read: no statement of it writes (docs/reeve-design.md, 6)
    bool hears_changes{};    // changes_of runs: nothing of its statement writes, since each wait lets go of all that is not committed
    bool nested_wrote{};
    std::map<std::string, std::shared_ptr<const ServiceDescription>, std::less<>> asked;   // SV2: what services said before the statement that keeps it began
    int nested_stmts{};   // a function's statements running (K-R2: SET CONSTRAINTS in one)
    bool pl_txn_fresh{};  // a procedure's transaction begun by its COMMIT, no query in it yet
    uint64_t current_sub() const noexcept { return sp_sub.empty() ? top_sub : sp_sub.back(); }
    // G13: the transaction's advisory holds, each with its subtransaction (a
    // ROLLBACK TO releases the later ones); the session took a session hold.
    struct AdvisoryXact {
        AdvisoryKey key;
        bool excl;
        uint64_t sub;
    };
    std::vector<AdvisoryXact> adv_xact;
    bool adv_session{};
    ~Engine();

    // SET in a transaction is undone by its ROLLBACK, and by ROLLBACK TO a
    // savepoint before it (PostgreSQL's; review Q-R5): the settings at BEGIN
    // and at each savepoint, as Storage keeps the search path's.
    using SettingsMap = std::map<std::string, std::string>;
    SettingsMap txn_settings;
    // A savepoint's: its name, the settings, SET LOCAL's bookkeeping (Q-R27:
    // ROLLBACK TO left a later SET's erasure of it, the SET LOCAL kept for good).
    struct SpSettings {
        std::string name;
        SettingsMap settings;
        std::map<std::string, std::optional<std::string>> local_saved;
        std::optional<std::vector<std::string>> local_search_path;
    };
    std::vector<SpSettings> sp_settings;
    // SET LOCAL's: the settings it changed as before it (nullopt: unset), put back
    // at the transaction's end (a ROLLBACK's txn_settings do it anyway), or at
    // the statement's or the implicit block's end outside a transaction.
    std::map<std::string, std::optional<std::string>> local_saved;
    std::optional<std::vector<std::string>> local_search_path;
    // Database::set_implicit_block: a server's implicit block of statements
    // run without its transaction lock (warn: SET LOCAL's WARNING given there too).
    bool implicit_block{}, implicit_warn{};
    // A query has run in the transaction (PostgreSQL's first snapshot): its
    // modes are fixed (SET TRANSACTION after it is 25001).
    bool txn_queried{};
    // CHECKPOINT in a transaction block: the file written at its end, with
    // what it committed (PostgreSQL's CHECKPOINT runs in a block; Q-R5).
    bool checkpoint_pending{};
    // H-R1: a statement whose parts (its data-modifying CTEs, itself) write
    // one table twice: by table key, the rows it had before the statement
    // and those a part changed; a later part's UPDATE or DELETE takes only
    // rows of the first not in the second (PostgreSQL's snapshot and its
    // TM_SelfModified skip). Null: none.
    struct StmtRows {
        std::unordered_map<std::string, std::unordered_set<int64_t>> before, touched;
    };
    StmtRows* stmt_rows{};
    // now() in a transaction: its clock, the same for its statements
    // (PostgreSQL's transaction start; Q-R35: each statement read its own).
    int64_t txn_now{INT64_MIN};
    // Stops a running statement (docs/sql-interrupt.md).
    std::shared_ptr<Interrupt> interrupt = std::make_shared<Interrupt>();
    std::function<void(bool)> waiting;    // Database::set_waiting
    bool& server_files{core->server_files};
    bool& closed{core->closed};
    std::shared_ptr<const Database::ServerHooks>& domains{core->domains};
    // Last: ends before what its plans were made of.
    std::shared_ptr<PlanCache> plans = std::make_shared<PlanCache>();
};

// SS6c (docs/session-store-design.md 7.3.2): a query's rows made by a fiber
// as step() takes them, a batch at a time.
struct Producer {
    fibers::fiber fiber;
    fibers::mutex m;
    fibers::condition_variable cv;
    Rows batch;                 // the rows made and not taken, from `next`
    size_t next{};
    bool waiting{};             // the producer waits for the batch to be taken
    bool done{};                // its run ended (its result in `result`)
    bool drain{};               // SS-L8: no more waits, the rest into the batch
    Expected<void> result{};
    // SS6d: a drained batch past work_mem moved to a table of the results
    // store, read before the batch; a row read from it, its values' bytes.
    std::unique_ptr<RowTable> table;
    uint64_t table_next{};
    std::optional<RowCodec> codec;
    Rows chunk;                 // the table's rows read, from chunk_next
    size_t chunk_next{};
};

namespace session_impl { struct MergeRun; }

struct Prepared {
    ~Prepared();
    bool writes_sequences{};   // a SELECT that calls nextval or setval (it writes)
    std::string waited;        // WAIT FOR: how it ended
    std::vector<std::string> asks_services;   // Binder::asks_services (SV2)
    bool listens{};            // changes_of: it does not end
    bool of_function{};        // a statement of a function's body: its rows are not a client's
    bool locks_rows{};         // CC4: a locking SELECT of the database's tables (Binder::locks_rows)
    // Not owned (a statement's session is kept by its Statement, a named
    // one's or a cursor's by the session itself).
    Engine* engine{};
    int float_digits{1};   // the session's extra_float_digits when it ran (F66)
    StmtP stmt;
    std::string text;

    // Bound
    bool describing{};          // a DML statement bound to describe it, not run
    std::vector<PermNeed>* uses{};   // described for what it uses (uses_in): its needs go here, unchecked
    // M4 B5g2: CREATE SCHEMA's CREATE TABLE: its foreign keys made after, by the ALTER
    // TABLEs that follow (run_create_table makes none).
    bool fkeys_later{};
    // M3 Q5: the record a SELECT's binding writes (Binder::resolutions); null: none.
    Resolutions* resolutions{};
    bool described{true};       // its parameters' types and columns known (a DML statement's: on demand)
    // Its result's types fixed at its first bind (SQL PREPARE's, a protocol
    // Parse's: a client holds their description): a re-plan that changes
    // them is 0A000 (Q-R16).
    bool fixed_shape{};
    std::vector<SqlType> shape;
    std::vector<std::string> shape_names;   // the columns' names too (equalTupleDescs': Q-R38)
    uint64_t version{};
    TextPool plan_pool;
    std::vector<SqlType> param_types;
    // The parameters' types given at prepare (a protocol's Parse; unknown: to
    // be inferred); param_types starts from them at each bind.
    std::vector<SqlType> declared;
    PlanP plan;
    PlanP rows_plan;   // the plan p.rows were made for (a nested statement's rows kept across its runs)
    std::vector<std::string> names;
    std::vector<SqlType> types;
    std::vector<Notice> notices;   // the last run's (S2)
    // N-R2: binding's (parse analysis'), given with the next run's.
    std::vector<Notice> parse_notices;
    std::string tag_override;      // a run's tag other than its statement's (a skipped CREATE TABLE AS)

    std::vector<Value> params;
    TextPool param_pool;

    // A run
    bool executed{};
    TextPool run_pool;
    Rows rows;                  // a query's result (6.3)
    // A run streamed (docs/sql-streaming-results.md): its sink, the rows given.
    const Statement::RowSink* sink{};
    bool stop_rows{};           // the sink's consumer stops the run (not an error: SS6c)
    Cursor* cursor{};           // the cursor whose query this is (SS6c)
    std::unique_ptr<Producer> producer;
    int64_t streamed{};
    size_t next{};
    Row current;
    int64_t changes{};
    std::string tag;            // PostgreSQL's command tag of the last run

    // The JIT (9.1, J5): the executions of the bound plan, whether compiled.
    uint32_t runs{};
    bool jit_tried{};

    // EXECUTE's: the prepared statement it runs and its parameters' expressions.
    std::shared_ptr<Prepared> exec_target;
    std::vector<BExprP> exec_args;

    // COPY's (docs/sql-copy-design.md): its options, streams, the statement
    // whose rows COPY TO writes, its columns' names.
    CopyOptions copy_opts;
    CopyStreams copy_io;
    std::shared_ptr<Prepared> copy_inner;
    std::vector<std::string> copy_names;

    // G6 (docs/sql-pg-gaps-design.md): the statement's top-level WITH (shared
    // with its data-modifying CTEs' statements), the CTEs of it this one sees;
    // those statements, run before it (null: a query's CTE); a SELECT's query
    // bound without its WITH.
    std::shared_ptr<Binder::StmtCtes> ctes;
    size_t ctes_visible{};
    std::vector<std::shared_ptr<Prepared>> cte_stmts;
    // H-R1: its reads of what its CTEs write (Binder::snapshots), their rows;
    // the rows of the tables two of its parts write.
    std::vector<std::pair<int, PlanP>> snapshots;
    std::vector<std::unique_ptr<Rows>> snapshot_rows;
    session_impl::MergeRun* merge{};   // a MERGE's action: what it shares with the others
    int parts{1};        // a MERGE: how many of its actions look for the rows they change
    std::unique_ptr<Engine::StmtRows> stmt_rows;
    std::vector<PermNeed> perms;   // G7b2: its query's privileges, checked at each run
    QueryH cte_main;   // B6e2: written, read as L2 (its plan's)
    bool cte_writes{};
    // G6: a MERGE's WITH and its join's CTE; its join's rows.
    std::vector<CteRef> merge_with;
    std::shared_ptr<const void> merge_join_doc;   // its join's CTE's (merge_with's last; B6e2: an L2 item)
    QueryH merge_join_query;   // B6e2: its join's query, written (its plan's)
    Rows merge_rows;
};

// A function's body: its statements, prepared (bound at their first run,
// again when the catalog changes); one call at a time uses it (a recursive
// call makes its own).
struct FnBody {
    uint64_t version{};
    int shift{};       // the parsed text's offset minus the body's (its positions')
    std::string sql;   // the definition it was made of
    ParamScope scope;
    std::vector<std::shared_ptr<Prepared>> stmts;
    bool busy{};
};

// A session's prepared statements: PREPARE's and a server's named ones (a
// protocol's Parse), one namespace, PostgreSQL's.
struct NamedStatement {
    std::shared_ptr<Prepared> p;
    bool from_sql{};
};
struct NamedStatements {
    std::map<std::string, NamedStatement, std::less<>> by_name;
};


// Another Database's insides (a server's databases' sessions, D5).
struct DatabaseAccess {
    static Expected<Database> memory();   // whatever MEMORIA_SQL_STORE says
    // The same as Database::open(), `copied`: one of the copies of a group of servers
    // (docs/msqld-copies-design.md).
    static Expected<Database> open(std::string_view path, StoreKind kind, bool copied);
    static Expected<Database> open_copied(std::string_view path) { return open(path, StoreKind::oltp, true); }
    static Engine& engine(const Database& d) { return *d.e_; }
    static const Plan& plan(const Statement& s) { return *s.p_->plan; }
    static SessionRegistry& registry(const Database& d) { return *d.e_->registry; }
    // pg_database_size's: its file's bytes; 0 in memory (A-R9).
    static int64_t disk_size(const Database& d)
    {
        std::error_code ec;
        const auto& path = d.e_->st->path();
        const auto n = path.empty() ? 0 : std::filesystem::file_size(path, ec);
        return ec ? 0 : int64_t(n);
    }
};
namespace session_impl {

int64_t scanned(const Plan& p);

inline const JitMode the_jit_mode = jit_mode_from_env();
}   // namespace session_impl

// ---- table_def.cpp (the definitions: ../analyze/table_def.hpp)

namespace session_impl {

bool name_taken(const Storage& st, uint64_t schema, std::string_view name);
std::string index_name(const Table& t, const std::vector<std::string>& cols, const Storage& st);
std::optional<Row> key_of(const UniqueKey& u, RowRef row);
ErrorObject rel_object(const Storage* st, const Table& t, std::string_view column = {}, std::string_view constraint = {});
Unexpected duplicate(const Storage* st, const Table& t, const UniqueKey& u, const Row& row);
std::string failing_row(const Row& row);
std::optional<std::pair<std::string_view, std::string_view>> domain_of_check(std::string_view n);
Unexpected domain_violation(std::string_view domain, std::string_view constraint);
Expected<void> rls_check_row(const Table& t, const Row& row, const RowChecks& checks, Ctx& ctx, size_t from = 0);
Expected<void> view_check_row(const Row& row, const RowChecks& checks, Ctx& ctx);
Expected<void> no_partition(const Table& t, const Row& row, const PartNode* failed, Ctx& ctx);
Expected<void> check_row(const Table& t, Row& row, const RowChecks& checks, Ctx& ctx);
// S14: a row's generated values and its domains' constraints alone (Binder::bind_computed's).
Expected<void> computed_row(const Table& t, Row& row, const RowChecks& computed, Ctx& ctx);
Expected<void> view_perm_needs(Storage& st, const TargetView& tv, PermNeed top,
                               std::vector<std::shared_ptr<std::vector<uint8_t>>> reads, std::vector<PermNeed>& out);
Expected<void> view_checks(Binder& b, const TargetView& tv, RowChecks& out);
RowSet key_set(const Table& t, const UniqueKey& u);
std::vector<SqlType> types_of(const Table& t);
}   // namespace session_impl

// ---- constraints.cpp

std::string fk_definition(const StoreAccess& st, const Table& child, const ForeignKey& fk, bool shown);
namespace session_impl {

bool fk_comparable(SqlType fk, SqlType pk);
}   // namespace session_impl

Expected<FkTarget> fk_target(const StoreAccess& st, const Table& child, const ForeignKey& fk);
namespace session_impl {

std::string fk_key_detail(const Table& t, const std::vector<int>& cols, RowRef row);

// Child side (L1): the rows `rows` of `child` (written), each foreign key's
// key present in its parent. `olds`: an UPDATE's rows before (a row whose
// key did not change is not checked).
Expected<void> fk_check_parted(Storage& st, const Table& t, const Rows& rows, const Rows* olds, Ctx& ctx, bool now);
Expected<void> fk_check_children(Storage& st, const Table& child, const Rows& rows, const Rows* olds, Ctx& ctx, bool now = false);
Expected<void> fk_check_parted(Storage& st, const Table& t, const Rows& rows, const Rows* olds, Ctx& ctx, bool now);

// The child's rows that reference keys (in the parent's key order and
// types): by an index of the child whose leading columns are the foreign
// key's, else the child read once into a set of keys and their RIDs.
struct ChildRefs {
    std::shared_ptr<const Table> child;
    const ForeignKey* fk{};
    FkTarget tg;
    const Index* index{};              // its leading columns the fk's
    std::vector<size_t> index_order;   // the key's position of index column i
    std::optional<RowSet> set;         // read once: the child's keys
    std::vector<std::vector<int64_t>> set_ids;   // their rows
    Index unique_index;                // a unique key's of the child, as an Index
    // K-R1: the key's columns (key order) of text referencing character(n):
    // compared as character(n)'s (trailing spaces not), so read by the set.
    std::vector<bool> pad;
    bool any_pad{};
};
Expected<void> child_refs_init(Storage& st, ChildRefs& cr);
Expected<std::vector<int64_t>> child_rows(Storage& st, ChildRefs& cr, const Row& key, Ctx& ctx);
Expected<PartRoute> row_route(Storage& st, const Table& t, const Row& row, Ctx& ctx);
Unexpected duplicate_in(Storage* st, const Table& t, const UniqueKey& u, const Row& row, Ctx& ctx);

// P1c2b: the keys of a partitioned table's rows written: each row's leaf's
// (its own, its parents' attached, its unique indexes': ExecInsertIndexTuples
// on the leaf), against the statement's rows before it and the leaf's index
// (a row the statement changes not in the way). The root's keys alone let a
// leaf's own key's duplicate in.
struct LeafKeys {
    Storage& st;
    const Table& t;
    std::shared_ptr<const PartTree> tree;
    bool keyed{};
    bool by_rows{true};   // the statement's rows before it (false: written one at a time, its index alone)
    std::unordered_map<uint64_t, std::vector<RowSet>> sets;   // a leaf's: by its key
    Row scratch;

    static Expected<LeafKeys> of(Storage& st, const Table& t)
    {
        LeafKeys k{st, t, {}, false, true, {}, {}};
        LOGOS_TRY(k.tree, partition_tree(st, t.oid));
        if (k.tree) {
            for (const auto& [oid, rel]: k.tree->rels) k.keyed |= rel.table && !rel.table->uniques.empty();
        }
        return k;
    }
    // `row` (t's) written into its leaf `lf` (none: routed here); `changing`:
    // the statement's rows changed (their RIDs, tagged).
    Expected<void> check(const Row& row, Ctx& ctx, const PartRoute* lf0 = nullptr, const std::unordered_set<int64_t>* changing = nullptr)
    {
        if (!keyed) return {};
        PartRoute lf;
        if (lf0 && lf0->table) lf = *lf0;
        else { LOGOS_TRY(lf, row_route(st, t, row, ctx)); }
        if (!lf.table || lf.table->uniques.empty()) return {};
        const Table& leaf = *lf.table;
        const Row& lrow = lf.reordered ? rel_row(*tree, t.oid, leaf.oid, row, scratch) : row;
        auto& ls = sets[leaf.oid];
        if (ls.empty() && by_rows) {
            for (const auto& u: leaf.uniques) ls.push_back(key_set(leaf, u));
        }
        for (size_t u = 0; u < leaf.uniques.size(); u++) {
            const auto& lu = leaf.uniques[u];
            auto k = key_of(lu, lrow);
            if (!k) continue;
            if (by_rows) {
                LOGOS_TRY(bool fresh, ls[u].insert(*k));
                if (!fresh) return duplicate(&st, leaf, lu, lrow);
            }
            if (!lu.ctr) continue;
            LOGOS_TRY(auto ids, st.lookup(lu.ctr, *k));
            for (int64_t id: ids) {
                if (!changing || !changing->contains(part_rid(lf.tag, id))) return duplicate(&st, leaf, lu, lrow);
            }
        }
        return {};
    }
};
Expected<int64_t> row_insert(Storage& st, Table& t, const Row& row, Ctx& ctx, const PartRoute* given = nullptr);
Expected<int64_t> row_update(Storage& st, Table& t, int64_t rid, const Row& row, const Row& old, Ctx& ctx);
Expected<void> rows_append(Storage& st, Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at, Ctx& ctx,
                           const uint32_t* tags = nullptr);
bool key_indexed(const Table& t, const UniqueKey& u) noexcept;
Expected<std::vector<int64_t>> key_rows_parted(Storage& st, const Table& t, const UniqueKey& u, std::span<const Value> key, Ctx& ctx);

inline Expected<std::vector<int64_t>> key_rows(Storage& st, const Table& t, const UniqueKey& u, std::span<const Value> key, Ctx& ctx)
{
    if (t.part_spec) [[unlikely]] return key_rows_parted(st, t, u, key, ctx);
    return st.lookup(u.ctr, key);
}
Expected<void> write_updates(Storage& st, Table& t, std::vector<int64_t>& ids, const Rows& olds, const Rows& news,
                             const Rows* kept, Ctx& ctx, const std::function<Expected<void> ()>& between = {});

// K-R1: an action's statement fires the child's triggers (PostgreSQL's RI
// query is a DELETE or UPDATE of the child): TriggerFire is defined below.
struct TriggerFire;
struct TriggerFireFree {
    void operator()(TriggerFire* f) const;
};
using ActionFire = std::unique_ptr<TriggerFire, TriggerFireFree>;
ActionFire action_fire(Prepared& p, Ctx& ctx, const Table& t, bool update, std::vector<int> set_cols);
bool action_fire_rows(const TriggerFire& f, char timing);
Expected<void> action_fire_statement(TriggerFire& f, char timing);
Expected<bool> action_fire_before(TriggerFire& f, const Row& old, Row* nw);
Expected<void> action_fire_after(TriggerFire& f, const Rows& olds, const Rows* news);
Expected<void> rows_unchanged(Storage& st, const Table& t, const std::vector<int64_t>& ids, const Rows& olds, bool del);

// Parent side (L1, L2, L3) of a statement that removed the rows `olds` of
// `parent` (`news` null) or changed them to `news` (written). A worklist of
// such changes (a cascade's are the child's), each: RESTRICT first (a child
// row referenced an old key), then the actions (FK2: CASCADE, SET NULL, SET
// DEFAULT: the child's rows changed as an UPDATE or DELETE of it would, its
// constraints checked, its change the next item); when the list is empty,
// NO ACTION for every item (a key gone that a child row still references).
// A row a cascade changed is not changed again (27000, PostgreSQL's).
// `p`: the statement's, whose session runs the child's triggers for an
// action (K-R1): BEFORE and AFTER STATEMENT once an action (PostgreSQL 19's
// batched RI query), BEFORE ROW (NULL: the row kept as it is; a changed
// row: as changed), AFTER ROW.
// P1c4b: a write to a referenced partition's rows: its violations name the
// leaf and the foreign key's constraint for it (PostgreSQL's action triggers
// are each partition's).
struct FkLeafNaming {
    std::string shown;   // the leaf's name
    uint64_t leaf{};     // its object
    bool moved{};        // a move's: the statement's relation's (a deferred check names the referenced table)
    std::string name_for(const ForeignKey& fk, const Table& p) const
    {
        if (fk.parent == leaf || p.oid == leaf) return fk.name;
        for (const auto& [rid, n]: fk.ref_parts) {
            if (rid == leaf) return n;
        }
        return fk.name;
    }
};

Expected<void> fk_check_parent_of(Storage& st, const Table& parent, const Rows& olds, const Rows* news, Ctx& ctx, Prepared* p_stmt,
                                  const FkLeafNaming* naming);
bool fk_referenced(Storage& st, const Table& t);
Expected<void> fk_check_parent(Storage& st, const Table& parent, const Rows& olds, const Rows* news, Ctx& ctx, Prepared* p_stmt);
Expected<void> fk_check_parent_of(Storage& st, const Table& parent, const Rows& olds, const Rows* news, Ctx& ctx, Prepared* p_stmt,
                                  const FkLeafNaming* naming);
Expected<void> fk_check_deferred(Storage& st, FkDeferred& d, Ctx& ctx, const std::function<bool (const ForeignKey&)>& which);
// ---- settings.cpp

Expected<void> run_insert(Prepared& p, Ctx& ctx);
void describe_dml(Prepared& p);
Expected<void> prepare_ctes(Prepared& p, std::vector<CteRef> with, bool recursive, const std::shared_ptr<const void>& doc);
Expected<void> run_dml(Prepared& p, Ctx& ctx);
StmtP written(std::shared_ptr<ast::Draft> s);   // B4d, B6b: a maker's draft written
// H-R1: while a statement runs, its rows' record (Engine::stmt_rows) is
// the engine's; the one before it back at its end.
struct StmtRowsScope {
    Engine* e{};
    Engine::StmtRows* prev{};
    StmtRowsScope() = default;
    StmtRowsScope(Engine* en, Engine::StmtRows* now) noexcept: e(en), prev(en->stmt_rows) { en->stmt_rows = now; }
    StmtRowsScope(StmtRowsScope&& o) noexcept: e(std::exchange(o.e, nullptr)), prev(o.prev) {}
    StmtRowsScope& operator=(StmtRowsScope&& o) noexcept
    {
        if (this != &o) {
            if (e) e->stmt_rows = prev;
            e = std::exchange(o.e, nullptr);
            prev = o.prev;
        }
        return *this;
    }
    ~StmtRowsScope()
    {
        if (e) e->stmt_rows = prev;
    }
};
Expected<StmtRowsScope> run_cte_stmts(Prepared& p, Ctx& ctx);
// A nested statement's context: its own pool and parameters, the rest the outer one's.
Ctx nested_ctx(Prepared& p, const Ctx& outer);

// A MERGE's actions are one statement: what their expressions read of the target is of before any of them wrote
// (`target`: read when they are bound, `reading`, if there are several); the foreign keys are checked and the AFTER
// triggers run when all have written (`keys`, `rows`; the actions' contexts live until then); the statement triggers
// are the MERGE's.
struct MergeRun {
    std::set<std::string> target;
    bool reading{};
    std::vector<std::unique_ptr<Ctx>> contexts;
    using Phase = std::move_only_function<Expected<void>()>;
    std::vector<Phase> keys, rows;
};

// F5 (docs/sql-functions-design.md 7): a statement's firing of a table's
// triggers for one event (TrigInsert, ...); `set_cols` an UPDATE's SET
// columns (UPDATE OF's).
struct TriggerFire {
    Prepared& p;
    Ctx& ctx;
    const Table& t;
    uint8_t ev;
    std::vector<int> set_cols;
    SqlType row_type;
    std::string schema;
    uint32_t relid{};
    bool shaped{};
    TextPool argv_pool;                                  // the triggers' TG_ARGV
    std::vector<std::pair<const Trigger*, Value>> argvs;
    bool replica{};   // session_replication_role = replica

    TriggerFire(Prepared& p, Ctx& ctx, const Table& t, uint8_t ev, std::vector<int> set_cols = {})
        : p(p), ctx(ctx), t(t), ev(ev), set_cols(std::move(set_cols))
    {
        if (!t.triggers.empty()) {
            auto it = p.engine->settings.find("session_replication_role");
            replica = it != p.engine->settings.end() && it->second == "replica";
            p.engine->busy.push_back(t.oid);
        }
    }
    ~TriggerFire()
    {
        if (!t.triggers.empty()) p.engine->busy.pop_back();
    }
    TriggerFire(const TriggerFire&) = delete;
    bool any(char timing, bool row) const;
    // BEFORE or AFTER STATEMENT.
    Expected<void> statement(char timing);
    // BEFORE ROW (INSTEAD OF ROW: timing 'i'): `nw` the row the triggers
    // return (INSERT, UPDATE); false: skipped (a trigger returned NULL).
    Expected<bool> before_row(const Row* old, Row* nw, char timing = 'b');
    // AFTER ROW, the rows in order (`olds` or `news` none where the event has none).
    Expected<void> after_rows(const Rows* olds, const Rows* news);
    // P1c3: AFTER ROW of one row, its triggers' WHENs evaluated when it was
    // queued (AfterTriggerSaveEvent's): `mask` one byte a trigger that applies.
    Expected<bool> after_when(const Row* old, const Row* nw, std::vector<uint8_t>& mask);
    Expected<void> after_row(const Row* old, const Row* nw, const uint8_t* mask);
    // P1c3: run after each BEFORE ROW trigger that returned a row (`nw` as it made it).
    std::function<Expected<void>(const Trigger&, const Row&)> on_before;

private:
    bool applies(const Trigger& tr, char timing, bool row) const;
    Value record(const Row& r);
    Expected<Row> row_of(const Trigger& tr, const Function& f, const Value& v);
    // The trigger's call: nullopt when its WHEN is not true.
    // `row_new`: a BEFORE ROW trigger's NEW (a built-in function changes it).
    // `when`: 'e' WHEN evaluated, then the trigger run; 'w' WHEN only (a
    // value: it holds); 's' WHEN not evaluated (held when the event was queued).
    Expected<std::optional<Value>> call(const Trigger& tr, bool row, const Value& nw, const Value& old, Row* row_new = nullptr, char when = 'e');
    Expected<void> tsvector_update(const Trigger& tr, Row& nw);
};

// P1c3 (docs/sql-fts-extensions-design.md): the row triggers of a write
// through the partitioned table `t`: each row's leaf's (its own triggers and
// its clones of its parents'), the row as the leaf's (E4), TG_TABLE_NAME the
// leaf's; the AFTER ROW events kept in the rows' order, fired by fire_after.
// (A partitioned table's own row triggers do not fire: its leaves' clones do.)
struct PartFire {
    Prepared& p;
    Ctx& ctx;
    const Table& t;
    std::vector<int> set_cols;   // UPDATE's SET columns, t's positions
    std::shared_ptr<const PartTree> tree;
    struct Leaf {
        std::shared_ptr<const Table> table;
        ColMap to, from;                             // t's row as the leaf's, back
        std::unique_ptr<TriggerFire> fires[3];       // INSERT, UPDATE, DELETE
        // The tree's key columns, the leaf's positions (an expression's key:
        // all), their values as the BEFORE triggers got the row: a clone's
        // row of the same is in the leaf (no route made).
        std::vector<int> key_cols;
        bool key_expr{};
        Row key_vals;
    };
    std::unordered_map<uint64_t, Leaf> leaves;       // the leaves with triggers
    bool has[2][3]{};                                // [before, after][event]: a leaf has such
    struct Event {
        uint64_t leaf;
        uint8_t ev;
        uint32_t o, n;
        uint32_t mask;   // in masks: its triggers' WHENs (TriggerFire::after_when)
    };
    Rows olds, news;
    std::vector<Event> events;
    std::vector<uint8_t> masks;

    PartFire(Prepared& p, Ctx& ctx, const Table& t, std::vector<int> set_cols = {});
    // The leaves' fires of the events `evs` (ast::Trig* bits).
    Expected<void> init(uint8_t evs);
    static int slot(uint8_t ev) { return ev == TrigInsert ? 0 : ev == TrigUpdate ? 1 : 2; }
    bool any(char timing, uint8_t ev) const { return has[timing == 'a'][slot(ev)]; }
    uint64_t leaf_of_tag(uint32_t tag) const { return tag && tag <= tree->leaves.size() ? tree->leaves[tag - 1] : 0; }
    // BEFORE ROW of the leaf (`nw` t's row, changed as the triggers change
    // it); false: a trigger returned NULL.
    Expected<bool> before_row(uint64_t leaf, uint8_t ev, const Row* old, Row* nw);
    // Whether t's row `nw` has the key values its leaf's BEFORE INSERT
    // triggers got (its route the same: Ctx::route_leaf).
    bool keys_kept(uint64_t leaf, const Row& nw) const;
    // An AFTER ROW event of the leaf (t's rows), kept for fire_after.
    Expected<void> after_row(uint64_t leaf, uint8_t ev, const Row* old, const Row* nw);
    // INSERT's AFTER ROW events: `rows`' (their leaves by `tags`), fired.
    Expected<void> after_inserted(const Rows& rows, const std::vector<uint32_t>& tags);
    Expected<void> fire_after();
};
void call_shape(const Function& f, std::vector<std::string>& names, std::vector<SqlType>& types);
Expected<void> run_update_delete(Prepared& p, Ctx& ctx);
std::string lower_ascii(std::string_view s);
Expected<std::string> show_setting(const Engine& e, std::string_view name);

// SET name = values; RESET name (no values).
Expected<void> set_text(Engine& e, std::string_view name, std::string_view value);
std::string login_user(const Engine& e);
std::string session_user_of(const Engine& e);
std::string current_user_of(const Engine& e);
std::string bootstrap_name(const Engine& e);

// A user: its role (none: the bootstrap superuser), RID, superuser or not.
struct Who {
    std::string name;
    RoleP role;
    uint64_t rid{};
    bool super{};
};
// A statement of the session, not in a transaction of anybody's, whose work is `body` (actor_host.cpp). `title`: its text for pg_stat_activity.
Expected<void> run_inner(Database& session, Engine::InnerAs as, std::string_view title, const std::function<Expected<void>(Ctx&, Storage&)>& body);
// What a module says of itself as a service, to the session's role: reeve_interface(module) (served.cpp).
Expected<std::string> module_interface(Engine& e, std::string_view module);
// The same of all that it has open, by the catalog of the statement; null: there is no such module, or it cannot be a service.
service::DescriptionP module_description(Engine& e, std::string_view module);
Who who_named(const Storage& st, std::string name);
Who current_who(const Engine& e);
Who rls_who(Engine& e, std::optional<uint64_t> as);   // `as`: a view's owner, 0 the bootstrap superuser
std::string role_name_of(const Engine& e, uint64_t rid);
bool member_of(const Storage& st, uint64_t rid, uint64_t of, char how);
bool has_privs_of(const Storage& st, const Who& w, uint64_t of);
bool can_set_role(const Storage& st, const Who& w, uint64_t of);
bool admin_of(const Storage& st, const Who& w, uint64_t of);
Expected<std::pair<uint64_t, std::string>> role_of_spec(const Engine& e, const std::string& spec);
Expected<void> set_setting(Engine& e, std::string_view name, const std::vector<std::string>& values);
Expected<void> set_text(Engine& e, std::string_view name, std::string_view value);

Expected<void> cursor_rows(Cursor& c, const std::vector<size_t>& rows, Rows& out);
Expected<Cursor*> find_cursor(Engine& e, const std::string& name);
Expected<std::shared_ptr<Prepared>> find_prepared(Engine& e, std::string_view name);
int64_t wall_clock_tstz();
SessionEntry& session_of(Engine& e);
void new_session(Engine& e, int32_t pid, std::function<void()> wake);
namespace adv {

bool take(SessionRegistry& r, const SessionEntry& me, AdvisoryKey k, bool excl, bool xact, bool wait);
void unwait(SessionRegistry& r, const SessionEntry& me, AdvisoryKey k);
bool release(SessionRegistry& r, const SessionEntry& me, AdvisoryKey k, bool excl, bool xact);
void release_all(SessionRegistry& r, const SessionEntry& me, bool session, bool xact);
const char* mode(bool excl);
std::string deadlock(SessionRegistry& r, const SessionEntry& me, uint32_t db);
}   // namespace adv

void note_identity(Engine& e, SessionEntry& me);
Expected<void> queue_notify(Engine& e, std::string_view channel, std::string_view payload);

// The transaction's end (N-2): at a commit its LISTEN operations apply and its
// NOTIFYs go to the listening sessions' inboxes, their wakes called after; at
// a rollback all dropped.
void deliver(Engine& e, const std::vector<std::pair<char, std::string>>& listens,
             const std::vector<std::pair<std::string, std::string>>& notes);
void notify_at_end(Engine& e, bool committed);
// Before a commit, after all that may write: the messages to actors that are to be there if the transaction is. True: they are rows that the commit
// has to have. And after it, committed or not.
Expected<bool> actors_before_commit(Engine& e);
void actors_at_end(Engine& e, bool committed);
std::vector<std::vector<SessionCell>> refused_rows(const Engine& e);
// reeve_actor_why, reeve_actor_would.
Expected<std::string> examine_actor(const Engine& e, std::string_view id, bool would, std::string_view facts, Ctx& ctx);
void deliver(Engine& e, const std::vector<std::pair<char, std::string>>& listens,
             const std::vector<std::pair<std::string, std::string>>& notes);
void notify_rollback_to(Engine& e, size_t i);
void forget_after(Engine& e, uint64_t mark);     // of Engine::at_commit

// Before a SET (LOCAL or not) of a setting: a local one's value before it,
// put back at the transaction's end; a plain one after SET LOCAL is the
// session's from now.
void fn_frames_forget(Engine& e, const std::string& key);
void remember_session_set(Engine& e, std::string_view name, bool local);
// ---- dml.cpp

Expected<Value> call_user_function(Engine& e, const Function& f, std::span<const Value> args, Ctx& ctx);
bool sql_inlinable(const Engine& e, const Function& f);
bool sql_inlined_immutable(const Engine& e, const Function& f);
Expected<void> engine_savepoint(Engine& e, std::string_view name, bool internal);
Expected<void> engine_rollback_to(Engine& e, std::string_view name, bool internal);
Expected<void> engine_release(Engine& e, std::string_view name, bool internal);
Expected<std::vector<std::vector<Value>>> call_user_function_rows(Engine& e, const Function& f, std::span<const Value> args, Ctx& ctx);

bool names_anywhere(const Stmt& s, std::string_view name);   // a name of a statement's, or a text in it, is this one
SqlUses uses_in(Engine& e, std::string_view sql, std::span<const SqlType> types, std::string_view unknown);   // uses.cpp
Expected<std::shared_ptr<NestedStmt>> nested_prepare_in(Engine& e, std::string_view sql);
Expected<std::shared_ptr<NestedStmt>> nested_prepare_in(Engine& e, const StmtP& s);
Expected<NestedResult> nested_run_in(Engine& e, NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types,
                                     std::span<const Value> params, Ctx& ctx, size_t max_rows);
std::vector<SqlType> nested_param_types_in(Engine& e, NestedStmt& s, std::span<const SqlType> types);
Expected<std::pair<FunctionP, ExprRef>> nested_callee_in(Engine& e, NestedStmt& s, const ParamScope* scope,
                                                                  std::span<const SqlType> types);

bool session_mapping_visible(Engine& e, const UserMapping& m);   // SV1
Expected<std::optional<bool>> session_has_privilege(Engine& e, const Session::PrivAsk& q);
Expected<bool> rls_applies_for(Engine& e, uint64_t rid, std::optional<uint64_t> as, bool no_error = false);
bool rls_member_for(Engine& e, std::span<const uint64_t> roles, std::optional<uint64_t> as);
Expected<std::pair<uint32_t, uint32_t>> privs_asked(std::string_view text, uint32_t allowed);
Expected<void> check_any(Engine& e, uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name);

void set_writer_timeouts(Engine& e);
bool transaction_read_only(const Engine& e);
// Reeve for models (docs/reeve-design.md, 11.1): its functions, and DO's block.
Expected<std::optional<std::string>> reeve_function(Engine& e, Session& s, ReeveFn f, std::string_view a, std::string_view b, Ctx& ctx);
Expected<void> do_reeve(Prepared& p, const std::string& code, Ctx& ctx);
Expected<std::unique_ptr<Bench>> make_bench(std::string_view setup);   // bench.cpp

class EngineSession final: public Session {
public:
    explicit EngineSession(Engine& e) noexcept: e_(e), at_(e.st.get())
    {
        if (at_) {
            prev_ = at_->calls_session;
            at_->calls_session = this;
        }
    }
    ~EngineSession()
    {
        if (at_ && at_->calls_session == this) at_->calls_session = prev_;
    }
    EngineSession(const EngineSession&) = delete;
    EngineSession& operator=(const EngineSession&) = delete;
    Expected<Value> call_function(const Function& fn, std::span<const Value> args, Ctx& ctx) override
    {
        return call_user_function(e_, fn, args, ctx);
    }
    Expected<std::optional<std::string>> reeve(ReeveFn f, std::string_view a, std::string_view b, Ctx& ctx) override
    {
        return reeve_function(e_, *this, f, a, b, ctx);
    }
    Expected<std::unique_ptr<Bench>> bench(std::string_view setup) override { return make_bench(setup); }
    SqlRows held_rows(int64_t number) const override { return reeve::held_rows(e_.pl_caches, number); }
    Expected<SqlRows> state_rows(std::string_view state, const std::optional<std::string>& actor, Ctx& ctx) override { return reeve::state_rows(state, actor, ctx); }
    Expected<FunctionP> open_function(std::string_view module, std::string_view name) override;
    Expected<void> with_settings(const Function& f, const std::function<Expected<void>()>& run) override;
    Expected<std::shared_ptr<ActorHost>> actor_host(bool make) override;
    Expected<std::shared_ptr<const ForeignServer>> service(std::string_view name) override;
    bool may_use(const ForeignServer& s) const override { return bool(check_any(e_, s.oid, 'S', priv::usage, "foreign server", s.name)); }
    Expected<std::shared_ptr<ServicePeer>> service_peer(const ForeignServer& s) override;
    void waits_for(std::string_view what) override;
    Expected<bool> changes_of(uint64_t table, bool rows, Ctx& ctx, const ChangeSink& sink) override;
    // The statement that its client waits for, if it listens: the only one that may.
    void listener(Prepared& p) noexcept { listener_ = p.listens && e_.nested_stmts == 0 && e_.fn_depth == 0 ? &p : nullptr; }
    Expected<void> keep_description(const ForeignServer& of, std::shared_ptr<const ServiceDescription> d) override;
    Expected<void> at_commit(Ctx& ctx, std::shared_ptr<ActorHost> to, ToActor message) override;
    uint64_t at_commits() const override { return e_.at_commits; }
    void forget_at_commit(uint64_t mark) override { forget_after(e_, mark); }
    std::vector<std::vector<SessionCell>> relation_rows(SessionRelation r) const override
    {
        if (r == SessionRelation::runs || r == SessionRelation::steps) return reeve::run_rows(e_.pl_caches, r);
        if (r == SessionRelation::refused) return refused_rows(e_);
        return reeve::program_rows(e_.st->catalog(), e_.pl_caches, *this, r);
    }
    SqlUses uses_of(std::string_view sql, std::span<const SqlType> types, std::string_view unknown) const override { return uses_in(e_, sql, types, unknown); }
    bool inlinable(const Function& fn) const override { return sql_inlinable(e_, fn); }
    bool inlined_immutable(const Function& fn) const override { return sql_inlined_immutable(e_, fn); }
    std::string function_qualifier(const Function& fn) const override
    {
        auto& st = *e_.st;
        if (function_on_path(st, fn)) return {};
        return sql_ident(st.catalog().schema_name(fn.schema)) + ".";
    }
    Expected<std::vector<std::vector<Value>>> call_function_rows(const Function& fn, std::span<const Value> args, Ctx& ctx) override
    {
        return call_user_function_rows(e_, fn, args, ctx);
    }
    Expected<std::shared_ptr<NestedStmt>> nested_prepare(std::string_view sql) override
    {
        return nested_prepare_in(e_, sql);
    }
    Expected<std::shared_ptr<NestedStmt>> nested_prepare(const StmtP& s) override { return nested_prepare_in(e_, s); }
    Expected<NestedResult> nested_run(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types,
                                      std::span<const Value> params, Ctx& ctx, size_t max_rows) override
    {
        return nested_run_in(e_, s, scope, types, params, ctx, max_rows);
    }
    std::unordered_map<const void*, std::shared_ptr<void>>* pl_caches() override { return &e_.pl_caches; }
    std::vector<const void*>* pl_frames() override { return &e_.pl_frames; }
    // F4: PL/pgSQL's subtransactions, savepoints of internal names (no user's
    // identifier starts with a control character).
    Expected<uint64_t> sub_begin() override
    {
        const uint64_t n = ++e_.pl_subs;
        LOGOS_TRY_VOID(engine_savepoint(e_, sub_name(n), true));
        e_.pl_subs_active++;
        return n;
    }
    Expected<void> sub_end(uint64_t n, bool rollback) override
    {
        e_.pl_subs_active--;
        if (rollback) {
            LOGOS_TRY_VOID(engine_rollback_to(e_, sub_name(n), true));
        }
        return engine_release(e_, sub_name(n), true);
    }
    static std::string sub_name(uint64_t n) { return "\x01plpgsql " + std::to_string(n); }
    // F6: PL/pgSQL's cursors, the session's (their rows made at OPEN).
    Expected<void> cursor_open(const std::string& name, const NestedResult& r, int scroll, std::string_view statement) override
    {
        if (e_.cursors && e_.cursors->by_name.contains(name)) return sql_error("42P03", std::format("cursor \"{}\" already in use", name));
        auto c = std::make_unique<Cursor>();
        c->name = name;
        c->statement = std::string(statement);
        c->names.assign(r.names.begin(), r.names.end());
        c->types.assign(r.types.begin(), r.types.end());
        c->rows = Rows(c->types);
        for (size_t i = 0; i < r.rows.size(); i++) {
            Row row(r.rows.arity());
            for (size_t k = 0; k < row.size(); k++) row[k] = r.rows.cell(i, k);
            LOGOS_TRY(uint32_t n, c->rows.append(RowRef(row)));
            (void)n;
        }
        c->scroll = scroll >= 0;
        c->in_txn = e_.st->in_transaction();
        c->created = wall_clock_tstz();
        if (!e_.cursors) e_.cursors = std::make_shared<Cursors>();
        c->seq = e_.cursors->next_seq++;
        e_.cursors->by_name.emplace(name, std::move(c));
        return {};
    }
    Expected<size_t> cursor_fetch(const std::string& name, const FetchDef& f, Rows* out, std::vector<std::string>* names) override
    {
        LOGOS_TRY(Cursor* c, find_cursor(e_, name));
        if (names) *names = c->names;
        if (c->source && c->source->producer) {
            return sql_error("0A000", std::format("cursor \"{}\" of a DECLARE whose rows are not all made: FETCH it in SQL", name));
        }
        if (out) *out = Rows(c->types);
        LOGOS_TRY(auto at, ::memoria::sql::cursor_fetch(*c, f));
        if (out && !f.move) {
            LOGOS_TRY_VOID(cursor_rows(*c, at, *out));
        }
        return at.size();
    }
    Expected<void> cursor_close(const std::string& name) override
    {
        if (!e_.cursors || !e_.cursors->by_name.erase(name)) return sql_error("34000", std::format("cursor \"{}\" does not exist", name));
        return {};
    }
    void cursor_pin(const std::string& name, bool pin) override
    {
        if (!e_.cursors) return;
        if (auto it = e_.cursors->by_name.find(name); it != e_.cursors->by_name.end()) it->second->pinned = pin;
    }
    Expected<void> pl_transaction(bool rollback, bool chain) override;
    Expected<void> pl_begin(bool write, std::string_view text) override;
    bool set_nonatomic(bool v) override { return std::exchange(e_.pl_nonatomic, v); }
    bool set_relation_reads(bool v) override { return std::exchange(e_.relation_reads, v); }
    bool hears_changes() const override { return e_.hears_changes; }
    std::string cursor_unnamed() override
    {
        // PostgreSQL's SPI_cursor_open: "<unnamed portal N>", a name not in use.
        while (true) {
            std::string n = std::format("<unnamed portal {}>", ++e_.unnamed_portals);
            if (!e_.cursors || !e_.cursors->by_name.contains(n)) return n;
        }
    }
    PlSettings pl_settings() const override
    {
        static const std::string vc = "plpgsql.variable_conflict", xw = "plpgsql.extra_warnings", xe = "plpgsql.extra_errors",
                                 sp = "plpgsql.print_strict_params", ca = "plpgsql.check_asserts";
        PlSettings r;
        const auto& m = e_.settings;
        if (m.empty()) return r;
        if (auto it = m.find(vc); it != m.end()) r.variable_conflict = it->second;
        if (auto it = m.find(xw); it != m.end()) r.extra_warnings = it->second;
        if (auto it = m.find(xe); it != m.end()) r.extra_errors = it->second;
        if (auto it = m.find(sp); it != m.end()) r.print_strict_params = it->second == "on";
        if (auto it = m.find(ca); it != m.end()) r.check_asserts = it->second != "off";
        return r;
    }
    std::vector<SqlType> nested_param_types(NestedStmt& s, std::span<const SqlType> types) override { return nested_param_types_in(e_, s, types); }
    Expected<std::pair<FunctionP, ExprRef>> nested_callee(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types) override
    {
        return nested_callee_in(e_, s, scope, types);
    }
    FkDeferred* fk_deferred() override { return &e_.fk_defer; }
    bool replica_role() const override
    {
        if (e_.settings.empty()) return false;
        auto it = e_.settings.find("session_replication_role");
        return it != e_.settings.end() && it->second == "replica";
    }
    uint64_t subtransaction() const override { return e_.current_sub(); }
    Expected<std::string> show(std::string_view name) const override { return show_setting(e_, name); }
    std::string login_user() const override { return sql::login_user(e_); }
    Expected<void> check_privilege(uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name) const override
    {
        return check_any(e_, rid, kind, privs, what, name);
    }
    Expected<bool> rls_applies(uint64_t rid, std::optional<uint64_t> as, bool no_error) const override { return rls_applies_for(e_, rid, as, no_error); }
    bool rls_member(std::span<const uint64_t> roles, std::optional<uint64_t> as) const override { return rls_member_for(e_, roles, as); }
    bool mapping_visible(const UserMapping& m) const override { return session_mapping_visible(e_, m); }
    Expected<std::optional<bool>> has_privilege(const PrivAsk& q) const override
    {
        return session_has_privilege(e_, q);
    }
    Expected<bool> has_role(std::string_view user, std::string_view role, char how) const override
    {
        LOGOS_TRY(auto u, role_of_spec(e_, user.empty() ? std::string("\x01current_user") : std::string(user)));
        LOGOS_TRY(auto r, role_of_spec(e_, std::string(role)));
        const Who w = who_named(*e_.st, u.second);
        if (w.super) return true;
        if (how == 'u') return has_privs_of(*e_.st, w, r.first);
        if (how == 's') return can_set_role(*e_.st, w, r.first);
        if (how == 'a') return admin_of(*e_.st, w, r.first);
        return member_of(*e_.st, u.first, r.first, 'm');
    }
    Expected<void> set(std::string_view name, std::string_view value) override { return set_text(e_, name, value); }
    Expected<std::string> set_config(std::string_view name, std::optional<std::string_view> value, bool local) override
    {
        // Outside a transaction a local one is the statement's (put back at its
        // end), or a server's implicit block's (Q-R27: put back at once, the
        // statement's current_setting saw the old value).
        remember_session_set(e_, name, local);
        LOGOS_TRY_VOID(value ? set_text(e_, name, *value) : set_setting(e_, name, {}));
        return show_setting(e_, name);
    }
    Expected<std::string> export_snapshot() override
    {
        LOGOS_TRY(auto iso, show_setting(e_, "transaction_isolation"));
        LOGOS_TRY(auto ro, show_setting(e_, "transaction_read_only"));
        return e_.st->export_snapshot(iso, ro == "on");
    }
    const Cursors* cursors() const override { return e_.cursors.get(); }
    Expected<void> notify(std::string_view channel, std::string_view payload) override
    {
        return queue_notify(e_, channel, payload);
    }
    std::vector<std::shared_ptr<SessionEntry>> activity() const override
    {
        session_of(e_);
        return e_.registry->live();
    }
    std::vector<DatabaseActivity> databases(bool with_sessions) const override
    {
        if (!e_.domains || !e_.domains->databases) return {};
        std::vector<DatabaseActivity> r;
        for (auto& d: e_.domains->databases()) {
            if (d.branch && !with_sessions) continue;
            DatabaseActivity a{d.name, d.oid, {}, d.branch || !d.db ? 0 : DatabaseAccess::disk_size(*d.db), d.branch,
                               d.db && d.db->locale() == "C.UTF-8"};
            if (with_sessions && d.db) a.sessions = DatabaseAccess::registry(*d.db).live();
            r.push_back(std::move(a));
        }
        return r;
    }
    int32_t backend_pid() const override { return session_of(e_).pid; }
    Expected<bool> advisory_take(AdvisoryKey k, bool excl, bool xact, bool wait) override
    {
        if (xact) {
            // CC4: no SQL locks inside a transaction (the user, 2026-12-20). A
            // transaction's advisory lock (pg_advisory_xact_lock,
            // pg_try_advisory_xact_lock, their _shared forms) is kept for the
            // clients' sake and upgrades the transaction to the branch's
            // writer: its only writer to its end, reading the head from here
            // on; a try waits for the writer as a write does and is true. A
            // read-only transaction's takes nothing. Session locks stay
            // advisory locks (a job's singleton held for minutes would hold
            // the writer, and the job's writes on other connections would wait).
            if (transaction_read_only(e_)) return true;
            set_writer_timeouts(e_);
            LOGOS_TRY_VOID(e_.st->writing());
            e_.nested_wrote = true;
            return true;
        }
        auto& me = session_of(e_);
        // pg_stat_activity: the wait shown (wait_event_type Lock, wait_event advisory).
        auto shown = [&](bool on) {
            std::lock_guard lk(me.mutex);
            if (!on && me.wait_event != "advisory") return;
            me.wait_event_type = on ? "Lock" : "";
            me.wait_event = on ? "advisory" : "";
        };
        if (!adv::take(*e_.registry, me, k, excl, xact, wait)) {
            if (wait) shown(true);
            return false;
        }
        if (wait) shown(false);
        if (xact) e_.adv_xact.push_back({k, excl, e_.current_sub()});
        else e_.adv_session = true;
        return true;
    }
    void advisory_unwait(AdvisoryKey k) override
    {
        auto& me = session_of(e_);
        adv::unwait(*e_.registry, me, k);
        std::lock_guard lk(me.mutex);
        if (me.wait_event == "advisory") me.wait_event_type.clear(), me.wait_event.clear();
    }
    std::string advisory_deadlock(AdvisoryKey) override { return adv::deadlock(*e_.registry, session_of(e_), e_.st->catalog().database_oid()); }
    bool advisory_unlock(AdvisoryKey k, bool excl) override { return adv::release(*e_.registry, session_of(e_), k, excl, false); }
    std::map<AdvisoryKey, AdvisoryLock> advisory_locks() const override
    {
        std::lock_guard lk(e_.registry->mutex);
        return e_.registry->advisory;
    }
    std::vector<WriterLock> writer_locks() const override
    {
        const void* holder = e_.st->writer_holder();
        std::vector<WriterLock> out;
        auto live = e_.registry->live();
        std::lock_guard lk(e_.registry->mutex);
        for (const auto& s: live) {
            if (s.get() == holder) out.insert(out.begin(), WriterLock{s->pid, true, 0});
        }
        for (const auto& s: live) {
            if (s->waits_for) out.push_back(WriterLock{s->pid, false, s->waits_since});
        }
        return out;
    }
    void advisory_unlock_all() override
    {
        if (e_.adv_session) adv::release_all(*e_.registry, session_of(e_), true, false);
        e_.adv_session = false;
    }
    std::pair<std::chrono::milliseconds, std::chrono::milliseconds> advisory_timeouts() const override
    {
        auto get = [&](const char* name, std::string_view def) {
            auto it = e_.settings.find(name);
            return timeout_of(it == e_.settings.end() ? def : std::string_view(it->second));
        };
        return {get("deadlock_timeout", "1s"), get("lock_timeout", "0")};
    }
    Expected<bool> signal_backend(int32_t pid, bool terminate) override
    {
        // H-R15: the session's own pid checked as another's (PostgreSQL's
        // pg_signal_backend): under SET ROLE a non-superuser cancelled and
        // terminated its superuser's session.
        const bool own = pid == session_of(e_).pid;
        bool live = false;
        std::optional<std::string> user;   // its session's login role (PostgreSQL's proc->roleId)
        for (const auto& s: e_.registry->live()) {
            if (s->pid != pid) continue;
            live = true;
            std::lock_guard lk(s->mutex);
            user = s->user;
        }
        // A session of another of the server's databases (D5).
        if (!live && (!e_.domains || !e_.domains->databases)) return false;
        if (!user) {
            for (const auto& d: databases(true)) {
                for (const auto& s: d.sessions) {
                    if (s->pid != pid) continue;
                    std::lock_guard lk(s->mutex);
                    user = s->user;
                }
            }
        }
        // CL7: pg_signal_backend's checks: a superuser's session a superuser's;
        // another, a role with its privileges or pg_signal_backend's.
        if (user && e_.st->catalog().has_roles()) {
            const Who me = current_who(e_);
            if (!me.super) {
                auto target = e_.st->catalog().role(*user);
                if (!target || target->super) {
                    return sql_error_detail_hint("42501", terminate ? "permission denied to terminate process" : "permission denied to cancel query",
                                                 terminate ? "Only roles with the SUPERUSER attribute may terminate processes of roles with the SUPERUSER attribute."
                                                           : "Only roles with the SUPERUSER attribute may cancel queries of roles with the SUPERUSER attribute.", "");
                }
                if (!has_privs_of(*e_.st, me, target->oid) && !has_privs_of(*e_.st, me, PgSignalBackend)) {
                    return sql_error_detail_hint("42501", terminate ? "permission denied to terminate process" : "permission denied to cancel query",
                                                 terminate ? "Only roles with privileges of the role whose process is being terminated or with privileges of the \"pg_signal_backend\" role may terminate this process."
                                                           : "Only roles with privileges of the role whose query is being canceled or with privileges of the \"pg_signal_backend\" role may cancel this query.", "");
                }
            }
        }
        if (own) {
            if (terminate) return sql_error("57P01", "terminating connection due to administrator command");
            return sql_error("57014", "canceling statement due to user request");
        }
        if (!e_.domains || !e_.domains->signal) {
            return sql_error("0A000", "another session's statement is cancelled by a server (msqld): this database's sessions are its program's");
        }
        // The server's sessions are of several threads: the call may wait
        // for another (the thread's other fibers run statements meanwhile).
        StackSuspend suspend;
        return e_.domains->signal(pid, terminate);
    }
    bool stats_visible(std::string_view user) const override
    {
        const Storage& st = *e_.st;
        if (!st.catalog().has_roles()) return true;
        const Who me = current_who(e_);
        if (me.super || me.name == user || has_privs_of(st, me, PgReadAllStats)) return true;
        auto r = st.catalog().role(user);
        return r && has_privs_of(st, me, r->oid);
    }
    uint32_t role_oid_of(std::string_view user) const override
    {
        auto r = e_.st->catalog().role(user);
        return r ? e_.st->catalog().role_oid(r->oid) : 10;
    }
    bool in_recovery() const override { return e_.st->reads_as_standby(); }
    Expected<bool> reload_conf() override
    {
        // PostgreSQL's: EXECUTE revoked from PUBLIC.
        if (e_.st->catalog().has_roles() && !current_who(e_).super) return sql_error("42501", "permission denied for function pg_reload_conf");
        if (!e_.domains || !e_.domains->reload_conf) return true;
        StackSuspend suspend;   // the server's main thread reads the file
        return e_.domains->reload_conf();
    }
    Expected<std::string> compare_copies(std::optional<std::string> database) override
    {
        if (e_.st->catalog().has_roles() && !current_who(e_).super) return sql_error("42501", "permission denied for function msql_compare");
        if (!e_.domains || !e_.domains->compare_copies) return sql_error("55000", "this database is not one of a group of servers");
        // It is a transaction of its own, which may wait for this one.
        if (e_.st->in_transaction()) return sql_error("25001", "msql_compare() cannot run inside a transaction block");
        StackSuspend suspend;
        return e_.domains->compare_copies(std::move(database));
    }
    Expected<std::string> change_group(std::optional<int64_t> goes, std::optional<std::string> comes, bool moves) override
    {
        if (e_.st->catalog().has_roles() && !current_who(e_).super) {
            return sql_error("42501", std::format("permission denied for function msql_group_{}", moves ? "move" : !comes ? "remove" : goes ? "replace" : "add"));
        }
        if (!e_.domains || !e_.domains->change_group) return sql_error("55000", "this database is not one of a group of servers");
        StackSuspend suspend;   // till the group has confirmed it
        return e_.domains->change_group(goes, std::move(comes), moves);
    }
    Expected<std::vector<Database::HbaRuleRow>> hba_file_rules() const override
    {
        if (e_.st->catalog().has_roles() && !current_who(e_).super) return sql_error("42501", "permission denied for view pg_hba_file_rules");
        if (!e_.domains || !e_.domains->hba_file_rules) return std::vector<Database::HbaRuleRow>{};
        StackSuspend suspend;
        return e_.domains->hba_file_rules();
    }
    std::vector<Database::DomainRow> domains() const override
    {
        if (!e_.domains || !e_.domains->list) return {};
        return e_.domains->list();
    }
    int32_t thread() const override
    {
        if (!e_.domains || !e_.domains->thread) return -1;
        return e_.domains->thread();
    }
    std::vector<Database::CacheRow> caches() const override
    {
        if (!e_.domains || !e_.domains->caches) return {};
        return e_.domains->caches();
    }
    std::vector<GroupRow> group() const override
    {
        if (!e_.domains || !e_.domains->group) return {};
        return e_.domains->group();
    }
    std::vector<CopyRow> copies() const override
    {
        if (!e_.domains || !e_.domains->copies) return {};
        return e_.domains->copies();
    }
    std::vector<HealthRow> health() const override { return e_.domains && e_.domains->health ? e_.domains->health() : std::vector<HealthRow>(); }
    std::optional<LogPlace> place() const override { return e_.domains && e_.domains->place ? e_.domains->place() : std::nullopt; }
    std::vector<Database::WorkerRow> workers() const override
    {
        if (!e_.domains || !e_.domains->workers) return {};
        return e_.domains->workers();
    }
    std::optional<bool> close_branch(std::string_view branch) override
    {
        if (!e_.domains || !e_.domains->close_branch) return std::nullopt;
        StackSuspend suspend;   // the sessions that it waits for end their statements meanwhile, on this thread
        return e_.domains->close_branch(std::string(branch));
    }
    Expected<void> checkout(std::string_view branch) override
    {
        if (!e_.domains || !e_.domains->checkout) return Session::checkout(branch);
        if (!e_.st->has_branches()) {
            return sql_error_detail("0A000", "this database has no branches",
                                    "Branches are a store of branches' (a database made with --store swmr).");
        }
        if (e_.st->in_block()) {
            return sql_error("25001", "memoria_checkout cannot run inside a transaction block");
        }
        // What is a session's of its branch's database does not move to
        // another's (docs/sql-branches-design.md 4.1): its settings do.
        const char* held = nullptr;
        if (e_.st->catalog().temp() && !e_.st->catalog().temp()->name.empty()) held = "temporary relations";
        else if (e_.cursors && !e_.cursors->by_name.empty()) held = "open cursors";
        else if (!listening_channels().empty()) held = "LISTEN channels";
        if (held) {
            return sql_error_detail("55000", std::format("memoria_checkout: the session has {}", held),
                                    "They are of the branch's database: DISCARD ALL (or their DROP, CLOSE, UNLISTEN) first.");
        }
        StackSuspend suspend;
        LOGOS_TRY_VOID(e_.domains->checkout(session_of(e_).pid, std::string(branch)));
        e_.checkout_to = std::string(branch);
        return {};
    }
    Expected<std::string> set_domains(std::string_view spec) override
    {
        if (!e_.domains || !e_.domains->set) {
            return sql_error("0A000", "domains are a server's (msqld): this database has none to change");
        }
        Expected<std::string> r = std::string{};
        {
            StackSuspend suspend;   // P-R10: it waits for the home thread
            r = e_.domains->set(spec);
        }
        if (!r) return sql_error("22023", sql_message(r.error()));
        return std::move(*r);
    }
    std::optional<store::DomainCacheStats> domain_cache_stats(int key) const override
    {
        return e_.st->domain_cache_stats(key);
    }
    std::vector<std::string> listening_channels() const override
    {
        if (!e_.session) return {};
        std::lock_guard lk(e_.session->mutex);
        return {e_.session->channels.begin(), e_.session->channels.end()};
    }
    std::vector<PreparedInfo> prepared() const override
    {
        std::vector<PreparedInfo> r;
        if (!e_.prepared) return r;
        for (const auto& [name, n]: e_.prepared->by_name) {
            describe_dml(*n.p);
            r.push_back(PreparedInfo{name, n.p->text, n.p->param_types, n.p->types, n.from_sql});
        }
        return r;
    }

private:
    Engine& e_;
    StoreAccess* at_{};
    Session* prev_{};
    Prepared* listener_{};
};
Expected<Value> param_value(const Value& v, SqlType t, TextPool& pool);
Expected<void> settle_params(Prepared& p);

Expected<void> rebind(Prepared& p);
Expected<void> run_exec_target(Prepared& p, Prepared& t, std::span<const BExprP> args);
Expected<void> arm_interrupt(Engine& e, Ctx& ctx);
Expected<void> check_shape(Prepared& p);

Expected<void> check_perms(Engine& e, const std::vector<PermNeed>& needs, bool rls_first = true);
// changes.cpp: whether the plan can pass on the rows of its changes_of as they come.
Expected<void> listens_alone(const Plan& p);
Expected<void> check_any(Engine& e, uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name);
Expected<std::vector<BExprP>> bind_exec_args(Prepared& p, Exprs args, std::string_view name, Prepared& target);
Expected<void> bind(Prepared& p);
void describe_dml(Prepared& p);
Expected<void> prepare_ctes(Prepared& p, std::vector<CteRef> with, bool recursive, const std::shared_ptr<const void>& doc);

Expected<void> run_fn_statement(Prepared& p, std::span<const Value> args, Ctx& outer, size_t max_rows, std::vector<Value>* one,
                                NestedStmt* nested = nullptr);
Expected<void> run_maintenance(Prepared& p);
Expected<void> set_transaction_snapshot(Prepared& p);
Expected<StmtRowsScope> run_cte_stmts(Prepared& p, Ctx& ctx);

Expected<SExpr> column_default(Binder& b, const Column& col);

// COPY's server file (Database::allow_server_files; docs/sql-copy-design.md):
// opened when the statement runs, as BeginCopyFrom's and BeginCopyTo's, with
// their errors; the streams of the statement read or write it.
struct CopyFile {
    std::FILE* f{};
    ~CopyFile()
    {
        if (f) std::fclose(f);
    }
};
Expected<void> open_copy_file(Prepared& p, bool from, std::shared_ptr<CopyFile>& file);
Expected<void> run_copy_from(Prepared& p, Ctx& ctx);
Unexpected catalog_write_denied(Engine& e, std::string_view name);
Unexpected not_as_trigger(const Function& f);
Expected<void> run_insert(Prepared& p, Ctx& ctx);
Expected<void> rows_unchanged(Storage& st, const Table& t, const std::vector<int64_t>& ids, const Rows& olds, bool del);

// G1 (docs/sql-pg-gaps-design.md): UPDATE ... FROM F WHERE W and DELETE ...
// USING F WHERE W, PostgreSQL's meaning: a target row is written when F has
// a row W joins it with (the first one found, when there are several). The
// join is a query, J = SELECT <the target's key>, <F's columns the SET
// values and RETURNING read> FROM target, F WHERE W, planned as any (a hash
// join on W's equalities); its rows by the key in a hash table. The
// statement then runs over the target alone: a row is hit when J has its
// key, and its SET values and RETURNING items are bound over the target's
// columns and F's after them, J's values (Binder::join_target). W's
// conditions that read the target alone are the statement's WHERE too (an
// index finds the rows by them).

Expected<void> run_update_delete(Prepared& p, Ctx& ctx);
namespace merge_ast {

ExprH lit(Lit k, std::string text, Pos pos);
ExprH binary(std::string op, ExprH a, ExprH b, Pos pos);
ExprH is(std::string what, bool negated, ExprH a, ExprH b, Pos pos);
}   // namespace merge_ast

Expected<void> run_dml(Prepared& p, Ctx& ctx);
// The schema a statement creates its object in (its name as written: schema, name, the
// name's place, ON COMMIT).
struct CreationName {
    std::string schema, name;
    Pos name_pos{};
    char on_commit{};
};
Expected<uint64_t> creation_schema(Storage& st, const CreationName& s, bool temp, bool implied = false);
inline Expected<uint64_t> creation_schema(Storage& st, NamedRef s, bool temp, bool implied = false)   // B5b
{
    return creation_schema(st, CreationName{std::string(s.schema()), std::string(s.name()), s.name_pos()}, temp, implied);
}
inline Expected<uint64_t> creation_schema(Storage& st, RoutineRef s, bool temp, bool implied = false)   // B5e2
{
    return creation_schema(st, CreationName{std::string(s.schema()), std::string(s.name()), s.name_pos()}, temp, implied);
}
inline Expected<uint64_t> creation_schema(Storage& st, TypeDefRef s, bool temp, bool implied = false)   // B5d
{
    return creation_schema(st, CreationName{std::string(s.schema()), std::string(s.name()), s.name_pos()}, temp, implied);
}
inline Expected<uint64_t> creation_schema(Storage& st, CreateTableRef s, bool temp, bool implied = false)   // B5g2
{
    return creation_schema(st, CreationName{std::string(s.schema()), std::string(s.name()), s.name_pos(), s.on_commit()}, temp, implied);
}
inline Expected<uint64_t> creation_schema(Storage& st, ViewRef s, bool temp, bool implied = false)   // B5g1
{
    return creation_schema(st, CreationName{std::string(s.schema()), std::string(s.name()), s.name_pos()}, temp, implied);
}
void keep_on_commit(Storage& st, CreateTableRef s, const Table& t);   // B5g2
// ---- partitions.cpp

// CREATE TABLE ... AS: a table of the query's columns (unknown types as text),
// its rows the query's. The catalog keeps the table's columns as a CREATE
// TABLE, not the query (a load does not run it again).
// ---- P1b: partitions (docs/sql-fts-extensions-design.md)

Expected<void> must_own(Engine& e, uint64_t rid, std::string_view what, std::string_view name);
bool btree_hash_opclass(bool hash, std::string_view name);
Expected<void> check_part_spec(Storage& st, const Table& t, const PartSpecDef& spec);
Expected<void> check_part_unique(Storage& st, const Table& t, const PartSpecDef* spec, const std::vector<int>& cols, const char* what);

// CREATE TABLE name PARTITION OF parent FOR VALUES ... (PostgreSQL's
// DefineRelation for a partition, transformPartitionBound,
// check_new_partition_bound, check_default_partition_contents).
void notice(Prepared& p, std::string_view state, std::string message, std::string detail, const char* severity);
Expected<void> each_partition_own(Storage& st, uint64_t root,
                                  const std::function<Expected<void>(const Table&, std::vector<ColumnDef>&, std::vector<CheckDef>&,
                                                                     std::vector<PartKeySql>&)>& fn);
Index index_cols_as(Index ix, const Table& from, const Table& to);
std::string index_key_label(ExprRef e0);
bool same_index_def(const Index& a, const Index& b, const Table& t);   // expressions over t
const Index* index_of_rid(Storage& st, uint64_t rid);
std::vector<const Index*> index_children(Storage& st, uint64_t rid);
Expected<std::vector<std::string>> partition_keys_of(Storage& st, const Table& t);
Expected<void> validate_part_index(Storage& st, std::string key);

Expected<void> index_partitions(Storage& st, const Table& t, std::string pkey);
Expected<void> index_partitions(Storage& st, const Table& t, std::string pkey);
void index_subtree(Storage& st, const std::string& key, std::vector<std::string>& out);

// P1c2b: a partition's keys (docs/sql-fts-extensions-design.md); below.
Expected<bool> partition_key_ensured(Storage& st, const Table& t, const std::string& pname, const std::string& ckey, bool same_kind = false);
Expected<bool> key_partitions(Storage& st, const Table& t, const std::string& name);
Expected<void> partition_keys_ensured(Storage& st, const Table& t, const std::string& ckey);
Expected<void> partition_triggers_cloned(Storage& st, const Table& t, const std::string& ckey);   // P1c3
Expected<void> partition_fkeys_cloned(Storage& st, const Table& t, const std::string& ckey, bool check_rows, Ctx& ctx);   // P1c4a
Expected<void> partition_fkeys_detached(Storage& st, const Table& t, const std::string& ckey);   // P1c4a
Expected<void> fkey_clones_dropped(Storage& st, const Table& t, const std::string& name);   // P1c4a
Expected<void> fk_clone_into(Storage& st, const ForeignKey& pfk, const std::string& ckey, bool check_rows, Ctx& ctx);   // P1c4a
Expected<void> fk_ref_parts_refreshed(Storage& st);   // P1c4b
Expected<void> fk_partition_removable(Storage& st, const Table& part, Ctx& ctx);   // P1c4b
Expected<void> alter_constraint(Prepared& p, const std::string& key, Ctx& ctx);
Expected<void> fk_rows_checked(Storage& st, const Table& t, const ForeignKey& fk, Ctx& ctx);   // P1c4a
Expected<void> fk_tree_alter(Storage& st, const std::string& key, const std::string& name,
                             const std::function<Expected<void>(const Table&, ForeignKey&)>& change);   // P1c4a
Expected<void> create_fkeys(Storage& st, const std::string& key, const std::vector<FkDef>& defs, bool check_rows, Ctx& ctx, bool only = false);
Expected<void> partition_trigger_clones_dropped(Storage& st, const std::string& ckey);
std::vector<std::string> key_col_names(const Table& t, const UniqueKey& u);
const UniqueKey* key_of_name(const Table& t, std::string_view name);
std::pair<std::shared_ptr<const Table>, const UniqueKey*> key_index_named(Storage& st, std::string_view schema, std::string_view name);
Expected<void> rename_by_text(Storage& st, const Table& t, std::string_view name, std::string_view now);
Expected<void> constraint_tree_renamed(Storage& st, const std::string& key, const std::string& name, const std::string& now);
Expected<void> rename_key(Storage& st, const std::string& key, const std::string& name, const std::string& now);
Expected<void> add_key_using_index(Prepared& p, const std::string& key);   // S17
Expected<void> validate_part_key(Storage& st, std::string tkey, std::string name);
Expected<void> create_partition(Prepared& p, Ctx& ctx, uint64_t schema);
Expected<std::vector<std::shared_ptr<Table>>> leaves_of(Storage& st, const Table& t);
std::vector<std::string> key_col_names(const Table& t, const UniqueKey& u);
const UniqueKey* key_of_name(const Table& t, std::string_view name);
Expected<bool> partition_key_ensured(Storage& st, const Table& t, const std::string& pname, const std::string& ckey, bool same_kind);
Expected<bool> key_partitions(Storage& st, const Table& t, const std::string& name);
Expected<void> partition_keys_ensured(Storage& st, const Table& t, const std::string& ckey);
Expected<void> validate_part_key(Storage& st, std::string tkey, std::string name);
Expected<void> drop_attached_keys(Storage& st, const Table& t, const std::string& name);
Expected<void> relink_keys(Storage& st, const Table& t, const std::string& before, const std::string& after);
Expected<void> attach_partition(Prepared& p, Ctx& ctx, const std::string& pkey);
Expected<void> detach_partition(Prepared& p, Ctx& ctx, const std::string& pkey);

std::string row_relation(Storage& st, const Table& t, const Row& row, Ctx& ctx);

Expected<void> not_in_use(Prepared& p, const Table& t, std::string_view what);
Expected<void> alter_partition(Prepared& p, const std::string& key, Ctx& ctx);
Expected<void> create_table_as(Prepared& p, Ctx& ctx);

Expected<void> check_any(Engine& e, uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name);
Expected<void> not_in_use(Prepared& p, const Table& t, std::string_view what);

// G11: REFRESH MATERIALIZED VIEW (matview.c's ExecRefreshMatView): its query
// run again, its rows replaced; WITH NO DATA: removed, not populated.
Expected<void> schema_usage(Engine& e, const std::string& schema);
Expected<void> lock_table(Prepared& p);
Expected<void> refresh_matview(Prepared& p, Ctx& ctx);
std::string described(Storage& st, const std::string& key);
std::string shown_rel(Storage& st, const std::string& key, const std::string& name);

// A view's columns as its query binds now: names (its own list's first),
// types; none when it does not bind.
struct ViewShape {
    std::vector<std::string> names;
    std::vector<std::pair<TypeId, TypeId>> types;
    bool operator==(const ViewShape&) const = default;
};
std::optional<ViewShape> reader_shape(Storage& st, const std::string& key);
Expected<std::vector<std::tuple<std::string, uint64_t, std::string>>>
readers_depth_first(Storage& st, std::vector<std::tuple<std::string, uint64_t, std::string>> firsts, const std::vector<std::string>& skip);
// ---- sequences.cpp

Expected<std::string> make_serial_sequence(Storage& st, uint64_t schema, const std::string& table, const std::string& column,
                                           TypeId type, const std::function<bool (const std::string&)>& also,
                                           std::span<const SeqOpt> opts = {});
ExprH serial_default(const Storage& st, const Sequence& q);
std::string seq_key(const Sequence& q);
Expected<void> unlink_defaults(Storage& st, uint64_t toid, std::optional<int16_t> attnum);
Expected<void> link_default(Storage& st, uint64_t toid, int16_t attnum, ExprRef def);
std::shared_ptr<const Sequence> identity_sequence(const Storage& st, uint64_t toid, int16_t attnum);
Expected<void> drop_owned(Storage& st, uint64_t toid, std::optional<int16_t> attnum);
Expected<void> alter_by_text(Storage& st, const Table& t, const std::string& text);
std::string column_named(const Table& t, int16_t attnum);
// ---- depends.cpp (S9b of docs/sql-stored-expressions-design.md)

// An object or a part of one: what depends on what.
struct DepObject {
    enum class K: uint8_t {
        schema, relation, sequence, index, function, type,
        array_type, row_type,             // a type's array type, a relation's row type (made with it)
        trigger, policy, default_, column, check, fkey,   // a relation's, by `name`
        domain_check, attribute,          // a type's, by `name`
        key                               // a table's unique constraint, by `name` (S9c)
    };
    K kind{};
    uint64_t rid{};      // the object's; a part's: the relation's or the type's
    std::string name;    // a part's
    auto operator<=>(const DepObject&) const = default;
};
struct Dependent {
    DepObject it;
    bool root{};         // named by the DROP
    bool automatic{};    // a part of another that goes, unnamed
    std::string shown;   // "view v"
    std::string on;      // what it was found to depend on
};
// The objects and all that depends on them, in the order they go: each after what depends on it.
Expected<std::vector<Dependent>> dependents_of(Storage& st, const std::vector<DepObject>& roots);
std::optional<DepObject> relation_object(const Storage& st, const std::string& key);
// S13: the types of the columns (of attributes) named are to change: refused, 0A000, by what names one and
// cannot follow (`views`: a view too).
Expected<void> retyped(Storage& st, const std::vector<DepObject>& roots, bool views);
// S14: the CHECKs that read one of them: the columns' tables' own, then other tables', each once.
Expected<std::vector<DepObject>> checks_reading(Storage& st, const std::vector<DepObject>& roots);
// The first of `roots` that `by` names, null: none.
Expected<const DepObject*> named_root(Storage& st, const std::vector<DepObject>& roots, const DepObject& by);
// S12: a column and its partitions' of the name, the partitions before their parent, each level's by age.
std::vector<DepObject> column_and_partitions(const Storage& st, const Table& t, std::string_view col);
// DROP of the objects: RESTRICT refused (2BP01) while others depend on them, CASCADE takes
// those too; what goes beyond the objects (`all`: with them) into `dropped`, as the NOTICE
// names it. No statement (p, ctx: null): the session's own, of temporary relations.
Expected<void> drop_objects(Storage& st, Prepared* p, Ctx* ctx, const std::vector<DepObject>& roots, bool cascade,
                            std::vector<std::string>* dropped = nullptr, bool all = false);
Expected<void> drop_trigger_clones(Storage& st, const Table& t, const std::string& name);
// ---- sequences.cpp

std::string command_tag(const Stmt& s, int64_t changes, int64_t rows, bool was_aborted);
void notice(Prepared& p, std::string_view state, std::string message, std::string detail = {}, const char* severity = "NOTICE");
void cascade_notice(Prepared& p, const std::vector<std::string>& dropped);
Expected<void> discard_temp(Storage& st);
Expected<void> on_commit_actions(Storage& st);
void forget_rolled_back(Storage& st);

Expected<void> reset_all(Engine& e, bool user);
std::pair<std::string, const char*> drop_missing(const Storage& st, const char* kind, std::string_view schema,
                                                 std::string_view name, const char* code);
std::string drop_hint(const Storage& st, const std::string& key);
Expected<std::pair<uint64_t, int16_t>> owned_by_of(const Storage& st, const SeqOpt& o, uint64_t seq_schema);
// ---- types.cpp

// ---- user types (docs/sql-pg-gaps-design.md, G3)

std::string fn_object(const Function& f);

Expected<void> run_ddl(Prepared& p, Ctx& ctx);

// A type's dependents in PostgreSQL's order (pg_depend's: by the order they
// were made, a domain over it followed by its own): its array type's columns,
// the domains over it, the tables' columns of it. A column: (table, index,
// the type's name it has); a domain: (null, 0, its name).
struct TypeDependent {
    std::shared_ptr<const Table> table;
    size_t col{};
    std::string line;   // DETAIL's line
    bool array{};       // H-R3: a column (S9b: a function) of its array type
    // H-R3 (DROP ... CASCADE): 't' a table's column, 'd' a type over it (a
    // domain's, a range's), 'c' a composite's attribute, 'f' a function; its RID.
    char kind{};
    uint64_t rid{};
};
// `deep`: with what depends on the types over it.
void type_dependents(Storage& st, const UserType& u, std::vector<TypeDependent>& out, bool deep = true);
Expected<void> create_type(Prepared& p);

Expected<void> alter_composite(Prepared& p, const std::shared_ptr<const UserType>& old, const Stmt& s, Ctx& ctx);
Expected<void> alter_type(Prepared& p, Ctx& ctx);
Expected<void> drop_types(Prepared& p, Ctx& ctx);
Expected<void> create_sequence(Prepared& p);
Expected<void> change_sequence(Storage& st, const std::string& key, const Sequence& old, std::span<const SeqOpt> opts);
Expected<void> alter_sequence(Prepared& p);
Expected<void> create_fkeys(Storage& st, const std::string& key, const std::vector<FkDef>& defs, bool check_rows, Ctx& ctx, bool only);
Expected<void> fk_clone_into(Storage& st, const ForeignKey& pfk, const std::string& ckey, bool check_rows, Ctx& ctx);
Expected<void> fk_ref_parts_refreshed(Storage& st);
Expected<void> fk_partition_removable(Storage& st, const Table& part, Ctx& ctx);
Expected<void> partition_fkeys_cloned(Storage& st, const Table& t, const std::string& ckey, bool check_rows, Ctx& ctx);
Expected<void> partition_fkeys_detached(Storage& st, const Table& t, const std::string& ckey);
Expected<void> fkey_clones_dropped(Storage& st, const Table& t, const std::string& name);
Expected<void> not_in_use(Prepared& p, const Table& t, std::string_view what);
std::string row_relation(Storage& st, const Table& t, const Row& row, Ctx& ctx);
Expected<void> check_rows(Storage& st, const Table& t, size_t check, Ctx& ctx);
// S14 (docs/sql-stored-expressions-design.md): what the rows meet once a table is written anew: the CHECKs
// named, bound again, the valid ones asked of their tables' rows; then foreign keys.
Expected<void> checks_hold(Storage& st, const std::vector<DepObject>& checks, Ctx& ctx);
Expected<void> fkeys_hold(Storage& st, const std::vector<DepObject>& fkeys, Ctx& ctx);
// The foreign keys, of either side, that a column of `cols` (a table's and its partitions') is in, by age,
// their types compared as the columns have them in `nt`: refused when one cannot be.
Expected<std::vector<DepObject>> fkeys_reading(Storage& st, const std::vector<DepObject>& cols, const Table& nt);
// A row of `nt`, made of t's row `old`: its columns `cols` computed (Binder::bind_computed's), not NULL.
Expected<void> rewritten_row(Storage& st, const Table& t, const Row& old, const Table& nt, const std::vector<size_t>& cols,
                             const RowChecks& computed, Row& row, Ctx& ctx);
// nt's unique keys of a column of `cols`: no two of its new rows have one key. A partitioned
// table's are its leaves', asked once they are written.
Expected<void> keys_hold(const Table& nt, const std::vector<size_t>& cols, const Rows& rows, Ctx& ctx);
Expected<void> partition_keys_hold(Storage& st, const std::vector<DepObject>& cols, Ctx& ctx);
Expected<SExpr> type_conversion(const Table& t, const Table& nt, const Stmt& s, Binder& b);
// The rows with each column `cols[k]` its conversion's value, all of them over the row as it was.
Expected<Rows> alter_column_types(Storage& st, const Table& t, const Table& nt, const std::vector<size_t>& cols,
                                  const std::vector<BExprP>& convs, const Rows& rows, const RowChecks& computed, Ctx& ctx);
Expected<void> alter_constraint(Prepared& p, const std::string& key, Ctx& ctx);
Expected<void> fk_rows_checked(Storage& st, const Table& t, const ForeignKey& fk, Ctx& ctx);
Expected<void> fk_tree_alter(Storage& st, const std::string& key, const std::string& name,
                             const std::function<Expected<void>(const Table&, ForeignKey&)>& change);
// ---- functions.cpp

// ---- user functions (docs/sql-functions-design.md, F1)

std::string write_word(const Stmt& s);
Expected<void> run_ddl(Prepared& p, Ctx& ctx);
bool writes(SK k);
bool transaction_read_only(const Engine& e);
Expected<std::vector<StmtP>> fn_statements(const Function& f, int& shift);
std::string statement_word(const Stmt& s);
Expected<std::shared_ptr<FnBody>> make_fn_body(Engine& e, const Function& f, bool at_call = true);
Expected<std::shared_ptr<NestedStmt>> nested_prepare_in(Engine& e, std::string_view sql);
Expected<std::shared_ptr<NestedStmt>> nested_prepare_in(Engine& e, const StmtP& s);
Expected<NestedResult> nested_run_in(Engine& e, NestedStmt& ns, const ParamScope* scope, std::span<const SqlType> types,
                                     std::span<const Value> params, Ctx& ctx, size_t max_rows);
Expected<std::pair<FunctionP, ExprRef>> nested_callee_in(Engine& e, NestedStmt& ns, const ParamScope* scope,
                                                                  std::span<const SqlType> types);
Expected<std::pair<std::shared_ptr<FnBody>, Prepared*>> run_fn_body(Engine& e, const Function& f, std::span<const Value> args,
                                                                    Ctx& ctx, bool first_row);
bool sql_inlinable(const Engine& e, const Function& f);
bool sql_inlined_immutable(const Engine& e, const Function& f);
Expected<Value> fn_result_value(const Value& v, SqlType to, TextPool& pool);
Expected<Value> fn_row_value(const Function& f, const Rows& rows, size_t i, TextPool& pool);

// A PL/pgSQL call: its depth counted as an SQL function's.
template <typename Fn>
auto pl_call(Engine& e, Fn&& fn) -> decltype(fn())
{
    // The stack's check is the limit; a count of calls a net under it (K-R10).
    if (e.fn_depth >= MaxFnDepth || stack_too_deep()) return stack_depth_error();
    e.fn_depth++;
    struct Dec { int& d; ~Dec() { d--; } } dec{e.fn_depth};
    return fn();
}

// F6: a call's transaction control (a nonatomic CALL's procedure's, else none).
struct NonAtomic {
    bool& b;
    bool old;
    NonAtomic(Engine& e, bool now): b(e.pl_nonatomic), old(std::exchange(e.pl_nonatomic, now)) {}
    ~NonAtomic() { b = old; }
};

// G7c: a call's own settings (PostgreSQL's fmgr_security_definer): a
// SECURITY DEFINER function runs as its owner (the role setting its owner's),
// a function's SET clauses hold while it runs; each put back at its end.
struct FnSettings final: FnFrame {
    Engine& e;
    std::vector<std::pair<std::string, std::optional<std::string>>> saved;
    std::optional<std::vector<std::string>> path;
    bool definer{};
    bool role{};

    explicit FnSettings(Engine& e): e(e) {}
    FnSettings(const FnSettings&) = delete;
    void forget(const std::string& key) override
    {
        if (key == "search_path") path.reset();
        else std::erase_if(saved, [&](const auto& x) { return x.first == key && key != "role"; });
    }
    bool holds(const std::string& key) const override
    {
        if (key == "search_path") return bool(path);
        return std::ranges::any_of(saved, [&](const auto& x) { return x.first == key; });
    }
    ~FnSettings()
    {
        std::erase(e.fn_frames, this);
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
            if (it->second) e.settings[it->first] = *it->second;
            else e.settings.erase(it->first);
        }
        if (path) e.st->set_search_path(*path);
        if (definer) e.definer_depth--;
        if (!saved.empty() || path) {
            e.identity_stale = true;
            if (role) e.st->user_changed();
        }
    }
    void save(const std::string& key)
    {
        if (std::ranges::any_of(saved, [&](const auto& x) { return x.first == key; })) return;
        const auto it = e.settings.find(key);
        saved.emplace_back(key, it == e.settings.end() ? std::nullopt : std::optional<std::string>(it->second));
        if (key == "role" || key == "session_authorization") role = true;
    }
    Expected<void> enter(const Function& f)
    {
        if (f.definer && e.st->catalog().has_roles()) {
            save("role");
            const uint64_t owner = e.st->catalog().owner_of(f.oid);
            e.settings["role"] = role_name_of(e, owner);
            e.identity_stale = true;
            e.st->user_changed();
            definer = true;
            e.definer_depth++;
        }
        for (const auto& [n, v]: f.config) {
            if (lower_ascii(n) == "search_path") {
                if (!path) path = e.st->catalog().search_path();
            }
            else if (const ParamDef* d = find_param(n)) {
                save(lower_ascii(d->name));
            }
            LOGOS_TRY_VOID(set_text(e, n, v));
        }
        e.fn_frames.push_back(this);
        return {};
    }
};
void fn_frames_forget(Engine& e, const std::string& key);

Expected<void> sql_call_result_check(const Function& f, const FnBody& body, const Prepared* last);
Expected<Value> call_user_function(Engine& e, const Function& f, std::span<const Value> args, Ctx& ctx);
// ---- triggers.cpp

ActionFire action_fire(Prepared& p, Ctx& ctx, const Table& t, bool update, std::vector<int> set_cols);
bool action_fire_rows(const TriggerFire& f, char timing);
Expected<void> action_fire_statement(TriggerFire& f, char timing);
Expected<bool> action_fire_before(TriggerFire& f, const Row& old, Row* nw);
Expected<void> action_fire_after(TriggerFire& f, const Rows& olds, const Rows* news);

Expected<void> sql_result_check(const Function& f, bool rows, std::vector<SqlType> out);
Expected<void> sql_call_result_check(const Function& f, const FnBody& body, const Prepared* last);
Expected<std::vector<std::vector<Value>>> call_user_function_rows(Engine& e, const Function& f, std::span<const Value> args, Ctx& ctx);

// CREATE FUNCTION's check of an SQL body (check_function_bodies): its
// statements bound, the last one's columns against the result. Its errors
// at their places in the CREATE's text; the result's mismatch with
// PostgreSQL's CONTEXT.
Expected<void> sql_result_check(const Function& f, bool rows, std::vector<SqlType> out);
Expected<void> sql_result_check(const Function& f, bool rows, std::vector<SqlType> out);
Expected<FunctionP> find_function(Storage& st, const FnRef& r, std::string_view kind, std::string& missing);
std::string fn_object(const Function& f);
std::string fn_object_shown(Storage& st, const Function& f);
Expected<void> compile_pl(Engine& e, const Stmt& create, Function& f, std::vector<Notice>* notices);
Expected<void> engine_savepoint(Engine& e, std::string_view name, bool internal);
Expected<void> engine_rollback_to(Engine& e, std::string_view name, bool internal);
Expected<void> engine_release(Engine& e, std::string_view name, bool internal);

Expected<void> must_own(Engine& e, uint64_t rid, std::string_view what, std::string_view name);
Expected<std::shared_ptr<const tsearch::Object>> ts_named(Storage& st, char kind, const std::string& schema, const std::string& name);
Expected<void> run_own(Prepared* p, Ctx* ctx, const std::string& text);
Expected<void> drop_collation_users(Prepared& p, Ctx& ctx, const UserCollation& c, std::vector<std::string>& dropped);
std::vector<std::shared_ptr<const tsearch::Object>> ts_users(Storage& st, const tsearch::Object& o);
std::vector<std::pair<uint64_t, std::string>> ts_literal_dependents(Storage& st, const tsearch::Object& o);
std::string ts_desc(Storage& st, const tsearch::Object& o);
bool owns_schema_of(Engine& e, uint64_t schema);
Expected<void> schema_usage(Engine& e, const std::string& schema);
Expected<std::pair<uint64_t, std::string>> role_of_spec(const Engine& e, const std::string& spec);
Expected<void> create_function(Prepared& p, Ctx& ctx);
Expected<void> drop_function(Prepared& p, Ctx& ctx);
}   // namespace session_impl

Expected<std::shared_ptr<Table>> view_table(StoreAccess& st, std::string_view key);
namespace session_impl {

bool when_column(std::string_view text, std::string_view rec, std::string_view col);
Expected<void> partition_triggers_cloned(Storage& st, const Table& t, const std::string& ckey);
Expected<void> partition_trigger_clones_dropped(Storage& st, const std::string& ckey);
Expected<void> create_trigger(Prepared& p);
Expected<void> drop_trigger(Prepared& p);
Expected<void> alter_trigger(Prepared& p);
Expected<void> enable_trigger(Prepared& p, const std::string& key);
Expected<void> alter_function(Prepared& p);
Expected<void> run_call(Prepared& p, Ctx& ctx);

Expected<void> set_transaction_modes(Engine& e, const std::vector<std::string>& modes);
Expected<void> set_constraints(Prepared& p);
Expected<void> wait_for_place(Prepared& p);
// ---- roles.cpp

Expected<void> must_own(Engine& e, uint64_t rid, std::string_view what, std::string_view name);
bool owns_schema_of(Engine& e, uint64_t schema);
Expected<void> schema_usage(Engine& e, const std::string& schema);
Expected<void> ownership_checks(Prepared& p);

std::vector<std::pair<uint32_t, std::string>> acl_dependents(Engine& e, uint64_t role);
std::vector<std::pair<std::string, uint32_t>> server_databases(const Engine& e);
std::optional<uint32_t> database_oid_named(const Engine& e, std::string_view name);
std::string database_name_of_oid(const Engine& e, uint32_t oid);
Expected<void> change_config(const Engine& e, std::vector<std::string>& cfg, UtilRef set);
Expected<void> acl_new_owner(Storage& st, uint64_t rid, uint64_t from, uint64_t to);
Expected<void> drop_owned_privileges(Storage& st, uint64_t role);
Expected<void> run_role_stmt(Prepared& p, Ctx& ctx);
std::vector<AclItem> obj_acl(const Storage& st, uint64_t rid, char kind);
std::pair<uint32_t, uint32_t> acl_mask(const Storage& st, const std::vector<AclItem>& acl, const Who& w, uint64_t owner, uint32_t all,
                                       char kind = 0);
Expected<void> run_grant(Prepared& p);
Expected<void> run_default_privs(Prepared& p);
std::vector<std::pair<uint32_t, std::string>> acl_dependents(Engine& e, uint64_t role);
Expected<void> acl_new_owner(Storage& st, uint64_t rid, uint64_t from, uint64_t to);
Expected<void> drop_owned_privileges(Storage& st, uint64_t role);
Expected<void> check_perms(Engine& e, const std::vector<PermNeed>& needs, bool rls_first);
Expected<bool> rls_applies_for(Engine& e, uint64_t rid, std::optional<uint64_t> as, bool no_error);
bool rls_member_for(Engine& e, std::span<const uint64_t> roles, std::optional<uint64_t> as);
Expected<void> check_any(Engine& e, uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name);
Expected<void> creation_checks(Prepared& p);
Expected<std::pair<uint32_t, uint32_t>> privs_asked(std::string_view text, uint32_t allowed);
Expected<std::optional<bool>> session_has_privilege(Engine& e, const Session::PrivAsk& q);
// ---- collations.cpp


std::string view_option_text(const std::pair<std::string, std::string>& o);
Expected<std::string> view_sql_with(Storage& st, const View& v, const std::vector<std::pair<std::string, std::string>>& opts);
std::string view_option_text(const std::pair<std::string, std::string>& o);
Expected<void> alter_view_options(Prepared& p);
Expected<void> run_policy(Prepared& p);
Expected<void> run_extension(Prepared& p);
Expected<void> run_collation(Prepared& p, Ctx& ctx);
// ---- servers.cpp (SV1, docs/reeve-services-design.md)
Expected<void> wait_for_fresh(Engine& e);   // follower_reads = fresh: till this server shows all that the group had confirmed by now
Expected<void> ask_services(Prepared& p);   // SV2: Prepared::asks_services, no transaction being held

Expected<std::shared_ptr<const ForeignServer>> server_named(const Storage& st, std::string_view name);   // 42704
Expected<void> wrapper_named(std::string_view name);   // 42704: another than hrpc
std::string mapping_desc(Engine& e, const UserMapping& m);   // "user mapping for alice on server shop"
Expected<void> run_server(Prepared& p);
Expected<void> run_user_mapping(Prepared& p);
// ---- text_search.cpp

std::string ts_desc(Storage& st, const tsearch::Object& o);
Expected<std::shared_ptr<const tsearch::Object>> ts_named(Storage& st, char kind, const std::string& schema, const std::string& name);
std::vector<std::pair<uint64_t, std::string>> ts_literal_dependents(Storage& st, const tsearch::Object& o);
std::vector<std::shared_ptr<const tsearch::Object>> ts_users(Storage& st, const tsearch::Object& o);
Expected<void> run_text_search(Prepared& p);
Expected<void> run_comment(Prepared& p);
// ---- ddl.cpp

Expected<void> run_ddl(Prepared& p, Ctx& ctx);
Expected<void> run_ddl(Prepared& p, Ctx& ctx);
std::vector<std::pair<std::string, uint32_t>> server_databases(const Engine& e);
std::optional<uint32_t> database_oid_named(const Engine& e, std::string_view name);
std::string database_name_of_oid(const Engine& e, uint32_t oid);
Expected<void> change_config(const Engine& e, std::vector<std::string>& cfg, UtilRef set);
Expected<void> database_statement(Prepared& p);
// ---- execute.cpp

Expected<void> execute_statement(Prepared& p);
Expected<void> arm_interrupt(Engine& e, Ctx& ctx);
void restore_locals(Engine& e);
void set_writer_timeouts(Engine& e);

// A statement; an error in a transaction aborts it (Storage::abort).
Expected<void> execute_run(Prepared& p);
Expected<void> reset_all(Engine& e, bool user);

void drain_producer(Prepared& p);
void hand_over(Prepared& p);
void stop_producer(Prepared& p);
void start_producer(Prepared& p);
void wait_producer(Prepared& p);
Expected<bool> producer_next(Prepared& p);
Expected<void> fetch_cursor(Prepared& p);
Expected<void> execute_prepared(Prepared& p);
Expected<void> execute_run(Prepared& p);
Expected<void> declare_cursor(Prepared& p, Ctx& ctx);
Expected<void> fetch_cursor(Prepared& p);
Expected<void> cursor_rows(Cursor& c0, const std::vector<size_t>& rows, Rows& out);
Expected<void> check_shape(Prepared& p);
Expected<void> rebind(Prepared& p);
Expected<void> run_exec_target(Prepared& p, Prepared& t, std::span<const BExprP> args);
bool writes(SK k);
std::string write_word(const Stmt& s);
Expected<void> set_transaction_modes(Engine& e, const std::vector<std::string>& modes);
Expected<void> set_transaction_snapshot(Prepared& p);
Expected<void> run_maintenance(Prepared& p);
Expected<void> execute_statement(Prepared& p);
bool lazy_kind(const Prepared& p);
void hand_over(Prepared& p);
void start_producer(Prepared& p);
void wait_producer(Prepared& p);
void drain_producer(Prepared& p);

// The next row into p.current from p's producer: false at its end (its
// fiber joined, its error given once).
Expected<bool> producer_next_rows(Prepared& p);
Expected<bool> producer_next(Prepared& p);
Expected<bool> producer_next_rows(Prepared& p);
void stop_producer(Prepared& p);
}   // namespace session_impl

}   // namespace memoria::sql

namespace memoria::sql::pg_port {

// ---- api.cpp

void set_tsearch_data_dir(std::string dir);
}   // namespace memoria::sql::pg_port

namespace memoria::sql {

// ---- handlers.cpp

// A statement's handlers, by its kind (docs/sql-architecture-design.md, M1): the
// runs execute_statement and run_ddl dispatch to, one entry a kind.
struct StmtHandler {
    // Before the statement's start (transaction control, the session's
    // statements): true when it ended the statement, false when it goes on.
    Expected<bool> (*control)(Prepared& p) = nullptr;
    // In the statement, after its start: its run (none: nothing to run).
    Expected<void> (*run)(Prepared& p, Ctx& ctx) = nullptr;
    // DDL's: run by run_ddl, under its checks and an ALTER TABLE's passes. A
    // kind no entry names is DDL's with no run: the checks, then nothing.
    bool ddl = true;
};
const StmtHandler& stmt_handler(SK kind);

namespace session_impl {
Expected<void> run_set_transaction(Prepared& p, Ctx& ctx);
Expected<void> run_do_block(Prepared& p, Ctx& ctx);
Expected<void> run_discard(Prepared& p, Ctx& ctx);
Expected<void> run_create_table(Prepared& p, Ctx& ctx);
Expected<void> run_alter_table(Prepared& p, Ctx& ctx);
Expected<void> run_truncate(Prepared& p, Ctx& ctx);
Expected<void> run_drop_relation(Prepared& p, Ctx& ctx);
Expected<void> run_drop_sequence(Prepared& p, Ctx& ctx);
Expected<void> run_create_schema(Prepared& p, Ctx& ctx);
Expected<void> run_drop_schema(Prepared& p, Ctx& ctx);
Expected<void> run_rename(Prepared& p, Ctx& ctx);
Expected<void> run_create_index(Prepared& p, Ctx& ctx);
Expected<void> run_create_view(Prepared& p, Ctx& ctx);
Expected<void> run_query(Prepared& p, Ctx& ctx);
Expected<void> prepare_named(Prepared& p);
Expected<void> execute_named(Prepared& p);
Expected<void> run_copy_to(Prepared& p);
Expected<void> control_begin(Prepared& p);
Expected<void> control_set_transaction(Prepared& p);
Expected<void> control_checkpoint(Prepared& p);
Expected<void> control_commit(Prepared& p);
Expected<void> control_close_cursor(Prepared& p);
Expected<void> control_notify(Prepared& p);
Expected<void> control_set(Prepared& p);
Expected<void> control_deallocate(Prepared& p);
}   // namespace session_impl

}   // namespace memoria::sql
