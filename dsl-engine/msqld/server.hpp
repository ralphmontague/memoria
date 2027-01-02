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

#pragma once

// msqld (docs/msql-design.md, M3, M4): databases served over PostgreSQL's
// protocol: one (--db, or in memory), or a data directory's
// (docs/msqld-databases-design.md: a client names one at its startup). A
// fiber per connection; the engine is called between socket reads. With an
// OLTP store the connections are spread over the reactor's threads (P3.2,
// docs/msqld-parallelism-design.md): a session reads on its own thread and
// writes on its database's (home); with the memory store they are all the
// home thread's. Connections share a database as SQLite's do: a
// connection takes the transaction lock at its first statement and keeps it
// until it is idle at a Sync (or the end of a simple query); a transaction
// keeps it to its end. Others wait, or fail with 55P03 after lock_timeout.

#include "group.hpp"
#include "served.hpp"
#include "services.hpp"

#include <memoria/http/stream.hpp>
#include <memoria/http/tls.hpp>
#include <memoria/pgwire/hba.hpp>
#include <memoria/pgwire/scram.hpp>
#include <memoria/sql/actors.hpp>
#include <memoria/sql/database.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/reactor/domains.hpp>
#include <memoria/store/device/domain_cache.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace memoria::msqld {

class Session;

