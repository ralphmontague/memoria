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

// What runs asks of its session (docs/sql-catalog-split-design.md): nested statements,
// settings, privileges, advisory locks, the server's sessions. The session implements it
// (lib/session/internal.hpp); the catalog's relations and the engines call it.

#pragma once

#include "catalog.hpp"
#include "../types/rows.hpp"

#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::sql {

struct Ctx;
struct Cursors;
struct FkDeferred;
struct ParamScope;
struct SessionEntry;
class Storage;
class ActorHost;
class ServicePeer;
struct ForeignServer;
struct ServiceDescription;

inline constexpr uint64_t PublicOid = 4;

// Column i's attnum.
inline int16_t attnum_of(const Table& t, size_t i) noexcept
{
    return t.cols[i].attnum ? t.cols[i].attnum : int16_t(i + 1);
}

// The parts of a statement's text that were composed into it (docs/reeve-design.md, 7.1): a name
// in one is never a WITH query from outside it. `doc` is the statement's document, since views
// and policies have places in texts of their own.
struct ClosedTexts {
    const void* doc{};
    std::vector<std::pair<uint32_t, uint32_t>> at;   // [begin, end) each, bytes of the text
    bool hides(uint32_t name, uint32_t with) const noexcept
    {
        for (const auto& [b, e]: at) {
            if (name >= b && name < e && (with < b || with >= e)) return true;
        }
        return false;
    }
};

// A statement of a PL/pgSQL function run by the session (docs/sql-functions-design.md,
// 4): prepared once, run with the variables as its parameters.
struct NestedStmt {
    virtual ~NestedStmt() = default;
    bool bind_failed{};   // its last run's error was its binding's (a plan's error)
    ClosedTexts closed;   // set by who composed its text
    std::string_view writes;   // the word of a statement that writes ("INSERT"), empty if it reads (K-R9)
    // A parameter, an array that its caller can change in place (-1: none): of the expression `$n || x` only x is
    // computed, and `appended` says so.
    int grows{-1};
    bool appended{};
};

// A nested statement's rows: its Rows, or the one row of a simple expression's
// SELECT (PostgreSQL's simple expressions: no executor, no rows kept). `->` as a
// pointer's, as the Rows' were read.
struct NestedRows {
    const Rows* rows{};
    std::span<const Value> one;
    bool single{};
    size_t size() const noexcept { return single ? 1 : rows ? rows->size() : 0; }
    bool empty() const noexcept { return size() == 0; }
    size_t arity() const noexcept { return single ? one.size() : rows ? rows->arity() : 0; }
    Value cell(size_t i, size_t c) const noexcept { return single ? one[c] : rows->cell(i, c); }
    const NestedRows* operator->() const noexcept { return this; }
};

struct NestedResult {
    NestedRows rows;                    // a query's rows, RETURNING's; valid until it runs again
    std::span<const std::string> names;
    std::span<const SqlType> types;
    uint64_t changes{};                 // INSERT, UPDATE, DELETE: the rows changed
    bool query{};                       // it returns rows (a query, RETURNING)
    bool dml{};                         // INSERT, UPDATE, DELETE (with RETURNING: query too)
};

// G13: advisory locks (docs/sql-pg-gaps-design.md): a key is the locktag's
// fields after the database's: (key >> 32, key & 0xffffffff, 1) of a bigint,
// (k1, k2, 2) of two int4s. A session is its entry (an embedded one's pid is
// the process's, shared).
struct AdvisoryKey {
    uint32_t f2{}, f3{};
    uint16_t f4{};
    auto operator<=>(const AdvisoryKey&) const = default;
};

// G13: Fn::advisory's first argument.
inline constexpr int64_t AdvExcl = 1, AdvXact = 2, AdvTry = 4, AdvUnlock = 8, AdvAll = 16;

struct AdvisoryLock {
    struct Hold {
        const SessionEntry* who;
        int32_t pid;
        bool excl;
        uint32_t session, xact;   // the session's and its transaction's counts
    };
    struct Wait {
        const SessionEntry* who;
        int32_t pid;
        bool excl;
        uint64_t seq;    // the order of the waits (PostgreSQL's wait queue)
        int64_t since;   // timestamptz (pg_locks' waitstart)
    };
    std::vector<Hold> holds;
    std::vector<Wait> waits;
};

