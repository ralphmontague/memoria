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

// The store (sql-storage): Storage, transactions, the writer, the catalog's
// persistence.

#pragma once

#include "../exec/compile.hpp"

#include <memoria/api/store/swmr_place.hpp>
#include <memoria/core/tools/block_hash.hpp>

namespace memoria::sql {

// Database::set_no_sync: the process's setting (lib/storage).
void set_store_no_sync(bool on, bool points) noexcept;

// Database::set_commit_flushes: the process's setting (lib/storage).
void set_store_commit_flushes(int n) noexcept;

bool store_no_sync() noexcept;

bool store_no_sync_points() noexcept;

// The relations a query names (schema, name; CTEs' names not), lib/storage.
std::vector<std::pair<std::string, std::string>> query_relations(QueryRef q);

// FTS2: the built-in trigger function of the name (Trigger::builtin), 0: none.
inline uint8_t builtin_trigger_function(std::string_view schema, std::string_view name) noexcept
{
    if (!schema.empty() && schema != "pg_catalog") return 0;
    if (name == "tsvector_update_trigger") return 1;
    if (name == "tsvector_update_trigger_column") return 2;
    return 0;
}

// G10: an index's keys as SQL ("lower(s), b"), its columns by name.
std::string index_key_names(const Index& ix, const Table& t);

// G10: CREATE INDEX's text of an index, as the catalog keeps it.
std::string index_sql(const Index& ix, const Table& t, std::string_view schema);

// Columns that can have an index container: any (T3: every type has ordered bytes).
bool indexable(const Table& t, const std::vector<int>& cols);

// P1e: a row of a partitioned table is read and written by its leaf's tag
// (1.., PartTree::leaves' index + 1) and its RID in the leaf.
inline constexpr int PartTagShift = 40;

inline int64_t part_rid(uint32_t tag, int64_t rid) noexcept { return int64_t((uint64_t(tag) << PartTagShift) | uint64_t(rid)); }

inline uint32_t part_tag(int64_t rid) noexcept { return uint32_t(uint64_t(rid) >> PartTagShift); }

inline int64_t part_local(int64_t rid) noexcept { return int64_t(uint64_t(rid) & ((uint64_t(1) << PartTagShift) - 1)); }

// V-b: which catalog a statement has: a published version, or a transaction's own.
struct CatalogMark {
    const void* catalog{};
    const void* session{};       // whose transaction's
    uint64_t version{};
    bool operator==(const CatalogMark&) const = default;
};

class ChangeListener;
struct CommandSink;

// What a server is to a database of its (docs/msqld-copies-design.md): `alone`, there are no copies;
// `waits`: nobody is known to lead, or this server has just lost the lead.
enum class CopyRole: uint8_t { alone, waits, leads, follows };

// Whether this server still leads a term, for any thread that reads (docs/replica-reads-design.md, 3 and 4).
class LeadProof {
public:
    virtual ~LeadProof() = default;
    virtual uint64_t now() const noexcept = 0;
    // Nobody else had confirmed anything by the time `at`, that is after a snapshot was taken. False: it is not known, maybe not yet.
    virtual bool holds(uint64_t term, uint64_t at) const noexcept = 0;
};

class Storage final: public StoreAccess {
public:
    // A new database: in a memory store, or with `path` a store of `kind`
    // (oltp, swmr) made at it (`temp`: its file removed at the end; P0).
    static Expected<std::unique_ptr<Storage>> create(std::string path = {}, bool temp = false,
                                                     StoreKind kind = StoreKind::oltp);
    // The database of the file (a memory store's image), or a new one written
    // there by save() (T-i).
    // `kind`: what a new file is made (an existing one is opened as the kind
    // it is).
    // `copied`: it is one of the copies of a group of servers, below. An OLTP store that is there.
    static Expected<std::unique_ptr<Storage>> open(std::string path, StoreKind kind = StoreKind::memory, bool copied = false);
    ~Storage();
    // H-R12: the references to the role in the other databases joined to
    // this one's cluster in this process (their names: their files' stems).
    std::vector<std::pair<std::string, size_t>> joined_role_references(uint64_t rid) const;
    // The first temporary relation the statement's SQL reads by an unqualified
    // or pg_temp name: its kind ("table", "view") and name; none: nullopt.
    Expected<std::optional<std::pair<std::string, std::string>>> temp_relation_read(const std::string& sql) const;
    // GIN (docs/sql-gin-design.md): the table's GIN indexes; the RIDs of the rows having
    // all (any) of the entries, ascending.
    std::vector<GinIndex> gin_indexes_of(const Table& t) override;
    // ts_view_ refers to the object: not copied, not moved.
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    // The store to its file (written aside, then renamed over it); outside a
    // transaction. Nothing to do for a database without a file.
    Expected<void> save();
    const std::string& path() const noexcept override;
    // Database::dropped_point().
    std::string dropped_point() const;
    // A server's database (docs/msqld-databases-design.md, D2): its name as
    // the server gave it (empty: the file's), its OID among the server's
    // databases (5 until one is written; the database object's datoid,
    // written by a statement of its own, outside a transaction).
    const std::string& name() const noexcept override;
    void set_name(std::string name);
    Expected<void> set_database_oid(uint32_t oid);
    Expected<void> set_locale(std::string_view locale);
    bool dirty() const noexcept;
    // Outside a transaction, the committed catalog taken when another
    // session's commit changed it (the version bumped: plans bound again);
    // whether it was.
    Expected<bool> refresh();   // an error: the thread's reads not opened (X-R7)
    // X2 (docs/sql-fts-extensions-design.md 8): the transaction's snapshot
    // exported (pg_export_snapshot: the view it reads, the one before its
    // first write if it wrote, with its catalog), alive until the
    // transaction's end; its ID. And one imported by this transaction (SET
    // TRANSACTION SNAPSHOT, the caller's checks before: no query yet, the
    // isolation level): its view and catalog the transaction's.
    Expected<std::string> export_snapshot(std::string_view isolation, bool read_only);
    Expected<void> import_snapshot(std::string_view id, bool serializable, bool read_only);
    // P3.2: the calling thread's read contexts (a thread other than the
    // store's reads the published heads through its own). release: the
    // heads no session reads let go (the writer reuses their blocks);
    // close: the contexts closed (before the thread's runtime ends).
    static void release_thread_reads() noexcept;
    // Database::release_view: the committed snapshot of a session with no
    // transaction let go.
    void release_view() noexcept;
    static void close_thread_reads() noexcept;
    // The calling thread's read context of this store closed (a server's
    // database dropped: its store let go everywhere).
    void close_thread_reads_of() const noexcept;
    // The last commit copied to a new file at `path` (CREATE DATABASE ...
    // TEMPLATE, docs/msqld-databases-design.md, D3); on the store's thread,
    // outside a transaction.
    Expected<void> copy_to(const std::string& path);
    // docs/msqld-cache-budget-design.md: an OLTP store's caches' bounds and
    // device reads (Database's); false / none: a memory store.
    Expected<bool> set_cache_bounds(uint64_t writer, uint64_t domain, uint64_t reader);
    std::optional<uint64_t> device_reads();
    std::optional<uint64_t> cache_resident_bytes();
    static void default_cache_bounds(uint64_t& writer, uint64_t& domain, uint64_t& reader) noexcept;
    // P3.4: a domain's cache of the store's read contexts (msql_domains).
    std::optional<store::DomainCacheStats> domain_cache_stats(int key) const;
    // The directory of the sessions' stores (docs/session-store-design.md,
    // SS-1): msqld's --temp-dir; empty: TMPDIR, else /tmp. Set before the
    // sessions run.
    static void set_temp_dir(std::string dir);
    static std::string temp_dir();
    // The sessions' store files in `dir` of processes that are gone (a crash
    // left them) removed: their number.
    static size_t remove_dead_session_files(const std::string& dir);
    // A spill's container (docs/session-store-design.md, SS6): a Vector<UBigInt>
    // in the session store's writer, not counted as a temporary write (a
    // ROLLBACK TO past it is not refused); removed with the result (SS-L6).
    Expected<std::unique_ptr<SpillCtr>> create_spill() override;
    // A heap table of the session's results store of this thread (SS6d),
    // made at its first need; and the tables alive.
    Expected<std::unique_ptr<RowTable>> create_row_table();
    uint64_t row_tables_alive() const noexcept;
    void close_thread_results() noexcept;
    // The spills alive (SS-L6: none at a statement's end), and made.
    uint64_t spills_alive() const noexcept;
    uint64_t spills_made() const noexcept;
    // The session's writers (the store's, its session store's) made the
    // current fiber's (W3): a statement's work moved between the session's
    // fiber and its rows' producer (docs/session-store-design.md 7.3.2).
    void adopt_writers() noexcept;
    // A new session over this storage's store: the committed catalog, its own
    // transactions, search path and temporary schema (P1 step 2c).
    std::unique_ptr<Storage> session() const;