struct ServerOptions {
    std::string db;                                    // a file; empty: in memory
    // A data directory (docs/msqld-databases-design.md, D1): its NAME.mdb
    // files the databases; `db` then unused.
    std::string data;
    sql::StoreKind store{sql::StoreKind::oltp};        // a new file's
    std::string locale{"C.UTF-8"};                     // L1: a new database's ("C" or "C.UTF-8")
    std::chrono::seconds history_retention{7 * 24 * 3600};   // a swmr database's points (BR3)
    std::map<std::string, pgwire::ScramVerifier> users;   // none: trust
    std::shared_ptr<http::TlsContext> tls;             // none: SSLRequest answered 'N'
    std::chrono::milliseconds lock_timeout{30000};     // when the session's lock_timeout is 0
    std::chrono::seconds checkpoint_interval{60};
    std::string domains{"numa"};                       // P3.4: "numa", "l3" or "CORES@NODE; ..."
    int max_active{0};                                 // P5c: statements a thread runs at once; 0: no cap
    // PostgreSQL's max_connections (X-R7): a connection past it is refused
    // with 53300 at its startup, before the descriptors run out.
    int max_connections{100};
    bool rebalance{false};
    // docs/msqld-cache-budget-design.md: the bytes the OLTP stores' caches
    // share; 0: one store's caches now (MEMORIA_SWMR_CACHE_BOUND and kin).
    uint64_t cache_budget{0};
    // The bytes the sessions' kept plans share (docs/sql-plan-cache-design.md, M); 0: none kept.
    uint64_t plan_cache_budget{uint64_t(64) << 20};
    // P-R2: how often a thread looks whether the clients of its sessions
    // running a statement are still there (PostgreSQL's
    // client_connection_check_interval); one gone: the statement cancelled
    // (its UPDATE queued for the writer ran after its client left). 0: never.
    std::chrono::milliseconds client_check{1000};
    // CL4 (docs/msqld-cluster-design.md): the bootstrap superuser's name (a
    // --data directory's cluster takes it when it is made); a user that is
    // no role nor it logs in (as the bootstrap superuser) only with
    // superuser_for_unknown (the behaviour before CL4).
    std::string superuser{"postgres"};
    bool superuser_for_unknown{false};
    // docs/reeve-actors-design.md, 8: actions at once and shards (0: one for each CPU) of a database.
    int actor_actions{8};
    // ActorHost::Settings::step_limit, ms.
    int64_t actor_step_limit{10'000};
    int64_t actor_memory{1024};             // MB, of a database's
    int actor_shards{0};
    int actor_waiting{1000};                // actions that wait for a service or an actor beside those that run
    std::string service_keys;               // docs/reeve-services-design.md: --service-keys
    std::chrono::milliseconds service_idle{300'000};
    ServedSettings served;                  // --hrpc-listen and its kin
    bool actor_durable{true};
    // Of the disk, for each commit of an OLTP store: 1 or 2 (docs/oltp-single-flush-design.md, 4).
    int commit_flushes{1};
    GroupSettings group;                    // --copies and its kin
    bool no_sync{};
    // Its databases are to be a new group's: the start is to leave a data directory that Server::make_group() can take.
    bool makes_group{};
    // CL6 (docs/msqld-cluster-design.md, C5): pg_hba.conf's path; empty: a
    // --data directory's DIR/pg_hba.conf when there is one. No file: the
    // implicit rules (role passwords and --passwords, else trust).
    std::string hba;                             // P5d: reads of a busy thread's sessions run elsewhere (measured: off)
};

// A database the server serves (docs/msqld-databases-design.md, D4).
struct Hosted {
    std::string name;
    std::string path;                                  // its file; empty: in memory
    std::shared_ptr<sql::Database> db;                 // the server's session of it (its core)
    int home{};                                        // its writer's thread
    uint32_t oid{};                                    // pg_database.oid (D2)
    bool shared{};                                     // an OLTP or SWMR store (P0): its sessions on any thread
    bool dirty{};                                      // changes since the last checkpoint
    std::chrono::steady_clock::time_point last_checkpoint{std::chrono::steady_clock::now()};
    // Under Server::dbs_mutex_: its sessions' process IDs; dropped or
    // renamed (no session joins it).
    std::set<int32_t> pids;
    bool closed{};
    // Its part of the cache budget (docs/msqld-cache-budget-design.md), on
    // the main thread: bytes; the bounds set from it; the device reads at
    // the last division.
    uint64_t share{};
    sql::Database::CacheBounds bounds{};
    uint64_t reads_seen{};
    double reads_rate{};   // the device reads a division, decayed (C4)
    uint64_t resident{};   // its caches' bytes at the last division (B-R3)
    // Branches (docs/sql-branches-design.md, BR2): a branch's database is a
    // Hosted of its own (its sessions, its catalog, NOTIFY's registry) over
    // its store's (`parent`, the main branch's), on its home thread. Under
    // Server::dbs_mutex_: the branches opened (closed with the store).
    std::string branch;
    // A point's database (BR3: `db@at`): read only, its sessions on its
    // home thread (no thread's read context opens a point).
    bool pinned{};
    std::weak_ptr<Hosted> parent;
    std::map<std::string, std::shared_ptr<Hosted>> branches;
    // Its actors (docs/reeve-actors-design.md, 8), opened when they are first asked for.
    std::mutex actors_mutex;                           // for `actors`, which any thread reads
    std::shared_ptr<sql::ActorHost> actors;
    // On the home thread: opened and ended one at a time; those of their actions that run, and the fiber that starts them.
    fibers::mutex actors_change;
    bool actors_ended{};
    fibers::fiber actions;
    // On the home thread: the sessions that calls of its modules run in (served.hpp).
    std::shared_ptr<ModulePool> modules;
    // On the home thread: the clock of its incremental views (docs/sql-views-time-design.md, 4), a session of its own.
    // One look at a time; after an error the next ones are further apart.
    std::optional<sql::Database> clock;
    fibers::mutex clock_runs;
    bool clock_ended{};
    // It has copies on other servers (docs/msqld-copies-design.md): its part of the group, which runs on the home thread.
    std::shared_ptr<sql::Copy> copy;
    fibers::fiber copying;
    std::chrono::steady_clock::time_point clock_next{};
    std::chrono::seconds clock_wait{1};
    std::string clock_said;                            // the error in the log
};

class Server {
public:
    // On the main thread (the first database's home).
    explicit Server(ServerOptions options);
    // The databases opened: the data directory's (`postgres` made in an
    // empty one), or the one. An error names the file.
    Expected<void> open();
    // After open(), instead of serving: the data directory becomes the beginning of a new group, to be copied to the other servers.
    Expected<void> make_group();
    // After open() of a server whose group is given up (GroupSettings::ends): returns when the databases have all that this server's log has. What is
    // to be known of it.
    Expected<std::string> ends_group(const std::function<bool ()>& stops);
    // At the end, after the sessions: the group goes on without this server.
    void leave_group();
    // At the end, after the sessions: each database closed on its thread.
    void close_all();

    // A connection's life, on its fiber (of the thread it was placed on).
    void serve(std::unique_ptr<http::TcpStream> tcp);
    // The thread for the next connection (P5b): with an OLTP store the least
    // loaded (its sessions, a thread fully busy counting as two more), the
    // home thread with the memory store. Its session count is taken: serve()
    // gives it back, or unplace() for a connection that never got there.
    int place() noexcept;
    void unplace(int cpu) noexcept;
    // P5d: where a session of thread `own`, its reads now on `current`, runs
    // them next: back on its own thread when that is no busier (5%); else on
    // the idlest thread when `current` is busier by 20%, one session leaving
    // a thread an epoch; else where it is.
    int rebalance(int own, int current) noexcept;
    // The calling thread's rebalancing epoch, every 100 ms (main's tickers).
    void tick_epoch() noexcept;
    // The calling thread's sessions running a statement whose clients are
    // gone: their statements cancelled (Options::client_check).
    void check_clients() noexcept;
    // Once a second, on each thread: while the plans' budget is short of room, its idle
    // sessions' unused ones given up (docs/sql-plan-cache-design.md, M).
    void drop_unused_plans() noexcept;
    std::chrono::milliseconds client_check() const noexcept { return options_.client_check; }
    std::vector<sql::Database::WorkerRow> worker_rows() const;
    // The main thread's (the domains', the first database's home).
    int home() const noexcept { return main_; }
    // Sessions run on other threads than the main one.
    bool parallel() const noexcept { return cpus_ > 1 && (many() || (single_ && single_->shared)); }
    bool many() const noexcept { return !options_.data.empty(); }

    // Every `checkpoint_interval`, a file database with changes is written
    // when no transaction holds it; at stop too. Each on its home thread.
    void tick();
    // The cache budget divided among the OLTP stores by their device reads
    // since the last division (docs/msqld-cache-budget-design.md, C4); on
    // the main thread, the DDL lock held (or at the start).
    // `joining`: a store hosted, not yet served (B-R2: it was served with
    // the default bounds, its share 0, until the division after).
    void divide_caches(const std::shared_ptr<Hosted>& joining = nullptr);
    // Before leave_group() and close_all(), when stop() was called.
    void end_healing();
    std::vector<sql::Database::CacheRow> cache_rows() const;
    void checkpoint_now();
    void stop();

    // P3.4: the domains given (options' at the start, msql_set_domains'
    // after): each thread bound to its domain's cores (thread i to domain
    // i mod their number, the home thread to the first), its read contexts
    // to the domain's cache. On the home thread; refused (nothing changed)
    // with a message naming the core or node.
    Expected<std::string> set_domains(std::string_view spec);
    // After stop(): the sessions whose statements did not end, cut.
    void abort_all();
    std::vector<sql::Database::DomainRow> domain_rows() const;

    size_t sessions() const noexcept { return count_.load(); }
    bool stopping() const noexcept { return stopping_.load(); }
    // The databases' modules as services (docs/reeve-services-design.md, SV5), from now on.
    Expected<void> serve_modules() { return modules_.listen(); }
    std::vector<HrpcAddress> module_addresses() const { return modules_.addresses(); }

private:
    friend class Session;
    friend struct ServedModules::Impl;

    // A session's database by the startup's name (any with one database), its
    // pid among its sessions; null: none of that name.
    std::shared_ptr<Hosted> attach(int32_t pid, const std::string& name);
    void detach(int32_t pid, Hosted& h);
    // The same for one that knows the database; false: it is closed.
    bool join(int32_t pid, Hosted& h);
    bool serves(const Hosted& h) const;
    // The database of the branch `branch` of `h`'s store (its main: `h`'s
    // store's), opened at the first ask; 3D000: no such branch.
    // `revision`: "branch", "branch@at", "@at" (BR3: a point's database, by
    // a point's ID or a time on the branch).
    Expected<std::shared_ptr<Hosted>> branch_host(const std::shared_ptr<Hosted>& h, const std::string& revision);
    // The session goes from `h` to the branch: one that was closed meanwhile is opened again, if it is there.
    Expected<std::shared_ptr<Hosted>> join_branch(int32_t pid, const std::shared_ptr<Hosted>& h, const std::string& revision);
    // `pid` moved to the database `to` (memoria_checkout) of the same store; false: it is closed.
    bool move_session(int32_t pid, Hosted& from, Hosted& to);
    // A database opened on its home thread (the one of fewest homes): `oid`
    // written when not 0.
    Expected<std::shared_ptr<Hosted>> host(std::string name, std::string path, uint32_t oid);
    // Its store let go: every thread's read context, then closed at home.
    void unhost(Hosted& h);
    void set_hooks(const std::shared_ptr<Hosted>& h);
    std::string file_of(std::string_view name) const;
    // A database's actors; null: it has none yet, and none are to be made.
    Expected<std::shared_ptr<sql::ActorHost>> actors_of(const std::shared_ptr<Hosted>& h, bool make);
    // Those that are there go on: their timers and actions wait for no session.
    void start_actors(const std::shared_ptr<Hosted>& h);
    void run_actions(Hosted& h, const std::shared_ptr<sql::ActorHost>& host);
    void end_actors(Hosted& h);
    // What a DROP or a RENAME that a crash cut short left of the actors' directories.
    Expected<void> recover_actors(std::string_view of = {});   // `of`: a file name of a database, what concerns it only
    std::atomic<bool> names_left_{false};       // some could not be given their names
    Expected<void> names_changed() const;
    Expected<void> dropped_files() const;
    void say_names_changed() const;
    // CREATE, DROP, ALTER DATABASE (ServerHooks; D3), from a session of `from`.
    // `own`: ServerHooks::create_database's.
    Expected<void> create_database(const Hosted& from, int32_t pid, const std::string& name, const std::string& templ,
                                   const std::string& locale, const std::function<Expected<void>(uint32_t oid)>& own);
    Expected<bool> drop_database(const Hosted& from, int32_t pid, const std::string& name, bool force);
    Expected<void> rename_database(const Hosted& from, const std::string& name, const std::string& target);
    std::vector<sql::Database::DatabaseRow> database_rows() const;
    // The other sessions of `h` (under dbs_mutex_): 55006's detail.
    static std::string others_detail(size_t n);

    void wait_others(const std::string& name, int32_t pid);

    // A session's transaction marked (CC8: nothing taken; a writer is
    // waited for in the store); 57P01 when the server stops.
    Expected<void> acquire(Session& s);
    void release(Session& s);
    void cancel(int32_t pid, int32_t key);
    void cancel_here(int cpu, int32_t pid, int32_t key);
    // pg_cancel_backend, pg_terminate_backend (P-R10): false: no session `pid`.
    // `why`: of a terminated one, for its client; empty: PostgreSQL's words.
    bool signal(int32_t pid, bool terminate, const std::string& why = {});
    // On h's home thread.
    void checkpoint_if_due(Hosted& h, bool force);
    // On its home thread: its incremental views' clock looks at the time; no more, as it is closed.
    void follow_time(const std::shared_ptr<Hosted>& h);
    static void end_clock(Hosted& h);
    std::vector<std::shared_ptr<Hosted>> hosts() const;

    ServerOptions options_;
    const std::shared_ptr<sql::PlanBudget> plan_budget_ = std::make_shared<sql::PlanBudget>(options_.plan_cache_budget);
    const std::vector<int> cpus_allowed_;             // the process's, before its threads were bound
    const std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
    const int main_;
    const int cpus_;
    // The databases by name (D4); `single_`: the one of --db or memory.
    mutable std::mutex dbs_mutex_;
    std::map<std::string, std::shared_ptr<Hosted>> dbs_;
    // CL4: the cluster's system database (--data DIR's global/catalog.mdb),
    // on the main thread; its roles every database's.
    std::shared_ptr<sql::Database> cluster_;
    // The databases joined to it (h's database and its sessions read roles there).
    Expected<void> join_cluster(const std::shared_ptr<Hosted>& h);
    Expected<void> open_cluster();
    Expected<void> make_cluster();
    Expected<void> lacks_no_roles(bool has_databases) const;
    // The other databases' references to a role (DROP ROLE's DETAIL).
    std::vector<std::pair<std::string, size_t>> role_references(const Hosted& from, uint64_t rid) const;
    // The group: each database's part of it, then the group itself.
    std::shared_ptr<void> held_;                    // the data directory
    std::unique_ptr<GroupPart> group_;
    std::optional<Begins> begins_;                  // what the directory said of it
    // Both are changed when another server's state comes: on the main thread, under the mutex; other threads use them under it.
    mutable std::mutex cluster_mutex_;
    std::shared_ptr<sql::Copy> cluster_copy_;       // the system database's, on the main thread
    std::atomic<bool> takes_state_{};
    fibers::fiber cluster_copying_;
    // Nobody is to read `h` yet, or any more. On any thread.
    bool not_ready(const Hosted& h) const noexcept
    {
        const std::lock_guard lk(cluster_mutex_);
        return (h.copy && !h.copy->usable()) || (group_ && !(cluster_copy_ && cluster_copy_->usable()));
    }
    // How a database joins the group: at the server's start, when another server or a statement gave it, or opened again after an error of its disk.
    enum class Attach { start, given, again };
    Expected<void> attach_cluster(Attach how);
    void run_copy(const std::shared_ptr<Hosted>& h);        // null: the system database's
    void take_state(const sql::Copies::Given& given);
    std::string group_file(uint32_t oid, const std::string& name) const;
    Expected<void> open_group();
    std::optional<std::string> gets_nobody_in() const;      // the group's reason, whatever database is asked for
    // Statements on databases (docs/msqld-copies-design.md, 16): what the group has confirmed is done on the main thread, one after another.
    fibers::fiber statements_;
    static constexpr const char* Dropped = ".dropped";  // after the name of a dropped database's file, till the group's state knows
    std::string dropped_file_;
    std::map<uint32_t, std::string> unknown_files_;     // files of databases that the group's state does not know: their CREATE comes again
    // Databases of the group that this server has no usable file of, by their OIDs: another server is to give them. Under dbs_mutex_.
    std::map<uint32_t, std::string> not_here_;
    bool is_not_here(std::string_view name) const;
    void not_here(uint32_t oid, const std::string& name);       // no name: it is here, or is no more
    void run_statements();
    Expected<std::shared_ptr<Hosted>> do_statement(const sql::DatabaseStatement& s);
    Expected<std::shared_ptr<Hosted>> host_copy(const std::string& name, const std::string& path, uint32_t oid, Attach how = Attach::given);
    void unhost_copy(const std::shared_ptr<Hosted>& h, const std::string& why);
    // The new database's file, as each server makes it: global/MARK.made.
    Expected<std::string> make_file(const sql::DatabaseStatement& s, const Hosted* from);
    std::shared_ptr<Hosted> hosted(uint32_t oid) const;
    Expected<void> make_in_group(sql::DatabaseStatement s, const std::shared_ptr<Hosted>& from, const std::function<Expected<void>(uint32_t oid)>& own);
    bool leads_group() const;
    Expected<void> settled(const Hosted& from, std::string_view what);
    static Unexpected not_led(std::string_view what);
    // Till a statement's database is served here.
    Expected<void> wait_hosted(uint32_t oid);
    sql::Copy::Hooks copy_hooks(const std::shared_ptr<Hosted>& h);
    // healing.cpp: a database whose disk failed is opened again when the disk works (docs/self-healing-design.md, 4).
    struct Sick {
        std::string why;                                // empty: it is well
        std::string name, path;
        bool closed{};                                  // it is not hosted, and is to be
        int tries{};
        int opens{};                                    // how many of them failed to open it, one after another
        int again{};                                    // how often it was sick soon after it was healed
        int healed{};
        std::chrono::seconds pause{};
        std::chrono::system_clock::time_point since{}, healed_at{};
        std::chrono::steady_clock::time_point sick_from{}, next{}, well_from{};
        void begin(std::string what);
        // Of a closed one: nothing but another file helps, and that is for the next start.
        static constexpr auto Never = std::chrono::steady_clock::time_point::max();
        bool damaged() const noexcept { return closed && next == Never; }
    };
    // Databases that could not be opened at the start have keys from here on in sick_: their OIDs are in their files.
    static constexpr uint32_t UnknownOid = 0xFFFF0000;
    std::map<uint32_t, std::string> damaged_;           // databases with a bad block, and which; under dbs_mutex_
    std::map<uint32_t, Sick> sick_;                     // by OID, under dbs_mutex_; a healed one stays for msql_health
    std::atomic<bool> heals_{};
    // Copies that are compared (docs/copies-compared-design.md, 6)
    Expected<std::string> compare_copies(const std::optional<std::string>& database);
    Expected<uint64_t> compare_copy(const std::string& name, int home, const std::shared_ptr<sql::Copy>& copy);
    void look_after_copies();                           // each second
    fibers::fiber comparer_;                            // likewise, as the next one
    std::atomic<bool> compares_{};
    std::chrono::steady_clock::time_point led_from_{}, compare_next_{};
    fibers::fiber healer_;                              // on the main thread, one at a time
    std::map<std::string, std::chrono::steady_clock::time_point> told_;     // errors of disks in the log, under dbs_mutex_
    std::string placing_;                               // why the files of a state are not in their places yet, under dbs_mutex_
    // Until it is done, or something else than the disk is the cause, or the server stops. `tries`: so often at most; -1: without an end.
    Expected<void> patiently(const std::string& what, int tries, const std::function<Expected<void> ()>& fn);
    void look_after_disks();
    void look_at_damage();
    std::vector<uint32_t> whose_time_has_come() const;
    std::string called(uint32_t oid, const std::string& name) const;
    std::unique_lock<fibers::mutex> without_sessions(const std::vector<std::shared_ptr<Hosted>>& these);
    void later(uint32_t oid, const std::string& why);
    void is_well(uint32_t oid);
    void has_come(uint32_t oid);                        // from another server, or it is dropped
    void begins_closed(uint32_t key, const std::string& name, const std::string& path, const Error& why);     // at the start
    std::optional<std::string> why_damaged(std::string_view name) const;     // its file is no database any more
    uint32_t free_oid() const;                          // above those of closed databases and those that the system database knows; with dbs_mutex_
    std::vector<std::string> closed_names() const;      // databases that are here, or are to be, and are not open
    Expected<bool> drop_damaged(const std::string& name);
    std::error_code remove_files(const std::string& name, const std::string& path);
    bool gives_up(uint32_t oid, const std::string& why, bool anyhow, bool useless = false);
    Expected<std::shared_ptr<Hosted>> open_again(const std::string& name, std::string path, uint32_t oid);
    void heal(uint32_t oid);
    void heal_system();
    void close_sick(const std::shared_ptr<Hosted>& h);
    void serve_again(const std::shared_ptr<Hosted>& h);
    void close_cluster();
    std::string closed_file(uint32_t oid) const;        // of one that is not hosted till its disk works, or another server gives it; else empty
    bool is_closed(std::string_view name) const;        // for a login: it is, or will be there again
    Expected<void> not_closed(const std::string& name) const;       // for a statement on a database
    std::vector<sql::HealthRow> health_rows() const;
    void tell_disk(const std::string& whose, const Error& e);
    void end_all(Hosted& h, const std::string& why);
    std::vector<sql::CopyRow> copy_rows() const;
public:
    // The bootstrap superuser's name: the cluster's, else --superuser.
    std::string superuser() const;

    // CL6: pg_hba.conf. load_hba at the start (a file with an error: the
    // start's error); reload_hba at SIGHUP and pg_reload_conf() (a file with
    // an error not taken: the rules before stay, a LOG line; false). hba():
    // the rules in force (none: no file). hba_rules(): the file as it is now
    // (pg_hba_file_rules).
    Expected<void> load_hba();
    bool reload_hba();
    // SIGHUP and pg_reload_conf(): pg_hba.conf and the group's certificates.
    void reload();
    std::shared_ptr<const pgwire::HbaFile> hba() const;
    std::vector<sql::Database::HbaRuleRow> hba_rules() const;
private:
    std::string hba_path() const;
    mutable std::mutex hba_mutex_;
    std::shared_ptr<const pgwire::HbaFile> hba_;
    std::set<std::string> making_;                    // names a CREATE or RENAME is making
    std::shared_ptr<Hosted> single_;
    std::vector<int> homes_;                          // databases a thread is home of
    fibers::mutex ddl_;                               // CREATE, DROP, RENAME one at a time
    // In a group the statements' fiber closes and opens databases, while the session that made the statement has ddl_ and waits for it. Never waited
    // for with ddl_.
    fibers::mutex replacing_;
    mutable std::mutex caches_mutex_;                 // Hosted's share, bounds, reads_seen (msql_caches reads them)
    // Each thread's sessions by their process id (BackendKeyData), its own
    // to read and change; `where_`: a process id's thread (a cancel's).
    std::vector<std::map<int32_t, Session*>> local_;
    // Each thread's counts (P5): sessions, and its admission (P5c), changed
    // on the thread, read by the views and place() from any.
    struct alignas(64) Worker {
        std::atomic<int> sessions{0};
        std::atomic<int> running{0};
        std::atomic<int> queued{0};
        std::atomic<uint64_t> epoch{0};               // P5d: its ticker's
        std::atomic<uint64_t> moved_epoch{~0ull};     // the epoch a session last left it
        std::atomic<uint64_t> moves{0};               // sessions' reads sent elsewhere
        // P5c's FIFO: the statements waiting for a place, in arrival order.
        fibers::mutex mutex;
        fibers::condition_variable cv;
        uint64_t next_ticket{}, serving{};
        int returning{};                              // those that waited for something outside and go on: first
        std::set<uint64_t> skipped;                   // tickets that left the queue (a cancel, the stop)
    };
    std::unique_ptr<Worker[]> workers_;
    // Who is behind the databases' foreign servers (docs/reeve-services-design.md).
    Services services_{ServiceSettings{.keys = options_.service_keys, .idle = options_.service_idle}, cpus_};
    // And the databases as services.
    ServedModules modules_{*this, options_.served};
    std::atomic<uint64_t> place_seed_{0x9e3779b97f4a7c15ull};
    friend class Admission;
    // H-R13: the logins admitted, per database and per role (all of the
    // cluster's databases): CONNECTION LIMIT's check and count are one step
    // under the mutex (the sessions' registries counted before a session was
    // in them, so a burst of logins passed a limit).
    std::mutex logins_mutex_;
    std::map<std::string, size_t> db_logins_, role_logins_;
public:
    // 0: admitted (counted); 1: the database's limit reached; 2: the role's.
    // A limit < 0: none.
    int admit_login(const std::string& db, const std::string& user, int64_t db_limit, int64_t role_limit);
    void release_login(const std::string& db, const std::string& user);
private:
    std::mutex where_mutex_;
    std::map<int32_t, int> where_;
    std::atomic<size_t> count_{0};
    std::atomic<int32_t> next_pid_{1000};
    std::atomic<bool> stopping_{false};
    // P3.4: the domains in force; a change's caches are new (their keys).
    fibers::mutex domains_change_;                    // the home thread's changes, one at a time
    mutable std::mutex domains_mutex_;
    std::vector<reactor::CpuDomain> domains_;
    reactor::Topology topology_;                      // the process's, before its threads were bound
    int domains_generation_{};
    static int cache_key(int generation, int domain) noexcept { return generation * 4096 + domain; }
};

}