// What Reeve has for models (docs/reeve-design.md, 11): the functions' and the relations'
// numbers, a relation's cell.
enum class ReeveFn : uint8_t { try_, report, with, why, service, interface, actor_why, actor_would };
enum class SessionRelation : uint8_t { runs, steps, modules, functions, calls, uses, refused, methods };
struct SqlRows {
    std::shared_ptr<const std::vector<std::vector<Value>>> rows;   // null: none
    std::vector<SqlType> types;
};
using SessionCell = std::variant<std::monostate, int64_t, std::string, bool, double>;

// What a statement of SQL uses of the database, told by the binder without a run
// (docs/reeve-design.md, 11.6).
struct SqlUse {
    char does{};                      // 'r' reads, 'w' writes, 'm' makes, changes or drops, 'c' calls a function
    std::string schema, relation, column;   // column empty: none told
    bool operator==(const SqlUse&) const = default;
};
struct SqlUses {
    std::vector<SqlUse> uses;
    std::optional<Error> error;       // it does not bind; `uses` then by the names in its text
};

// A database in memory where the statements of actors' handlers run (docs/reeve-actors-design.md, 2). Its schema of tables that no
// statement names: a handler sees them by views.
constexpr std::string_view BenchSchema = "reeve_own";
struct Bench {
    // Who may end what runs there, and when it ends anyway.
    struct Within {
        Interrupt* interrupt{};
        std::chrono::steady_clock::time_point deadline{std::chrono::steady_clock::time_point::max()};
    };
    virtual ~Bench() = default;
    // One transaction of it, at this time, `reeve.actor` being the actor's number there; an
    // error of `fn` undoes it. What the thread does meanwhile elsewhere waits.
    virtual Expected<void> run(int64_t now, int64_t actor, const Within& within, const std::function<Expected<void>(Ctx&, Storage&)>& fn) = 0;
};

struct ToActor {
    uint64_t actor{};
    std::string type;                 // it is made first; else empty
    std::vector<uint8_t> message;
};