    // A statement's bounds: outside a transaction a statement is one (its
    // branch committed at the end, dropped on an error).
    // A statement's start: the committed snapshot read; `write`: a statement
    // that may write, the writer begun (P0.1). `data`: it reads some, which SHOW does not.
    Expected<void> begin_statement(bool write = false, bool data = true);
    // The writer begun when it is not yet (a write outside a statement that
    // was known to write: ON COMMIT's actions).
    Expected<void> writing();
    // nextval's and setval's: the writer, the transaction marked as writing.
    Expected<void> seq_writing();
    // How long a write waits for the branch's writer (lock_timeout, bounded
    // by statement_timeout; 0: no limit).
    void set_lock_timeout(std::chrono::milliseconds lock, std::chrono::milliseconds statement) noexcept;
    // A session's waits for the branch's writer (CC2, docs/msqld-concurrency-design.md).
    struct WaitHooks {
        // A statement starts waiting (true, the writer's holder: its tag),
        // the holder changes (true again), it stops (false, null): the
        // session's pg_stat_activity entry and its edge in the waits-for graph.
        std::function<void (bool, const void*)> waiting;
        // The cycle through the session's wait, PostgreSQL's DETAIL lines
        // (empty: none); looked for once deadlock_after() has passed, and
        // again when the holder changes.
        std::function<std::string ()> deadlock;
        std::function<std::chrono::milliseconds ()> deadlock_after;
        // The session (its registry's entry): a writer's holder as the
        // others' waits see it.
        std::function<const void* ()> tag;
        // Before a snapshot, with follower_reads = fresh on a server that does not lead: till it will have all that was confirmed by now.
        std::function<Expected<void> ()> fresh;
    };
    void set_wait_hooks(WaitHooks hooks);
    // The database is one of a group's, and the session's reads are to be as fresh on each server as on the one that leads.
    bool reads_fresh() const;
    // CC8: the sessions wait for the writer as fibers (Database::set_fiber_sessions).
    void set_fiber_sessions() noexcept;
    // A session holds or waits for a branch's writer.
    bool writers_busy() const;
    // The holder of the branch's writer (its tag; null: none), for pg_locks.
    const void* writer_holder() const;
    // G16: a key's values are not shown in errors about the table (its
    // policies apply to the user: BuildIndexValueDescription's, ri_ReportViolation's).
    std::function<bool (uint64_t)> keys_hidden;
    bool hides_keys(uint64_t rid) const { return keys_hidden && keys_hidden(rid); }
    // The session's interrupt: a wait for the writer ends at its request (57014).
    void set_interrupt(Interrupt* i) noexcept;
    // The database is in an OLTP store (P0).
    bool oltp() const noexcept;
    // The kind of the store (docs/sql-branches-design.md: swmr has branches).
    StoreKind kind() const noexcept;

    // Branches (docs/sql-branches-design.md, BR2): of a store of branches.
    bool has_branches() const noexcept;
    // The transaction is a server's implicit one (msqld's around a batch):
    // a branch's operation runs in it while it has not written (G-R1).
    void set_implicit(bool on) noexcept { implicit_ = on && explicit_; }
    // In a transaction block for a branch's operation (25001).
    bool in_block() const noexcept;
    // The branch the session's database is ("main" of a store without).
    const std::string& branch() const noexcept override;
    // A session of the branch `name` (its own catalog; one shared state a
    // branch: a branch opened again is joined). 3D000: no such branch.
    Expected<std::unique_ptr<Storage>> open_branch(std::string_view name) const;
    // A branch made at `from`'s head (none: the session's branch), a point
    // at once. Outside a transaction block (25001); 42710: the name taken.
    Expected<void> create_branch(std::string_view name, std::string_view at) override;
    // A branch removed (its snapshots go with the history's eviction): not
    // main, not the session's, none with sessions (55006; `close`: a
    // server's database of it).
    Expected<void> delete_branch(std::string_view name, const CloseBranch& close = {}) override;
    // memoria_branch_reset (BR3): the branch made again at `at` (its later
    // points go with it); as delete_branch's refusals.
    Expected<void> reset_branch(std::string_view name, std::string_view at, const CloseBranch& close = {}) override;
    Expected<std::vector<BranchRow>> branches() override;

    Expected<std::vector<PointRow>> points(bool ancestry) override;
    // The point the session reads (memoria_snapshot()); none: no history.
    std::optional<std::string> current_point() const override;
    // A session of the point `at` (a point's ID, a branch's name, a time on
    // the session's branch): read only (25006), its catalog the point's.
    Expected<std::unique_ptr<Storage>> open_point(std::string_view at) const;
    bool pinned() const noexcept;
    const std::string& point() const noexcept;
    // How long the points are kept (0: no history).
    void set_history_retention(std::chrono::seconds s) noexcept;
    Expected<void> end_statement(bool ok, bool wrote = true);
    // A statement of the transaction block may have changed the store: its
    // COMMIT commits the branch (a block that only read drops it).
    void mark_written() noexcept;

    Expected<void> begin(bool write = false);   // `write`: the writer first, then what is read
    Expected<void> commit();
    Expected<void> rollback();
    bool in_transaction() const noexcept { return explicit_; }
    // The transaction block read or wrote a temporary object (a container of
    // the session store): PREPARE TRANSACTION's 0A000.
    bool temp_touched() const noexcept;
    // The session's store is made (SS1): temp_buffers is fixed.
    bool session_store_made() const noexcept;

    // Savepoints (C12, 12.1): a savepoint is the transaction's snapshot
    // committed and branched again; ROLLBACK TO drops the branch and branches
    // the savepoint's snapshot anew. PostgreSQL's errors: 25P01 outside a
    // transaction, 3B001 for a name not there.
    // On OLTP (F4, docs/sql-functions-design.md 6): an undo log of the rows
    // written since, applied backwards by ROLLBACK TO; DDL since it is 0A000 then.
    // `internal`: PL/pgSQL's (an EXCEPTION block), in an implicit transaction too.
    Expected<void> savepoint(std::string_view name, bool internal = false);
    // A savepoint is open (PostgreSQL's subtransaction; X2).
    bool in_subtransaction() const noexcept;
    Expected<void> rollback_to(std::string_view name, bool internal = false);
    Expected<void> release(std::string_view name, bool internal = false);
private:
    Expected<void> oltp_rollback_to(std::string_view name);
public:

    // A failed statement in a transaction aborts it (PostgreSQL's): until
    // ROLLBACK or ROLLBACK TO, statements fail with 25P02, and COMMIT rolls back.
    bool aborted() const noexcept { return aborted_; }
    // The transaction failed: only its end runs now. With no savepoint to go
    // back to, its writes are rolled back at once and the branch's writer
    // released (CC2: PostgreSQL's AbortTransaction releases the locks at the
    // error; a session waiting for this one, a deadlock's other side, goes
    // on), the block left open, aborted.
    void abort() noexcept;
    // Failed, its writes rolled back, no savepoint: only its end is left.
    bool aborted_released() const noexcept;

    // An external relation, in pg_catalog (or `schema`): the database's for its life.
    Expected<void> attach(std::shared_ptr<const External> e, uint64_t schema = PgCatalogOid);

    // The views that read the relation (a table or a view), by the catalog's
    // reverse references (T7): their keys and OIDs.
    Expected<std::vector<std::pair<std::string, uint64_t>>> dependents(std::string_view key) const;
    // S9b (docs/sql-stored-expressions-design.md): the objects (their RIDs) whose references
    // or trees name the object, by the catalog's Depends keys.
    Expected<std::vector<uint64_t>> depending(uint64_t rid) const;

    // A new type (its object; `u->oid`, `u->mod` set); one changed (its SQL and
    // description anew, its object kept; the tables' columns of it retyped).
    Expected<void> create_type(std::shared_ptr<UserType> u);
    Expected<void> redefine_type(std::shared_ptr<UserType> u);
    // H-R3: an enum made or given a label by this transaction (UserType::fresh,
    // pending): the commit's pending_enums_committed looks (else it costs nothing).
    bool enums_pending{};
    Expected<void> drop_type(uint64_t rid);