class Session {
public:
    virtual ~Session() = default;
    virtual Expected<std::unique_ptr<Bench>> bench(std::string_view setup)
    {
        (void)setup;
        return sql_error("0A000", "a session is needed here");
    }
    // `reeve_try(code)`, `reeve_report()`, `reeve_with(module, piece)`,
    // `reeve_why(code, row)`, `reeve_actor_why(actor, fact)`, `reeve_actor_would(actor, facts)`; none: a NULL.
    virtual Expected<std::optional<std::string>> reeve(ReeveFn f, std::string_view a, std::string_view b, Ctx& ctx)
    {
        (void)f; (void)a; (void)b; (void)ctx;
        return sql_error("0A000", "a session is needed here");
    }
    // `m.f(..)` of another module: what SQL knows of it, null for what it has no function for (one that takes a function, or a set of
    // rules); an error if the session's role may not call it.
    virtual Expected<FunctionP> open_function(std::string_view module, std::string_view name)
    {
        (void)module; (void)name;
        return FunctionP();
    }
    // `run` with what the function has of its own: its owner's rights, its settings.
    virtual Expected<void> with_settings(const Function& f, const std::function<Expected<void>()>& run) { (void)f; return run(); }
    // The database's actors; null: it has none, and `make` does not say that it is to have.
    virtual Expected<std::shared_ptr<ActorHost>> actor_host(bool make)
    {
        (void)make;
        return sql_error("0A000", "a session is needed here");
    }
    // A message for one of these actors that goes when the transaction is committed, and not at all if it is rolled back, to a savepoint before it
    // too. How surely, the setting `actor_send` says.
    virtual Expected<void> at_commit(Ctx& ctx, std::shared_ptr<ActorHost> to, ToActor message)
    {
        (void)ctx; (void)to; (void)message;
        return sql_error("0A000", "a session is needed here");
    }
    // SV2 (docs/reeve-services-design.md): a service that the session's role may use; who is behind it; its description put into the
    // catalog, unless the server has become another one meanwhile.
    virtual Expected<std::shared_ptr<const ForeignServer>> service(std::string_view name)
    {
        (void)name;
        return sql_error("0A000", "a session is needed here");
    }
    virtual bool may_use(const ForeignServer& s) const { (void)s; return false; }
    virtual Expected<std::shared_ptr<ServicePeer>> service_peer(const ForeignServer& s)
    {
        (void)s;
        return sql_error("0A000", "a session is needed here");
    }
    // SV3: while a program waits for `what`, outside of the database, and holds nothing of the database: shown in pg_stat_activity and
    // told to who runs the session (Database::set_waiting). Empty: it goes on, which may take its time too.
    virtual void waits_for(std::string_view what) { (void)what; }
    // The rows of a relation, unless only what comes is asked for, and then its changes, commit by commit, till `sink` says false. For the
    // statement that the client waits for, and no other.
    using ChangeSink = std::function<Expected<bool>(bool there, int64_t commit, RowRef row)>;
    virtual Expected<bool> changes_of(uint64_t table, bool rows, Ctx& ctx, const ChangeSink& sink)
    {
        (void)table; (void)rows; (void)ctx; (void)sink;
        return sql_error("0A000", "changes_of is not possible here");
    }
    virtual Expected<void> keep_description(const ForeignServer& of, std::shared_ptr<const ServiceDescription> d)
    {
        (void)of; (void)d;
        return sql_error("0A000", "a session is needed here");
    }
    // A mark: what comes after it is forgotten by `forget_at_commit`.
    virtual uint64_t at_commits() const { return 0; }
    virtual void forget_at_commit(uint64_t mark) { (void)mark; }
    // An array of documents that a statement of Reeve's reads as a relation, `reeve_rows(number)`; null: none.
    virtual SqlRows held_rows(int64_t number) const { (void)number; return {}; }
    // The rows that actors have in a `pub state`, `reeve_state("module.actor.state")`; `actor`: this one's alone.
    virtual Expected<SqlRows> state_rows(std::string_view state, const std::optional<std::string>& actor, Ctx& ctx)
    {
        (void)state, (void)actor, (void)ctx;
        return sql_error("0A000", "a session is needed here");
    }
    virtual std::vector<std::vector<SessionCell>> relation_rows(SessionRelation r) const { (void)r; return {}; }
    // `types`: the parameters' (unknown: not told). `unknown`: a name in FROM that stands for
    // a relation nobody knows yet; a statement with it is told of by its names alone.
    virtual SqlUses uses_of(std::string_view sql, std::span<const SqlType> types, std::string_view unknown) const
    {
        (void)sql; (void)types; (void)unknown;
        return {};
    }
    // F5: the triggers' functions running (pg_trigger_depth()).
    int trigger_depth{};
    // A nested statement of one SQL text (42601 for none or several).
    virtual Expected<std::shared_ptr<NestedStmt>> nested_prepare(std::string_view sql)
    {
        (void)sql;
        return sql_error("0A000", "nested statements need a session");
    }
    // S9: that of a statement parsed already.
    virtual Expected<std::shared_ptr<NestedStmt>> nested_prepare(const StmtP& s)
    {
        (void)s;
        return sql_error("0A000", "nested statements need a session");
    }
    // It run: `scope` the variables' names (none: $1.. only, EXECUTE's), `types`
    // and `params` their slots'; `max_rows` rows kept (0: all).
    virtual Expected<NestedResult> nested_run(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types,
                                              std::span<const Value> params, Ctx& ctx, size_t max_rows)
    {
        (void)s; (void)scope; (void)types; (void)params; (void)ctx; (void)max_rows;
        return sql_error("0A000", "nested statements need a session");
    }
    // A nested CALL's procedure, bound and not run; its call.
    // The types that the statement finds for its parameters, `unknown` those of `types` that it is to find: it is bound as
    // it would run, and does not run. Empty: it does not bind so.
    virtual std::vector<SqlType> nested_param_types(NestedStmt& s, std::span<const SqlType> types)
    {
        (void)s;
        (void)types;
        return {};
    }
    virtual Expected<std::pair<FunctionP, ExprRef>> nested_callee(NestedStmt& s, const ParamScope* scope, std::span<const SqlType> types)
    {
        (void)s; (void)scope; (void)types;
        return sql_error("0A000", "nested statements need a session");
    }
    // plpgsql.* settings as a call reads them (no name lookup: a call reads them
    // each time); views valid until a setting changes.
    struct PlSettings {
        std::string_view variable_conflict{"error"};
        std::string_view extra_warnings{"none"};
        std::string_view extra_errors{"none"};
        bool print_strict_params{};
        bool check_asserts{true};
    };
    virtual PlSettings pl_settings() const { return {}; }
    // A subtransaction (PL/pgSQL's EXCEPTION block, F4): begun, its number;
    // ended: rolled back or not, then released.
    virtual Expected<uint64_t> sub_begin() { return sql_error("0A000", "subtransactions need a session"); }
    virtual Expected<void> sub_end(uint64_t n, bool rollback)
    {
        (void)n; (void)rollback;
        return sql_error("0A000", "subtransactions need a session");
    }
    // A relation of Reeve is read (docs/reeve-design.md, 6): a statement that writes is an
    // error while it is; as it was before.
    virtual bool set_relation_reads(bool v) { return v && false; }
    // The statement is one of changes_of: it may not write.
    virtual bool hears_changes() const { return false; }
    // PL/pgSQL's compiled functions of the session, by their code.
    virtual std::unordered_map<const void*, std::shared_ptr<void>>* pl_caches() { return nullptr; }
    // PL/pgSQL's calls running in the session, the innermost last (GET
    // DIAGNOSTICS pg_context's lines, K-R6).
    virtual std::vector<const void*>* pl_frames() { return nullptr; }
    // F6: PL/pgSQL's cursors are the session's (SQL's DECLARE's, pg_cursors'):
    // one opened with a query's rows (42P03 if the name is taken; `scroll` -1
    // NO SCROLL); a FETCH's or MOVE's rows into `out` (its columns' types),
    // their count; closed (34000 if none). A name for an unnamed one.
    virtual Expected<void> cursor_open(const std::string& name, const NestedResult& r, int scroll, std::string_view statement)
    {
        (void)name; (void)r; (void)scroll; (void)statement;
        return sql_error("0A000", "cursors need a session");
    }
    virtual Expected<size_t> cursor_fetch(const std::string& name, const FetchDef& f, Rows* out, std::vector<std::string>* names)
    {
        (void)name; (void)f; (void)out; (void)names;
        return sql_error("0A000", "cursors need a session");
    }
    virtual Expected<void> cursor_close(const std::string& name)
    {
        (void)name;
        return sql_error("0A000", "cursors need a session");
    }
    virtual std::string cursor_unnamed() { return "<unnamed portal>"; }
    // A FOR loop's cursor kept by a COMMIT in its body (PostgreSQL's pinned portal, held).
    virtual void cursor_pin(const std::string& name, bool pin) { (void)name; (void)pin; }
    // F6: COMMIT or ROLLBACK in a procedure (a CALL's or a DO's outside a
    // transaction block, not in a function's): the statement's transaction
    // ended, a new one begun; 2D000 where it may not.
    virtual Expected<void> pl_transaction(bool rollback, bool chain)
    {
        (void)rollback; (void)chain;
        return sql_error("2D000", "invalid transaction termination");
    }
    // Before a statement of a task of Reeve: its transaction is begun if none goes on, the writer taken if it
    // writes, or if `text` calls what may. Nothing where a CALL took the writer at its start.
    virtual Expected<void> pl_begin(bool write, std::string_view text)
    {
        (void)write; (void)text;
        return {};
    }
    // The running procedure's transaction control set (EXECUTE's statements
    // are atomic); the previous setting.
    virtual bool set_nonatomic(bool v) { return v && false; }
    // docs/sql-functions-design.md: a user function's call, its arguments of its
    // input types: its value; a set-returning one's rows (each its columns, or
    // one value). Strings in the statement's pool (`ctx.pool`).
    // G5 (F59): PostgreSQL would inline a call of the function (inline_function:
    // an SQL function's one SELECT of an expression); its error's CONTEXT then
    // says "during inlining", or nothing when the arguments are not constants.
    virtual bool inlinable(const Function& fn) const
    {
        (void)fn;
        return false;
    }
    // H-R4: its inlined body immutable (the plan's constant folding evaluates
    // the functions it calls; a volatile one's error is the run's).
    virtual bool inlined_immutable(const Function& fn) const
    {
        (void)fn;
        return false;
    }
    // H-R5: format_procedure's qualifier of a function ("schema." when the
    // search path would not find it by its name and types; else empty).
    virtual std::string function_qualifier(const Function& fn) const
    {
        (void)fn;
        return {};
    }
    virtual Expected<Value> call_function(const Function& fn, std::span<const Value> args, Ctx& ctx)
    {
        (void)args; (void)ctx;
        return sql_error("0A000", std::format("function {} is called where no session runs it", fn.name));
    }
    virtual Expected<std::vector<std::vector<Value>>> call_function_rows(const Function& fn, std::span<const Value> args, Ctx& ctx)
    {
        (void)args; (void)ctx;
        return sql_error("0A000", std::format("function {} is called where no session runs it", fn.name));
    }
    // FK3: the transaction's deferred checks and the subtransaction now; none: checks are immediate.
    virtual FkDeferred* fk_deferred() { return nullptr; }
    // session_replication_role = replica: the foreign keys' checks and actions
    // do not run (PostgreSQL's RI triggers are ENABLE ORIGIN).
    virtual bool replica_role() const { return false; }
    virtual uint64_t subtransaction() const { return 0; }
    virtual Expected<std::string> show(std::string_view name) const = 0;
    // G7 (docs/sql-pg-gaps-design.md): the user the session started as;
    // pg_has_role(user, role, privilege) ('m' MEMBER, 'u' USAGE, 's' SET), the
    // users and roles by name (42704 for none).
    virtual std::string login_user() const { return "memoria"; }
    // CL7: whether the current user sees the activity of a session of
    // `user` (PostgreSQL's HAS_PGSTAT_PERMISSIONS: its own, a role it has the
    // privileges of, pg_read_all_stats'); and that user's role's OID.
    virtual bool stats_visible(std::string_view user) const { (void)user; return true; }
    virtual uint32_t role_oid_of(std::string_view user) const { (void)user; return 10; }
    // pg_has_role's: `how` 'm' MEMBER, 'u' USAGE, 's' SET, 'a' MEMBER WITH
    // ADMIN OPTION.
    virtual Expected<bool> has_role(std::string_view user, std::string_view role, char how) const
    {
        (void)user; (void)role; (void)how;
        return sql_error("0A000", "roles need a session");
    }
    // G7b: has_*_privilege's question. `what`: 't' table, 'c' column, 'a' any
    // column, 's' sequence, 'n' schema, 'd' database, 'f' function, 'T' type,
    // 'l' language, 'S' foreign server, 'F' foreign-data wrapper, 'p' tablespace; the user (none: the current; by name or
    // OID), the object by OID (none: by name), the column (by name or attnum),
    // the privileges as written. nullopt: NULL (an OID of nothing).
    struct PrivAsk {
        char what{};
        std::optional<std::string> user;
        std::optional<uint32_t> user_oid;
        std::optional<uint32_t> oid;
        std::string name;
        std::optional<std::string> column;
        std::optional<int32_t> attnum;
        std::string privs;
    };
    virtual Expected<std::optional<bool>> has_privilege(const PrivAsk& q) const
    {
        (void)q;
        return std::optional<bool>(true);
    }
    // SV1: a user mapping's options are the current user's to see (pg_user_mappings').
    virtual bool mapping_visible(const UserMapping& m) const { (void)m; return true; }
    // G7b2: the current user has one of `privs` on the object (42501 when not).
    virtual Expected<void> check_privilege(uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name) const
    {
        (void)rid; (void)kind; (void)privs; (void)what; (void)name;
        return {};
    }
    // G16: PostgreSQL's check_enable_rls (the table's policies apply to the
    // current user, or to `as`, a view owner's RID; 42501 with row_security
    // off), check_role_for_policy (the user a member of one of the roles).
    virtual Expected<bool> rls_applies(uint64_t rid, std::optional<uint64_t> as, bool no_error = false) const
    {
        (void)rid; (void)as; (void)no_error;
        return false;
    }
    virtual bool rls_member(std::span<const uint64_t> roles, std::optional<uint64_t> as) const
    {
        (void)roles; (void)as;
        return true;
    }
    virtual Expected<void> set(std::string_view name, std::string_view value) = 0;
    // set_config(name, value, is_local): the value it has after; a local one
    // is the transaction's, as SET LOCAL (outside a transaction block: the
    // statement's, so nothing after it). No value: its default (RESET's).
    virtual Expected<std::string> set_config(std::string_view name, std::optional<std::string_view> value, bool local)
    {
        (void)local;
        if (!value) return sql_error("0A000", "set_config with a NULL value is not supported here");
        LOGOS_TRY_VOID(set(name, *value));
        return show(name);
    }
    // Its SQL cursors (pg_cursors); none: no DECLARE yet.
    virtual const Cursors* cursors() const { return nullptr; }
    // Its prepared statements (pg_prepared_statements).
    struct PreparedInfo {
        std::string name, statement;
        std::vector<SqlType> params, results;
        bool from_sql{};
    };
    virtual std::vector<PreparedInfo> prepared() const { return {}; }
    // pg_notify: a NOTIFY of the transaction; pg_listening_channels.
    virtual Expected<void> notify(std::string_view, std::string_view) { return sql_error("0A000", "no session here"); }
    virtual std::vector<std::string> listening_channels() const { return {}; }
    // pg_stat_activity's sessions (the engine's registry) and pg_backend_pid().
    virtual std::vector<std::shared_ptr<SessionEntry>> activity() const { return {}; }
    // A server's databases (docs/msqld-databases-design.md, D5): each one's
    // name and OID (pg_database), and its sessions (pg_stat_activity: every
    // database's). Empty: the session's database is the only one.
    struct DatabaseActivity {
        std::string name;
        uint32_t oid{};
        std::vector<std::shared_ptr<SessionEntry>> sessions;
        int64_t bytes{};   // pg_database_size: its file's
        bool branch{};     // a branch's or a point's (only with_sessions lists them)
        bool utf8{};       // L1: its locale C.UTF-8
    };
    virtual std::vector<DatabaseActivity> databases(bool with_sessions) const { (void)with_sessions; return {}; }
    virtual int32_t backend_pid() const { return 0; }
    // X2: pg_export_snapshot(), the transaction's snapshot exported.
    virtual Expected<std::string> export_snapshot() { return sql_error("0A000", "no session here"); }
    // pg_cancel_backend, pg_terminate_backend (P-R10): the session `pid`'s
    // statement cancelled, or the session ended; false: no session has it.
    // The calling session's own: its statement's error (57014, 57P01).
    virtual Expected<bool> signal_backend(int32_t, bool) { return sql_error("0A000", "no session here"); }
    // CL6: pg_reload_conf() (a superuser's; no server: no files, true) and
    // pg_hba_file_rules' rows (a superuser's; no server: none).
    virtual Expected<bool> reload_conf() { return true; }
    // The copies of a database on all servers of the group are to be compared, none: of all (ServerHooks::compare_copies). A superuser's.
    virtual Expected<std::string> compare_copies(std::optional<std::string>) { return sql_error("0A000", "no session here"); }
    // The server `goes` of the group is to go, one at `comes` to come; or the first one `moves` there (ServerHooks::change_group). A superuser's.
    virtual Expected<std::string> change_group(std::optional<int64_t>, std::optional<std::string>, bool = false) { return sql_error("0A000", "no session here"); }
    virtual bool in_recovery() const { return false; }
    virtual Expected<std::vector<HbaRuleRow>> hba_file_rules() const { return std::vector<HbaRuleRow>{}; }
    // G13: advisory locks. advisory_take: taken (true); else, `wait`, the
    // request queued (once). advisory_unwait: a queued request given up.
    // advisory_deadlock: the waits-for cycle through the session's wait, its
    // lines (empty: none). advisory_unlock: a session hold released (false:
    // none). advisory_timeouts: deadlock_timeout and lock_timeout (0: none).
    virtual Expected<bool> advisory_take(AdvisoryKey, bool excl, bool xact, bool wait)
    {
        (void)excl; (void)xact; (void)wait;
        return sql_error("0A000", "advisory locks need a session");
    }
    virtual void advisory_unwait(AdvisoryKey) {}
    virtual std::string advisory_deadlock(AdvisoryKey) { return {}; }
    virtual bool advisory_unlock(AdvisoryKey, bool excl) { (void)excl; return false; }
    virtual void advisory_unlock_all() {}
    virtual std::map<AdvisoryKey, AdvisoryLock> advisory_locks() const { return {}; }   // pg_locks
    // CC2: the branch's writer, its holder's and its waiters' rows of pg_locks
    // (the holder first, granted).
    struct WriterLock {
        int32_t pid{};
        bool granted{};
        int64_t since{};   // a waiter's waitstart
    };
    virtual std::vector<WriterLock> writer_locks() const { return {}; }
    virtual std::pair<std::chrono::milliseconds, std::chrono::milliseconds> advisory_timeouts() const { return {}; }
    // A server's domains (msql_domains, msql_set_domains; P3.4).
    virtual std::vector<DomainRow> domains() const { return {}; }
    virtual std::vector<WorkerRow> workers() const { return {}; }
    virtual std::vector<CacheRow> caches() const { return {}; }
    virtual std::vector<GroupRow> group() const { return {}; }
    virtual std::vector<CopyRow> copies() const { return {}; }
    virtual std::vector<HealthRow> health() const { return {}; }
    virtual std::optional<LogPlace> place() const { return std::nullopt; }
    virtual int32_t thread() const { return -1; }
    virtual Expected<std::string> set_domains(std::string_view) { return sql_error("0A000", "no session here"); }
    // memoria_branch_delete, memoria_branch_reset: a server closes its database of the branch, or says that it has
    // sessions (false). None: no server, the engine counts its open sessions.
    virtual std::optional<bool> close_branch(std::string_view) { return std::nullopt; }
    // memoria_checkout (BR2): the session's branch becomes `branch` after
    // the statement (a server's connection; an embedded session's is its
    // Database's: Database::branch).
    virtual Expected<void> checkout(std::string_view) {
        return sql_error_detail("0A000", "memoria_checkout needs a server's session",
                                "An embedded session's branch is its Database's: Database::branch(name) opens another.");
    }
    virtual std::optional<store::DomainCacheStats> domain_cache_stats(int) const { return std::nullopt; }
};