    // A new one (its object, `uc->oid` and `uc->id` set; `d` its description);
    // one renamed or moved to another schema; one dropped.
    Expected<void> create_collation(std::shared_ptr<UserCollation> uc, CollationDesc d);
    Expected<void> move_collation(uint64_t rid, std::string_view name, uint64_t schema);
    Expected<void> drop_collation(uint64_t rid);

    Expected<void> put_ts_object(std::shared_ptr<tsearch::Object> o);
    Expected<void> drop_ts_object(uint64_t rid);

    // An extension turned on (`x->oid` set), its version or schema changed, off.
    Expected<void> create_extension(std::shared_ptr<Extension> x);
    Expected<void> update_extension(uint64_t rid, std::string version, uint64_t schema);
    Expected<void> drop_extension(uint64_t rid);

    // SV1 (docs/reeve-services-design.md, 2): a foreign server made (`s->oid` set; its
    // owner the creator), its name or options changed (its RID's), dropped, its mappings
    // with it; a user mapping put (`m->oid` 0: a new one) and dropped; the wrapper hrpc's
    // object, made when there is none (something is to be kept of it: its rights, a comment).
    Expected<void> create_server(std::shared_ptr<ForeignServer> s);
    Expected<void> replace_server(std::shared_ptr<ForeignServer> s);
    Expected<void> drop_server(uint64_t rid);
    Expected<void> put_user_mapping(std::shared_ptr<UserMapping> m);
    Expected<void> drop_user_mapping(uint64_t rid);
    Expected<uint64_t> make_wrapper();

    Expected<void> create_schema(std::string_view name);
    // The schema's object removed; its relations are the caller's to drop first.
    Expected<void> drop_schema(std::string_view name);
    // The bytes of a relation's blocks (pg_relation_size and its kin): of its
    // heap, of its indexes (the unique keys' too), or both; an index's own.
    Expected<int64_t> relation_size(std::string_view key, RelPart part) override;
    // The rows a table has in the statement's snapshot: its heap's (clustered
    // tree's) size; a partitioned table's its leaves' sum.
    Expected<int64_t> row_count(const Table& t) override;
    void set_search_path(std::vector<std::string> path);
    // The session's settings, for "$user" in the search path (its
    // session_authorization; "memoria" when not set): the engine's map, which
    // outlives the storage.
    // Who is given the database's transactions as commands from the next one on; null:
    // nobody. An OLTP store's, while no session of it writes.
    void tell(std::unique_ptr<CommandSink> to);

    // A database that has copies on other servers (docs/msqld-copies-design.md). Called on its own
    // thread, by whoever speaks for the group. What a session of it does is above: a COMMIT waits
    // for agreed(), and a write is refused (25006) while the server does not lead.
    CopyRole copy_role() const noexcept;
    // Likewise on any thread: it has copies, and is not led here. standby_error(): `what` ("write", "execute LISTEN") can't be done then.
    bool stands_by() const noexcept;
    // Or it leads by now, and the open snapshot was taken before, so it may be old.
    bool reads_as_standby() const noexcept;
    Unexpected standby_error(std::string_view what) const;
    SWMRPlace last_place() const noexcept;
    // Of the transaction whose commands are being told.
    SWMRPlace next_place() const noexcept;
    // After open(): the last commit may be one that nobody confirmed. The place of the commit that
    // was then the last one surely confirmed; none: settle_doubt() was called.
    std::optional<SWMRPlace> place_before() const;
    bool doubt() const noexcept;
    Expected<void> settle_doubt(bool confirmed);
    // The database has all that was confirmed: its sessions write, in the new term. CONFLICT: not yet, a COMMIT of the last lead has not ended.
    // `proof`: each snapshot that a session takes from now on waits till it holds, and is an error (40001) when the lead is lost before.
    Expected<void> lead(uint64_t term, std::shared_ptr<const LeadProof> proof = {});
    // The group has confirmed the transactions of this term up to this one.
    void agreed(uint64_t number);
    // Shows what is agreed on and nobody waits for: a COMMIT's wait can be cancelled.
    Expected<void> show_agreed();
    bool all_shown() const noexcept;
    // Of the last commit that others see. The group has it, and the disk may not (docs/shown-commits-design.md).
    SWMRPlace shown_place() const noexcept;
    // Of the last commit that is confirmed and that a crash leaves there: a consistency point has it.
    SWMRPlace on_disk_place() const noexcept;
    bool commits_wait() const noexcept;     // a COMMIT that waits for the group has not ended
    // Of a transaction that waits before its commit: an error if it was cancelled or can't be committed any more.
    Expected<void> still_writes();
    // Who leads instead of this server, for the errors; empty: nobody knows.
    void set_leader(std::string who);
    // No session writes from now on. The sessions that hold the writer are to end their transactions, then go_back() takes back
    // what was not confirmed, and follow() lets a Follower apply what comes.
    void stop_leading();
    // The same when nothing can be taken back or shown any more: nobody will know what became of the COMMITs that wait.
    void abandon();
    bool can_go_back() const;
    Expected<void> go_back();
    void follow() noexcept;
    // What a Follower has applied is seen by the sessions.
    Expected<void> show_applied();
    // A consistency point of the last commit. False: none was made, since there is nothing new, or the last one has a commit that the group has not
    // confirmed yet. Sessions go on meanwhile, but none commits while the disk is flushed.
    Expected<bool> make_point();
    bool point_lags() const noexcept;           // there are commits since the last one
    uint64_t bytes_since_point() const noexcept;    // about
    // Both.
    Expected<void> checkpoint();
    // Why its store takes no writers until it is opened again (writers_refused() of the store), or a confirmed commit could not be written; empty: it does.
    std::string writers_refused() const;
    // ---- Copies that are compared (docs/copies-compared-design.md)
    // On the leader: a transaction, its number, after which each server is to add up its copy. It returns as a COMMIT does.
    Expected<uint64_t> compare_copies(int64_t now);
    Expected<int64_t> compared_at();        // when that was last, 0: never
    // What the containers' entries add up to, one after another in their order.
    struct Sums {
        struct One {
            uint64_t sum{}, entries{};
            friend bool operator==(const One&, const One&) = default;
        };
        SWMRPlace place;
        int64_t at{};                       // when it was asked for
        std::map<uint64_t, One> all;        // by their numbers
        uint64_t bytes{};
        uint64_t total() const noexcept;
    };
    // Called when such a transaction is shown here, whoever leads, on the database's thread. It is not to wait, nor to read the database.
    void on_compare(std::function<void ()> fn);
    // The sums of the last one, once; none: there is nothing to add up. A session of its own, which has nothing open. `pause` is called every few entries and
    // may let other fibers run; false: no more.
    Expected<std::optional<Sums>> sums(const std::function<bool ()>& pause);
    // What a container is of, for people: "the table public.t".
    Expected<std::string> container_of(uint64_t container);
    // The first block that was found bad on its disk (damaged() of the store); empty: none was. It may read the disk.
    std::string damaged() const;
    // Tests': as if a reader had met one.
    void meet_damage(std::string why);
    // A database that is to be one of a new group's: what follows from the documents is written anew from them, and no place is left of a
    // group that it was in. An OLTP store's, opened as ever, outside of a transaction.
    Expected<void> make_member();
    // Tests': between the head of a commit that the group has confirmed and its catalog.
    static void set_point_shown_hook(std::function<void ()> fn);

    void set_settings_source(const std::map<std::string, std::string>* settings) noexcept;
    // session_authorization changed: the names resolve anew.
    void user_changed() noexcept { rebind(); }
    // The session's statements bound again, the catalog not changed (a
    // commit after it publishes no version): a user, a search path.
    void rebind() noexcept;
    void set_temp(std::shared_ptr<TempSchema> t);
    // The session's temporary schema, made when it has none (in the transaction).
    Expected<uint64_t> temp_creation_schema();

    // A relation renamed (ALTER TABLE | VIEW | INDEX ... RENAME TO, T-c2): its
    // document and name; the views that read it read it under the new name.
    Expected<void> rename(std::string_view key, std::string_view to);

    Expected<void> create_table(std::shared_ptr<Table> t);
    Expected<void> drop_table(std::string_view key);
    // G11: a materialized view populated (REFRESH) or not (WITH NO DATA).
    Expected<void> set_populated(std::string_view key, bool populated);
    // V-b (docs/sql-datalog-views-design.md, 12): the incremental views follow their tables, at a
    // statement's end; ViewFill: storage/keeper.hpp's Fill.
    enum class ViewFill: uint8_t { as_needed, fill, anew, due };
    Expected<void> settle_views(ViewFill fill = ViewFill::as_needed, std::optional<int64_t> now = {});
    // docs/sql-views-time-design.md, 4: outside a transaction, on the database's thread. Rows of
    // the incremental views come and go by the time, in a transaction of its own; when the next do.
    Expected<std::optional<int64_t>> tick_views(int64_t now);
    size_t view_rows(uint64_t view) const;
    // Told of each row this session changes (storage/keeper.hpp); null: nobody. Who it was before.
    ChangeListener* listen(ChangeListener* to) noexcept;
    // `changes_of` (docs/sql-changes-design.md, 3): from here on the table's commits are heard, those after the view that is open then.
    // Not in a transaction. `most`: the bytes that may wait.
    Expected<std::shared_ptr<class ChangesEar>> listen_changes(const Table& t, size_t most);
    uint64_t view_number() const noexcept;       // the commit that the view stands at
    void leave_view() noexcept;                  // outside of a transaction; begin_statement() opens another
    // The rows' keys are given by who listens, as they are written (ChangeListener::keys): what a statement has there is no key yet.
    bool keys_given(const Table& t) const noexcept;
    // V-e (17): values of the branch, by numbers, that the keeper has there; they go with the transaction. Not for a store that no
    // file has.
    bool keeps_view_state() const noexcept;
    // Those of [from, to), in order, until `fn` says false.
    Expected<void> view_state(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t number, std::span<const uint8_t> value)>& fn);
    Expected<void> put_view_state(int64_t number, std::span<const uint8_t> value);
    Expected<void> drop_view_state(int64_t from, int64_t to);
    Expected<void> drop_view_state();            // all, the container too
    // The outbox: messages to actors that go with the commit of the transaction that has the writer, by their numbers.
    bool has_writer() const noexcept;
    Expected<uint64_t> outbox_last();            // the greatest number there; 0: none
    Expected<void> outbox(const std::function<Expected<void>(uint64_t number, std::span<const uint8_t> value)>& fn);
    Expected<void> put_outbox(uint64_t number, std::span<const uint8_t> value);
    Expected<void> forget_outbox(uint64_t up_to);
    // Which rows a table with rows has, as this transaction sees it: another mark when some row changed, and the same after an open.
    // None: it has none of its own, or is not there.
    Expected<std::optional<Hash128>> rows_mark(uint64_t table);
    std::optional<ViewCircuit> view_circuit() const override;
    // What runs long in the views' keeper asks it whether to go on (none: it does).
    void set_poll(std::function<Expected<void>()> poll) { poll_ = std::move(poll); }
    Expected<void> poll() const { return poll_ ? poll_() : Expected<void>{}; }
    size_t incremental_work_mem() const;
    CatalogMark catalog_mark() const noexcept;
    std::shared_ptr<const void> catalog_held() const noexcept;
    const Catalog& committed_catalog() const noexcept;   // as before this transaction
    bool catalog_changed() const noexcept;       // by this transaction
    bool undoing() const noexcept;               // ROLLBACK TO on OLTP writes the rows back
    Expected<int64_t> next_rid(const Table& t);
    // Every row removed: the table's containers made anew (TRUNCATE).
    Expected<void> truncate(Table& t);
    Expected<void> create_index(Index ix);
    Expected<void> drop_index(std::string_view key);
    // S17: the unique index `index` made the key `name` of its table, whose definition with it is `nt` (the index not
    // among its keys): the index's
    // container, OID and comment are the key's, its object goes (a key that clusters the table: the table made anew).
    Expected<void> index_to_key(std::string_view index, std::shared_ptr<Table> nt, const std::string& name);
    // P1c2b: the links of the key `name` of the table `table` (UniqueKey::parent, made_inh, invalid).
    Expected<void> set_key_tree(std::string_view table, std::string_view name, std::string parent, bool made_inh, bool invalid);
    // P1c2a: an index's parent index (its RID; 0: none) and validity.
    Expected<void> set_index_tree(std::string_view key, uint64_t parent, bool valid);
    // P1c4: a foreign key's links (ForeignKey::parent_fk, ref_parts), its object rewritten.
    Expected<void> set_fkey_links(std::string_view key, std::string_view name, std::string parent_fk,
                                  std::vector<std::pair<uint64_t, std::string>> ref_parts);
    // H-R7: ALTER INDEX ... SET | RESET (options): its storage parameters.
    Expected<void> set_index_options(std::string_view key, std::vector<std::pair<std::string, std::string>> opts);
    Expected<uint64_t> create_role(Role r);
    Expected<void> forget_own_roles();
    // Its attributes, members or name anew (its object kept).
    Expected<void> replace_role(Role r);
    Expected<void> drop_role(uint64_t rid);
    // CL3 (docs/msqld-cluster-design.md, C2, C3): the cluster's system
    // database. With one set, this storage's sessions read and write roles
    // there (the functions above keep their signatures); a transaction that
    // writes both commits in two phases (the cluster prepared, this
    // database's commit recording the decision). Set outside a transaction,
    // before the sessions are made; `cluster` a storage of a file store
    // (Storage::open_cluster), this one too.
    Expected<void> set_cluster(const Storage& cluster);
    // The cluster's system database at `path` (made when there is none); a
    // head in doubt (a crash between C3's steps 1 and 2) kept when
    // `decided(mark)`, else dropped.
    static Expected<std::unique_ptr<Storage>> open_cluster(std::string path, std::function<bool (const UUID&)> decided);
    static void set_two_phase_hook(std::function<void (int step)> fn);
    // CL4: see Database's.
    void set_cluster_runner(std::function<void (const std::function<void ()>&)> run);
    Expected<void> set_cluster_superuser(std::string name);
    size_t role_references(uint64_t rid) const;
    std::vector<uint32_t> databases_with_attrs() const;     // of the last commit, whoever made it; on any thread
    // CL4: the cluster's writer taken for the transaction (DROP ROLE before
    // its checks of references); nothing without a cluster.
    Expected<void> lock_roles();
    // Before a statement of roles or databases' attributes reads any: the cluster's writer, waited for, and then the catalog as the one who had it
    // left it. Without this what the statement had read was old by the time it could write: 40001 instead of a wait. Nothing without a cluster.
    Expected<void> start_on_cluster();
    Expected<void> set_db_attrs(DbAttrs a);
    Expected<void> set_owner(uint64_t rid, uint64_t role);
    void set_creator(uint64_t role) noexcept;
    uint64_t creator() const noexcept;
    // An object's kind and name ("table", "t") by its RID; nullopt: none.
    std::optional<std::pair<std::string, std::string>> object_named(uint64_t rid) override;
    Expected<void> set_acl(uint64_t rid, Acl a);
    // G10: COMMENT ON: an object's comment (kind 'o' the object's, key empty;
    // 'c' a column's, key its attnum; 'k' a constraint's, key its name); none
    // or empty: removed. All of them, by object.
    Expected<void> set_comment(uint64_t rid, char kind, std::string key, std::optional<std::string> text);   // not a role's
    Expected<void> set_role_comment(uint64_t rid, std::optional<std::string> text);
    Expected<void> set_default_acls(std::vector<DefaultAcl> d);