// The engine's live sessions (docs/sql-notify-design.md; the registry of
// docs/sql-system-catalog-design.md 3): in the process's memory.
struct SessionEntry {
    // P3.2: the sessions are of several threads; the entry is written by
    // its session and read by the others (pg_stat_activity, a NOTIFY's
    // delivery) under it. backend_start is set before the entry is registered
    // and does not change; pid may: a login that ran a query before it had one.
    mutable std::mutex mutex;
    std::atomic<int32_t> pid{};
    std::set<std::string, std::less<>> channels;   // LISTEN's, committed
    std::deque<Notification> inbox;
    // The inbox not empty: read without the lock (a session becoming idle
    // checks it: a wake that came while it was busy found it busy).
    std::atomic<bool> pending{false};
    std::function<void()> wake;
    std::atomic<bool> ended{};
    // pg_stat_activity (docs/sql-system-catalog-design.md, SC3): kept as each
    // statement starts and ends. Times are timestamptz's (0: none).
    enum class State: uint8_t { idle, active, idle_in_transaction, idle_in_transaction_aborted };
    State state{State::idle};
    std::string user, application;   // session_authorization, application_name
    std::string query;                // the running or the last statement's text
    // A server's: the client's text (a Query's whole, an Execute's Parse's), the
    // query shown for each statement it runs (Q-R26: its implicit COMMIT's).
    std::string client_query;
    // Waiting for another session's transaction (a server's lock): "Lock".
    std::string wait_event_type, wait_event;
    // The startup's parameters (a server's): their RESET's, DEFAULT's and RESET
    // ALL's values, PostgreSQL's (Q-R26: the built-in defaults), by lower-case name.
    std::map<std::string, std::string, std::less<>> reset_values;
    int64_t backend_start{}, xact_start{}, query_start{}, state_change{};
    // CC2 (docs/msqld-concurrency-design.md): the session this one waits for
    // (the branch's writer, a server's database: its holder) and since when,
    // under the registry's mutex: an edge of the waits-for graph.
    const SessionEntry* waits_for{};
    int64_t waits_since{};
};

}   // namespace memoria::sql