    // FK1: a foreign key of the table `key` (its object made); one dropped by name.
    Expected<void> create_fkey(std::string_view key, ForeignKey fk);
    Expected<void> drop_fkey(std::string_view key, std::string_view name);
    // S16: the foreign key `name` made `fk` (its name, its options), the same object: its OID and comment stay.
    Expected<void> replace_fkey(std::string_view key, std::string_view name, ForeignKey fk);
    // S16: the constraint `name` of the table or domain `rid` is `now` in its definition: its OIDs, its index's, and
    // their comments go by the new name.
    Expected<void> constraint_renamed(uint64_t rid, const std::string& name, const std::string& now);
    // F5: a trigger of the table or view `key` made (kept in name order), dropped,
    // replaced (OR REPLACE, ALTER TRIGGER RENAME, ENABLE | DISABLE: its
    // object anew, its PostgreSQL OID kept). The trigger's `oid` is set.
    Expected<void> create_trigger(std::string_view key, Trigger tr, std::string sql);
    Expected<void> drop_trigger(std::string_view key, std::string_view name);
    Expected<void> replace_trigger(std::string_view key, std::string_view name, Trigger tr, std::string sql);
    // G16: the table's policies: made, dropped, replaced (ALTER POLICY's; a rename's).
    Expected<void> create_policy(std::string_view key, Policy pol);
    Expected<void> drop_policy(std::string_view key, std::string_view name);
    Expected<void> replace_policy(std::string_view key, std::string_view name, Policy pol);
    // A view; its SQL's relations are qualified by their schemas here, so that
    // it reads what they named when it was made, whatever the search path.
    Expected<void> create_view(View v);
    // P1e: a partition's SQL replaced (its own column options and CHECKs, a
    // renamed column's): its table made again from its parent's, the
    // partitions under it too.
    Expected<void> set_partition_sql(std::string_view key, std::string sql);
    // P1e: the partitions under the table `oid` made again from their
    // parents' (a parent's columns or CHECKs changed); their containers,
    // indexes, triggers kept.
    // `renamed`: the parents' column just renamed, the partitions' own keys, options and
    // CHECKs naming it so too.
    Expected<void> refresh_partitions(uint64_t oid, const ColumnRename* renamed = nullptr);
    // CREATE OR REPLACE VIEW's: the view's definition anew, its object (its OID,
    // the views that read it) kept.
    Expected<void> replace_view(std::string_view key, View v);
    // M3 Q3: the views with trees read again from them (a column's rename's).
    Expected<void> reread_views();
    // S11: the table's columns are others now: what names it reads a function's rows of its row type by them. What cannot
    // be read (it names a column gone) stays as it was, for who changed the table to find.
    Expected<void> reread_row(uint64_t rid);
    // S9c: a constraint of the table `rel` is named `now`: the SQL-standard bodies that name it (ON CONFLICT ON
    // CONSTRAINT) do so by its new name.
    Expected<void> rename_constraint_uses(uint64_t rel, std::string_view name, std::string_view now);
    // S10 (docs/sql-stored-expressions-design.md): the field `name` of the type `rid`, a composite type's or a
    // table's row's, is named `now`: what is stored and names it does so by its new name.
    Expected<void> rename_field_uses(uint64_t rid, std::string_view name, std::string_view now);
    Expected<void> drop_view(std::string_view key);

    // A new sequence: its object, its heap, its state at its start.
    Expected<void> create_sequence(std::shared_ptr<Sequence> s);
    // A new function (its object; `f->oid` given); CREATE OR REPLACE's and
    // ALTER's: the definition anew, its object kept (`f->oid` the old one's).
    Expected<void> create_function(std::shared_ptr<Function> f);
    Expected<void> replace_function(std::shared_ptr<Function> f);
    // M3 Q5: function `rid`'s body's tree (null: none), written to its object.
    Expected<void> set_function_def(uint64_t rid, std::shared_ptr<const logos::writ::WritCtr> def, std::vector<uint64_t> refs);
    Expected<void> drop_function(uint64_t rid);

    // ALTER SEQUENCE: the definition replaced (its object's SQL), the state kept.
    Expected<void> redefine_sequence(std::string_view key, std::shared_ptr<Sequence> s);
    Expected<void> drop_sequence(std::string_view key);
    // OWNED BY and the defaults' columns of a sequence written (SQ2).
    // `identity`: the owner column's identity sequence (SQ3).
    Expected<void> relink_sequence(std::string_view key, uint64_t owner, int16_t owner_col,
                                   std::vector<std::pair<uint64_t, int16_t>> defaults, bool identity = false);
    // nextval: the next value under the definition (2200H past a bound
    // without CYCLE); the session's currval and lastval. It and setval write:
    // the writer taken (waited for), the transaction's cache of the state
    // written to its row before the commit.
    Expected<int64_t> nextval(const Sequence& s) override;
    // setval and ALTER ... RESTART: the state set (22003 outside the bounds);
    // `remember`: the session's currval too (setval with is_called).
    Expected<void> setval(const Sequence& s, int64_t v, bool called, bool remember) override;
    Expected<SeqValue> sequence_value(const Sequence& s) override;
    // A view calls nextval or setval (its text says): a read of it may write.
    bool views_write_sequences() const;
    // The session's: the value its last nextval(s) gave; the last of any.
    std::optional<int64_t> currval(uint64_t oid) const override;
    std::optional<std::pair<uint64_t, int64_t>> lastval() const override;
    // DISCARD SEQUENCES | ALL: the session's memory of them.
    void forget_sequences() noexcept;

    // The rows of a table as they are read: fn(rowid, row), the row's strings
    // views into its document, valid during the call; fn must not write to the
    // table. false from fn stops the scan.
    // `used`: the columns decoded (the others NULL); null: all. `from`: the
    // rows from this row number (0: the first, in the table's order) on.
    Expected<void> stream(const Table& t, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                          const std::vector<uint8_t>* used = nullptr, uint64_t from = 0) override;
    // The rows of `ids` as stream's (an id not in the table skipped).
    Expected<void> fetch(const Table& t, std::span<const int64_t> ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                         const std::vector<uint8_t>* used = nullptr) override;
    // H-R7: its derived UNIQUE indexes (expressions, predicates), in their
    // creation's order: ON CONFLICT's arbiters.
    std::vector<const Index*> derived_unique_indexes(const Table& t);
    Expected<std::vector<int64_t>> gin_lookup(uint64_t ctr, const GinQuery& q) override;
    // The rows of a table read whole into batches (6.3), and their ids: for a
    // statement that writes to the table it reads.
    Expected<std::pair<Rows, std::vector<int64_t>>> read(const Table& t);
    // Those of `ids` only (in increasing order).
    Expected<std::pair<Rows, std::vector<int64_t>>> read(const Table& t, std::span<const int64_t> ids);
    // A row inserted: its RID (a heap's next, a clustered table's key); the
    // indexes follow.
    Expected<int64_t> insert(Table& t, const Row& row);
    // ALTER TABLE (T-h): the table's definition replaced, its rows as they are
    // (a column renamed, one added that the rows read as NULL).
    // `partitions`: a partitioned table's partitions made of it again (P1e; `renamed`:
    // refresh_partitions').
    Expected<void> redefine(std::string_view key, std::shared_ptr<Table> nt, bool partitions = true, const ColumnRename* renamed = nullptr);
    // P1d (E3): the table under `key` made the partition (nt->part_parent) or
    // the table `nt` defines (ATTACH and DETACH PARTITION), its object,
    // containers, indexes and rows kept; its rows written again only when
    // their layout changes (its columns in another order, a table clustered
    // by its key becoming a leaf or a leaf becoming one).
    Expected<void> reparent(std::string_view key, std::shared_ptr<Table> nt);
    // P1c4a: the foreign keys of the table `key` and those referencing it
    // renumbered by column name from `old`'s attnums (ATTACH and DETACH
    // number a table's columns again).
    Expected<void> remap_fkeys(std::string_view key, const Table& old);
    // The same of all else that has the columns of these (by their keys, as they were) by number: the trees of views,
    // function bodies and policies, triggers' UPDATE OF and WHEN, sequences' owners and defaults, comments, privileges.
    Expected<void> renumber_columns(std::span<const std::pair<std::string, std::shared_ptr<const Table>>> before);
    Expected<void> reparent_table(std::string_view key, std::shared_ptr<Table> nt);
    // The table made again of the new definition and rows: its containers new,
    // its indexes kept whose columns it still has, the others dropped. The
    // rows keep their RIDs `rids` (increasing), and the table its next RID
    // (T2: stable, never given twice). `values`: columns that were there have
    // other values, or another type. `was`: a row as it was, of the old
    // columns: other servers are told of what is another only.
    Expected<void> rebuild(std::string_view key, std::shared_ptr<Table> nt, size_t n,
                           const std::function<void (size_t, Row&)>& row_at,
                           std::span<const int64_t> rids, bool values = false,
                           const std::function<void (size_t, Row&)>& was = {});
    // The row of `rid` replaced by `row`: its RID after (a clustered table's
    // row whose key changes moves: removed, then inserted).
    Expected<int64_t> update(Table& t, int64_t rid, const Row& row, const Row& old);
    // Whether an update of `old` to `row` changes the row's RID (a clustered
    // table's key): such updates of a statement remove all their rows first.
    bool moves(const Table& t, const Row& old, const Row& row) const;
    // n rows under new row ids (C15, 12.1): the heap's entries one append,
    // each index's keys sorted and merged (ctr::upsert_sorted). row_at(i, row)
    // is called twice a row, `row` of the table's columns.
    Expected<void> append_rows(Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at);
    Expected<void> remove(const Table& t, int64_t rowid, const Row& old);
    // The row ids whose columns of the index are `key` (none when a value is NULL).
    Expected<std::vector<int64_t>> lookup(uint64_t ctr, std::span<const Value> key) override;
    // H-R7: a NULLS NOT DISTINCT index's: a NULL equal to a NULL.
    Expected<std::vector<int64_t>> lookup_nulls_equal(uint64_t ctr, std::span<const Value> key);
    // The row ids whose leading columns of the index are `eq` and whose next
    // column is within the bounds (nullptr: unbounded; a NULL bound: none).
    Expected<std::vector<int64_t>> lookup(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict,
                                          const Value* hi, bool hi_strict) override;
    Expected<void> index_page(uint64_t ctr, std::span<const Value> eq, const Value* lo, bool lo_strict, const Value* hi, bool hi_strict,
                              bool backward, size_t n, std::string& at, std::vector<int64_t>& ids) override;

    // P1e: the leaf a row of the partitioned table `t` is in (its RID's tag).
    Expected<std::shared_ptr<Table>> part_leaf(const Table& t, int64_t rid);

private:
    Expected<void> scan(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                        const std::vector<uint8_t>* used, uint64_t from = 0);
    Expected<void> scan_parted(const Table& t, const std::span<const int64_t>* ids, const std::function<Expected<bool> (int64_t, RowRef)>& fn,
                               const std::vector<uint8_t>* used, uint64_t from);

    Storage() = default;
    friend class Inspection;
    friend class Follower;
    friend struct Mirror;
public:
    // Opaque (lib/storage's): named by its helpers there.
    struct Shared;
    struct StoreHost;   // what the branches of one store share (BR2)
    struct Impl;
private:
    Expected<int64_t> put(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old);
    Expected<int64_t> put_row(Table& t, std::optional<int64_t> rid, const Row& row, const Row* old);
    Expected<void> append(Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at);
    // V-b: all rows of the table go: said to the views' keeper.
    Expected<void> rows_go(const Table& t);
    // CL3: the statement's end with the cluster's writer held; the
    // cluster's session joined for a write (its writer taken); the commit's
    // check of the roles the transaction newly refers to.
    Expected<void> end_statement_local(bool ok, bool wrote);
    Expected<void> end_with_cluster(bool ok, bool wrote);
    Expected<Storage*> cluster_writing();
    // CL4: fn on the cluster's thread (its runner's), the cluster session's
    // writers made that fiber's.
    Expected<void> on_cluster(const std::function<Expected<void> ()>& fn);
    Expected<void> check_new_role_refs();
    std::unique_ptr<Impl> impl_;
    std::function<Expected<void>()> poll_;
    bool explicit_{};
    bool implicit_{};   // the transaction is a server's implicit one (set_implicit)
    bool aborted_{};
};

}   // namespace memoria::sql
