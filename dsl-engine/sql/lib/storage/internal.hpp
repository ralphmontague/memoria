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

// The default table model over a Memoria store (docs/sql-engine-design.md, 6.1):
// a table is a heap, Map<BigInt, WritDoc>, a row id to a Row document of Q1's
// TableHeader; the catalog is three containers (docs/sql-tables-design.md, T7,
// T-c1): the objects, a Multimap<RowId, UTinyInt> of Writ documents whose RIDs
// are the objects' OIDs; the names, a Map<WritKey, WritDoc>; the reverse
// references, a Set<Varchar> of [referenced, referencing] as ordered bytes. A statement outside a
// transaction is a branch committed at its end; a rollback drops the branch and
// reloads the catalog from the master.
//
// The internals of the table model (docs/sql-architecture-design.md, M1): the types and
// declarations the files of lib/storage share. Not a public header.

#pragma once

#include "storage.hpp"
#include <memoria/sql/collation.hpp>
#include "../exec/gin.hpp"
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/inspect.hpp>
#include <memoria/sql/dense_row.hpp>
#include <memoria/store/internal/writer.hpp>
#include "../types/temporal_cells.hpp"
#include "../types/settings.hpp"
#include "changes.hpp"
#include "commands.hpp"
#include "keeper.hpp"
#include <memoria/sql/parser.hpp>
#include <array>
#include <charconv>
#include <cstring>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <tuple>
#include <memoria/tables/row.hpp>
#include <memoria/api/map/map_api.hpp>
#include <memoria/api/common/ctr_sources.hpp>
#include <memoria/api/map/map_writ.hpp>
#include <memoria/api/multimap/multimap_api.hpp>
#include <memoria/api/set/set_api.hpp>
#include <memoria/api/vector/vector_api.hpp>
#include <memoria/api/common/frame.hpp>
#include "../exec/spill.hpp"
#include <memoria/api/store/memory_store_api.hpp>
#include <memoria/api/store/swmr_store_api.hpp>
#include <memoria/fibers/condition_variable.hpp>
#include <memoria/fibers/fiber.hpp>
#include <memoria/fibers/mutex.hpp>
#include <memoria/store/swmr/common/oltp_reader_hub.hpp>
#include <memoria/core/error_adapters.hpp>
#include <memoria/core/tools/writ_documents.hpp>
#include <memoria/core/tools/writ_keys.hpp>
#include <memoria/memoria.hpp>
#include <memoria/profiles/impl/cow_profile.hpp>
#include <logos/writ/arena_string.hpp>
#include <logos/writ/compound_types.hpp>
#include <logos/writ/semantics.hpp>
#include <logos/writ/object_array.hpp>
#include <logos/writ/object_map.hpp>
#include <logos/writ/view.hpp>
#include <cstdio>
#include <cmath>
#include <filesystem>
#include <signal.h>
#include <cctype>
#include <cstring>
#include "../analyze/l3.hpp"

#include <logos/writ/clone.hpp>

#include <format>
#include <generator>
#include <numeric>
#include <mutex>
#include <tuple>

namespace memoria::sql {

// ---- common.cpp

// The file's helpers live in a named namespace, not an anonymous one, so that the
// files of lib/storage share them (M1); lookup is as an anonymous namespace's.
namespace storage_impl {}
using namespace storage_impl;

namespace lw = logos::writ;
namespace storage_impl {
Expected<lw::WritCtr> copy_def(const lw::WritCtr& d);   // databases.cpp
// M3 Q5: the text a definition's tree prints over c now (a view's or a materialized
// view's query, a policy's expressions over t, a function's body): a reread compares it
// with the text it printed when last read. databases.cpp.
Expected<std::string> printed_query(const lw::WritCtr& def, const Catalog& c);
Expected<std::string> printed_policy(const lw::WritCtr& def, const Table& t, const Catalog& c);
Expected<std::string> printed_body(char body_kind, const lw::WritCtr& def, const Catalog& c);
}
using P = CoreApiProfile;
using CtrID = ApiProfileCtrID<P>;
using Heap = Multimap<RowId, UTinyInt>;   // DenseSQLRows by RID (T1, T2, T5)
using Clustered = Multimap<BigInt, UTinyInt>;   // DenseSQLRows by their integer key (T1, T-f)
using IndexCtr = Set<Varchar>;   // keys: the columns' values and the RID as ordered bytes (T3, T-e)
using Objects = Multimap<RowId, UTinyInt>;
using Names = Map<WritKey, WritDoc>;
using Depends = Set<Varchar>;
namespace storage_impl {

CtrID ctr_id(uint64_t n);

// The catalog's containers (T7, T-c1), and the first of the objects'.
constexpr uint64_t ObjectsCtr = 1;
constexpr uint64_t NamesCtr = 2;
constexpr uint64_t DependsCtr = 3;
// Clustered: what the incremental views' keeper has in the branch (V-e); made when it is needed, so not among the first.
constexpr uint64_t ViewStateCtr = TempBase - 1;
// The messages of its transactions to actors (docs/reeve-actors-design.md, 8).
constexpr uint64_t OutboxCtr = TempBase - 2;

// The system objects, made with the store (the bootstrap).
constexpr uint64_t DatabaseOid = 1;
constexpr uint64_t DefaultTablespaceOid = 2;

// S4c (docs/sql-stored-expressions-design.md, D8): the catalog's format, the database
// object's `catfmt`. 3: a table, an index and a domain are their definitions (`def`: no
// SQL replayed), every object keeps its OIDs. A store of another format, an older one or
// a newer build's, is refused at its open (check_catalog_format).
// 4: some view's query is, or has in it, a Datalog program (docs/sql-datalog-views-design.md, V-a).
// 5: an index's keys of arrays have their shape in them, those of records are their fields' (types/dense_key.cpp;
// docs/datalog-views-review.md, R4).
// 6: stored names with their schemas, calls by their functions' RIDs (docs/sql-stored-expressions-design.md, S8, S9).
// 7: a field with the RID of the type it is of, a function's columns in FROM all named (S10).
// 8: those columns with the type's fields they are (S11).
// 9: a join's USING and NATURAL columns by number (S19).
constexpr uint64_t CatalogFormat = 9;
Expected<void> check_catalog_format(uint64_t format);

// An object of the catalog as its document says (T-c1).
struct ObjDoc {
    std::string kind;
    std::string name;
    uint64_t schema{};
    uint64_t tablespace{};
    std::vector<uint64_t> refs;
    // S9 (docs/sql-stored-expressions-design.md): what its trees name (l3::named_objects;
    // Impl::save's, add_object's): Depends keys, as the refs are.
    std::vector<uint64_t> names;
    std::vector<uint64_t> containers;
    std::string sql;
    uint32_t pg_oid{};   // PostgreSQL's OID (docs/sql-pg-compat-design.md, P4); 0: given when made
    // A sequence's OWNED BY (table RID, attnum) and its defaults' columns
    // (pairs, flat): Sequence::owner, defaults (SQ2).
    std::vector<uint64_t> owner;
    std::vector<uint64_t> defaults;
    // FK1: a foreign key's definition (fk_ints()): its options, then the
    // child's and the parent's attnums, then ON DELETE SET's.
    std::vector<uint64_t> fk;
    // F5: a trigger's (trigger_ints()): timing, events, row, enabled, n, n attnums
    // (UPDATE OF); its WHEN and arguments are its SQL's (read at the load).
    std::vector<uint64_t> trig;
    // A relation's keys' PostgreSQL OIDs (its row type, constraints,
    // defaults: Catalog::key_oids): (kind, OID) pairs, flat, and their names,
    // each "<length>:<name>".
    std::vector<uint64_t> keys;
    std::string key_names;
    // M2 (docs/sql-stored-expressions-design.md, S3): the object's definition as an L3
    // tree: a table's, a domain's (no `sql` beside it), an index's (`sql` its CREATE INDEX
    // as text); a trigger's WHEN, a view's query, a policy's expressions, an SQL-standard
    // function body (null: one the tree does not hold: its `sql`).
    lw::WritCtr def;
    // The database object's: the next PostgreSQL OID (Catalog::next_pg; S-R9).
    uint64_t next_oid{};
    uint64_t catfmt{};   // the database object's: the catalog's format (S4c)
    // The database object's: its OID among a server's databases
    // (docs/msqld-databases-design.md, D2); 0: PostgreSQL's postgres's, 5.
    uint32_t datoid{};
    // CL3: the database object's last two-phase decision (a cluster's mark: hi, lo).
    std::vector<uint64_t> twophase;
    int64_t compared{};      // the database object's: when the servers of a group were last to add it up (docs/copies-compared-design.md)
    std::string superuser;   // CL4: a cluster's database object: its bootstrap superuser's name
    std::string locale;      // L1: the database object's locale ("C.UTF-8"; empty: C)
    // G7: the object's owner (a role's RID; 0 the bootstrap superuser); a
    // role's attributes (role_ints), password, settings ('\n' between), members
    // (member, grantor, options, OID; flat).
    uint64_t rolowner{};
    std::vector<uint64_t> role;
    std::string password;
    std::string config;
    std::vector<uint64_t> members;
    // G7b: the object's ACL (aclset: it has one; none: its defaults), flat
    // (grantee, grantor, privileges | grant options << 32); its columns'
    // (attnum, then as acl's); the database object's default privileges
    // (role, schema, kind, OID, grantee, grantor, bits; flat).
    bool aclset{};
    std::vector<uint64_t> acl;
    std::vector<uint64_t> colacl;
    std::vector<uint64_t> defacl;
    // G10: COMMENT ON's (ObjectComments: kind, key, text; "\x1f" between, "\x1e" after each).
    std::string comments;
    // G11: a materialized view's query (Table::mv_sql), not populated.
    std::string mvquery;
    bool mvnodata{};
    lw::WritCtr mvdef;   // M3 Q3b: its query's tree (null: none)
    lw::WritCtr argdef;  // S9: a function's arguments' DEFAULTs (null: none, or their text alone)
    // E4: a partition of its own column order: Table::col_order (attnums).
    std::vector<uint64_t> colorder;
    // P1c2a: an index's parent index (Index::parent) and !Index::valid.
    uint64_t ixparent{};
    bool ixinvalid{};
    // P1c2b: a table's keys' links (UniqueKey::parent, made_inh, invalid):
    // name, parent, flags ("\x1f" between, "\x1e" after each) of each key
    // that has any.
    std::string keytree;
    std::string tgparent;   // P1c3: a trigger's parent's name (a partition's clone)
    // P1c4: a foreign key's parent's name (ForeignKey::parent_fk) and its
    // referenced partitions' constraints (ref_parts: RID "\x1f" name "\x1e" each).
    std::string fkparent;
    std::string fkparts;
};
std::string fkparts_text(const ForeignKey& fk);
void apply_fkparts(ForeignKey& fk, std::string_view s);
ObjectComments comments_of_text(std::string_view s);
std::string keytree_text(const Table& t);
void apply_keytree(Table& t, std::string_view s);
void keep_keytree(Table& nt, const Table& old);
std::string text_of_comments(const ObjectComments& c);

uint32_t system_pg_oid(uint64_t rid);
std::string name_key(uint64_t schema, char cls, std::string_view name);

// The unique keys a table may have.
constexpr uint64_t MaxUniqueKeys = 63;
}   // namespace storage_impl

bool indexable(const Table& t, const std::vector<int>& cols);
namespace storage_impl {

int cluster_column(const Table& t);
}   // namespace storage_impl

Unexpected sql_error(std::string_view state, std::string message);
Unexpected sql_error_detail(std::string_view state, std::string message, std::string_view detail);
Unexpected sql_error_fields(std::string_view state, std::string message, std::string_view detail, std::string_view hint,
                            std::string_view context);
Unexpected sql_error_detail_hint(std::string_view state, std::string message, std::string_view detail, std::string_view hint);
namespace storage_impl {

Unexpected role_dropped(uint64_t rid);
// The name is free for the role `rid` (0: a new one), in the catalog that is written: a
// statement looked in its snapshot, and another session may have taken the name since.
Expected<void> role_name_free(const Catalog& c, std::string_view name, uint64_t rid);
}   // namespace storage_impl

std::string sqlstate(const Error& e);
Unexpected about(Unexpected&& e, const ErrorObject& o);
const std::map<std::string, RoleP, std::less<>>& predefined_roles_map();

// FTS3: a text search object's document. Its kind's name; a reference to
// another (a dictionary's template, a configuration's parser and dictionaries)
// a built-in's OID or a user's RID with the top bit; the user's RIDs its refs
// (after the schema). A parser's functions and a template's in its SQL (names,
// one space between, "-" none); a dictionary's options options_text's.
constexpr uint64_t TsUserRef = uint64_t(1) << 63;
std::string_view ts_kind_name(char kind);
char ts_kind_of(std::string_view name);

// ---- store.cpp

// ---- a session's store (docs/session-store-design.md, SS-1, SS-2)

namespace storage_impl {

std::string session_dir();

constexpr std::string_view SessionFilePrefix = "msql-session-";

// A transaction's exported snapshots made by the process (store.cpp's).
extern std::atomic<uint32_t> exports_made;
}   // namespace storage_impl

// A session's own OLTP store (SS-1): made at its first temporary relation,
// in the sessions' directory, never durable (no consistency point: its
// blocks reach the file only when its cache evicts them), its file removed
// when the session ends. Only its session uses it.
struct SessionStore {
    SharedPtr<IOLTPStore<P>> store;
    std::string path;
    // The transaction's writer, from its first temporary write; the last
    // commit read, from its first temporary read.
    SharedPtr<ISWMRStoreWritableSnapshot<P>> writer;
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> view;
    // The catalog's containers of the snapshot read (the writer's, else the view's).
    CtrSharedPtr<ICtrApi<Objects, P>> objects;
    CtrSharedPtr<ICtrApi<Names, P>> names;
    CtrSharedPtr<ICtrApi<Depends, P>> depends;
    bool found_on_writer{};
    // The next container's number; the session's PostgreSQL OIDs (a range
    // of 2^20 above 2^31, the database's counter far below it). Not rolled
    // back: a number is not given twice.
    uint64_t next_ctr{TempBase + 4};
    uint32_t pg_first{}, pg_end{}, next_pg{};
    // The temporary writes made (statements' calls): a savepoint's ROLLBACK
    // TO past one is refused (SS-2).
    uint64_t writes{};
    // The committed temporary part of the catalog: the session's relations,
    // their schema, their OIDs (none: no relation).
    std::shared_ptr<const Catalog> committed;

    ~SessionStore()
    {
        objects.reset();
        names.reset();
        depends.reset();
        auto r = catch_as_error([&]{
            if (writer && writer->is_active()) store::internal::rollback(writer);
            writer.reset();
            view.reset();
            if (store) store->close();
            store.reset();
        });
        (void)r;
        if (!path.empty()) ::unlink(path.c_str());
    }
};
namespace storage_impl {

using SpillWords = Vector<UBigInt>;

// SS6d (docs/session-store-design.md 7.3.4): a session's store of the rows
// that outlive their statement (a cursor's, a drained query's), one a
// thread; its writer begun once, never committed. SS7 (8.3): the spills of
// the statements run on its thread too (a store is used on the thread that
// made it only; a session runs on several, P3.2).
struct ResultsStore {
    SharedPtr<IOLTPStore<P>> store;
    std::string path;
    SharedPtr<ISWMRStoreWritableSnapshot<P>> writer;
    std::thread::id thread;
    uint64_t next_ctr{16};
    uint64_t alive{};
    // The spills alive (SS-L6: none at a statement's end) and made.
    uint64_t spills{};
    uint64_t spills_made{};

    ~ResultsStore()
    {
        auto r = catch_as_error([&]{
            if (writer && writer->is_active()) store::internal::rollback(writer);
            writer.reset();
            if (store) store->close();
            store.reset();
        });
        (void)r;
        if (!path.empty()) ::unlink(path.c_str());
    }
};
Unexpected results_write_error(const ResultsStore& s, const Error& e);

class HeapTable final: public RowTable {
public:
    HeapTable(ResultsStore& s, uint64_t n, CtrSharedPtr<ICtrApi<Multimap<RowId, UTinyInt>, P>> ctr):
        s_(&s), n_(n), ctr_(std::move(ctr))
    {
        s_->alive++;
    }

    ~HeapTable() override
    {
        ctr_.reset();
        auto r = catch_as_error([&]{
            if (s_->writer && s_->writer->is_active()) {
                memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s_->writer)->drop_ctr(ctr_id(n_));
            }
        });
        (void)r;
        s_->alive--;
    }

    Expected<void> append(size_t n, const std::function<std::span<const uint8_t> (size_t)>& row_at) override
    {
        if (n == 0) return {};
        size_t i = 0;
        auto r = catch_as_error([&]{
            return ctr_->append_rows([&](auto& buff) {
                for (size_t k = 0; k < 256 && i < n; k++, i++) {
                    const auto b = row_at(i);
                    buff.add_row(Span<const uint8_t>(b.data(), b.size()));
                }
                return i == n;
            });
        });
        if (!r) return results_write_error(*s_, r.error());
        const uint64_t rid = *r;
        if (size_ == 0) first_ = rid;
        size_ += n;
        return {};
    }

    Expected<void> read(uint64_t i, std::string& out) override
    {
        out.clear();
        return catch_as_error([&]{
            ctr_->read(first_ + i, [&](Span<const uint8_t> b) { out.append(reinterpret_cast<const char*>(b.data()), b.size()); });
        });
    }

    Expected<void> scan(uint64_t from, uint64_t n, const std::function<void (std::span<const uint8_t>)>& fn) override
    {
        if (n == 0) return {};
        uint64_t left = n;
        return catch_as_error([&]{
            ctr_->scan(first_ + from, [&](auto, Span<const uint8_t> b) {
                fn(std::span<const uint8_t>(b.data(), b.size()));
                return --left > 0;
            });
        });
    }

    uint64_t size() const noexcept override { return size_; }

private:
    ResultsStore* s_;
    uint64_t n_;
    CtrSharedPtr<ICtrApi<Multimap<RowId, UTinyInt>, P>> ctr_;
    uint64_t first_{}, size_{};
};

// SS6 (docs/session-store-design.md): a spill's Vector<UBigInt>; SS7 (8.3):
// in the writer of the results store of the thread the statement runs on
// (never committed), dropped with the spill (SS-L6).
class SpillVector final: public SpillCtr {
public:
    SpillVector(ResultsStore& s, uint64_t n, CtrSharedPtr<ICtrApi<SpillWords, P>> ctr):
        s_(&s), n_(n), ctr_(std::move(ctr))
    {
        s_->spills++;
        s_->spills_made++;
    }

    ~SpillVector() override
    {
        ctr_.reset();
        auto r = catch_as_error([&]{
            if (s_->writer && s_->writer->is_active()) {
                memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(s_->writer)->drop_ctr(ctr_id(n_));
            }
        });
        (void)r;
        s_->spills--;
    }

    Expected<void> append(std::span<const uint64_t> words) override
    {
        auto r = catch_as_error([&]{
            ctr_->append(Span<const uint64_t>(words.data(), words.size()));
        });
        if (!r) return results_write_error(*s_, r.error());
        return {};
    }

    class Reader final: public Cursor {
    public:
        Reader(CtrSharedPtr<ICtrApi<SpillWords, P>> ctr, uint64_t at): ctr_(std::move(ctr)), at_(at) {}

        Expected<bool> next(std::span<const uint64_t>& piece) override
        {
            return catch_as_error([&]() -> bool {
                size_t skip = 0;
                if (!started_) {
                    started_ = true;
                    if (at_ >= uint64_t(ctr_->size())) return false;
                    chunk_ = ctr_->seek_entry(int64_t(at_));
                    if (!chunk_) return false;
                    skip = chunk_->entry_offset_in_chunk();
                }
                else {
                    if (!chunk_) return false;
                    chunk_ = chunk_->next_chunk();
                    if (!chunk_) return false;
                }
                frame_ = Frame<SpillWords>::make(Frame<SpillWords>::request_all(), [&](FrameRequest r, FrameABI& abi) {
                    chunk_->export_frame(r, abi);
                });
                const auto values = frame_.template column<"value">();
                const size_t len = size_t(values.end() - values.begin());
                const uint64_t* p = len ? &*values.begin() : nullptr;
                piece = std::span<const uint64_t>(p + skip, len - skip);
                return true;
            });
        }

    private:
        CtrSharedPtr<ICtrApi<SpillWords, P>> ctr_;
        uint64_t at_;
        bool started_{};
        IterSharedPtr<CollectionChunk<UBigInt, P>> chunk_;
        Frame<SpillWords> frame_;
    };

    Expected<std::unique_ptr<Cursor>> read_from(uint64_t word) override
    {
        return std::unique_ptr<Cursor>(std::make_unique<Reader>(ctr_, word));
    }

private:
    ResultsStore* s_;
    uint64_t n_;
    CtrSharedPtr<ICtrApi<SpillWords, P>> ctr_;
};
}   // namespace storage_impl

// What the branches of one store share (docs/sql-branches-design.md, BR2):
// the store, its one writer, its group commit and durability, its read
// contexts' hub. Each branch is a Storage::Shared of its own (its catalog,
// its sessions' state) over it; a store with no branches has one.
// Tests': between the head of a commit that the group has confirmed and its catalog.
inline std::function<void ()> point_shown_hook;

struct Storage::StoreHost {
    // A database that has copies on other servers (docs/msqld-copies-design.md, 4 to 7). All of it is
    // the home thread's, but for the role and the leader's name. A commit of the server that leads waits until its group has confirmed it: then
    // `agreed` says so, the store is told, and the sessions see it.
    struct Copied {
        std::atomic<CopyRole> role{CopyRole::waits};
        uint64_t term{};             // that this server leads in, or did last
        mutable std::mutex leader_mutex;
        std::string leader;          // who does otherwise, for errors
        SWMRPlace place;             // of the last commit
        SWMRPlace agreed;            // confirmed by the group, with all before
        struct Commit {
            uint64_t seq{};          // in `commits`
            SWMRPlace place;
            ApiProfileSnapshotID<P> id;
        };
        std::deque<Commit> under;    // the store has not been told that they are confirmed
        bool point_waits{};          // the store's last consistency point has one of them, this:
        Commit point;
        bool pointing{};             // one is being made
        uint64_t point_commits{};    // StoreHost::commits when the last one was begun
        SWMRPlace on_disk;           // of the last confirmed commit that a consistency point has
        uint64_t sure{};             // the lead is lost: the last commit that was confirmed
        size_t waits{};              // COMMITs in wait_agreed(): one that lost its lead has to see that before the next lead
        bool doubt{};                // since the open: is the last point confirmed?
        std::string disk;            // a confirmed commit could not be shown, since the file can't be written: why
        std::shared_ptr<const LeadProof> proof;      // read by any thread that has found `proves` set
        std::atomic<uint64_t> proves{};              // the term that this server leads in, if it has a proof of that
        // The database after the last transaction that asks for a comparison, till somebody adds it up (docs/copies-compared-design.md, 3).
        SharedPtr<ISWMRStoreReadOnlySnapshot<P>> compares;
        std::function<void ()> on_compare;
        // A commit that changed the catalog is waited for: what shows its catalog, with its point.
        uint64_t shows_seq{};
        std::function<void ()> shows;

        bool leads() const noexcept { return role == CopyRole::leads; }
        // The last commit that the group has confirmed.
        uint64_t agreed_seq(uint64_t durable) const noexcept
        {
            uint64_t r = durable;
            for (const Commit& c: under) {
                if (c.place <= agreed) r = c.seq;
            }
            return r;
        }
        // It is not known what became of it, or never will be there.
        bool is_lost(uint64_t seq) const noexcept { return role != CopyRole::leads && seq > sure; }
    };
    std::unique_ptr<Copied> copied;

    // The OLTP store (P0, docs/msqld-parallelism-design.md): one linear
    // branch, its history ephemeral, its file the database.
    SharedPtr<IOLTPStore<P>> oltp;
    // A store of branches and history (docs/sql-branches-design.md): SWMR's
    // block counters.
    SharedPtr<ISWMRStore<P>> swmr;
    bool oltp_temp{};     // a file of its own (MEMORIA_SQL_STORE=oltp or swmr): removed at the end
    std::string path;
    // The commits made, by all branches: a snapshot read's mark (a writer of
    // a transaction that read finds the head moved by them).
    uint64_t commits{};

    // One writer (P0: SWMR's model; the memory store's branches each have
    // theirs): a session that writes holds it from its first write to its
    // transaction's end, another that would write waits, whatever branch.
    struct BranchWriter {
        const void* owner{};
        const void* tag{};   // CC2: the holder's session (Storage::WaitHooks::tag)
        std::thread::id thread;
        fibers::fiber::id fiber;
    };
    std::mutex writer_mutex;
    std::condition_variable writer_freed;
    std::map<std::string, BranchWriter, std::less<>> writers;
    // CC2: the writer's holder (its session's tag), read by pg_locks on any
    // thread (the fiber mutex is the store thread's).
    std::atomic<const void*> writer_tag{};
    // The OLTP store is one thread's: its sessions are that thread's fibers
    // (msqld's), and they wait for the writer and for durability as fibers,
    // not blocking the thread (P4). The memory store's sessions may be of
    // threads: they wait as threads.
    bool fiber_waits{};
    fibers::mutex fiber_mutex;
    fibers::condition_variable fiber_cv;   // the writer freed, durability advanced
    uint32_t writer_waiters{};
    std::atomic<uint32_t> sessions{};   // the sessions open (a group commit waits only with others)

    // P3.2 (docs/msqld-parallelism-design.md): the thread that owns the
    // store (it writes, commits, makes durable), and its read contexts'
    // hub: a session on another thread reads the published heads there.
    std::thread::id home = std::this_thread::get_id();
    std::shared_ptr<OLTPReaderHub> hub;

    // Group commit (P4): a commit that changed rows only is made without a
    // consistency point; its session waits until one covers it, made by one
    // of the sessions waiting (the flusher) for all of them, of any branch.
    uint64_t durable{};    // the commits a consistency point covers
    bool flushing{};
    // How long the flusher lets writers that hold or wait for the writer
    // commit into its consistency point.
    std::chrono::microseconds commit_delay{2000};

    // The branches open (each one's durable view follows the points).
    std::mutex branches_mutex;
    std::vector<std::weak_ptr<Storage::Shared>> branches;
    // Branches being deleted (the home thread's): not opened meanwhile.
    std::set<std::string, std::less<>> deleting;
    // History (docs/sql-branches-design.md, BR3): each commit is a point
    // kept this long (0: no history, commits transient); the points older
    // removed by a writer at most once a second.
    std::chrono::seconds retention{7 * 24 * 3600};
    std::chrono::steady_clock::time_point last_prune{};

    ~StoreHost()
    {
        if (oltp) {
            auto r = catch_as_error([&]{ oltp->close(); });
            (void)r;
            oltp.reset();
            if (oltp_temp) ::unlink(path.c_str());
        }
        if (swmr) {
            auto r = catch_as_error([&]{ swmr->close(); });
            (void)r;
            swmr.reset();
            if (oltp_temp) ::unlink(path.c_str());
        }
    }
};

struct Storage::Shared {
    explicit Shared(std::shared_ptr<StoreHost> h): host(std::move(h)) {}

    // CL4: a cluster's operations on its store, run on its thread (a
    // server's); none: on the caller's.
    std::function<void (const std::function<void ()>&)> runner;
    // H-R12: a cluster's databases joined to it (set_cluster), for DROP
    // ROLE's references in the others when no server answers for them.
    std::mutex joined_mutex;
    std::vector<std::weak_ptr<Shared>> joined;

    // A branch's Shared over `h` (a new store's: none), registered there.
    static std::shared_ptr<Shared> make(std::shared_ptr<StoreHost> h = {}, std::string branch_name = "main")
    {
        auto sh = std::make_shared<Shared>(h ? std::move(h) : std::make_shared<StoreHost>());
        sh->branch = std::move(branch_name);
        std::lock_guard lk(sh->host->branches_mutex);
        std::erase_if(sh->host->branches, [](const auto& w) { return w.expired(); });
        sh->host->branches.push_back(sh);
        return sh;
    }

    // The branches of the host open now.
    std::vector<std::shared_ptr<Shared>> open_branches()
    {
        std::vector<std::shared_ptr<Shared>> r;
        std::lock_guard lk(host->branches_mutex);
        for (const auto& w: host->branches) {
            if (auto b = w.lock()) r.push_back(std::move(b));
        }
        return r;
    }

    std::shared_ptr<StoreHost> host;
    IMemoryStorePtr<P> store;
    SharedPtr<IOLTPStore<P>>& oltp{host->oltp};
    SharedPtr<ISWMRStore<P>>& swmr{host->swmr};
    // The branch this is (a store of branches; "main" otherwise), and its
    // sessions open (a branch in use is not deleted, BR-L6).
    std::string branch{"main"};
    std::atomic<uint32_t> branch_sessions{};
    // Deleted (memoria_branch_delete): no head followed, not joined.
    std::atomic<bool> removed{false};
    // A point's database (BR3, Storage::open_point): its view the point,
    // read only; `point` its ID's text.
    bool pinned{};
    std::string point;
    bool& oltp_temp{host->oltp_temp};

    // The SWMR family's (oltp, swmr) operations the engine asks for.
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> open_head()
    {
        if (pinned) return durable_view;
        if (oltp) return oltp->open();
        return swmr->open(U8StringView(branch));
    }
    // The head made durable. OLTP (CC1, docs/msqld-concurrency-design.md):
    // without the writer's lock, an open writer staying open; SWMR: a
    // consistency point of its own, after an open writer's end.
    void flush_store()
    {
        if (oltp) oltp->flush_head();
        else swmr->flush();
    }
    SharedPtr<ISWMRStoreWritableSnapshot<P>> begin_writer()
    {
        if (oltp) return store::internal::begin(*oltp);
        auto w = store::internal::begin(*swmr, U8StringView(branch));
        keep_point(*w);
        return w;
    }
    // BR3: the writer's commit a point (kept), and the points past the
    // retention removed by it (at most once a second, 256 at a time).
    void keep_point(ISWMRStoreWritableSnapshot<P>& w)
    {
        if (host->retention.count() <= 0) return;
        w.set_transient(false);
        const auto now = std::chrono::steady_clock::now();
        if (now - host->last_prune < std::chrono::seconds(1)) return;
        host->last_prune = now;
        const auto wall = std::chrono::system_clock::now().time_since_epoch();
        const int64_t before = std::chrono::duration_cast<std::chrono::microseconds>(wall - host->retention).count();
        if (before <= 0) return;
        for (const auto& id: swmr->expired_snapshots(uint64_t(before), 256)) {
            auto r = catch_as_error([&]{ w.remove_snapshot(id); });
            (void)r;   // a point a writer may not remove now: the next prune's
        }
    }
    void set_cache_bounds(const OLTPCacheBounds& b)
    {
        if (oltp) oltp->set_cache_bounds(b);
        else swmr->set_cache_bounds(b);
    }
    uint64_t device_reads() { return oltp ? oltp->device_reads() : swmr->device_reads(); }
    uint64_t cache_resident_bytes() { return oltp ? oltp->cache_resident_bytes() : swmr->cache_resident_bytes(); }
    // The branch a thread's read context opens (none: an OLTP store's head).
    std::string_view read_branch() const noexcept { return swmr ? std::string_view(branch) : std::string_view(); }
    uint64_t& commits{host->commits};
    std::string& path{host->path};
    std::string name;      // current_database()'s, as its opener gave it (a server's); empty: the file's
    // V-b: the branch's incremental views; whose writer it is calls it.
    std::unique_ptr<ViewKeeper> keeper;
    // Who is given its transactions as commands (docs/replication-ddl-design.md); none: nobody. Set before
    // the first write, or between two transactions. An OLTP store's only.
    std::unique_ptr<CommandSink> sink;
#ifndef NDEBUG
    // The mirror's (mirror.cpp): the database is a copy; its sessions.
    bool is_mirror{};
    std::mutex impls_mutex;
    std::vector<Impl*> impls;
#endif
    // Who listens to its relations (`changes_of`).
    const std::shared_ptr<Changes> changes = std::make_shared<Changes>();
    bool dirty{};
    uint64_t next_tmp{};   // a save's own file's number

    std::map<std::string, std::shared_ptr<const External>, std::less<>> externals;

    // The keys' OIDs of relations that are not the snapshot's (a temporary
    // table's), given on the first ask; the others' are Catalog::key_oids.
    std::mutex key_mutex;
    std::map<std::tuple<uint64_t, char, std::string>, uint32_t> key_oids;   // (relation's RID, kind, name)
    std::unordered_map<uint32_t, uint8_t> key_of;
    uint32_t fallback_next{UINT32_MAX};

    // The sessions' open branches by the master they branched from, and the
    // old masters a commit replaced while another session's branch was on
    // them: dropped when its last branch ends (P1 step 3: dropped at once,
    // the store freed their blocks twice).
    // The branches on the master last branched from are counted apart (a
    // statement's branch and its end: no map's lookup).
    // X-R10: under branches_mutex. A memory database's sessions may be of
    // threads (the others wait as threads, P0): TSan found two threads'
    // statements ending at once.
    std::mutex branches_mutex;
    ApiProfileSnapshotID<P> head{};
    uint32_t head_branches{};
    std::map<ApiProfileSnapshotID<P>, uint32_t> branches_on;   // the older masters'
    std::map<ApiProfileSnapshotID<P>, SnpSharedPtr<IMemorySnapshot<P>>> to_drop;

    void add_branch(const ApiProfileSnapshotID<P>& id)
    {
        std::lock_guard lk(branches_mutex);
        if (id == head) {
            head_branches++;
            return;
        }
        if (head_branches) branches_on[head] += head_branches;
        head = id;
        head_branches = 1;
        if (auto it = branches_on.find(id); it != branches_on.end()) {
            head_branches += it->second;
            branches_on.erase(it);
        }
    }

    // X2: one more reader of a master some session reads now (an exported
    // snapshot, its importer), older than the head perhaps; end_branch() ends it.
    void hold_branch(const ApiProfileSnapshotID<P>& id)
    {
        std::lock_guard lk(branches_mutex);
        if (id == head) head_branches++;
        else branches_on[id]++;
    }

    uint32_t branches(const ApiProfileSnapshotID<P>& id) const
    {
        if (id == head) return head_branches;
        auto it = branches_on.find(id);
        return it == branches_on.end() ? 0 : it->second;
    }

    // `old`, the master a commit replaced, branched from as `id`: dropped
    // now, or when another session's branch on it ends.
    void drop_replaced(const ApiProfileSnapshotID<P>& id, SnpSharedPtr<IMemorySnapshot<P>> old)
    {
        {
            std::lock_guard lk(branches_mutex);
            if (branches(id) > 1) {
                to_drop[id] = std::move(old);
                return;
            }
        }
        old->drop();
    }

    // A branch on `id` ended: the old master dropped when it was the last.
    void end_branch(const ApiProfileSnapshotID<P>& id)
    {
        SnpSharedPtr<IMemorySnapshot<P>> old;
        {
            std::lock_guard lk(branches_mutex);
            if (id == head) {
                if (head_branches) head_branches--;
                if (head_branches || to_drop.empty()) return;
            }
            else if (auto it = branches_on.find(id); it != branches_on.end()) {
                if (--it->second) return;
                branches_on.erase(it);
            }
            if (auto d = to_drop.find(id); d != to_drop.end()) {
                old = std::move(d->second);
                to_drop.erase(d);
            }
        }
        if (old) {
            auto r = catch_as_error([&]{ old->drop(); });
            (void)r;
        }
    }

    // The store's (StoreHost's): its writer, its group commit, its hub.
    using BranchWriter = StoreHost::BranchWriter;
    std::mutex& writer_mutex{host->writer_mutex};
    std::condition_variable& writer_freed{host->writer_freed};
    std::map<std::string, BranchWriter, std::less<>>& writers{host->writers};
    std::atomic<const void*>& writer_tag{host->writer_tag};
    bool& fiber_waits{host->fiber_waits};
    fibers::mutex& fiber_mutex{host->fiber_mutex};
    fibers::condition_variable& fiber_cv{host->fiber_cv};
    uint32_t& writer_waiters{host->writer_waiters};
    std::atomic<uint32_t>& sessions{host->sessions};
    std::thread::id& home{host->home};
    std::shared_ptr<OLTPReaderHub>& hub{host->hub};
    // Set while a commit that changed the catalog is published: its head
    // goes to the hub before its catalog version is published, and a
    // reader of another thread must not pair the old version with it.
    std::atomic<bool> catalog_changing{false};

    // Group commit (P4, the OLTP store): a commit that changed rows only is
    // made without a consistency point; its session waits until one covers
    // it, made by one of the sessions waiting (the flusher) for all of them.
    // Readers read the last durable snapshot: a commit is seen by the others
    // once it is durable. A commit that changed the catalog is a consistency
    // point at once (the catalog published is never ahead of the snapshot
    // read).
    uint64_t& durable{host->durable};
    bool& flushing{host->flushing};
    // The branch's head at the last point (each branch's is set at every
    // point, whichever branch's session made it: set_durable()).
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> durable_view;
    std::chrono::microseconds& commit_delay{host->commit_delay};

    // The store's point made, covering the commits through `seq`: each open
    // branch's view is its head now (`heads`: taken before the point, else
    // now).
    void set_durable(uint64_t seq, std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> heads = {})
    {
        if (heads.empty()) heads = open_heads();
        durable = seq;
        for (auto& [b, h]: heads) {
            b->durable_view = std::move(h);
            b->changes->durable(seq);
        }
    }
    std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> open_heads()
    {
        std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> r;
        for (auto& b: open_branches()) {
            if (b->removed || b->pinned) continue;
            auto h = b->open_head();
            r.emplace_back(std::move(b), std::move(h));
        }
        return r;
    }

    uint32_t next_temp{1};    // pg_temp_<n>: one per session

    ~Shared()
    {
        durable_view.reset();
    }
    std::atomic<uint32_t> since_pack{};    // statements since the store's history was packed (sessions of threads)

    // The published catalog (docs/msqld-parallelism-design.md, P2): an
    // immutable version, shared; a commit that changed the catalog publishes
    // the next. A session reads the version it took; a rollback goes back to
    // the published one (not to the store: P1 step 2b); a session whose
    // version is older takes the published one at its next statement outside
    // a transaction. `generation`: its number (Catalog::generation), set
    // after it is published (a session that sees it finds the version).
    std::atomic<std::shared_ptr<const Catalog>> catalog;
    std::atomic<uint64_t> generation{};
};
namespace storage_impl {

// P3.2 (docs/msqld-parallelism-design.md): a thread's read contexts, one per
// OLTP store it reads (by the store's hub), and the head each opened last:
// the thread's sessions share it (a head is opened once, not per statement).
// The contexts are the thread's: made and closed on it (close_thread_reads(),
// or at the thread's end).
struct ThreadReader {
    std::weak_ptr<OLTPReaderHub> hub;
    const OLTPReaderHub* key{};
    SharedPtr<IOLTPReadContext<P>> ctx;
    // The head opened last of each branch the thread's sessions read (BR2:
    // a store of branches'; an OLTP store's: ""), the hub's published
    // sequence before its open, the thread's domain at the open (P3.4).
    struct Head {
        SharedPtr<ISWMRStoreReadOnlySnapshot<P>> snp;
        uint64_t sequence{};
        int domain{-1};
        OLTPPoint point{};   // the point snp reads (X2)
    };
    std::map<std::string, Head, std::less<>> heads;
};
std::shared_ptr<ThreadReader> thread_reader(const std::shared_ptr<OLTPReaderHub>& hub);
std::pair<SharedPtr<ISWMRStoreReadOnlySnapshot<P>>, OLTPPoint> thread_head(ThreadReader& r, const OLTPReaderHub& hub, std::string_view branch);

// X2 (docs/sql-fts-extensions-design.md 8): a transaction's snapshot
// exported (pg_export_snapshot), alive while the transaction is; the
// process's, by its ID.
struct SnapshotExport {
    std::string id;
    const void* db{};                          // the branch's Shared: a database's identity
    std::shared_ptr<const Catalog> catalog;    // published with the view
    uint64_t commits{};                        // Shared::commits when the view was read
    std::string isolation;
    bool read_only{};
    // A memory store's: the master read, held (Shared::hold_branch) until
    // the export is gone.
    SnpSharedPtr<IMemorySnapshot<P>> view;
    ApiProfileSnapshotID<P> base{};
    std::function<void ()> end_hold;
    // The SWMR family's: the head on the exporter's thread (let go there,
    // at the export's end), its published point pinned for the others.
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> oview;
    std::thread::id thread;
    std::optional<OLTPPoint> point;
    std::shared_ptr<OLTPReaderHub::Slot> pin;

    ~SnapshotExport()
    {
        view = {};
        if (end_hold) end_hold();
    }
};

inline std::mutex exports_mutex;
inline std::map<std::string, std::shared_ptr<SnapshotExport>, std::less<>> exports_by_id;
}   // namespace storage_impl

#ifndef NDEBUG
namespace storage_impl {
// RD1, RD4, RD5 (docs/replication-ddl-design.md): with MEMORIA_SQL_MIRROR set, an OLTP
// store has a second one that follows it by its commands, and the two are compared before
// the commits (mirror.cpp). With "swap" they change places every few commits, too.
void mirror_begins(Storage::Impl& m);    // the writer is taken, and has not begun
void mirror_ends(Storage::Impl& m);      // the session ends
void mirror_swaps(Storage::Impl& m);     // a statement begins outside a transaction
}
#endif

struct Storage::Impl {
    Storage* self{};   // its storage (G10: a derived index's keys are computed over it)
    // CL3 (docs/msqld-cluster-design.md): the session of the cluster's system
    // database (none: roles in this catalog); its writes in the transaction
    // and their count at each savepoint (by name: a ROLLBACK TO past one is
    // refused); the commit's two-phase decision to record (a consistency
    // point then).
    std::unique_ptr<Storage> cl;
    uint64_t cl_writes{};
    std::vector<std::pair<std::string, uint64_t>> cl_sps;
    UUID cl_mark;
    uint64_t db_writes{};   // the transaction's writes of this database's store (write_on's)
    // Its commit is one with the cluster's, which follows as soon as the store has this one (docs/msqld-copies-design.md, 16).
    std::function<void ()> joint;
    bool tp_prepared{};   // CL3: the cluster's writer prepared in two phases (its keys given before)
    // G7: the role the objects made are owned by (the current user's; 0 the
    // bootstrap superuser).
    uint64_t creator{};
    static bool owned_kind(std::string_view k) noexcept
    {
        return k == "table" || k == "view" || k == "sequence" || k == "function" || k == "type" || k == "schema" || k == "collation"
            || k == "tsdict" || k == "tsconfig"   // FTS3 (parsers and templates have no owner)
            || k == "server";   // SV1 (a mapping's is its role: put_user_mapping)
    }
    explicit Impl(std::shared_ptr<Shared> s): sh(std::move(s))
    {
        sh->sessions++;
        sh->branch_sessions++;
#ifndef NDEBUG
        std::lock_guard lk(sh->impls_mutex);
        sh->impls.push_back(this);
#endif
        sc.externals = &sh->externals;
        sc.key_oid_fallback = [this](uint64_t rel, char kind, std::string_view name) { return key_oid_fallback(rel, kind, name); };
    }
    ~Impl()
    {
#ifndef NDEBUG
        mirror_ends(*this);
        {
            std::lock_guard lk(sh->impls_mutex);
            std::erase(sh->impls, this);
        }
#endif
        drop_exports();
        check_head_thread();
        sh->sessions--;
        sh->branch_sessions--;
        // A transaction left open: its writer rolled back, its snapshots released.
        if (open()) drop_branch();
        release_writer();
        // The session store's handles before the store (its TempSchema may go first).
        heaps.clear();
        clustereds.clear();
        index_ctrs.clear();
        read_before.ctrs.clear();
        read_before.tviews.clear();
        tdrop(true);
    }
    // The session's interrupt (Database::interrupt()): a wait for the writer
    // ends with 57014 at its request.
    Interrupt* interrupt{};

    // The branch this session writes (the main one), held or not.
    static constexpr std::string_view the_branch = "main";
    bool holds_writer{};
    // lock_timeout: how long a write waits for the branch (0: no limit);
    // statement_timeout bounds it too (its own error, 57014).
    std::chrono::milliseconds lock_timeout{0};
    std::chrono::milliseconds stmt_timeout{0};
    // The session waits for the writer, and stops (pg_stat_activity's
    // wait_event Lock; CC2: the waits-for graph).
    Storage::WaitHooks hooks;

    // The wait's end: its deadline and the error at it.
    std::chrono::milliseconds wait_bound() const
    {
        if (stmt_timeout.count() > 0 && (lock_timeout.count() == 0 || stmt_timeout <= lock_timeout)) return stmt_timeout;
        return lock_timeout;
    }
    Unexpected wait_timed_out() const
    {
        if (stmt_timeout.count() > 0 && (lock_timeout.count() == 0 || stmt_timeout <= lock_timeout)) {
            return sql_error("57014", "canceling statement due to statement timeout");
        }
        return lock_timed_out();
    }
    // CC2 (docs/msqld-concurrency-design.md): a wait for the branch's writer
    // as the session's registry sees it: an edge to the holder, kept as
    // the holder changes; the cycle through it looked for once
    // deadlock_timeout has passed, again after a change of holder. The
    // hooks run with the writer's lock released.
    struct WriterWait {
        Impl& m;
        const void* holder{};
        bool on{};
        bool checked{};
        std::chrono::steady_clock::time_point since{};
        explicit WriterWait(Impl& i): m(i) {}
        ~WriterWait()
        {
            if (on && m.hooks.waiting) m.hooks.waiting(false, nullptr);
        }
        template <typename Lock>
        void note(Lock& lk, const void* h)
        {
            if (on && h == holder) return;
            on = true;
            holder = h;
            checked = false;
            since = std::chrono::steady_clock::now();
            if (m.hooks.waiting) {
                lk.unlock();
                m.hooks.waiting(true, h);
                lk.lock();
            }
        }
        // 40P01's DETAIL when the wait closes a cycle; empty: none (yet).
        template <typename Lock>
        std::string cycle(Lock& lk)
        {
            if (checked || !m.hooks.deadlock) return {};
            const auto after = m.hooks.deadlock_after ? m.hooks.deadlock_after() : std::chrono::milliseconds(1000);
            if (std::chrono::steady_clock::now() - since < after) return {};
            checked = true;
            lk.unlock();
            auto c = m.hooks.deadlock();
            lk.lock();
            return c;
        }
    };
    static Unexpected deadlock_detected(const std::string& cycle)
    {
        return sql_error_detail_hint("40P01", "deadlock detected", cycle, "See server log for query details.");
    }

    // The branch's writer taken: at once when free; else waited for, as
    // PostgreSQL's lock waits (lock_timeout: 55P03). A writer that is a
    // session of this thread can not end while this one waits: 40P01 at once
    // (sessions of one thread, interleaved by their program).
    Expected<void> acquire_writer()
    {
        if (holds_writer) return {};
        // CC1: the SWMR store's consistency point takes the store's writer:
        // a writer does not begin while commits wait for one (they would
        // wait for its transaction's end, a COMMIT for another session's).
        // Checked again once the writer is this session's: a commit made
        // while it waited is not durable yet.
        if (sh->swmr) {
            for (;;) {
                if (sh->durable < sh->commits) {
                    LOGOS_TRY_VOID(wait_durable(sh->commits));
                }
                LOGOS_TRY_VOID(acquire_writer_once());
                if (sh->durable >= sh->commits) break;
                release_writer();
            }
        }
        else { LOGOS_TRY_VOID(acquire_writer_once()); }
        // Who listens now does for the whole transaction, and nobody else.
        if (auto l = sh->changes->log()) [[unlikely]] {
            heard = std::move(l);
            views_version = ~uint64_t{0};
        }
        return {};
    }

    StoreHost::Copied* copied() const noexcept { return sh->host->copied.get(); }
    // Another server's to write.
    bool not_ours() const noexcept { return copied() && !copied()->leads() && !applying; }
    // `what` can't be done here: "write", "execute LISTEN". On any thread.
    [[gnu::cold]] Unexpected not_ours_error(std::string_view what = "write") const
    {
        const auto& c = *copied();
        std::string leader;
        {
            const std::lock_guard lk(c.leader_mutex);
            leader = c.leader;
        }
        return sql_error_fields("25006", std::format("cannot {}: {}", what, leader.empty() ? "no server is known to lead now" : "this server follows another one"),
                                leader.empty() ? "" : std::format("The server that leads is {}.", leader),
                                leader.empty() ? "Try again later." : "Do it there.", "");
    }

    Expected<void> acquire_writer_once()
    {
        if (MMA_UNLIKELY(!on_home())) return remote_write_error();
        if (not_ours()) [[unlikely]] return not_ours_error();
        // A statement cancelled before it writes does not start writing: a
        // cancel (a server's stop among them) asked while it was on its way
        // here, the writer free, ended nothing (msqld: the waiting INSERT
        // written after the stop rolled back the transaction it waited for).
        if (interrupt && interrupt->requested()) [[unlikely]] {
            interrupt->clear();   // consumed: the next statement runs
            return sql_error("57014", "canceling statement due to user request");
        }
        if (sh->fiber_waits) return acquire_writer_fiber();
        const void* tag = hooks.tag ? hooks.tag() : nullptr;
        std::unique_lock lk(sh->writer_mutex);
        auto free = [&] {
            auto it = sh->writers.find(the_branch);
            return it == sh->writers.end() || !it->second.owner;
        };
        if (!free()) {
            if (sh->writers.find(the_branch)->second.thread == std::this_thread::get_id()) {
                return sql_error_detail("40P01", "deadlock detected",
                    "Another session of this thread holds the branch's writer (one writer at a time); "
                    "this session would wait for it forever.");
            }
            const auto bound = wait_bound();
            const auto deadline = std::chrono::steady_clock::now() + bound;
            WriterWait waiting(*this);
            while (!free()) {
                waiting.note(lk, sh->writers.find(the_branch)->second.tag);
                if (free()) break;
                if (interrupt && interrupt->requested()) {
                    interrupt->clear();   // consumed: the next statement runs
                    return sql_error("57014", "canceling statement due to user request");
                }
                if (auto c = waiting.cycle(lk); !c.empty()) return deadlock_detected(c);
                if (free()) break;
                auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
                if (bound.count() > 0 && deadline < until) until = deadline;
                sh->writer_freed.wait_until(lk, until);
                if (!free() && bound.count() > 0 && std::chrono::steady_clock::now() >= deadline) {
                    return wait_timed_out();
                }
            }
        }
        auto& w = sh->writers[std::string(the_branch)];
        w.owner = this;
        w.tag = tag;
        sh->writer_tag.store(tag, std::memory_order_relaxed);
        w.thread = std::this_thread::get_id();
        holds_writer = true;
        return {};
    }

    static Unexpected lock_timed_out()
    {
        return sql_error_detail("55P03", "canceling statement due to lock timeout",
                                "Another session's transaction writes the branch (one writer at a time).");
    }

    Expected<void> acquire_writer_fiber()
    {
        // The wait lets the thread's other statements run (the writer's
        // among them); declared first, ended after the lock below.
        std::optional<StackSuspend> suspend;
        const void* tag = hooks.tag ? hooks.tag() : nullptr;
        std::unique_lock lk(sh->fiber_mutex);
        auto& w = sh->writers[std::string(the_branch)];
        if (w.owner) {
            if (w.fiber == fibers::this_fiber::get_id()) {
                return sql_error_detail("40P01", "deadlock detected",
                    "Another session of this fiber holds the branch's writer (one writer at a time); "
                    "this session would wait for it forever.");
            }
            lk.unlock();
            suspend.emplace();
            lk.lock();
            const auto bound = wait_bound();
            const auto deadline = std::chrono::steady_clock::now() + bound;
            WriterWait waiting(*this);
            sh->writer_waiters++;
            struct Leave {
                uint32_t& n;
                ~Leave() { n--; }
            } leave{sh->writer_waiters};
            while (w.owner) {
                waiting.note(lk, w.tag);
                if (!w.owner) break;
                if (interrupt && interrupt->requested()) {
                    interrupt->clear();   // consumed: the next statement runs
                    return sql_error("57014", "canceling statement due to user request");
                }
                if (auto c = waiting.cycle(lk); !c.empty()) return deadlock_detected(c);
                if (!w.owner) break;
                auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
                if (bound.count() > 0 && deadline < until) until = deadline;
                sh->fiber_cv.wait_until(lk, until);
                if (not_ours()) [[unlikely]] return not_ours_error();
                if (w.owner && bound.count() > 0 && std::chrono::steady_clock::now() >= deadline) {
                    return wait_timed_out();
                }
            }
        }
        w.owner = this;
        w.tag = tag;
        sh->writer_tag.store(tag, std::memory_order_relaxed);
        w.fiber = fibers::this_fiber::get_id();
        holds_writer = true;
        return {};
    }

    // CC8: a memory store's image holds no branch being written (store()
    // refuses an active snapshot): its save waits, as a fiber, until no
    // session holds or waits for a writer, as long as a writer is waited for.
    Expected<void> wait_no_writers()
    {
        auto busy = [&] {
            if (sh->writer_waiters > 0) return true;
            for (const auto& [branch, w]: sh->writers) {
                if (w.owner && w.owner != this) return true;
            }
            return false;
        };
        std::unique_lock lk(sh->fiber_mutex);
        if (!busy()) return {};
        lk.unlock();
        StackSuspend suspend;   // the writers' statements run meanwhile
        lk.lock();
        const auto bound = wait_bound();
        const auto deadline = std::chrono::steady_clock::now() + bound;
        while (busy()) {
            if (interrupt && interrupt->requested()) {
                interrupt->clear();
                return sql_error("57014", "canceling statement due to user request");
            }
            auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
            if (bound.count() > 0 && deadline < until) until = deadline;
            sh->fiber_cv.wait_until(lk, until);
            if (busy() && bound.count() > 0 && std::chrono::steady_clock::now() >= deadline) return wait_timed_out();
        }
        return {};
    }

    bool branch_busy()
    {
        auto it = sh->writers.find(the_branch);
        return (it != sh->writers.end() && it->second.owner) || sh->writer_waiters > 0;
    }

    // The OLTP store's head made durable: a consistency point (flush), the
    // commits it covers counted, the head read as the readers' snapshot.
    Expected<void> make_durable()
    {
        const uint64_t target = sh->commits;
        std::vector<std::pair<std::shared_ptr<Shared>, SharedPtr<ISWMRStoreReadOnlySnapshot<P>>>> heads;
        auto r = catch_as_error([&]{
            heads = sh->open_heads();
            sh->flush_store();
        });
        if (r) {
            if (target > sh->durable) {
                sh->set_durable(target, std::move(heads));
            }
        }
        std::lock_guard lk(sh->fiber_mutex);
        sh->fiber_cv.notify_all();
        return r;
    }

    [[gnu::cold]] static Unexpected outcome_unknown(std::string_view why)
    {
        return sql_error_detail_hint("40003", std::format("it is not known whether the transaction was committed: {}", why),
                                     "It was sent to the other servers of the group, and they may confirm it yet.",
                                     "Look for what it wrote before it is tried again.");
    }

    // The same of a database that has copies: until the group has confirmed the commit, and it is shown. The group's log is what makes it
    // durable, and no consistency point is waited for (docs/shown-commits-design.md). One of those that wait shows all that are confirmed.
    // `last`: the writer is held, and the wait is not cancelled.
    Expected<void> wait_agreed(uint64_t seq, bool last = false)
    {
        auto& c = *copied();
        const auto settled = [&] { return sh->durable >= seq || c.is_lost(seq); };
        const auto result = [&]() -> Expected<void> {
            if (c.is_lost(seq)) return outcome_unknown("this server does not lead the group any more");
            return {};
        };
        if (settled()) return result();
        StackSuspend suspend;
        struct Waits {
            size_t& n;
            explicit Waits(size_t& n): n(n) { n++; }
            ~Waits() { n--; }
        } waits{c.waits};
        const auto pause = [&] {
            std::unique_lock lk(sh->fiber_mutex);
            sh->fiber_cv.wait_for(lk, std::chrono::milliseconds(10));
        };
        const auto cancelled = [&] {
            if (last || !interrupt || !interrupt->requested()) return false;
            interrupt->clear();
            return true;
        };
        const auto give_up = [] { return outcome_unknown("the wait for the other servers was cancelled"); };
        while (!settled()) {
            const auto of = std::ranges::find_if(c.under.rbegin(), c.under.rend(), [&](const auto& x) { return x.place <= c.agreed; });
            if (sh->flushing || of == c.under.rend()) {
                pause();
                if (!settled() && cancelled()) return give_up();
                continue;
            }
            sh->flushing = true;
            struct Shown {
                Shared& sh;
                ~Shown()
                {
                    sh.flushing = false;
                    std::lock_guard lk(sh.fiber_mutex);
                    sh.fiber_cv.notify_all();
                }
            } shown{*sh};
            const StoreHost::Copied::Commit shows = *of;            // maybe an earlier one than this
            if (auto r = show(shows); !r) {
                const std::string why = std::format("this server can't write to its database: {}", to_string(r.error()));
                if (const auto code = error_code(r.error()); c.disk.empty() && (code == ErrorCode::IO || code == ErrorCode::OUT_OF_SPACE)) c.disk = to_string(r.error());
                if (shows.seq < seq) return outcome_unknown(why);
                // Not 58030, which is told of a transaction that is not there.
                return sql_error_detail_hint("40003", std::format("the transaction is committed, but {}", why),
                                             "The other servers of the group have it.", "It is not to be done again.");
            }
        }
        return result();
    }

    // The group has confirmed the commit, with all before it.
    Expected<void> show(const StoreHost::Copied::Commit& of)
    {
        auto& c = *copied();
        // The threads that read take the commit and the catalog that goes with it.
        const bool catalog = c.shows && c.shows_seq <= of.seq;
        if (catalog) sh->catalog_changing.store(true, std::memory_order_seq_cst);
        if (sh->sink) sh->sink->shows(of.place);
        auto r = [&]() -> Expected<SharedPtr<ISWMRStoreReadOnlySnapshot<P>>> {
            LOGOS_TRY_VOID(sh->oltp->confirm(of.id));
            return sh->oltp->show();
        }();
        if (r) {
            while (!c.under.empty() && c.under.front().seq <= of.seq) c.under.pop_front();
            if (c.point_waits && c.point.seq <= of.seq) {
                c.point_waits = false;
                c.on_disk = c.point.place;
            }
            sh->set_durable(of.seq, {{sh, std::move(*r)}});
            if (sh->sink) sh->sink->shown();
            if (point_shown_hook) [[unlikely]] point_shown_hook();
            if (catalog) std::exchange(c.shows, nullptr)();
        }
        if (catalog) sh->catalog_changing.store(false, std::memory_order_seq_cst);
        if (!r) return std::unexpected(std::move(r.error()));
        return {};
    }

    // The transaction that was shown just now, and none after it, asks for a comparison.
    void hold_compared()
    {
        auto& c = *copied();
        c.compares = sh->durable_view;
        if (c.on_compare) c.on_compare();
    }

    // The same where nothing waits for the group: all commits are confirmed.
    Expected<void> show_head()
    {
        const uint64_t target = sh->commits;
        LOGOS_TRY(auto head, sh->oltp->show());
        if (target > sh->durable) sh->set_durable(target, {{sh, std::move(head)}});
        std::lock_guard lk(sh->fiber_mutex);
        sh->fiber_cv.notify_all();
        return {};
    }

    // What the store's last consistency point has, after one was made or taken back.
    void look_at_point()
    {
        auto& c = *copied();
        auto p = sh->oltp->open_point();
        if (!p) return;
        const auto at = std::ranges::find_if(c.under, [id = (*p)->snapshot_id()](const auto& x) { return x.id == id; });
        c.point_waits = at != c.under.end();
        if (c.point_waits) c.point = *at;
        else c.on_disk = (*p)->place();
    }

    // Storage::make_point().
    Expected<bool> make_point()
    {
        auto& c = *copied();
        StackSuspend suspend;
        const auto pause = [] { fibers::this_fiber::sleep_for(std::chrono::milliseconds(1)); };
        while (c.pointing) pause();
        // Without the lead a commit that waits is go_back()'s.
        if (c.doubt || c.point_waits || (!c.leads() && !c.under.empty())) return false;
        c.pointing = true;
        const uint64_t before = sh->commits;
        bool made = false;
        auto r = catch_as_error([&]{ made = sh->oltp->flush_head(); });
        c.pointing = false;
        LOGOS_TRY_VOID(std::move(r));
        c.point_commits = before;
        look_at_point();        // the store's go_back() waited for the flush, and may have been here before this
        return made;
    }

    // CHECKPOINT: when it returns, all that was committed before is in the file.
    Expected<void> checkpoint_copied()
    {
        auto& c = *copied();
        if (!c.leads()) {
            if (c.doubt || !c.under.empty()) return {};
            LOGOS_TRY_VOID(show_head());
            LOGOS_TRY_VOID(make_point());
            return {};
        }
        LOGOS_TRY_VOID(wait_agreed(sh->commits));
        const auto confirmed = [&]() -> Expected<void> {
            while (c.point_waits && c.leads()) {
                if (interrupt && interrupt->requested()) {
                    interrupt->clear();
                    return sql_error("57014", "canceling statement due to user request");
                }
                fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
            }
            return {};
        };
        LOGOS_TRY_VOID(confirmed());
        LOGOS_TRY_VOID(make_point());
        return confirmed();
    }

    // The other sessions' commits join this consistency point:
    // the flusher sleeps (the reactor takes their statements)
    // while commits keep coming, at most commit_delay, until
    // none came for a tenth of it. Alone, it flushes at once.
    void let_others_commit()
    {
        if (sh->sessions <= 1) return;
        using clock = std::chrono::steady_clock;
        const auto start = clock::now();
        auto last = start;
        uint64_t seen = sh->commits;
        while (clock::now() - start < sh->commit_delay) {
            fibers::this_fiber::sleep_for(std::chrono::microseconds(50));
            if (sh->commits != seen || branch_busy()) {
                seen = sh->commits;
                last = clock::now();
            }
            else if (clock::now() - last > sh->commit_delay / 10) break;
        }
    }

    // Group commit: the session's commit `seq` waited for until durable.
    Expected<void> wait_durable(uint64_t seq)
    {
        if (copied()) [[unlikely]] return wait_agreed(seq);
        if (sh->durable >= seq) return {};
        StackSuspend suspend;   // the others' statements run, their commits join
        while (sh->durable < seq) {
            if (!sh->flushing) {
                sh->flushing = true;
                let_others_commit();
                auto r = make_durable();
                sh->flushing = false;
                if (!r) {
                    std::lock_guard lk(sh->fiber_mutex);
                    sh->fiber_cv.notify_all();
                    return sql_error_detail("58030", std::format("could not make the commit durable: {}", to_string(r.error())),
                                            "The transaction may be there when the database is opened again.");
                }
                continue;
            }
            std::unique_lock lk(sh->fiber_mutex);
            if (sh->durable < seq && sh->flushing) sh->fiber_cv.wait_for(lk, std::chrono::milliseconds(10));
        }
        return {};
    }

    void release_writer() noexcept
    {
        if (!holds_writer) return;
        if (heard) [[unlikely]] {
            heard.reset();
            views_version = ~uint64_t{0};
        }
        if (sh->keeper) sh->keeper->finish(committed_now);
        if (listener) listener->finish(committed_now);
        committed_now = false;
        sh->writer_tag.store(nullptr, std::memory_order_relaxed);
        if (sh->fiber_waits) {
            {
                std::lock_guard lk(sh->fiber_mutex);
                if (auto it = sh->writers.find(the_branch); it != sh->writers.end() && it->second.owner == this) {
                    it->second = {};
                }
            }
            holds_writer = false;
            sh->fiber_cv.notify_all();
            return;
        }
        {
            std::lock_guard lk(sh->writer_mutex);
            if (auto it = sh->writers.find(the_branch); it != sh->writers.end() && it->second.owner == this) {
                it->second = {};
            }
        }
        holds_writer = false;
        sh->writer_freed.notify_all();
    }

    std::shared_ptr<Shared> sh;
    IMemoryStorePtr<P>& store{sh->store};

    // P3.2: a session of another thread than the store's reads the
    // published heads through the thread's read context; it does not write.
    bool on_home() const noexcept {
        return !sh->hub || std::this_thread::get_id() == sh->home;
    }
    [[gnu::cold]] static Expected<void> remote_write_error()
    {
        return sql_error("0A000", "a statement that writes runs on the database's own thread "
                                  "(a session of another thread reads only: docs/msqld-parallelism-design.md, P3.2)");
    }

    // The head refresh() took with the catalog version it goes with.
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> pending_head;
    // X2: the published points pending_head and oview read (none: a home
    // view that is not one, a memory store).
    std::optional<OLTPPoint> pending_point, oview_point;
    // The point a home thread's snapshot reads: the published one, if it is.
    std::optional<OLTPPoint> home_point(const SharedPtr<ISWMRStoreReadOnlySnapshot<P>>& v) const
    {
        if (!sh->hub || !v) return std::nullopt;
        OLTPReaderHub::Head h;
        if (const auto b = sh->read_branch(); b.empty()) h = sh->hub->head();
        else if (auto x = sh->hub->head(b)) h = x->first;
        else return std::nullopt;
        if (h.sequence == v->sequence_id()) return OLTPPoint{h.sequence, h.superblock_pos, h.file_size};
        // A store of branches keeps every commit (its history), each with its
        // superblock: one durable (at or before the published point; its
        // flush is a point of its own after the commit) is opened there.
        if (swmr_durable(v, h)) return OLTPPoint{v->sequence_id(), v->superblock_position(), h.file_size};
        return std::nullopt;
    }
    bool swmr_durable(const SharedPtr<ISWMRStoreReadOnlySnapshot<P>>& v, const OLTPReaderHub::Head& h) const
    {
        return sh->swmr && v->superblock_position() && v->sequence_id() <= h.sequence;
    }
    // The thread the session's heads (pending_head, oview) were taken on: a
    // thread's read context's, they are let go on it (its fiber primitives,
    // P-R2); one let go on another thread is a server's error.
    std::thread::id head_thread{};
    void check_head_thread() const noexcept
    {
        if (sh->hub && (pending_head || oview) && head_thread != std::this_thread::get_id()) {
            std::fprintf(stderr, "memoria::sql: a session's snapshot let go on another thread than the one that read it "
                                 "(Database::release_view before its statements move)\n");
            std::abort();
        }
    }

    // A version of the catalog and a head that go together: the head is
    // read between two reads of the published version, none of them while
    // a commit that changed the catalog is being published.
    // A thread's reads not opened (X-R7: a file not opened at the process's
    // limit of descriptors threw from a session's fiber and the server
    // terminated): the statement's error, PostgreSQL's 53000 for EMFILE.
    static Error reads_not_opened(const Error& e)
    {
        const std::string why = to_string(e);
        const bool limit = why.find("Too many open files") != std::string::npos;
        return std::move(sql_error_fields(limit ? "53000" : "58030", "could not open the database's file for this thread's reads",
                                          why, limit ? "Raise the server's limit of open files (ulimit -n)." : "", "").error());
    }

    Expected<std::shared_ptr<const Catalog>> remote_pair()
    {
        pending_term = term_to_prove();
        for (;;) {
            // A catalog's commit in progress (its flush among it): the thread's
            // other sessions run meanwhile (P-R1: the wait spun the thread,
            // every session of it stalled for the writer's fdatasync).
            while (sh->catalog_changing.load(std::memory_order_seq_cst)) {
                StackSuspend suspend;
                fibers::this_fiber::yield();
                std::this_thread::yield();
            }
            // Taken after the wait: another statement of the thread may have
            // changed the thread's readers meanwhile.
            auto rr = catch_as_error([&]{ return thread_reader(sh->hub); });
            if (!rr) return std::unexpected(reads_not_opened(rr.error()));
            auto r = std::move(*rr);
            auto c = sh->catalog.load();
            auto hh = catch_as_error([&]{ return thread_head(*r, *sh->hub, sh->read_branch()); });
            if (!hh) return std::unexpected(reads_not_opened(hh.error()));
            auto h = std::move(hh->first);
            if (!sh->catalog_changing.load(std::memory_order_seq_cst) && sh->catalog.load() == c) {
                check_head_thread();
                pending_point = hh->second;
                pending_head = std::move(h);
                head_thread = std::this_thread::get_id();
                return c;
            }
        }
    }
    // The term that this server led in just before the head was taken; 0: it did not, or needs no proof.
    uint64_t pending_term{};
    uint64_t view_term{};       // of the view that is open
    uint64_t term_to_prove() const noexcept { return copied() ? copied()->proves.load(std::memory_order_seq_cst) : 0; }

    static Expected<void> leads_no_more()
    {
        return sql_error_detail("40001", "this server does not lead the group any more",
                                "What the statement would have read may be old. The next one reads as on any server that does not lead.");
    }

    // The snapshot was taken while this server led, as it thought. Another one may lead since, and have confirmed more. In a sound group there is a proof
    // of the opposite at any moment, so this does not wait.
    Expected<void> led_surely(uint64_t term)
    {
        const StoreHost::Copied& c = *copied();
        const LeadProof& proof = *c.proof;
        const uint64_t at = proof.now();
        if (proof.holds(term, at)) [[likely]] return {};
        StackSuspend suspend;
        while (!proof.holds(term, at)) {
            if (c.proves != term) {
                return leads_no_more();
            }
            if (interrupt && interrupt->requested()) {
                interrupt->clear();
                return sql_error("57014", "canceling statement due to user request");
            }
            fibers::this_fiber::sleep_for(std::chrono::milliseconds(1));
        }
        return {};
    }

    // The open transaction's writer: an interactive transaction spans
    // statements, so the internal writer handle, not write()
    // (docs/write-transactions.md).
    SnpSharedPtr<IMemoryWritableSnapshot<P>> snp;
    // A statement's or a transaction's committed snapshot while it has not
    // written (P0.1, docs/msqld-parallelism-design.md): its containers are
    // found there; the writer (snp) is begun from it at the first write.
    SnpSharedPtr<IMemorySnapshot<P>> view;
    // The OLTP store's: its writer and the head's snapshot read.
    SharedPtr<ISWMRStoreWritableSnapshot<P>> owriter;
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> oview;
    uint64_t view_commits{};   // Shared::commits when the view was read
    // The commits the OLTP writer began on (Shared::commits then): the head,
    // its last commits maybe not durable yet (a commit of rows lets the
    // writer go before its group's flush).
    uint64_t writer_seen{};
    // A transaction ended without its commit sees what its writer saw
    // published before its end returns: a 23505 met on another session's
    // commit, its rollback, then a read missed the row (the read's head is
    // the durable one). PostgreSQL's: the waiter goes on after the commit.
    // `ok`: it ends well, and what it saw is to stay.
    Expected<void> see_durable(bool ok)
    {
        const uint64_t seen = std::exchange(writer_seen, 0);
        if (!sh->oltp || seen <= sh->durable) return {};
        auto r = wait_durable(seen);
        if (!r && !ok && copied() && copied()->is_lost(seen)) return {};
        return r;
    }
    // The SWMR family's store (oltp or swmr): a writer and a head's view.
    bool is_oltp() const noexcept { return sh->oltp || sh->swmr; }
    // What the containers are found on: the writer, else the view.
    SnpSharedPtr<IROStoreSnapshotCtrOps<P>> reader() const
    {
        if (snp) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(snp);
        if (owriter) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(owriter);
        if (oview) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(oview);
        return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(view);
    }
    // What the containers are made and dropped on: the writer.
    SnpSharedPtr<IROStoreWritableSnapshotCtrOps<P>> wsnp() const
    {
        if (snp) return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(snp);
        return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(owriter);
    }
    bool writing() const noexcept { return snp || owriter; }
    bool open() const noexcept { return snp || view || owriter || oview; }
    // A container's blocks: the snapshot read's (the OLTP store's writer is
    // not inspected: its committed head is).
    InspectCursorPtr<InspectBlockInfo<P>> inspect_blocks(const CtrID& c, bool tmp = false)
    {
        if (tmp) {
            // The session store's last commit.
            auto* s = ts();
            auto ro = s->view ? s->view : s->store->open();
            return ro->inspect_blocks(Optional<CtrID>{c});
        }
        if (is_oltp()) {
            auto ro = oview ? oview : sh->open_head();
            return ro->inspect_blocks(Optional<CtrID>{c});
        }
        IMemorySnapshot<P>* sn = snp ? static_cast<IMemorySnapshot<P>*>(snp.get()) : view.get();
        return sn->inspect_blocks(Optional<CtrID>{c});
    }
    // A heap's handle on the transaction's snapshot and its next RID there
    // (0: not asked yet): the RIDs are the store's, not the catalog's (P1).
    struct HeapRef {
        CtrSharedPtr<ICtrApi<Heap, P>> ctr;
        int64_t next{};
    };
    std::unordered_map<uint64_t, HeapRef> heaps;
    std::unordered_map<uint64_t, CtrSharedPtr<ICtrApi<Clustered, P>>> clustereds;
    CtrSharedPtr<ICtrApi<Objects, P>> objects;
    CtrSharedPtr<ICtrApi<Names, P>> names;
    CtrSharedPtr<ICtrApi<Depends, P>> depends;

    // The catalog the session reads: a published version (P2), or the
    // transaction's draft once it changed the catalog: the version's maps
    // copied, its tables shared until one is changed (wtable).
    // The session's catalog (docs/sql-catalog-split-design.md, 2.2): what it
    // reads; the members below name its parts.
    SessionCatalog sc;
    std::shared_ptr<const Catalog>& cat_{sc.cat_};
    std::shared_ptr<Catalog>& draft_{sc.draft_};
    // The published version taken (SS-2): cat_ is it with the session's
    // temporary part, or it.
    std::shared_ptr<const Catalog>& pub_{sc.pub_};
    const Catalog& cat() const noexcept { return sc.cat(); }
    Catalog& wcat()
    {
        if (!draft_) draft_ = std::make_shared<Catalog>(*cat_);
        catalog_touched = true;
        catalog_writes++;
        return *draft_;
    }
    uint64_t catalog_writes{};   // DDL's changes of the draft, and unlogged() (F4: an OLTP savepoint's check)
    // The database is about to be written past the undo log: an OLTP savepoint of before is none to go back to. Told
    // before the write, not when all is done: a cancel or an error may come in between.
    void unlogged(bool tmp) noexcept
    {
        if (!tmp) catalog_writes++;   // a temporary relation's: twriter() counts them
    }
    // P1e: what a partition's table made again keeps of the one before: its
    // object, containers, indexes' keys, triggers, foreign keys, policies.
    static void keep_partition_state(Table& nt, const Table& old)
    {
        keep_col_order(nt, old);   // E4
        nt.name = old.name;
        nt.schema = old.schema;
        nt.oid = old.oid;
        nt.sql = old.sql;
        nt.ctr = old.ctr;
        nt.large = old.large;
        nt.cluster = -1;
        nt.size_hint = old.size_hint;
        // Its constraint keys (P1c2b: its SQL's, named): one of the old's name
        // keeps its container (and its links: keep_keytree), else one of its
        // columns; its unique indexes' keys the old's.
        for (auto& u: nt.uniques) {
            if (u.index) continue;
            const UniqueKey* same = nullptr;
            for (const auto& x: old.uniques) {
                if (!x.index && x.name == u.name) same = &x;
            }
            for (const auto& x: old.uniques) {
                if (!same && !x.index && x.cols == u.cols && x.primary == u.primary) same = &x;
            }
            if (same && same->cols == u.cols) u.ctr = same->ctr;
        }
        for (const auto& x: old.uniques) {
            if (x.index) nt.uniques.push_back(x);
        }
        nt.fkeys = old.fkeys;
        nt.triggers = old.triggers;
        nt.policies = old.policies;
        nt.rls = old.rls;
        nt.rls_force = old.rls_force;
    }
    // The draft's table under `key`, its own (copied when the version's).
    std::shared_ptr<Table> wtable(std::string_view key)
    {
        auto& c = wcat();
        auto it = c.tables.find(key);
        if (it == c.tables.end()) return {};
        if (std::ranges::any_of(cat_->tables, [&](const auto& kv) { return kv.second == it->second; })) {
            it->second = std::make_shared<Table>(*it->second);
        }
        return it->second;
    }
    // The table's large-value table as the session's catalog has it: a
    // plan's Table may be the version's, made before the statement's first
    // large value.
    uint64_t large_of(const Table& t) const
    {
        // Without a draft the plan's table is the version's (a plan is bound
        // again on a version's change): no lookup on the read path.
        if (t.large || !draft_) return t.large;
        if (auto it = draft_->tables.find(rel_key(t.schema, t.name)); it != draft_->tables.end() && it->second->oid == t.oid) {
            return it->second->large;
        }
        return 0;
    }
    std::map<std::string, std::shared_ptr<const External>, std::less<>>& externals{sh->externals};
    std::mutex& key_mutex{sh->key_mutex};
    std::map<std::tuple<uint64_t, char, std::string>, uint32_t>& key_oids{sh->key_oids};
    std::unordered_map<uint32_t, uint8_t>& key_of{sh->key_of};

    // The session's version when its catalog was the published one, and
    // the published one's number.
    uint64_t committed_version{};
    uint64_t seen_generation{};
    // The transaction block wrote (a statement that may change the store).
    bool txn_wrote{};
    // P1c2a: Storage::reparent's redefine or rebuild: an index's columns by name.
    bool cols_by_name{};
    // The transaction read or wrote a temporary object (PostgreSQL's
    // XACT_FLAGS_ACCESSEDTEMPNAMESPACE: PREPARE TRANSACTION refuses it).
    bool temp_touched{};
    // The master the transaction branched from (another session's commit
    // may have replaced it, and dropped it).
    ApiProfileSnapshotID<P> base{};
    // A change of the catalog that does not bump the version (a table's
    // large-value table made at its first large value).
    bool catalog_touched{};

    // lock_timeout and statement_timeout now (a statement that reads has
    // not been given them: nextval's wait for the writer).
    void timeouts_from_settings()
    {
        if (!settings) return;
        auto get = [&](const char* k) {
            auto it = settings->find(k);
            return it == settings->end() ? std::chrono::milliseconds(0) : timeout_of(it->second);
        };
        lock_timeout = get("lock_timeout");
        stmt_timeout = get("statement_timeout");
    }

    // ---- sequences (docs/sql-sequences-design.md, section 2)

    // Some view of the catalog calls nextval or setval (by its text): its
    // reads write. Cached per catalog.
    const Catalog* views_seq_cat{};
    std::shared_ptr<const Catalog> views_seq_keep;   // views_seq_cat alive (its address not reused)
    bool views_seq{};

    // The session's memory of what its nextval gave (currval, lastval; S3).
    std::unordered_map<uint64_t, int64_t> currvals;
    std::optional<std::pair<uint64_t, int64_t>> last_seq;

    // A state's row in its heap (the snapshot's): last_value (8 bytes, the
    // machine's order), is_called.
    static constexpr uint64_t SeqRid = 1;
    static std::array<uint8_t, 9> seq_row(int64_t last, bool called) noexcept
    {
        std::array<uint8_t, 9> b{};
        std::memcpy(b.data(), &last, 8);
        b[8] = called ? 1 : 0;
        return b;
    }
    // The transaction's cache of states (by sequence RID): read from their
    // rows once, written back before the commit and a SAVEPOINT's mark,
    // dropped at the transaction's end and a rollback to a savepoint.
    struct SeqCached {
        uint64_t ctr{};
        int64_t last{};
        bool called{};
        bool changed{};
    };
    std::unordered_map<uint64_t, SeqCached> seq_cache;
    // The catalog version whose keys assign_keys gave OIDs (S-R10).
    uint64_t keys_version{UINT64_MAX};
    bool seq_changed{};   // a state changed in the transaction: it commits

    Expected<SeqCached*> seq_cached(const Sequence& q)
    {
        if (auto it = seq_cache.find(q.oid); it != seq_cache.end()) return &it->second;
        LOGOS_TRY(auto row, seq_read(q));
        return &seq_cache.emplace(q.oid, SeqCached{q.ctr, row.first, row.second, false}).first->second;
    }
    // The state's row in the snapshot the statement reads (the writer's
    // branch when it writes).
    Expected<std::pair<int64_t, bool>> seq_read(const Sequence& q)
    {
        LOGOS_TRY(auto* h, heap(q.ctr));
        int64_t last = q.start;
        bool called = false;
        LOGOS_TRY(bool found, catch_as_error([&]{
            return h->read(SeqRid, [&](auto row) {
                if (row.size() < 9) return;
                std::memcpy(&last, row.data(), 8);
                called = row[8] != 0;
            });
        }));
        if (!found) return make_error(ErrorCode::CORRUPT_DATA, "sequence {}: no state row", q.name);
        return std::pair{last, called};
    }
    // The changed states to their rows (the writer's branch).
    Expected<void> seq_flush()
    {
        for (auto& [rid, c]: seq_cache) {
            if (!c.changed) continue;
            const auto row = seq_row(c.last, c.called);
            if (temp_id(c.ctr)) {
                LOGOS_TRY_VOID(twriter());   // a temporary sequence's (SS-2)
            }
            LOGOS_TRY(auto* h, heap(c.ctr));
            LOGOS_TRY(bool there, catch_as_error([&]{
                return h->update(SeqRid, Span<const uint8_t>(row.data(), row.size()));
            }));
            if (!there) return make_error(ErrorCode::CORRUPT_DATA, "sequence {}: no state row", rid);
            if (rec && !temp_id(c.ctr)) { LOGOS_TRY_VOID(rec->set_sequence(c.ctr, c.last, c.called)); }
            c.changed = false;
        }
        return {};
    }
    void seq_drop_cache() noexcept
    {
        seq_cache.clear();
        seq_changed = false;
    }

    // A sequence's object's `owner`: [table, attnum], [table, attnum, 1] for
    // an identity's (SQ3), none.
    static std::vector<uint64_t> owner_of(const Sequence& q)
    {
        if (!q.owner) return {};
        if (q.identity) return {q.owner, uint64_t(q.owner_col), 1};
        return {q.owner, uint64_t(q.owner_col)};
    }

    // A sequence's column default: nextval of its name with its schema (S8; pg_temp a
    // temporary one's).
    ExprH seq_default_of(const Sequence& q)
    {
        std::string schema;
        for (const auto& [n, o]: wcat().schemas) {
            if (o == q.schema) schema = n;
        }
        if (temp_id(q.schema)) schema = "pg_temp";
        return nextval_default(schema.empty() ? sql_ident(q.name) : sql_ident(schema) + "." + sql_ident(q.name));
    }

    // A sequence's column default (its table's in the draft catalog).
    void seq_default_set(const Sequence& q, uint64_t toid, int16_t attnum)
    {
        for (auto& [tk, t]: wcat().tables) {
            if (t->oid != toid) continue;
            for (size_t i = 0; i < t->cols.size(); i++) {
                if (attnum_of(*t, i) != attnum) continue;
                auto nt = std::make_shared<Table>(*t);   // a published version is not changed
                nt->cols[i].default_ = seq_default_of(q);
                t = std::move(nt);
                return;
            }
        }
    }
    // The session's catalog published: the next version.
    void keep_committed(uint64_t version)
    {
        if (!draft_) draft_ = std::make_shared<Catalog>(*cat_);
        // The database's thread publishes the versions: none between.
        draft_->generation = sh->generation.load() + 1;
        seen_generation = draft_->generation;
        // The session's temporary part kept by the session, not published (SS-2).
        std::shared_ptr<const Catalog> pub = draft_;
        if (auto* s = ts()) {
            s->committed = temp_part(*draft_);
            if (s->committed) {
                auto c = std::make_shared<Catalog>(*draft_);
                strip_temp(*c);
                pub = std::move(c);
            }
        }
        cat_ = std::move(draft_);
        pub_ = pub;
        sh->catalog.store(std::move(pub));
        sh->generation.store(seen_generation);
        committed_version = version;
        catalog_touched = false;
    }

    bool catalog_changed(uint64_t version) const { return catalog_touched || version != committed_version; }
    // CL3: the version bumped for the cluster's roles (plans bound again),
    // this catalog's state of change as it was.
    void bump(uint64_t& version) noexcept
    {
        const bool same = !catalog_changed(version);
        version++;
        if (same) committed_version = version;
    }

    // A commit that changed the session's temporary relations only (SS-2):
    // its catalog kept by the session, the published version as it was.
    void keep_temp(uint64_t version)
    {
        if (!draft_) return;
        if (auto* s = ts()) s->committed = temp_part(*draft_);
        cat_ = std::move(draft_);
        committed_version = version;
        catalog_touched = false;
    }

    // The catalog after a commit that failed. Nothing is read for it: what
    // failed the commit may fail the reading, and a catalog read in part had
    // lost the session's relations, to be published by its next DDL. `done`:
    // the database's commit is there, the session store's is not.
    void after_failed_commit(uint64_t& version, bool done)
    {
        const bool changed = catalog_changed(version);
        version++;
        if (done && changed) {
            auto* s = ts();
            auto before = s ? s->committed : nullptr;
            strip_temp(wcat());
            if (before) add_part(wcat(), *before);
            keep_committed(version);
            return;
        }
        restore_committed();
        committed_version = version;
    }

    // The published version taken (a rollback, a refresh).
    void restore_committed()
    {
        draft_.reset();
        pub_ = sh->catalog.load();
        cat_ = with_temp(pub_);
        seen_generation = pub_ ? pub_->generation : 0;
        catalog_touched = false;
    }

    // The session's search path (SET search_path): PostgreSQL's default; as
    // it was when the transaction began and at its savepoints.
    // An OID of a relation's thing the catalog has none for (SessionCatalog::key_pg_oid).
    uint32_t key_oid_fallback(uint64_t rel, char kind, std::string_view name)
    {
        auto& m = *this;
        const auto key = std::make_tuple(rel, kind, std::string(name));
        {
            std::lock_guard lock(m.key_mutex);
            auto it = m.key_oids.find(key);
            if (it != m.key_oids.end()) return it->second;
        }
        // A relation whose keys have no OIDs yet (a store made before S-R1, until
        // its first DDL commit): one of the process's, from the top of the space
        // down, the catalog not touched (S-R11: a read changed the session's
        // catalog, copied whole, and a later commit published it).
        std::lock_guard lock(m.key_mutex);
        if (auto it = m.key_oids.find(key); it != m.key_oids.end()) return it->second;
        const auto& c = cat();
        while (m.sh->fallback_next >= FirstNormalOid) {
            const uint32_t o = m.sh->fallback_next--;
            if (c.rid_of.contains(o) || c.key_oid_set.contains(o) || m.key_of.contains(o)) continue;
            m.key_oids.emplace(key, o);
            m.key_of.emplace(o, 0);
            return o;
        }
        return 0;   // every OID in use
    }

    std::vector<std::string>& path{sc.path};
    std::shared_ptr<TempSchema>& temp{sc.temp_};   // the session's temporary schema
    // SS6d: the session's results stores, by thread (a server runs its
    // statements on two); before the temporary schema goes, as its tables.
    std::map<std::thread::id, std::unique_ptr<ResultsStore>> results;
    // T-R3: the failed ones, by thread, until nothing of them is alive
    // (closed on their thread, as the others).
    std::multimap<std::thread::id, std::unique_ptr<ResultsStore>> retired;

    void prune_retired() noexcept
    {
        auto [b, e] = retired.equal_range(std::this_thread::get_id());
        for (auto it = b; it != e;) {
            if (it->second->alive || it->second->spills) ++it;
            else it = retired.erase(it);
        }
    }

    // ---- the session's store (docs/session-store-design.md, SS-1, SS-2)

    SessionStore* ts() const noexcept { return temp ? temp->store.get() : nullptr; }

    // temp_buffers (PostgreSQL's, in 8kB blocks): the session's stores' cache
    // (8MB by default, at least 1MB).
    uint64_t temp_cache() const
    {
        uint64_t cache = uint64_t(8) << 20;
        if (settings) {
            if (auto it = settings->find("temp_buffers"); it != settings->end()) {
                if (auto b = setting_integer("temp_buffers", it->second); b && *b > 0) cache = uint64_t(*b) * 8192;
            }
        }
        return std::max<uint64_t>(cache, uint64_t(1) << 20);
    }

    // The results store of this thread (SS6d, SS7), made when it has none.
    // One whose writer failed (T-R3: a full disk) is retired: what of it is
    // alive keeps it until it ends, and a new one is made.
    // The files a crashed process left in `dir`: removed once a process, at
    // its first session store or results store there (T-R8: a process that
    // only spilled did not remove them).
    static void sweep_once(const std::string& dir)
    {
        static std::mutex m;
        static std::set<std::string> cleaned;
        std::lock_guard lk(m);
        if (cleaned.insert(dir).second) (void)Storage::remove_dead_session_files(dir);
    }

    Expected<ResultsStore*> results_store()
    {
        prune_retired();
        if (auto it = results.find(std::this_thread::get_id()); it != results.end()) {
            if (!it->second->writer || !it->second->writer->is_failed()) return it->second.get();
            retired.emplace(it->first, std::move(it->second));
            results.erase(it);
            prune_retired();
        }
        auto s = std::make_unique<ResultsStore>();
        const std::string dir = session_dir();
        sweep_once(dir);
        static std::atomic<uint64_t> files{0};
        s->path = std::format("{}/{}{}-{}.results.mma", dir, SessionFilePrefix, ::getpid(), files++);
        s->thread = std::this_thread::get_id();
        if (::access(dir.c_str(), W_OK | X_OK) != 0) {
            // X-R1, SS6: where, and what decides it.
            const int err = errno;
            return sql_error_detail_hint(err == ENOSPC || err == EDQUOT ? "53100" : "58030",
                                         std::format("could not create the session's store in \"{}\": {}", dir, std::strerror(err)),
                                         "The spills of operators past work_mem, the rows a cursor keeps for going back or past its transaction, and a query's rows read later are kept there.",
                                         "msqld's --temp-dir names its directory, else TMPDIR (/tmp when unset).");
        }
        const uint64_t cache = temp_cache();
        LOGOS_TRY_VOID(catch_as_error([&]{
            SWMRParams params(4);
            params.cache_size(cache);
            params.no_sync();   // nothing of it is durable (SS-L5)
            s->store = create_oltp_store(U8String(s->path), params);
            s->store->set_async(false);
            s->writer = store::internal::begin(*s->store);
        }));
        auto* made = s.get();
        results.emplace(std::this_thread::get_id(), std::move(s));   // none on an error (the sums read every entry)
        return made;
    }

    // The session's store, made when it has none (its first temporary relation).
    Expected<SessionStore*> session_store()
    {
        if (!temp) temp = std::make_shared<TempSchema>();
        if (temp->store) return temp->store.get();
        auto s = std::make_shared<SessionStore>();
        const std::string dir = session_dir();
        sweep_once(dir);
        static std::atomic<uint64_t> files{0};
        static std::atomic<uint32_t> ranges{0};
        s->path = std::format("{}/{}{}-{}.mma", dir, SessionFilePrefix, ::getpid(), files++);
        const uint64_t cache = temp_cache();
        if (::access(dir.c_str(), W_OK | X_OK) != 0) {
            // X-R1, SS6: where, and what decides it.
            const int err = errno;
            return sql_error_detail_hint(err == ENOSPC || err == EDQUOT ? "53100" : "58030",
                                         std::format("could not create the session's store in \"{}\": {}", dir, std::strerror(err)),
                                         "The session's temporary relations are kept there.",
                                         "msqld's --temp-dir names its directory, else TMPDIR (/tmp when unset).");
        }
        s->pg_first = 0x80000000u + ((ranges++ % 2047) << 20);
        s->pg_end = s->pg_first + (1u << 20);
        s->next_pg = s->pg_first;
        LOGOS_TRY_VOID(catch_as_error([&]{
            SWMRParams params(4);
            params.cache_size(cache);
            params.no_sync();   // SS-L5: no fdatasync, no FUA
            s->store = create_oltp_store(U8String(s->path), params);
            s->store->set_async(false);
            auto w = store::internal::begin(*s->store);
            auto ws = memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(w);
            memoria::create(ws, Objects(), ctr_id(ObjectsCtr));
            memoria::create(ws, Names(WritKey::of<Varchar>(), WritDoc()), ctr_id(NamesCtr));
            memoria::create(ws, Depends(), ctr_id(DependsCtr));
            store::internal::commit(w, ConsistencyPoint::NO);
        }));
        temp->store = std::move(s);
        return temp->store.get();
    }

    // The session store's catalog containers found on its snapshot read.
    void find_tcatalog(SessionStore& s)
    {
        SnpSharedPtr<IROStoreSnapshotCtrOps<P>> r;
        if (s.writer) r = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s.writer);
        else r = memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s.view);
        s.objects = find<Objects>(r, ctr_id(ObjectsCtr));
        s.names = find<Names>(r, ctr_id(NamesCtr));
        s.depends = find<Depends>(r, ctr_id(DependsCtr));
        s.found_on_writer = bool(s.writer);
    }

    // What the temporary containers are found on: the session store's
    // writer, else its last commit (opened at the first read).
    SnpSharedPtr<IROStoreSnapshotCtrOps<P>> treader()
    {
        auto* s = ts();
        if (!s) throw_error(std::move(make_error(ErrorCode::CORRUPT_DATA, "a temporary container of no session store").error()));
        if (s->writer) return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s->writer);
        if (!s->view) {
            s->view = s->store->open();
            find_tcatalog(*s);
        }
        return memoria_static_pointer_cast<IROStoreSnapshotCtrOps<P>>(s->view);
    }

    // A container's snapshot by its number (errors thrown).
    SnpSharedPtr<IROStoreSnapshotCtrOps<P>> reader_of(uint64_t n)
    {
        if (MMA_UNLIKELY(temp_id(n))) {
            temp_touched = true;
            return treader();
        }
        return reader();
    }
    SnpSharedPtr<IROStoreWritableSnapshotCtrOps<P>> wsnp_of(uint64_t n)
    {
        if (temp_id(n)) return memoria_static_pointer_cast<IROStoreWritableSnapshotCtrOps<P>>(ts()->writer);
        unlogged(false);
        return wsnp();
    }
    uint64_t new_ctr(bool tmp)
    {
        if (tmp) return ts()->next_ctr++;
        return wcat().next_ctr++;
    }

    // The session store's writer begun (from the transaction's first
    // temporary write to its end): what was read keeps reading the view,
    // as writer()'s.
    Expected<void> twriter()
    {
        LOGOS_TRY(auto* s, session_store());
        s->writes++;
        temp_touched = true;
        return tbegin(*s);
    }

    // The writer begun, no write counted (a spill's, SS6).
    Expected<void> tbegin(SessionStore& st)
    {
        SessionStore* s = &st;
        if (s->writer) return {};
        return catch_as_error([&]{
            s->writer = store::internal::begin(*s->store);
            for (auto it = heaps.begin(); it != heaps.end();) {
                if (!temp_id(it->first)) { ++it; continue; }
                read_before.ctrs.push_back(it->second.ctr);
                it = heaps.erase(it);
            }
            for (auto it = clustereds.begin(); it != clustereds.end();) {
                if (!temp_id(it->first)) { ++it; continue; }
                read_before.ctrs.push_back(it->second);
                it = clustereds.erase(it);
            }
            for (auto it = index_ctrs.begin(); it != index_ctrs.end();) {
                if (!temp_id(it->first)) { ++it; continue; }
                read_before.ctrs.push_back(it->second);
                it = index_ctrs.erase(it);
            }
            if (s->view) read_before.tviews.push_back(std::move(s->view));
            find_tcatalog(*s);
        });
    }

    // A write's writer: the session store's for a temporary relation's
    // (`tmp`), else the database's.
    Expected<void> write_on(bool tmp)
    {
        if (tmp) return twriter();
        db_writes++;   // CL3: the database written (a cluster's two-phase commit needs it)
        return writer();
    }

    bool twriting() const noexcept { return ts() && ts()->writer; }

    // The session store's transaction committed (no consistency point: no IO).
    Expected<void> tcommit()
    {
        auto* s = ts();
        if (!s || !s->writer) return {};
        return catch_as_error([&]{
            s->objects.reset();
            s->names.reset();
            s->depends.reset();
            store::internal::commit(s->writer, ConsistencyPoint::NO);
            s->writer.reset();
            s->view.reset();
        });
    }

    // The session store's snapshots let go: its writer rolled back at the
    // transaction's end (`txn_end`), its view always.
    void tdrop(bool txn_end)
    {
        auto* s = ts();
        if (!s) return;
        if (txn_end && s->writer) {
            s->objects.reset();
            s->names.reset();
            s->depends.reset();
            auto r = catch_as_error([&]{
                if (s->writer->is_active()) store::internal::rollback(s->writer);
            });
            (void)r;
            s->writer.reset();
        }
        if (!s->writer) {
            s->objects.reset();
            s->names.reset();
            s->depends.reset();
            s->view.reset();
        }
    }

    // A catalog object's containers and its RID there, by its RID: the
    // session store's for a temporary one (its RIDs there from 1).
    struct ObjCtrs {
        ICtrApi<Objects, P>* objects;
        ICtrApi<Names, P>* names;
        ICtrApi<Depends, P>* depends;
        uint64_t rid;
    };
    Expected<ObjCtrs> objs(uint64_t rid)
    {
        if (!temp_id(rid)) return ObjCtrs{objects.get(), names.get(), depends.get(), rid};
        auto* s = ts();
        if (!s) return make_error(ErrorCode::CORRUPT_DATA, "a temporary object {} of no session store", rid);
        LOGOS_TRY_VOID(catch_as_error([&]{
            (void)treader();
            if (!s->objects || s->found_on_writer != bool(s->writer)) find_tcatalog(*s);
        }));
        return ObjCtrs{s->objects.get(), s->names.get(), s->depends.get(), rid - TempBase};
    }
    // To write to them.
    Expected<ObjCtrs> wobjs(uint64_t rid)
    {
        unlogged(temp_id(rid));
        return objs(rid);
    }
    Expected<void> obj_update(uint64_t rid, Span<const uint8_t> bytes)
    {
        LOGOS_TRY(auto c, wobjs(rid));
        if (rec && !temp_id(rid)) rec->document(rid);
        return catch_as_error([&]{ c.objects->update(c.rid, bytes); });
    }

    // ---- its transactions as commands (docs/replication-ddl-design.md)

    // The transaction's, while it writes a database that has a sink.
    std::unique_ptr<Recorder> rec;
    // The session writes what another server's transaction wrote (Follower): nothing is
    // checked or computed again but the indexes' keys, and nobody is told of it.
    bool applying{};
    SWMRPlace applied_place;     // of the transaction, as the server that leads gave it
    bool telling(const Table& t) const noexcept { return rec && !temp_id(t.oid); }

    // The documents that wait, as they are now; the mark of two phases is this server's.
    Expected<void> tell_waiting();
    Expected<void> tell_needed() { return rec->waiting() ? tell_waiting() : Expected<void>{}; }
    // A row written: its bytes in row_bytes, unless its large values were moved out of them.
    // `was`: the row it replaces, of the RID `old`.
    Expected<void> tell_row(const Table& t, std::optional<int64_t> old, const Row* was, int64_t rid, const Row& row);
    Expected<void> tell_gone(const Table& t, int64_t rid, const Row& was);
    // rebuild() wrote the rows of `t`, that were those of `old`: `row_at` and `was` give one as it is and as it was.
    Expected<void> tell_anew(const Table& old, const Table& t, size_t n, const std::function<void (size_t, Row&)>& row_at,
                             const std::function<void (size_t, Row&)>& was, std::span<const int64_t> rids);
    bool rows_told{};            // rebuild() tells of the rows that it writes
    struct TellScratch {
        std::vector<uint32_t> changed;
        std::vector<SqlType> types;
        Row values;
        std::vector<uint8_t> bytes;
    } tell_scratch;
    static uint64_t row_mark(const Table& t, int64_t rid, RowRef row) noexcept
    {
        uint64_t h = uint64_t(rid);
        for (size_t c = 0; c < t.cols.size() && c < row.size(); c++) h = dense::mark(h, t.cols[c].type.id, row[c]);
        return h;
    }
    // All of the transaction, before its commit.
    Expected<void> tell_end();
    void told(bool committed) noexcept
    {
        if (!rec) return;
        committed ? rec->committed() : rec->dropped();
        rec.reset();
    }

    // A container of the database's or of the session's store.
    template <typename Ctr>
    Expected<void> make_ctr(uint64_t n)
    {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(wsnp_of(n), Ctr(), ctr_id(n)); }));
        constexpr auto kind = std::is_same_v<Ctr, Heap> ? ContainerKind::heap : std::is_same_v<Ctr, IndexCtr> ? ContainerKind::index : ContainerKind::clustered;
        return rec && !temp_id(n) ? rec->make_container(n, kind) : Expected<void>{};
    }
    Expected<void> drop_ctr(uint64_t n)
    {
        LOGOS_TRY_VOID(catch_as_error([&]{ wsnp_of(n)->drop_ctr(ctr_id(n)); }));
        return rec && !temp_id(n) ? rec->drop_container(n) : Expected<void>{};
    }

    // The table has another name: the functions that take or give its rows name it in their SQL.
    Expected<void> rename_rowtype(const Table& t);

    // An index whose keys are computed: a follower is told of them and computes none.
    // They may run a user's function, which has its session, its settings, its temporary
    // objects on the leader only.
    Recorder* telling_keys(const Index* ix, uint64_t ctr) const noexcept { return ix && rec && !temp_id(ctr) ? rec.get() : nullptr; }
    Expected<void> tell_run(const Index* ix, uint64_t ctr, const auto& run)
    {
        auto* const r = telling_keys(ix, ctr);
        for (size_t i = 0; r && i < run.size(); i++) { LOGOS_TRY_VOID(r->index_key(ctr, true, bytes_of(run.key(i)))); }
        return {};
    }

    // ---- the catalog's temporary part (SS-2): the session's relations, in
    // its catalog only, never published.
    static bool temp_entries(const Catalog& c)
    {
        return std::ranges::any_of(c.schemas, [](const auto& kv) { return temp_id(kv.second); });
    }
    static std::shared_ptr<const Catalog> temp_part(const Catalog& c)
    {
        if (!temp_entries(c)) return nullptr;
        auto r = std::make_shared<Catalog>();
        for (const auto& [k, o]: c.schemas) if (temp_id(o)) r->schemas.emplace(k, o);
        for (const auto& [k, t]: c.tables) if (temp_id(t->oid)) r->tables.emplace(k, t);
        for (const auto& [k, x]: c.indexes) if (temp_id(x.oid)) r->indexes.emplace(k, x);
        for (const auto& [k, v]: c.views) if (temp_id(v.oid)) r->views.emplace(k, v);
        for (const auto& [k, q]: c.sequences) if (temp_id(q->oid)) r->sequences.emplace(k, q);
        for (const auto& [k, f]: c.functions) if (temp_id(k)) r->functions.emplace(k, f);   // X1
        for (const auto& [rid, pg]: c.pg_of) {
            if (!temp_id(rid)) continue;
            r->pg_of.emplace(rid, pg);
            r->rid_of.emplace(pg, rid);
        }
        for (const auto& [k, pg]: c.key_oids) {
            if (!temp_id(std::get<0>(k))) continue;
            r->key_oids.emplace(k, pg);
            r->key_oid_set.insert(pg);
        }
        return r;
    }
    static void strip_temp(Catalog& c)
    {
        std::erase_if(c.schemas, [](const auto& kv) { return temp_id(kv.second); });
        std::erase_if(c.tables, [](const auto& kv) { return temp_id(kv.second->oid); });
        std::erase_if(c.indexes, [](const auto& kv) { return temp_id(kv.second.oid); });
        std::erase_if(c.views, [](const auto& kv) { return temp_id(kv.second.oid); });
        std::erase_if(c.sequences, [](const auto& kv) { return temp_id(kv.second->oid); });
        std::erase_if(c.functions, [](const auto& kv) { return temp_id(kv.first); });   // X1: never published
        for (auto it = c.pg_of.begin(); it != c.pg_of.end();) {
            if (!temp_id(it->first)) { ++it; continue; }
            c.rid_of.erase(it->second);
            it = c.pg_of.erase(it);
        }
        for (auto it = c.key_oids.begin(); it != c.key_oids.end();) {
            if (!temp_id(std::get<0>(it->first))) { ++it; continue; }
            c.key_oid_set.erase(it->second);
            it = c.key_oids.erase(it);
        }
    }
    static void add_part(Catalog& c, const Catalog& part)
    {
        for (const auto& [k, o]: part.schemas) c.schemas.insert_or_assign(k, o);
        for (const auto& [k, t]: part.tables) c.tables.insert_or_assign(k, t);
        for (const auto& [k, x]: part.indexes) c.indexes.insert_or_assign(k, x);
        for (const auto& [k, v]: part.views) c.views.insert_or_assign(k, v);
        for (const auto& [k, q]: part.sequences) c.sequences.insert_or_assign(k, q);
        for (const auto& [k, f]: part.functions) c.functions.insert_or_assign(k, f);
        for (const auto& [rid, pg]: part.pg_of) {
            c.pg_of[rid] = pg;
            c.rid_of[pg] = rid;
        }
        for (const auto& [k, pg]: part.key_oids) {
            c.key_oids[k] = pg;
            c.key_oid_set.insert(pg);
        }
    }
    // A published version with the session's committed temporary part.
    std::shared_ptr<const Catalog> with_temp(std::shared_ptr<const Catalog> pub) const
    {
        auto* s = ts();
        if (!s || !s->committed || !pub) return pub;
        auto c = std::make_shared<Catalog>(*pub);
        add_part(*c, *s->committed);
        return c;
    }
    uint32_t& next_temp{sh->next_temp};
    std::vector<std::string> txn_path;
    const std::map<std::string, std::string>*& settings{sc.settings};
    std::string user() const { return sc.user(); }
    std::vector<std::vector<std::string>> sp_paths;
    std::vector<uint64_t> sp_twrites;   // the session store's writes at each savepoint (SS-2)

    std::vector<uint64_t> path_oids() const { return sc.path_oids(); }

    bool relation_exists(std::string_view key) const { return sc.relation_exists(key); }

    void find_catalog()
    {
        auto r = reader();
        objects = find<Objects>(r, ctr_id(ObjectsCtr));
        names = find<Names>(r, ctr_id(NamesCtr));
        depends = find<Depends>(r, ctr_id(DependsCtr));
    }

    void reset_catalog()
    {
        objects.reset();
        names.reset();
        depends.reset();
    }

    // A row being written, its bytes.
    std::vector<uint8_t> row_bytes;

    // The committed snapshot read (a statement's, a transaction's).
    Expected<void> open_view()
    {
        if (on_home()) pending_term = term_to_prove();
        LOGOS_TRY_VOID(take_view());
        view_term = pending_term;
        return pending_term ? led_surely(pending_term) : Expected<void>{};
    }

    Expected<void> take_view()
    {
        if (MMA_UNLIKELY(sh->pinned && !on_home())) {
            return sql_error("0A000", "a session of a point reads on its database's thread (docs/sql-branches-design.md, BR3)");
        }
        if (is_oltp() && !on_home()) {
            if (!pending_head) {
                // No refresh before (a transaction's view dropped): a head of
                // the session's catalog version, or none.
                LOGOS_TRY(auto c, remote_pair());
                if (c != pub_ || draft_) {
                    pending_head.reset();
                    return sql_error("40001", "could not serialize access due to a concurrent change of the catalog");
                }
            }
            return catch_as_error([&]{
                check_head_thread();
                oview = std::move(pending_head);
                oview_point = pending_point;
                head_thread = std::this_thread::get_id();
                heaps.clear();
                clustereds.clear();
                index_ctrs.clear();
                find_catalog();
            });
        }
        view_commits = sh->commits;
        if (is_oltp()) {
            view_commits = sh->durable;
            return catch_as_error([&]{
                check_head_thread();
                oview = sh->durable_view ? sh->durable_view : sh->open_head();
                oview_point.reset();   // found at an export (home_point)
                head_thread = std::this_thread::get_id();
                heaps.clear();
                clustereds.clear();
                index_ctrs.clear();
                find_catalog();
            });
        }
        return catch_as_error([&]{
            view = store->master();
            base = view->uuid();
            sh->add_branch(base);
            heaps.clear();
            clustereds.clear();
            index_ctrs.clear();
            find_catalog();
        });
    }

    // A snapshot that somebody has kept, on the store's thread.
    Expected<void> take_kept_view(SharedPtr<ISWMRStoreReadOnlySnapshot<P>> kept)
    {
        return catch_as_error([&]{
            check_head_thread();
            oview = std::move(kept);
            oview_point.reset();
            head_thread = std::this_thread::get_id();
            heaps.clear();
            clustereds.clear();
            index_ctrs.clear();
            find_catalog();
        });
    }

    // The writer, begun from the view: what the transaction read is what
    // it writes on (a commit since is found at its COMMIT: 40001).
    [[gnu::cold]] Unexpected point_read_only() const
    {
        return sql_error_detail("25006", "cannot write: the session reads a point of the history (read only)",
                                std::format("The point {} of branch \"{}\"; a branch made there is written: memoria_branch(name, '{}').",
                                            sh->point, sh->branch, sh->point));
    }

    // `version`: the caller binds its statement again when the catalog
    // version changes (CC7: a statement's start); null: a running one.
    Expected<void> writer(uint64_t* version = nullptr)
    {
        if (writing()) return {};
        if (MMA_UNLIKELY(sh->pinned)) return point_read_only();
        if (MMA_UNLIKELY(!on_home())) return remote_write_error();
        LOGOS_TRY_VOID(acquire_writer());
        if (!view && !oview) {
            LOGOS_TRY_VOID(open_view());
        }
        // The writer begins on the branch's head: what other writers
        // committed since the view is written on, not lost. Their rows are
        // found in the head's containers; a catalog changed since this
        // session's (their DDL) is taken with the head at a statement's
        // start, the statement bound again (CC7: a dynamic transaction's
        // READ COMMITTED-like step, docs/msqld-concurrency-design.md); a
        // running statement's plan, a transaction's own catalog changes (its
        // temporary relations') can not be: 40001.
        // X2: what an export of this transaction reads (the view before its write).
        read_before.pub = pub_;
        read_before.commits = view_commits;
        if (view_commits != sh->commits && seen_generation != sh->generation) {
            if (!version || draft_ || catalog_touched) {
                release_writer();
                return sql_error("40001", "could not serialize access due to concurrent update");
            }
            restore_committed();
            ++*version;
            committed_version = *version;
        }
        auto keep_read = [&] {
            for (auto& [n, h]: heaps) read_before.ctrs.push_back(h.ctr);
            for (auto& [n, c]: clustereds) read_before.ctrs.push_back(c);
            for (auto& [n, c]: index_ctrs) read_before.ctrs.push_back(c);
            heaps.clear();
            clustereds.clear();
            index_ctrs.clear();
        };
        if (is_oltp()) {
#ifndef NDEBUG
            mirror_begins(*this);
#endif
            auto r = catch_as_error([&]{
                owriter = sh->begin_writer();
                writer_seen = sh->commits;
                read_before.point = oview_point;
                read_before.oview = std::move(oview);
                keep_read();
                find_catalog();
            });
            // Begun or not (its catalog may have failed to be read), the store's
            // writer goes with this session's turn: an idle session that kept
            // it held up every writer after it, for good.
            if (!r) {
                drop_branch(!self->explicit_);
                release_writer();
            }
            else if (sh->sink && !applying) rec = std::make_unique<Recorder>(*sh->sink, *self);
            return r;
        }
        return catch_as_error([&]{
            auto head = store->master();
            snp = store::internal::branch(*head);
            // What was read keeps reading the view (a cursor declared before
            // the first write): kept to the transaction's end, its base
            // counted until then.
            read_before.view = std::move(view);
            read_before.base = base;
            base = head->uuid();
            sh->add_branch(base);
            for (auto& [n, h]: heaps) read_before.ctrs.push_back(h.ctr);
            for (auto& [n, c]: clustereds) read_before.ctrs.push_back(c);
            for (auto& [n, c]: index_ctrs) read_before.ctrs.push_back(c);
            heaps.clear();
            clustereds.clear();
            index_ctrs.clear();
            find_catalog();
        });
    }
    struct ReadBefore {
        SnpSharedPtr<IMemorySnapshot<P>> view;
        SharedPtr<ISWMRStoreReadOnlySnapshot<P>> oview;
        std::vector<SharedPtr<ISWMRStoreReadOnlySnapshot<P>>> tviews;   // the session store's
        ApiProfileSnapshotID<P> base{};
        std::vector<CtrSharedPtr<CtrReferenceable<P>>> ctrs;
        std::shared_ptr<const Catalog> pub;   // X2: the catalog read with the view
        uint64_t commits{};
        std::optional<OLTPPoint> point;
    } read_before;

    // `txn_end`: the transaction's end, its writer released (ROLLBACK TO
    // replaces the branch and keeps both).
    // X2: this session's exported snapshots, gone at its transaction's end
    // (a statement's outside a block), on its thread.
    std::vector<std::shared_ptr<SnapshotExport>> exports;
    void drop_exports() noexcept
    {
        if (exports.empty()) return;
        auto r = catch_as_error([&]{
            {
                std::lock_guard lk(exports_mutex);
                for (auto& e: exports) {
                    exports_by_id.erase(e->id);
                    e->oview = {};   // the exporter's thread's
                }
            }
            exports.clear();
        });
        (void)r;
    }

    void drop_branch(bool txn_end = true)
    {
        heaps.clear();
        clustereds.clear();
        index_ctrs.clear();
        reset_catalog();
        tdrop(txn_end);
        if (is_oltp()) {
            if (txn_end) told(false);   // a commit has said so before
            if (owriter) {
                // Not committed: rolled back (an ended writer's handle only dropped).
                auto r = catch_as_error([&]{
                    if (owriter->is_active()) store::internal::rollback(owriter);
                });
                (void)r;
                owriter.reset();
            }
            check_head_thread();
            oview.reset();
            oview_point.reset();
            if (txn_end) {
                read_before = {};
                release_writer();
            }
            return;
        }
        if (snp || view) {
            snp.reset();
            view.reset();
            sh->end_branch(base);
        }
        if (txn_end) {
            if (read_before.view) {
                auto b = read_before.base;
                read_before = {};
                sh->end_branch(b);
            }
            release_writer();
        }
        // The dropped snapshots' history nodes stay in the store's history
        // until it is packed (store() packs it): every 64 statements here
        // (Q-R16: an in-memory database slowed by every statement, read-only
        // ones too, 0.07 ms to 6 ms a `select 1` after 500000).
        if (since_pack.fetch_add(1, std::memory_order_relaxed) + 1 == 64) {
            since_pack.store(0, std::memory_order_relaxed);
            auto r = catch_as_error([&]{ store->pack(); });
            (void)r;
        }
    }
    std::atomic<uint32_t>& since_pack{sh->since_pack};

    // The transaction's savepoints, and every snapshot it committed on its way
    // (marks): dropped when it ends, none of them a master.
    std::vector<std::pair<std::string, decltype(snp)>> savepoints;
    std::vector<decltype(snp)> marks;

    // OLTP's savepoints (F4): the undo log's length and the catalog's version
    // at each; the log of the rows written while one is open.
    struct OltpSavepoint {
        std::string name;
        size_t mark{};
        uint64_t version{};    // catalog_writes
        uint64_t twrites{};
        // The sequences' states (S2: a rollback to the savepoint gives the
        // values back); not flushed on OLTP, so a state read later is as here.
        std::unordered_map<uint64_t, SeqCached> seqs;
        bool seq_changed{};
    };
    // Logged before the write, `done` after it: a write that failed half way
    // (an index key refused after others were added) is repaired key by key.
    struct Undo {
        char op{};             // 'i' inserted (rid, nrow), 'u' updated (rid the new RID, rid2 the old; row the old, nrow the new), 'd' deleted (rid, row)
        bool done{};
        std::string key;       // the table's
        int64_t rid{};
        int64_t rid2{};
        Row row, nrow;
    };
    std::vector<OltpSavepoint> osp;
    std::vector<Undo> undo;
    std::unique_ptr<TextPool> undo_pool;
    bool undoing{};

    // V-b: a transaction's end is a commit: said to the views' keeper as the writer is let go.
    bool compares{};             // the transaction asks for a comparison of the database's copies
    bool committed_now{};
    // The savepoints' places in it, by sp_paths' numbers; none: the transaction's start.
    std::vector<std::optional<ViewKeeper::Mark>> sp_views;
    bool rebuilding{};           // the rows written are those that were there
    uint64_t views_version{~uint64_t{0}};
    bool views_on{};             // there are incremental views, by the catalog of views_version
    bool told_on{};              // the same, or somebody listens
    std::unique_ptr<HeardLog> heard;   // what this transaction changed of relations that somebody listens to; null: nobody
    std::vector<size_t> sp_told;       // the savepoints' places in it, as sp_views
    // The transaction is commit `number`.
    void tell_changes(uint64_t number, const SessionCatalog* changed)
    {
        if (heard) [[unlikely]] sh->changes->committed(number, *heard, changed);
    }
    // DDL wrote the table's rows anew, and they are others.
    void values_rewritten(uint64_t table)
    {
        if (heard) heard->rewritten(table);
    }

    // A listener stands before the views' keeper and passes on what it hears.
    ChangeListener* listener{};
    struct Tap final: ViewKeeper {
        Impl& m;
        explicit Tap(Impl& of): m(of) {}
        ViewKeeper* under() const { return m.views_on ? m.sh->keeper.get() : nullptr; }
        Expected<void> before(Storage& st, const Table& t) override { return under() ? under()->before(st, t) : Expected<void>{}; }
        Expected<void> changed(Storage& st, const Table& t, const Row* old, int64_t rid, const Row* row, int64_t now) override
        {
            if (m.listener) m.listener->changed(st, t, old, rid, row, now);
            if (m.heard) m.heard->changed(t.oid, old, row);
            return under() ? under()->changed(st, t, old, rid, row, now) : Expected<void>{};
        }
        Expected<bool> watches_now(Storage& st, const Table& t) override
        {
            if (m.listener || (m.heard && m.heard->hears(t.oid))) return true;
            return under() ? under()->watches_now(st, t) : Expected<bool>(false);
        }
        // The rest is asked of the keeper itself.
        Expected<void> settle(Storage&, Fill, std::optional<int64_t>) override { return {}; }
        bool due(int64_t) const noexcept override { return false; }
        std::optional<int64_t> next_due() const noexcept override { return std::nullopt; }
        bool unsaved() const noexcept override { return false; }
        Expected<void> keep(Storage&) override { return {}; }
        std::optional<Storage::ViewCircuit> circuit() const override { return std::nullopt; }
        size_t rows(uint64_t) const override { return 0; }
        Mark mark() const override { return {}; }
        Mark start() const override { return {}; }
        void back(Storage&, const Mark&, std::span<const Relocated>) noexcept override {}
        void rewritten(uint64_t, Rewritten) noexcept override {}
        void finish(bool) noexcept override {}
    } tap{*this};
    std::vector<size_t> sp_heard;   // the savepoints' places in what the listener heard, as sp_views

    // Who is to know of a write to the table; null: nobody.
    ViewKeeper* keeper_for(const Table& t, uint64_t version)
    {
        if (applying) [[unlikely]] return nullptr;
        if (!views_known(version)) [[unlikely]] find_views(version);
        return told_on && !rebuilding && !temp_id(t.oid) ? listener || heard ? &tap : sh->keeper.get() : nullptr;
    }
    // False also when the circuit went since (a commit that failed, one that was taken back): another one is made.
    bool views_known(uint64_t version) const noexcept
    {
        return views_version == version && (!views_on || sh->keeper || !view_keeping());
    }
    [[gnu::cold]] void find_views(uint64_t version)
    {
        views_version = version;
        views_on = std::ranges::any_of(cat().tables, [](const auto& kv) {
            return kv.second->matview() && kv.second->populated && kv.second->incremental();
        });
        if (views_on && !sh->keeper && view_keeping()) sh->keeper = view_keeping()->make();
        told_on = views_on || listener || heard;
    }
    void mark_views(size_t savepoints)
    {
        sp_views.resize(savepoints - 1);
        sp_views.push_back(sh->keeper && writing() ? std::optional(sh->keeper->mark()) : std::nullopt);
        sp_heard.resize(savepoints - 1);
        sp_heard.push_back(listener ? listener->mark() : 0);
        sp_told.resize(savepoints - 1);
        sp_told.push_back(heard ? heard->mark() : 0);
    }
    // ROLLBACK TO the last of sp_paths, the store's rows as they were then, but these at other RIDs.
    void views_back(Storage& st, std::span<const ViewKeeper::Relocated> rows)
    {
        if (listener && sp_heard.size() >= sp_paths.size()) listener->back(sp_heard[sp_paths.size() - 1]);
        if (heard) heard->back(sp_told.size() >= sp_paths.size() ? sp_told[sp_paths.size() - 1] : 0);
        if (!sh->keeper || !holds_writer) return;
        const auto& m = sp_views.at(sp_paths.size() - 1);
        sh->keeper->back(st, m ? *m : sh->keeper->start(), rows);
    }

    bool logging(const Table& t) const noexcept { return !osp.empty() && !undoing && !temp_id(t.oid); }

    // The entry's index (to mark it done).
    size_t log(char op, const Table& t, int64_t rid, int64_t rid2, const Row* row, const Row* nrow)
    {
        if (!undo_pool) undo_pool = std::make_unique<TextPool>();
        Undo u{op, false, rel_key(t.schema, t.name), rid, rid2, {}, {}};
        auto copy = [&](const Row* from, Row& to) {
            if (!from) return;
            to.reserve(from->size());
            for (const auto& v: *from) to.push_back(own(v, *undo_pool));
        };
        copy(row, u.row);
        copy(nrow, u.nrow);
        undo.push_back(std::move(u));
        return undo.size() - 1;
    }

    void drop_undo()
    {
        osp.clear();
        undo.clear();
        undo_pool.reset();
    }

    // A logged write that failed before its row was written: the keys it may
    // have added removed, the ones it may have removed added back.
    Expected<void> repair(const Table& t, const Undo& u)
    {
        Row vals;
        TextPool pool;
        for (const auto& e: index_cols(t)) {
            if (u.op == 'i' || u.op == 'u') {
                LOGOS_TRY(bool in, key_vals(t, e, u.nrow, vals, pool));
                if (in) { LOGOS_TRY_VOID(index_remove(e, vals, u.rid)); }
            }
            if (u.op == 'u' || u.op == 'd') {
                LOGOS_TRY(bool in, key_vals(t, e, u.row, vals, pool));
                if (in) { LOGOS_TRY_VOID(index_add(e, vals, u.op == 'u' ? u.rid2 : u.rid)); }
            }
        }
        for (const auto& g: gin_cols(t)) {
            if (u.op == 'i' || u.op == 'u') {
                LOGOS_TRY(auto v, gin_value(t, g, u.nrow, pool));
                LOGOS_TRY_VOID(gin_remove(g, v, u.rid));
            }
            if (u.op == 'u' || u.op == 'd') {
                LOGOS_TRY(auto v, gin_value(t, g, u.row, pool));
                LOGOS_TRY_VOID(gin_add(g, v, u.op == 'u' ? u.rid2 : u.rid));
            }
        }
        return {};
    }

    // The current branch's containers found again.
    Expected<void> reopen()
    {
        heaps.clear();
        clustereds.clear();
        index_ctrs.clear();
        return catch_as_error([&]{ find_catalog(); });
    }

    void drop_marks()
    {
        for (auto& s: marks) {
            auto r = catch_as_error([&]{ s->drop(); });
            (void)r;
        }
        marks.clear();
        savepoints.clear();
    }

    Expected<ICtrApi<Clustered, P>*> clustered(uint64_t n)
    {
        auto it = clustereds.find(n);
        if (it != clustereds.end()) {
            return it->second.get();
        }
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<Clustered>(reader_of(n), ctr_id(n)); }));
        auto* r = h.get();
        clustereds.emplace(n, std::move(h));
        return r;
    }

    // The views' keeper's container (V-e); null: there is none yet.
    Expected<ICtrApi<Clustered, P>*> view_state(bool make) { return kept(ViewStateCtr, make); }
    // A container that no table has.
    Expected<ICtrApi<Clustered, P>*> kept(uint64_t ctr, bool make)
    {
        if (!clustereds.contains(ctr)) {
            LOGOS_TRY(const bool there, catch_as_error([&]{ return bool(reader()->ctr_type_name_for(ctr_id(ctr))); }));
            if (!there && !make) return nullptr;
            if (!there) {
                LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(wsnp(), Clustered(), ctr_id(ctr)); }));
            }
        }
        return clustered(ctr);
    }

    // The table clustered by its container `ctr`, or none.
    const Table* clustered_by(uint64_t ctr) const
    {
        for (const auto& [k, t]: cat().tables) {
            if (t->ctr == ctr && t->cluster >= 0) return t.get();
        }
        return nullptr;
    }

    // An entry's bytes: in place when in one leaf, else gathered into `buf`.
    template <typename KeysChunk>
    static std::span<const uint8_t> entry_bytes(const KeysChunk& ii, std::vector<uint8_t>& buf)
    {
        auto vv = ii->values_chunk();
        const size_t size = size_t(vv->size());
        auto bytes_of = [](const auto& chunk) {
            auto st = chunk->values().storage();
            return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(st.data()), st.size());
        };
        auto first = bytes_of(vv);
        if (first.size() >= size) return first.subspan(0, size);
        buf.clear();
        while (buf.size() < size && !vv->is_after_end()) {
            auto b = bytes_of(vv);
            buf.insert(buf.end(), b.begin(), b.begin() + ptrdiff_t(std::min(b.size(), size - buf.size())));
            vv = vv->next_chunk();
        }
        return buf;
    }

    // The run of the entry at a cursor as bytes: the leaf's in place, or
    // gathered into `buf` when it goes on past the leaf.
    template <typename Cur>
    static std::span<const uint8_t> run_bytes(const Cur& cur, std::vector<uint8_t>& buf)
    {
        const auto& f = *cur.frame();
        const size_t i = cur.index_in_chunk();
        if (i + 1 < f.stream(0).size) {
            const auto [a, b] = f.template run_at<1>(i);
            const auto st = f.template column_at<1>().storage();
            return {reinterpret_cast<const uint8_t*>(st.data()) + a, size_t(b - a)};
        }
        buf.clear();
        for (const auto& col: cur.run().spans()) {
            const auto st = col.storage();
            buf.insert(buf.end(), reinterpret_cast<const uint8_t*>(st.data()), reinterpret_cast<const uint8_t*>(st.data()) + st.size());
        }
        return buf;
    }

    // A row under its key, replacing one there.
    static void clustered_put(ICtrApi<Clustered, P>& c, int64_t key, std::span<const uint8_t> bytes)
    {
        c.upsert(key, Span<const uint8_t>(bytes.data(), bytes.size()));
    }

    // A clustered table's row as bytes: without its key, the entry's (T1);
    // its large values moved out (T6).
    void encode_clustered(Table& t, const Row& row)
    {
        std::vector<SqlType> types;
        for (const auto& c: t.cols) types.push_back(c.type);
        scratch_row.assign(row.begin(), row.end());
        scratch_row[size_t(t.cluster)] = Value::null_of(t.cols[size_t(t.cluster)].type.id);
        row_bytes.clear();
        row_moved = false;
        const auto put = put_large(t);
        dense::encode(types, scratch_row, row_bytes, &put);
    }
    Row scratch_row;
    bool row_moved{};   // row_bytes lacks values that went to the large-value table

    // ---- large values (T6, T-g)

    // The table's large-value table: made at its first large value, its
    // container recorded as the table's object's last.
    Expected<ICtrApi<Heap, P>*> large_heap(Table& t)
    {
        if (const uint64_t l = large_of(t)) return heap(l);
        const uint64_t c = new_ctr(temp_id(t.schema));
        LOGOS_TRY_VOID(make_ctr<Heap>(c));
        LOGOS_TRY(auto o, object(t.oid));
        o.containers.push_back(c);
        LOGOS_TRY(auto bytes, encode(o));
        LOGOS_TRY_VOID(obj_update(t.oid, bytes));
        // The catalog's table changed in the draft (a version's is not);
        // one not in it (a temporary table) is the session's own.
        const auto k = rel_key(t.schema, t.name);
        // A plan bound before (a prepared statement's) has the table without
        // it: the version bumped binds it again, or after the commit, with no
        // draft, large_of read its 0 (a moved value "no table to read it
        // from", its delete leaving the value).
        if (auto it = cat().tables.find(k); it != cat().tables.end() && it->second->oid == t.oid) {
            wtable(k)->large = c;
            bump(self->catalog_->version);
        }
        else t.large = c;
        return heap(c);
    }

    // Where the table's moved values go (errors thrown: in a container's call).
    dense::PutLarge put_large(Table& t)
    {
        return [this, &t](std::span<const uint8_t> bytes) -> uint64_t {
            auto* h = value_or_throw(large_heap(t));
            row_moved = true;
            return h->append(Span<const uint8_t>(bytes.data(), bytes.size()));
        };
    }

    // Where they come from, read whole into `pool` (cleared a row at a time).
    dense::GetLarge get_large(const Table& t, std::deque<std::string>& pool)
    {
        return [this, &t, &pool](uint64_t rid, size_t size) -> Expected<std::string_view> {
            LOGOS_TRY(auto* h, heap(large_of(t)));
            // Not reserved by `size`, the row's word (M-R18: a damaged one
            // reserved up to 2^63 bytes, the exception outside the capture).
            std::string& v = pool.emplace_back();
            LOGOS_TRY(bool found, catch_as_error([&]{
                return h->read(rid, [&](Span<const uint8_t> b) { v.assign(reinterpret_cast<const char*>(b.data()), b.size()); });
            }));
            if (!found || v.size() != size) {
                return make_error(ErrorCode::CORRUPT_DATA, "table {}: no large value {} of {} bytes", t.name, rid, size);
            }
            return std::string_view(v);
        };
    }

    // The RIDs of the moved values of the row `rid` as stored.
    Expected<std::vector<uint64_t>> moved_of(const Table& t, int64_t rid)
    {
        std::vector<uint64_t> r;
        const uint64_t large = large_of(t);
        if (!large) return r;
        std::vector<SqlType> types;
        for (const auto& c: t.cols) types.push_back(c.type);
        std::vector<uint8_t> buf;
        Expected<void> st{};
        if (t.cluster >= 0) {
            LOGOS_TRY(auto* c, clustered(t.ctr));
            LOGOS_TRY_VOID(catch_as_error([&]{
                auto ii = c->find_key(rid);
                if (ii->is_found(rid)) st = dense::moved_values(types, entry_bytes(ii, buf), r);
            }));
        }
        else {
            LOGOS_TRY(auto* h, heap(t.ctr));
            LOGOS_TRY_VOID(catch_as_error([&]{
                h->read(uint64_t(rid), [&](Span<const uint8_t> b) { st = dense::moved_values(types, {b.data(), b.size()}, r); });
            }));
        }
        LOGOS_TRY_VOID(std::move(st));
        return r;
    }

    Expected<void> drop_moved(const Table& t, const std::vector<uint64_t>& rids)
    {
        if (rids.empty()) return {};
        LOGOS_TRY(auto* h, heap(large_of(t)));
        return catch_as_error([&]{
            for (uint64_t r: rids) (void)h->remove(r);
        });
    }

    Expected<ICtrApi<Heap, P>*> heap(uint64_t n)
    {
        auto it = heaps.find(n);
        if (it != heaps.end()) {
            return it->second.ctr.get();
        }
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<Heap>(reader_of(n), ctr_id(n)); }));
        auto* r = h.get();
        heaps.emplace(n, HeapRef{std::move(h), 0});
        return r;
    }

    // The RID the heap gives its next row: asked once per transaction's
    // handle, then counted here.
    Expected<int64_t> next_rid(uint64_t n)
    {
        LOGOS_TRY(auto* h, heap(n));
        auto& ref = heaps.find(n)->second;
        if (ref.next == 0) {
            LOGOS_TRY(auto next, catch_as_error([&]{ return h->next_rid(); }));
            ref.next = int64_t(next);
        }
        return ref.next;
    }

    void rids_given(uint64_t n, int64_t next)
    {
        if (auto it = heaps.find(n); it != heaps.end()) it->second.next = next;
    }

    std::unordered_map<uint64_t, CtrSharedPtr<ICtrApi<IndexCtr, P>>> index_ctrs;

    Expected<ICtrApi<IndexCtr, P>*> index_ctr(uint64_t n)
    {
        auto it = index_ctrs.find(n);
        if (it != index_ctrs.end()) {
            return it->second.get();
        }
        LOGOS_TRY(auto h, catch_as_error([&]{ return find<IndexCtr>(reader_of(n), ctr_id(n)); }));
        auto* r = h.get();
        index_ctrs.emplace(n, std::move(h));
        return r;
    }

    // An index's key: the values' ordered bytes, then the RID's when given
    // (T3, dense_key.hpp); valid until the next key.
    std::string key_buf;

    Expected<U8StringView> tuple_key(std::span<const Value> vals, std::optional<int64_t> rowid)
    {
        key_buf.clear();
        for (const auto& v: vals) dense::key_append(v, key_buf);
        if (rowid) dense::key_append_int(*rowid, key_buf);
        return U8StringView(key_buf.data(), key_buf.size());
    }

    static std::string_view bytes_of(const U8StringView& k) noexcept {
        return std::string_view(k.data(), k.size());
    }

    // The row ids of the values (the index's leading columns' values): the
    // keys from the values' bytes on while they begin with them (C14: a key's
    // values are the keys after it), in key order.
    // `nulls_equal`: a NULL a value like another (NULLS NOT DISTINCT, H-R7).
    Expected<std::vector<int64_t>> ids(ICtrApi<IndexCtr, P>& ix, std::span<const Value> vals, bool nulls_equal = false)
    {
        std::vector<int64_t> r;
        for (const auto& v: vals) {
            if (v.null && !nulls_equal) return r;
        }
        LOGOS_TRY(auto pk, tuple_key(vals, std::nullopt));
        const std::string prefix(bytes_of(pk));
        bool corrupt = false;
        LOGOS_TRY_VOID(catch_as_error([&]{
            for (auto cur = ctr::lower_bound(ix, U8StringView(prefix.data(), prefix.size())); cur; cur.advance()) {
                const auto k = bytes_of(cur.key());
                if (!k.starts_with(prefix)) return;
                const auto rid = dense::key_rid(k, prefix.size());
                if (!rid) {
                    corrupt = true;
                    return;
                }
                r.push_back(*rid);
            }
        }));
        if (corrupt) return make_error(ErrorCode::CORRUPT_DATA, "an index key without a row id");
        return r;
    }

    // The row ids of the keys whose leading columns are `eq` and whose next
    // column is within the bounds (a bound NULL: none), in key order. A
    // column's bytes order as its values (T3).
    Expected<std::vector<int64_t>> range_ids(ICtrApi<IndexCtr, P>& ix, std::span<const Value> eq,
                                             const Value* lo, bool lo_strict, const Value* hi, bool hi_strict)
    {
        std::vector<int64_t> r;
        for (const auto& v: eq) {
            if (v.null) return r;
        }
        if ((lo && lo->null) || (hi && hi->null)) return r;
        LOGOS_TRY(auto ek, tuple_key(eq, std::nullopt));
        const std::string prefix(bytes_of(ek));
        std::string lo_b, hi_b;
        if (lo) dense::key_append(*lo, lo_b);
        if (hi) dense::key_append(*hi, hi_b);
        const std::string start = prefix + lo_b;
        bool corrupt = false;
        LOGOS_TRY_VOID(catch_as_error([&]{
            for (auto cur = ctr::lower_bound(ix, U8StringView(start.data(), start.size())); cur; cur.advance()) {
                const auto k = bytes_of(cur.key());
                if (!k.starts_with(prefix)) return;
                const size_t sz = dense::key_column_size(k, prefix.size());
                if (!sz) {
                    corrupt = true;
                    return;
                }
                const auto col = k.substr(prefix.size(), sz);
                // NULLs last: no bounded range has them.
                if ((lo || hi) && uint8_t(col[0]) == dense::NullCode) return;
                if (lo && lo_strict && col == lo_b) continue;
                if (hi) {
                    const int o = col.compare(hi_b);
                    if (o > 0 || (hi_strict && o == 0)) return;
                }
                const auto rid = dense::key_rid(k, prefix.size());
                if (!rid) {
                    corrupt = true;
                    return;
                }
                r.push_back(*rid);
            }
        }));
        if (corrupt) return make_error(ErrorCode::CORRUPT_DATA, "an index key without a row id");
        return r;
    }

    // A clustered table's keys within the bounds (eq: none, one column), in
    // order: the RIDs. Bounds of other numeric types compare as SQL's.
    Expected<std::vector<int64_t>> clustered_range(const Table& t, std::span<const Value> eq, const Value* lo,
                                                   bool lo_strict, const Value* hi, bool hi_strict)
    {
        std::vector<int64_t> r;
        if (eq.size() == 1) {
            // The key's one column equal: no range after it.
            if (lo || hi) return r;
            lo = hi = &eq[0];
            lo_strict = hi_strict = false;
        }
        else if (!eq.empty()) {
            return r;
        }
        if ((lo && lo->null) || (hi && hi->null)) return r;
        LOGOS_TRY(auto* c, clustered(t.ctr));
        const TypeId kt = t.cols[size_t(t.cluster)].type.id;
        // Where to start: the bound's integer at or below it.
        std::optional<int64_t> from;
        if (lo) {
            if (is_integer(lo->type)) from = lo->i;
            else if (is_float(lo->type) || lo->type == TypeId::numeric) {
                const double d = std::floor(lo->type == TypeId::numeric ? lo->n.to_double() : lo->f);
                if (d >= 9.2e18) return r;
                if (d > -9.2e18) from = int64_t(d) - 1;
            }
        }
        LOGOS_TRY_VOID(catch_as_error([&]{
            auto cur = from ? ctr::lower_bound(*c, *from) : ctr::cursor(*c);
            for (; cur; cur.advance()) {
                const int64_t k = int64_t(cur.key());
                const Value kv = Value::of_int(kt, k);
                if (lo) {
                    const int o = compare(kv, *lo);
                    if (o < 0 || (lo_strict && o == 0)) continue;
                }
                if (hi) {
                    const int o = compare(kv, *hi);
                    if (o > 0 || (hi_strict && o == 0)) return;
                }
                r.push_back(k);
            }
        }));
        return r;
    }

    // Storage::index_page. The keys asked for are those within [from, to) by their bytes, whatever the direction: a column
    // ends by itself (dense_key.hpp), so the keys with a value begin with its bytes, and end before those bytes' successor.
    static std::optional<std::string> successor(std::string s)
    {
        while (!s.empty() && uint8_t(s.back()) == 0xFF) s.pop_back();
        if (s.empty()) return std::nullopt;
        s.back() = char(uint8_t(s.back()) + 1);
        return s;
    }

    Expected<void> index_page(ICtrApi<IndexCtr, P>& ix, std::span<const Value> eq, const Value* lo, bool lo_strict, const Value* hi, bool hi_strict,
                              bool backward, size_t n, std::string& at, std::vector<int64_t>& ids)
    {
        for (const auto& v: eq) {
            if (v.null) return {};
        }
        if ((lo && lo->null) || (hi && hi->null)) return {};
        LOGOS_TRY(auto ek, tuple_key(eq, std::nullopt));
        const std::string prefix(bytes_of(ek));
        std::optional<std::string> from = prefix, to;
        if (lo) {
            dense::key_append(*lo, *from);
            if (lo_strict) from = successor(std::move(*from));
        }
        if (hi) {
            to = prefix;
            dense::key_append(*hi, *to);
            if (!hi_strict) to = successor(std::move(*to));
        }
        else if (lo) {
            to = prefix + char(dense::NullCode);   // no bounded range has the NULLs
        }
        else if (!prefix.empty()) {
            to = successor(prefix);
        }
        if (!from) return {};
        if (!at.empty()) {
            if (backward) to = at;
            else from = at + '\0';
        }
        bool corrupt = false;
        auto take = [&](std::string_view k) {
            const auto rid = dense::key_rid(k, prefix.size());
            corrupt = !rid;
            if (rid) ids.push_back(*rid);
            return !corrupt;
        };
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (!backward) {
                std::string last;
                for (auto cur = ctr::lower_bound(ix, U8StringView(from->data(), from->size())); cur && ids.size() < n; cur.advance()) {
                    const auto k = bytes_of(cur.key());
                    if ((to && k >= *to) || !take(k)) break;
                    last.assign(k);
                }
                if (!ids.empty()) at = std::move(last);
                return;
            }
            // A page before the end, read forward.
            const size_t end = to ? size_t(ctr::lower_bound(ix, U8StringView(to->data(), to->size())).position()) : size_t(ix.size());
            const size_t begin = end > n ? end - n : 0;
            auto cur = ctr::cursor(ix, begin);
            std::string first;
            for (size_t i = begin; i < end && cur; i++, cur.advance()) {
                const auto k = bytes_of(cur.key());
                if (k < *from) continue;
                if (first.empty()) first.assign(k);
                if (!take(k)) return;
            }
            std::ranges::reverse(ids);
            if (!ids.empty()) at = std::move(first);
        }));
        if (corrupt) return make_error(ErrorCode::CORRUPT_DATA, "an index key without a row id");
        return {};
    }

    // The same of a clustered table: its keys, which are the RIDs. The bounds are integers.
    Expected<void> clustered_page(const Table& t, std::span<const Value> eq, const Value* lo, bool lo_strict, const Value* hi, bool hi_strict,
                                  bool backward, size_t n, std::string& at, std::vector<int64_t>& ids)
    {
        if (eq.size() == 1 && !lo && !hi) {
            lo = hi = &eq[0];
            lo_strict = hi_strict = false;
        }
        else if (!eq.empty()) return {};
        if ((lo && lo->null) || (hi && hi->null)) return {};
        if ((lo && !is_integer(lo->type)) || (hi && !is_integer(hi->type))) return sql_error("XX000", "a table's key within bounds that are no integers");
        __int128 from = lo ? __int128(lo->i) + lo_strict : __int128(std::numeric_limits<int64_t>::min());
        __int128 to = hi ? __int128(hi->i) - hi_strict : __int128(std::numeric_limits<int64_t>::max());
        if (!at.empty()) {
            int64_t k;
            std::memcpy(&k, at.data(), sizeof k);
            if (backward) to = __int128(k) - 1;
            else from = __int128(k) + 1;
        }
        if (from > to || from > std::numeric_limits<int64_t>::max() || to < std::numeric_limits<int64_t>::min()) return {};
        LOGOS_TRY(auto* c, clustered(t.ctr));
        LOGOS_TRY_VOID(catch_as_error([&]{
            if (!backward) {
                for (auto cur = ctr::lower_bound(*c, int64_t(from)); cur && ids.size() < n; cur.advance()) {
                    const int64_t k = int64_t(cur.key());
                    if (k > to) break;
                    ids.push_back(k);
                }
                return;
            }
            const size_t end = to < std::numeric_limits<int64_t>::max() ? size_t(ctr::lower_bound(*c, int64_t(to + 1)).position()) : size_t(c->size());
            const size_t begin = end > n ? end - n : 0;
            auto cur = ctr::cursor(*c, begin);
            for (size_t i = begin; i < end && cur; i++, cur.advance()) {
                const int64_t k = int64_t(cur.key());
                if (k >= from) ids.push_back(k);
            }
            std::ranges::reverse(ids);
        }));
        if (!ids.empty()) at.assign(reinterpret_cast<const char*>(&ids.back()), sizeof(int64_t));
        return {};
    }

    // An index key longer than its container takes (Q-R4: four keys fill a
    // branch; longer ones crashed or hung the tree): PostgreSQL's 54000. The
    // container refuses it before anything changes.
    static Expected<void> index_key_error(Expected<void> r)
    {
        if (!r && error_code(r.error()) == ErrorCode::INVALID_ARGUMENT) {
            const std::string what = to_string(r.error());
            if (what.find("longer than the container's largest") != std::string::npos) {
                return sql_error("54000", std::format("index row size exceeds the maximum: {}", what));
            }
        }
        return r;
    }

    using IxCols = SessionCatalog::IxCols;
    Expected<void> index_add(const IxCols& e, std::span<const Value> vals, int64_t rowid)
    {
        LOGOS_TRY(auto* ix, index_ctr(e.first));
        LOGOS_TRY(auto k, tuple_key(vals, rowid));
        LOGOS_TRY_VOID(index_key_error(catch_as_error([&]{ ix->upsert(k); })));
        auto* const r = telling_keys(e.ix, e.first);
        return r ? r->index_key(e.first, true, bytes_of(k)) : Expected<void>{};
    }

    // Keys of many rows: their images one after another.
    struct KeyRun {
        std::string bytes;
        std::vector<size_t> offsets{0};
        U8StringView key(size_t i) const { return U8StringView(bytes.data() + offsets[i], offsets[i + 1] - offsets[i]); }
        size_t size() const { return offsets.size() - 1; }
    };

    Expected<void> key_run_add(KeyRun& run, std::span<const Value> vals, int64_t rowid)
    {
        LOGOS_TRY(auto k, tuple_key(vals, rowid));
        run.bytes.append(k.data(), k.size());
        run.offsets.push_back(run.bytes.size());
        return {};
    }

    // The keys sorted, merged into the index in runs between its keys (C7,
    // ctr::upsert_sorted).
    Expected<void> index_add_sorted(uint64_t ctr, const KeyRun& run)
    {
        std::vector<uint32_t> order(run.size());
        std::iota(order.begin(), order.end(), 0u);
        std::ranges::sort(order, [&](uint32_t a, uint32_t b) { return run.key(a) < run.key(b); });
        LOGOS_TRY(auto* ix, index_ctr(ctr));
        return index_key_error(catch_as_error([&]{
            ctr::upsert_sorted(*ix, order | std::views::transform([&](uint32_t i) { return run.key(i); }));
        }));
    }

    Expected<void> index_remove(const IxCols& e, std::span<const Value> vals, int64_t rowid)
    {
        LOGOS_TRY(auto* ix, index_ctr(e.first));
        LOGOS_TRY(auto k, tuple_key(vals, rowid));
        LOGOS_TRY_VOID(catch_as_error([&]{ ix->remove(k); }));
        auto* const r = telling_keys(e.ix, e.first);
        return r ? r->index_key(e.first, false, bytes_of(k)) : Expected<void>{};
    }

    // The indexes that a write of a row changes. One with computed keys has them from the
    // server that is followed (telling_keys).
    std::vector<IxCols> index_cols(const Table& t) const
    {
        auto r = sc.index_cols(t);
        if (applying) [[unlikely]] std::erase_if(r, [](const IxCols& e) { return e.ix != nullptr; });
        return r;
    }

    // A row's key in an index: its columns' values, a derived index's
    // computed; false: no entry (a partial index's predicate not true).
    Expected<bool> key_vals(const Table& t, const IxCols& e, const Row& row, Row& vals, TextPool& pool)
    {
        if (e.ix) [[unlikely]] return index_keys(*self, t, *e.ix, row, vals, pool);
        vals.resize(e.second.size());
        for (size_t c = 0; c < e.second.size(); c++) vals[c] = row[size_t(e.second[c])];
        return true;
    }

    // G10: a derived UNIQUE index's check where an entry is added, as
    // PostgreSQL's btree's at the insertion: another RID under the values.
    Expected<void> unique_check(const Table& t, const IxCols& e, std::span<const Value> vals, int64_t rid)
    {
        if (!e.ix || !e.ix->unique) return {};
        for (const auto& v: vals) {
            if (v.null && !e.ix->nulls_not_distinct) return {};
        }
        LOGOS_TRY(auto* c, index_ctr(e.first));
        LOGOS_TRY(auto ids_, ids(*c, vals, e.ix->nulls_not_distinct));
        for (int64_t id: ids_) {
            if (id == rid) continue;
            std::string shown;
            for (size_t i = 0; i < vals.size(); i++) shown += (i ? ", " : "") + format(vals[i]).value_or("null");
            return about(sql_error_detail("23505", std::format("duplicate key value violates unique constraint \"{}\"", e.ix->name),
                                          std::format("Key ({})=({}) already exists.", index_key_names(*e.ix, t), shown)),
                         ErrorObject{self->catalog().schema_name(t.schema), t.name, {}, e.ix->name, {}});
        }
        return {};
    }

    // The table's GIN indexes (G2; FTS4: on an expression).
    std::vector<GinIndex> gin_cols(const Table& t)
    {
        std::vector<GinIndex> r;
        for (const auto& [n, ix]: cat().indexes) {
            if (ix.table != rel_key(t.schema, t.name) || !ix.ctr || !ix.gin) continue;
            if (ix.derived()) {
                if (applying) continue;   // as index_cols'
                // Its operator class written (CREATE stores it: index_sql).
                const auto oc = gin_opclass(ix.opclass, TypeId::unknown);
                auto k = index_key_expr(*self, t, ix);
                r.push_back(GinIndex{ix.ctr, -1, uint8_t(oc ? *oc : GinOpclass::tsvector_ops), ix.name, &ix, k ? k->first : std::string()});
                continue;
            }
            const auto oc = gin_opclass(ix.opclass, t.cols[size_t(ix.cols[0])].type.id);
            r.push_back(GinIndex{ix.ctr, ix.cols[0], uint8_t(oc ? *oc : GinOpclass::jsonb_ops), ix.name});
        }
        return r;
    }

    // A row's value a GIN index keys: its column's, an expression's computed
    // (into `pool`).
    Expected<Value> gin_value(const Table& t, const GinIndex& g, const Row& row, TextPool& pool)
    {
        if (!g.ix) [[likely]] return row[size_t(g.col)];
        Row vals;
        LOGOS_TRY(bool in, index_keys(*self, t, *g.ix, row, vals, pool));
        if (!in || vals.empty()) return Value::null_of(TypeId::unknown);
        return vals[0];
    }

    // A value's GIN keys: an entry's (as a T3 string), then the RID's.
    Expected<std::vector<std::string>> gin_keys(const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto es, gin_entries(GinOpclass(g.opclass), v));
        std::vector<std::string> r;
        r.reserve(es.size());
        for (const auto& e: es) {
            std::string k;
            dense::key_append(Value::of_text(TypeId::bytea, e), k);
            dense::key_append_int(rowid, k);
            r.push_back(std::move(k));
        }
        return r;
    }

    Expected<void> gin_add(const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto keys, gin_keys(g, v, rowid));
        if (keys.empty()) return {};
        LOGOS_TRY(auto* ix, index_ctr(g.ctr));
        for (const auto& k: keys) {
            LOGOS_TRY_VOID(index_key_error(catch_as_error([&]{ ix->upsert(U8StringView(k.data(), k.size())); })));
            if (auto* const r = telling_keys(g.ix, g.ctr)) { LOGOS_TRY_VOID(r->index_key(g.ctr, true, k)); }
        }
        return {};
    }

    Expected<void> gin_remove(const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto keys, gin_keys(g, v, rowid));
        if (keys.empty()) return {};
        LOGOS_TRY(auto* ix, index_ctr(g.ctr));
        for (const auto& k: keys) {
            LOGOS_TRY_VOID(catch_as_error([&]{ ix->remove(U8StringView(k.data(), k.size())); }));
            if (auto* const r = telling_keys(g.ix, g.ctr)) { LOGOS_TRY_VOID(r->index_key(g.ctr, false, k)); }
        }
        return {};
    }

    Expected<void> gin_run_add(KeyRun& run, const GinIndex& g, const Value& v, int64_t rowid)
    {
        LOGOS_TRY(auto keys, gin_keys(g, v, rowid));
        for (const auto& k: keys) {
            run.bytes.append(k);
            run.offsets.push_back(run.bytes.size());
        }
        return {};
    }

    // An index's container filled from the table's rows (CREATE INDEX, a table rewritten).
    Expected<void> index_fill(const Index& ix, const Table& t, const std::pair<Rows, std::vector<int64_t>>& rows)
    {
        if (telling(t) && !ix.derived()) rec->fill_index(t.oid, ix.ctr);
        KeyRun run;
        if (ix.gin && ix.derived()) {
            // FTS4: an expression's values computed.
            const auto oc = gin_opclass(ix.opclass, TypeId::unknown);
            const GinIndex g{ix.ctr, -1, uint8_t(oc ? *oc : GinOpclass::tsvector_ops), ix.name, &ix, {}};
            Row row(t.cols.size());
            TextPool pool;
            for (size_t i = 0; i < rows.first.size(); i++) {
                for (size_t c = 0; c < row.size(); c++) row[c] = rows.first.cell(i, c);
                LOGOS_TRY(auto v, gin_value(t, g, row, pool));
                LOGOS_TRY_VOID(gin_run_add(run, g, v, rows.second[i]));
                pool.clear();
            }
        }
        else if (ix.gin) {
            const auto oc = gin_opclass(ix.opclass, t.cols[size_t(ix.cols[0])].type.id);
            const GinIndex g{ix.ctr, ix.cols[0], uint8_t(oc ? *oc : GinOpclass::jsonb_ops), ix.name};
            for (size_t i = 0; i < rows.first.size(); i++) {
                LOGOS_TRY_VOID(gin_run_add(run, g, rows.first.cell(i, size_t(g.col)), rows.second[i]));
            }
        }
        else if (ix.derived()) {
            // G10: the keys computed; a UNIQUE one's values distinct.
            Row row(t.cols.size()), vals;
            TextPool pool;
            const IxCols e{ix.ctr, ix.cols, &ix};
            std::set<std::string> keys_seen;
            for (size_t i = 0; i < rows.first.size(); i++) {
                for (size_t c = 0; c < row.size(); c++) row[c] = rows.first.cell(i, c);
                LOGOS_TRY(bool in, key_vals(t, e, row, vals, pool));
                if (!in) continue;
                if (ix.unique && (ix.nulls_not_distinct || std::ranges::none_of(vals, [](const Value& v) { return v.null; }))) {
                    LOGOS_TRY(auto k, tuple_key(vals, std::nullopt));
                    if (!keys_seen.insert(std::string(reinterpret_cast<const char*>(k.data()), k.size())).second) {
                        std::string shown;
                        for (size_t j = 0; j < vals.size(); j++) shown += (j ? ", " : "") + format(vals[j]).value_or("null");
                        return about(sql_error_detail("23505", std::format("could not create unique index \"{}\"", ix.name),
                                                      std::format("Key ({})=({}) is duplicated.", index_key_names(ix, t), shown)),
                                     ErrorObject{self->catalog().schema_name(t.schema), t.name, {}, ix.name, {}});
                    }
                }
                LOGOS_TRY_VOID(key_run_add(run, vals, rows.second[i]));
                if (pool.size() > 4096) pool.clear();
            }
        }
        else {
            Row vals(ix.cols.size());
            for (size_t i = 0; i < rows.first.size(); i++) {
                for (size_t c = 0; c < ix.cols.size(); c++) vals[c] = rows.first.cell(i, size_t(ix.cols[c]));
                LOGOS_TRY_VOID(key_run_add(run, vals, rows.second[i]));
            }
        }
        LOGOS_TRY_VOID(index_add_sorted(ix.ctr, run));
        return tell_run(ix.derived() ? &ix : nullptr, ix.ctr, run);
    }

    static Expected<WritKeyImage> key(std::string_view k)
    {
        LOGOS_TRY(auto doc, lw::WritCtr::make(64 + k.size()));
        LOGOS_TRY(auto v, detail::dt_make_str(doc.arena(), k));
        return writ_key_image(datatype_of<Varchar>(), v);
    }

    // ---- the catalog's objects (T7, T-c1)

    static Expected<lw::AnyVal> int_array(lw::Arena& arena, const std::vector<uint64_t>& xs)
    {
        LOGOS_TRY(auto* arr, lw::ObjectArray::create(arena, xs.size() + 1));
        for (uint64_t x: xs) {
            LOGOS_TRY(auto v, detail::dt_make_int(arena, int64_t(x)));
            LOGOS_TRY_VOID(arr->push_back(v, arena));
        }
        lw::AnyVal a;
        a.set_ref(arr);
        return a;
    }

    static Expected<lw::AnyVal> str_val(lw::Arena& arena, std::string_view x)
    {
        LOGOS_TRY(auto* str, lw::ArenaString::create(arena, x));
        lw::AnyVal v;
        v.set_ref(str);
        return v;
    }

    // An object's document as its image's bytes.
    static Expected<std::vector<uint8_t>> encode(const ObjDoc& o)
    {
        LOGOS_TRY(auto doc, lw::WritCtr::make(512 + o.sql.size() + o.name.size()));
        auto& arena = doc.arena();
        LOGOS_TRY(auto* map, lw::ObjectMap::create(arena, 32));
        LOGOS_TRY(auto kind, str_val(arena, o.kind));
        LOGOS_TRY_VOID(map->put("kind", kind, arena));
        LOGOS_TRY(auto name, str_val(arena, o.name));
        LOGOS_TRY_VOID(map->put("name", name, arena));
        LOGOS_TRY(auto schema, detail::dt_make_int(arena, int64_t(o.schema)));
        LOGOS_TRY_VOID(map->put("schema", schema, arena));
        LOGOS_TRY(auto ts, detail::dt_make_int(arena, int64_t(o.tablespace)));
        LOGOS_TRY_VOID(map->put("tablespace", ts, arena));
        LOGOS_TRY(auto refs, int_array(arena, o.refs));
        LOGOS_TRY_VOID(map->put("refs", refs, arena));
        if (!o.names.empty()) {
            LOGOS_TRY(auto names, int_array(arena, o.names));
            LOGOS_TRY_VOID(map->put("names", names, arena));
        }
        LOGOS_TRY(auto ctrs, int_array(arena, o.containers));
        LOGOS_TRY_VOID(map->put("containers", ctrs, arena));
        LOGOS_TRY(auto sql, str_val(arena, o.sql));
        LOGOS_TRY_VOID(map->put("sql", sql, arena));
        if (o.pg_oid) {
            LOGOS_TRY(auto po, detail::dt_make_int(arena, int64_t(o.pg_oid)));
            LOGOS_TRY_VOID(map->put("pgoid", po, arena));
        }
        if (!o.owner.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.owner));
            LOGOS_TRY_VOID(map->put("owner", a, arena));
        }
        if (!o.defaults.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.defaults));
            LOGOS_TRY_VOID(map->put("defaults", a, arena));
        }
        if (!o.fk.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.fk));
            LOGOS_TRY_VOID(map->put("fk", a, arena));
        }
        if (!o.colorder.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.colorder));
            LOGOS_TRY_VOID(map->put("colorder", a, arena));
        }
        if (o.ixparent) {
            LOGOS_TRY(auto a, detail::dt_make_int(arena, int64_t(o.ixparent)));
            LOGOS_TRY_VOID(map->put("ixparent", a, arena));
        }
        if (o.ixinvalid) {
            LOGOS_TRY(auto a, detail::dt_make_int(arena, int64_t(1)));
            LOGOS_TRY_VOID(map->put("ixinvalid", a, arena));
        }
        if (!o.fkparent.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.fkparent));
            LOGOS_TRY_VOID(map->put("fkparent", a, arena));
        }
        if (!o.fkparts.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.fkparts));
            LOGOS_TRY_VOID(map->put("fkparts", a, arena));
        }
        if (!o.tgparent.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.tgparent));
            LOGOS_TRY_VOID(map->put("tgparent", a, arena));
        }
        if (!o.keytree.empty()) {
            LOGOS_TRY(auto a, str_val(arena, o.keytree));
            LOGOS_TRY_VOID(map->put("keytree", a, arena));
        }
        if (!o.trig.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.trig));
            LOGOS_TRY_VOID(map->put("trig", a, arena));
        }
        if (o.next_oid) {
            LOGOS_TRY(auto no, detail::dt_make_int(arena, int64_t(o.next_oid)));
            LOGOS_TRY_VOID(map->put("nextoid", no, arena));
        }
        if (o.catfmt) {
            LOGOS_TRY(auto f, detail::dt_make_int(arena, int64_t(o.catfmt)));
            LOGOS_TRY_VOID(map->put("catfmt", f, arena));
        }
        if (o.datoid) {
            LOGOS_TRY(auto no, detail::dt_make_int(arena, int64_t(o.datoid)));
            LOGOS_TRY_VOID(map->put("datoid", no, arena));
        }
        if (!o.twophase.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.twophase));
            LOGOS_TRY_VOID(map->put("twophase", a, arena));
        }
        if (o.compared) {
            LOGOS_TRY(auto at, detail::dt_make_int(arena, o.compared));
            LOGOS_TRY_VOID(map->put("compared", at, arena));
        }
        if (!o.locale.empty()) {
            LOGOS_TRY(auto lc, str_val(arena, o.locale));
            LOGOS_TRY_VOID(map->put("locale", lc, arena));
        }
        if (!o.superuser.empty()) {
            LOGOS_TRY(auto su, str_val(arena, o.superuser));
            LOGOS_TRY_VOID(map->put("superuser", su, arena));
        }
        if (o.rolowner) {
            LOGOS_TRY(auto ro, detail::dt_make_int(arena, int64_t(o.rolowner)));
            LOGOS_TRY_VOID(map->put("rolowner", ro, arena));
        }
        if (!o.role.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.role));
            LOGOS_TRY_VOID(map->put("role", a, arena));
        }
        if (!o.password.empty()) {
            LOGOS_TRY(auto pw, str_val(arena, o.password));
            LOGOS_TRY_VOID(map->put("password", pw, arena));
        }
        if (!o.config.empty()) {
            LOGOS_TRY(auto cf, str_val(arena, o.config));
            LOGOS_TRY_VOID(map->put("config", cf, arena));
        }
        if (!o.members.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.members));
            LOGOS_TRY_VOID(map->put("members", a, arena));
        }
        if (o.aclset) {
            LOGOS_TRY(auto one, detail::dt_make_int(arena, 1));
            LOGOS_TRY_VOID(map->put("aclset", one, arena));
        }
        if (!o.acl.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.acl));
            LOGOS_TRY_VOID(map->put("acl", a, arena));
        }
        if (!o.colacl.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.colacl));
            LOGOS_TRY_VOID(map->put("colacl", a, arena));
        }
        if (!o.defacl.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.defacl));
            LOGOS_TRY_VOID(map->put("defacl", a, arena));
        }
        if (!o.comments.empty()) {
            LOGOS_TRY(auto cm, str_val(arena, o.comments));
            LOGOS_TRY_VOID(map->put("comments", cm, arena));
        }
        if (!o.mvquery.empty()) {
            LOGOS_TRY(auto q, str_val(arena, o.mvquery));
            LOGOS_TRY_VOID(map->put("mvquery", q, arena));
        }
        if (o.mvnodata) {
            LOGOS_TRY(auto one, detail::dt_make_int(arena, 1));
            LOGOS_TRY_VOID(map->put("mvnodata", one, arena));
        }
        if (o.mvdef) {
            lw::DeepCopyState cs(doc.holder());
            const lw::AnyVal d = lw::deep_copy_anyval(o.mvdef.root(), cs);
            if (d.is_null() || cs.failed) return make_error(ErrorCode::INTERNAL, "a materialized view's tree not copied");
            LOGOS_TRY_VOID(map->put("mvdef", d, arena));
        }
        if (o.argdef) {
            lw::DeepCopyState cs(doc.holder());
            const lw::AnyVal d = lw::deep_copy_anyval(o.argdef.root(), cs);
            if (d.is_null() || cs.failed) return make_error(ErrorCode::INTERNAL, "a function's defaults not copied");
            LOGOS_TRY_VOID(map->put("argdef", d, arena));
        }
        if (!o.keys.empty()) {
            LOGOS_TRY(auto a, int_array(arena, o.keys));
            LOGOS_TRY_VOID(map->put("keys", a, arena));
            LOGOS_TRY(auto n, str_val(arena, o.key_names));
            LOGOS_TRY_VOID(map->put("keynames", n, arena));
        }
        if (o.def) {
            lw::DeepCopyState cs(doc.holder());
            const lw::AnyVal d = lw::deep_copy_anyval(o.def.root(), cs);
            if (d.is_null() || cs.failed) return make_error(ErrorCode::INTERNAL, "a catalog object's definition not copied");
            LOGOS_TRY_VOID(map->put("def", d, arena));
        }
        lw::AnyVal root;
        root.set_ref(map);
        doc.set_root(root);
        LOGOS_TRY(auto image, writ_image(doc));
        auto bytes = writ_image_bytes(image);
        return std::vector<uint8_t>(bytes.begin(), bytes.end());
    }

    static Expected<ObjDoc> decode(std::span<const uint8_t> bytes)
    {
        // Aligned for the image's words.
        std::vector<uint64_t> words((bytes.size() + 7) / 8);
        std::memcpy(words.data(), bytes.data(), bytes.size());
        LOGOS_TRY(auto doc, writ_load_image({reinterpret_cast<const uint8_t*>(words.data()), bytes.size()}));
        lw::Object root = doc.root_object();
        if (!root.is_map()) {
            return make_error(ErrorCode::CORRUPT_DATA, "a catalog object is not a map");
        }
        const auto& map = root.as_map();
        auto str = [&](std::string_view k) -> std::string {
            lw::Object o(map.get(k), nullptr);
            auto v = o.as_str();
            return v ? std::string(*v) : std::string();
        };
        auto num = [&](std::string_view k) -> uint64_t {
            lw::Object o(map.get(k), nullptr);
            auto v = o.as_i64();
            return v ? uint64_t(*v) : 0;
        };
        auto nums = [&](std::string_view k) {
            std::vector<uint64_t> r;
            lw::Object o(map.get(k), nullptr);
            if (o.is_array()) {
                const auto& a = o.as_array();
                for (uint64_t i = 0; i < a.size(); i++) {
                    lw::Object e(a.get(i), nullptr);
                    r.push_back(uint64_t(e.as_i64().value_or(0)));
                }
            }
            return r;
        };
        ObjDoc o;
        o.kind = str("kind");
        o.name = str("name");
        o.schema = num("schema");
        o.tablespace = num("tablespace");
        o.refs = nums("refs");
        o.names = nums("names");
        o.containers = nums("containers");
        o.sql = str("sql");
        o.pg_oid = uint32_t(num("pgoid"));
        o.owner = nums("owner");
        o.defaults = nums("defaults");
        o.fk = nums("fk");
        o.colorder = nums("colorder");
        o.ixparent = num("ixparent");
        o.ixinvalid = num("ixinvalid") != 0;
        o.keytree = str("keytree");
        if (const lw::AnyVal d = map.get("def"); !d.is_null()) {
            LOGOS_TRY(o.def, lw::WritCtr::make(256));
            lw::DeepCopyState cs(o.def.holder());
            const lw::AnyVal c = lw::deep_copy_anyval(d, cs);
            if (c.is_null() || cs.failed) return make_error(ErrorCode::CORRUPT_DATA, "a catalog object's definition not read");
            o.def.set_root(c);
        }
        o.tgparent = str("tgparent");
        o.fkparent = str("fkparent");
        o.fkparts = str("fkparts");
        o.trig = nums("trig");
        o.keys = nums("keys");
        o.key_names = str("keynames");
        o.next_oid = num("nextoid");
        o.catfmt = num("catfmt");
        o.datoid = uint32_t(num("datoid"));
        o.twophase = nums("twophase");
        o.compared = int64_t(num("compared"));
        o.superuser = str("superuser");
        o.locale = str("locale");
        o.rolowner = num("rolowner");
        o.role = nums("role");
        o.password = str("password");
        o.config = str("config");
        o.members = nums("members");
        o.aclset = num("aclset") != 0;
        o.acl = nums("acl");
        o.colacl = nums("colacl");
        o.defacl = nums("defacl");
        o.comments = str("comments");
        o.mvquery = str("mvquery");
        o.mvnodata = num("mvnodata") != 0;
        if (const lw::AnyVal d = map.get("mvdef"); !d.is_null()) {
            LOGOS_TRY(o.mvdef, lw::WritCtr::make(256));
            lw::DeepCopyState cs(o.mvdef.holder());
            const lw::AnyVal c = lw::deep_copy_anyval(d, cs);
            if (c.is_null() || cs.failed) return make_error(ErrorCode::CORRUPT_DATA, "a materialized view's tree not read");
            o.mvdef.set_root(c);
        }
        if (const lw::AnyVal d = map.get("argdef"); !d.is_null()) {
            LOGOS_TRY(o.argdef, lw::WritCtr::make(256));
            lw::DeepCopyState cs(o.argdef.holder());
            const lw::AnyVal c = lw::deep_copy_anyval(d, cs);
            if (c.is_null() || cs.failed) return make_error(ErrorCode::CORRUPT_DATA, "a function's defaults not read");
            o.argdef.set_root(c);
        }
        return o;
    }

    Expected<lw::WritCtr> name_doc(uint64_t oid, std::string_view kind)
    {
        LOGOS_TRY(auto doc, lw::WritCtr::make(256));
        auto& arena = doc.arena();
        LOGOS_TRY(auto* map, lw::ObjectMap::create(arena, 4));
        LOGOS_TRY(auto o, detail::dt_make_int(arena, int64_t(oid)));
        LOGOS_TRY_VOID(map->put("oid", o, arena));
        LOGOS_TRY(auto k, str_val(arena, kind));
        LOGOS_TRY_VOID(map->put("kind", k, arena));
        lw::AnyVal root;
        root.set_ref(map);
        doc.set_root(root);
        return doc;
    }

    // The class of an object's name: relations share one (pg_class's).
    static char name_class(std::string_view kind)
    {
        if (kind == "schema") return 'n';
        if (kind == "tablespace") return 't';
        if (kind == "database") return 'd';
        if (kind == "fkey") return 'c';   // FK1: named "<table's RID>:<name>" (a table's constraints)
        if (kind == "trigger") return 'g';   // F5: named "<table's RID>:<name>" (a table's triggers)
        if (kind == "policy") return 'y';    // G16: named "<table's RID>:<name>" (a table's policies)
        if (kind == "function") return 'p';   // named by its identity (function_identity)
        if (kind == "role") return 'a';       // G7: pg_authid's (schema 0)
        if (kind == "collation") return 'l';  // G15: pg_collation's names apart from the relations'
        if (kind == "extension") return 'x';  // E1: pg_extension's (schema 0: one name a database)
        if (kind == "server") return 'v';     // SV1: pg_foreign_server's
        if (kind == "usermapping") return 'u';   // SV1: named "<server's RID>:<role's RID>"
        if (kind == "wrapper") return 'w';    // SV1: pg_foreign_data_wrapper's
        if (kind == "tsparser") return 'S';   // FTS3: pg_ts_parser's, pg_ts_template's, pg_ts_dict's, pg_ts_config's
        if (kind == "tstemplate") return 'T';
        if (kind == "tsdict") return 'D';
        if (kind == "tsconfig") return 'C';
        if (kind == "dbattr") return 'b';     // CL5: named by the database's OID
        if (kind == "predefrole") return 'P'; // CL7: a predefined role's members, by its name
        return 'r';
    }

    Expected<U8StringView> dep_key(uint64_t referenced, uint64_t referencing)
    {
        const Value v = Value::of_int(TypeId::int8, int64_t(referenced));
        return tuple_key(std::span<const Value>(&v, 1), int64_t(referencing));
    }

    // G7b: an object's ACL from its document, its document's fields from an ACL.
    static std::shared_ptr<const Acl> acl_of_doc(const ObjDoc& o)
    {
        if (!o.aclset && o.colacl.empty()) return nullptr;
        auto a = std::make_shared<Acl>();
        auto item = [](const uint64_t* x) {
            return AclItem{x[0], x[1], uint32_t(x[2]), uint32_t(x[2] >> 32)};
        };
        if (o.aclset) {
            a->obj.emplace();
            for (size_t i = 0; i + 3 <= o.acl.size(); i += 3) a->obj->push_back(item(&o.acl[i]));
        }
        for (size_t i = 0; i + 4 <= o.colacl.size(); i += 4) a->cols[int16_t(o.colacl[i])].push_back(item(&o.colacl[i + 1]));
        return a;
    }
    static void doc_of_acl(ObjDoc& o, const Acl& a)
    {
        auto put = [](std::vector<uint64_t>& v, const AclItem& x) {
            v.insert(v.end(), {x.grantee, x.grantor, uint64_t(x.privs) | uint64_t(x.grants) << 32});
        };
        o.aclset = bool(a.obj);
        o.acl.clear();
        o.colacl.clear();
        if (a.obj) {
            for (const auto& x: *a.obj) put(o.acl, x);
        }
        for (const auto& [n, items]: a.cols) {
            for (const auto& x: items) {
                o.colacl.push_back(uint64_t(n));
                put(o.colacl, x);
            }
        }
    }
    static std::vector<DefaultAcl> default_acls_of_doc(const ObjDoc& o)
    {
        std::vector<DefaultAcl> r;
        for (size_t i = 0; i + 7 <= o.defacl.size(); i += 7) {
            const uint64_t* x = &o.defacl[i];
            if (r.empty() || r.back().role != x[0] || r.back().schema != x[1] || r.back().kind != char(x[2])) {
                r.push_back(DefaultAcl{x[0], x[1], char(x[2]), uint32_t(x[3]), {}});
            }
            r.back().items.push_back(AclItem{x[4], x[5], uint32_t(x[6]), uint32_t(x[6] >> 32)});
        }
        return r;
    }
    // get_user_default_acl: the owner's default privileges for the kind
    // (its global entry, else acldefault), the schema's entry's added; the
    // defaults themselves: none.
    void made_acl(ObjDoc& o) const
    {
        const char k = o.kind == "table" || o.kind == "view" ? 'r' : o.kind == "sequence" ? 's' : o.kind == "function" ? 'f'
                     : o.kind == "type" ? 'T' : o.kind == "schema" ? 'n' : 0;
        if (!k) return;   // no default privileges are of its kind (a collation, a foreign server)
        const char dk = k == 's' ? 'S' : k;
        const DefaultAcl *glob = nullptr, *sch = nullptr;
        for (const auto& d: cat().default_acls) {
            if (d.role != o.rolowner || d.kind != dk) continue;
            if (!d.schema) glob = &d;
            else if (d.schema == o.schema && k != 'n') sch = &d;
        }
        if (!glob && !sch) return;
        const auto def = acl_default(k, o.rolowner);
        std::vector<AclItem> r = glob ? glob->items : def;
        if (sch) {
            for (const auto& x: sch->items) {
                acl_add(r, x.grantee, x.grantor, x.privs, false);
                for (auto& y: r) {
                    if (y.grantee == x.grantee && y.grantor == x.grantor) y.grants |= x.grants;
                }
            }
        }
        auto sorted = [](std::vector<AclItem> v) {
            std::ranges::sort(v, {}, [](const AclItem& a) { return std::tuple(a.grantee, a.grantor, a.privs, a.grants); });
            return v;
        };
        if (sorted(r) == sorted(def)) return;
        Acl a;
        a.obj = std::move(r);
        doc_of_acl(o, a);
    }

    // S9: what o's trees name: its definition's, a materialized view's query's, a
    // function's arguments' DEFAULTs'.
    static std::vector<uint64_t> names_of(const ObjDoc& o)
    {
        std::vector<uint64_t> r = l3::named_objects(o.def);
        for (const auto* d: {&o.mvdef, &o.argdef}) {
            const auto more = l3::named_objects(*d);
            r.insert(r.end(), more.begin(), more.end());
        }
        std::ranges::sort(r);
        r.erase(std::unique(r.begin(), r.end()), r.end());
        return r;
    }

    // The objects a document leads to in `Depends`: its references and what its trees name.
    static std::vector<uint64_t> referred_by(const ObjDoc& o)
    {
        std::vector<uint64_t> r = o.refs;
        r.insert(r.end(), o.names.begin(), o.names.end());
        std::ranges::sort(r);
        r.erase(std::unique(r.begin(), r.end()), r.end());
        return r;
    }

    // `Names` and `Depends` follow from the documents (docs/replication-ddl-design.md, RD2):
    // here they are brought from an object's document `was` (null: the object is made) to
    // `is` (null: it goes). Nothing else writes to them.
    Expected<void> put_derived(uint64_t oid, const ObjDoc* was, const ObjDoc* is)
    {
        LOGOS_TRY_VOID(drop_name(oid, was, is));
        return put_name_and_refs(oid, was, is);
    }
    // The two halves: of several documents changed at once, the names that go do so first,
    // since one object may take the name another had.
    static std::string name_of_doc(const ObjDoc* o) { return o ? name_key(o->schema, name_class(o->kind), o->name) : std::string(); }
    Expected<void> drop_name(uint64_t oid, const ObjDoc* was, const ObjDoc* is)
    {
        const auto before = name_of_doc(was);
        if (!was || before == name_of_doc(is)) return {};
        LOGOS_TRY(auto c, wobjs(oid));
        LOGOS_TRY(auto k, key(before));
        return catch_as_error([&]{ c.names->remove_key(k.view()); });
    }
    Expected<void> put_name_and_refs(uint64_t oid, const ObjDoc* was, const ObjDoc* is)
    {
        LOGOS_TRY(auto c, wobjs(oid));
        if (const auto after = name_of_doc(is); name_of_doc(was) != after) {
            if (is) {
                LOGOS_TRY(auto nd, name_doc(oid, is->kind));
                LOGOS_TRY(auto k, key(after));
                LOGOS_TRY(auto r, writ_upsert(*c.names, k.view(), nd));
                (void)r;
            }
        }
        const auto before = was ? referred_by(*was) : std::vector<uint64_t>();
        const auto after = is ? referred_by(*is) : std::vector<uint64_t>();
        for (uint64_t r: before) {
            if (std::ranges::binary_search(after, r)) continue;
            LOGOS_TRY(auto k, dep_key(r, oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
        }
        for (uint64_t r: after) {
            if (std::ranges::binary_search(before, r)) continue;
            LOGOS_TRY(auto k, dep_key(r, oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
        }
        return {};
    }

    // An object's document written anew, whatever of it has changed: its name, its schema,
    // its references too.
    Expected<void> save(uint64_t oid, ObjDoc& o)
    {
        o.names = names_of(o);
        std::erase(o.names, oid);
        LOGOS_TRY(const auto was, object(oid));
        LOGOS_TRY(auto bytes, encode(o));
        LOGOS_TRY_VOID(obj_update(oid, bytes));
        return put_derived(oid, &was, &o);
    }

    // SV1: a foreign server's document has its TYPE and VERSION among its options, as
    // the statements have them.
    static ServiceOptions options_of_server(const ForeignServer& s)
    {
        ServiceOptions r;
        if (s.type) r.emplace_back("=type", *s.type);
        if (s.version) r.emplace_back("=version", *s.version);
        if (s.described) r.emplace_back("=description", s.described->image);
        r.insert(r.end(), s.options.begin(), s.options.end());
        return r;
    }
    static std::shared_ptr<ForeignServer> server_of_options(std::string name, ServiceOptions options)
    {
        auto s = std::make_shared<ForeignServer>();
        s->name = std::move(name);
        std::string described;
        for (auto& [n, v]: options) {
            if (n == "=type") s->type = std::move(v);
            else if (n == "=version") s->version = std::move(v);
            else if (n == "=description") described = std::move(v);
            else s->options.emplace_back(std::move(n), std::move(v));
        }
        // SV2: one that cannot be read any more is asked for again.
        if (const auto* i = s->option("interface"); i && !described.empty()) {
            if (auto d = service_description(std::move(described), *i)) s->described = std::move(*d);
        }
        return s;
    }
    // A user mapping's name: "<server's RID>:<role's RID>".
    static Expected<std::pair<uint64_t, uint64_t>> mapping_of_name(std::string_view name)
    {
        uint64_t server = 0, role = 0;
        const auto* end = name.data() + name.size();
        const auto a = std::from_chars(name.data(), end, server);
        if (a.ec == std::errc{} && a.ptr != end && *a.ptr == ':') {
            const auto b = std::from_chars(a.ptr + 1, end, role);
            if (b.ec == std::errc{} && b.ptr == end) return std::pair{server, role};
        }
        return make_error(ErrorCode::CORRUPT_DATA, "a user mapping's object is named \"{}\"", name);
    }

    // An object made: its document (its OID the RID given), its name, the
    // reverse entries of its references.
    // A temporary relation's (its schema the session's) and the session's
    // temporary schema are the session store's (SS-2), their RIDs past TempBase.
    Expected<uint64_t> add_object(const ObjDoc& made, bool tmp = false)
    {
        ObjDoc o = made;
        if (!o.rolowner && owned_kind(o.kind)) o.rolowner = creator;
        if (!o.aclset && owned_kind(o.kind) && !cat().default_acls.empty()) made_acl(o);   // G7b
        tmp = tmp || temp_id(o.schema);
        if (!o.pg_oid) {
            LOGOS_TRY(o.pg_oid, alloc_pg_oid(tmp));
        }
        o.names = names_of(o);
        LOGOS_TRY(auto bytes, encode(o));
        LOGOS_TRY(auto c, wobjs(tmp ? TempBase : 0));
        LOGOS_TRY(uint64_t oid, catch_as_error([&]{ return c.objects->append(bytes); }));
        if (tmp) oid += TempBase;
        else if (rec) rec->document(oid);
        name_pg_oid(oid, o.pg_oid);
        // CL5: a database's attributes are its owner's and ACL (no object's).
        if (o.rolowner && o.kind != "dbattr") wcat().owners[oid] = o.rolowner;
        if (auto a = o.kind == "dbattr" ? nullptr : acl_of_doc(o)) wcat().acls[oid] = std::move(a);
        if (!o.comments.empty()) wcat().comments[oid] = std::make_shared<const ObjectComments>(comments_of_text(o.comments));
        LOGOS_TRY_VOID(put_derived(oid, nullptr, &o));
        return oid;
    }

    // FK1: a foreign key's document fields: (match, on_delete, on_update,
    // deferrable, deferred, validated (bit 0; bit 1: NOT ENFORCED), n, the child's n attnums, the parent's
    // n, m, ON DELETE SET's m attnums).
    static std::vector<uint64_t> fk_ints(const ForeignKey& fk)
    {
        std::vector<uint64_t> r{uint64_t(fk.match), uint64_t(fk.on_delete), uint64_t(fk.on_update),
                                fk.deferrable, fk.deferred, uint64_t(fk.validated) | (fk.enforced ? 0u : 2u), fk.cols.size()};
        for (int16_t c: fk.cols) r.push_back(uint64_t(c));
        for (int16_t c: fk.parent_cols) r.push_back(uint64_t(c));
        r.push_back(fk.delete_set_cols.size());
        for (int16_t c: fk.delete_set_cols) r.push_back(uint64_t(c));
        return r;
    }

    static std::vector<uint64_t> trigger_ints(const Trigger& tr)
    {
        std::vector<uint64_t> r{uint64_t(tr.timing), tr.events, tr.row, uint64_t(tr.enabled), tr.update_cols.size()};
        for (int16_t c: tr.update_cols) r.push_back(uint64_t(c));
        return r;
    }

    ObjDoc trigger_doc(uint64_t schema, uint64_t rel, const Trigger& tr, std::string sql)
    {
        ObjDoc o{.kind = "trigger", .name = std::format("{}:{}", rel, tr.name), .schema = schema,
                 .tablespace = DefaultTablespaceOid, .refs = {schema, rel, tr.fn}, .sql = std::move(sql)};
        if (tr.builtin) o.refs.pop_back();   // FTS2: a built-in function's: no object
        o.trig = trigger_ints(tr);
        o.tgparent = tr.parent;   // P1c3
        return o;
    }

    // G16: a policy's document: its command, permissive, its roles (n, RIDs)
    // in `trig`; its expressions its SQL's (CREATE POLICY's).
    Expected<ObjDoc> policy_doc(uint64_t schema, uint64_t rel, const Policy& pol, std::string sql)
    {
        ObjDoc o{.kind = "policy", .name = std::format("{}:{}", rel, pol.name), .schema = schema,
                 .tablespace = DefaultTablespaceOid, .refs = {schema, rel}, .sql = std::move(sql)};
        o.refs.insert(o.refs.end(), pol.refs.begin(), pol.refs.end());
        o.trig = {uint64_t(pol.cmd), pol.permissive, pol.roles.size()};
        o.trig.insert(o.trig.end(), pol.roles.begin(), pol.roles.end());
        LOGOS_TRY(o.def, storage_impl::copy_def(*pol.def));   // M3 Q4
        return o;
    }

    Expected<void> attach_policy(uint64_t oid, const ObjDoc& o)
    {
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "policy {}: its document", o.name); };
        if (o.refs.size() < 2 || o.trig.size() < 3 || o.trig.size() != 3 + o.trig[2]) return bad();
        auto t = wtable_of_rid(o.refs[1]);
        if (!t) return make_error(ErrorCode::CORRUPT_DATA, "policy {}: its table", o.name);
        Policy pol;
        pol.oid = oid;
        const auto colon = o.name.find(':');
        pol.name = colon == std::string::npos ? o.name : o.name.substr(colon + 1);
        pol.cmd = char(o.trig[0]);
        pol.permissive = o.trig[1];
        pol.roles.assign(o.trig.begin() + 3, o.trig.end());
        pol.refs.assign(o.refs.begin() + 2, o.refs.end());
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.size() != 1 || stmts[0]->kind != SK::policy || !AttachedRef(*stmts[0]).has_policy()) return bad();
        const PolicyDef d = AttachedRef(*stmts[0]).policy();   // M4 B5e1
        pol.using_ = d.using_text;
        pol.check = d.check_text;
        pol.using_expr = d.using_;
        pol.check_expr = d.check;
        // M3 Q4: its expressions made from the tree once all is loaded.
        if (!o.def) return make_error(ErrorCode::CORRUPT_DATA, "policy {}: its catalog object keeps no definition", o.name);
        LOGOS_TRY(auto c, storage_impl::copy_def(o.def));
        pol.def = std::make_shared<const lw::WritCtr>(std::move(c));
        auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
        t->policies.insert(at, std::move(pol));
        return {};
    }

    // The triggers of the table or view `key`, to be written; its schema and OID.
    std::vector<Trigger>* wtriggers(std::string_view key, uint64_t& schema, uint64_t& rel)
    {
        if (cat().tables.contains(key)) {
            auto t = wtable(key);
            schema = t->schema;
            rel = t->oid;
            return &t->triggers;
        }
        auto v = wcat().views.find(key);
        if (v == wcat().views.end()) return nullptr;
        schema = v->second.schema;
        rel = v->second.oid;
        return &v->second.triggers;
    }

    // A trigger's document onto its table (a load): its WHEN and arguments
    // from its CREATE TRIGGER.
    Expected<void> attach_trigger(uint64_t oid, const ObjDoc& o)
    {
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "trigger {}: its document", o.name); };
        if (o.refs.size() < 2 || o.trig.size() < 5 || o.trig.size() != 5 + o.trig[4]) return bad();
        auto t = wtable_of_rid(o.refs[1]);
        View* view = nullptr;
        if (!t) {
            for (auto& [k, v]: wcat().views) {
                if (v.oid == o.refs[1]) view = &v;
            }
        }
        if (!t && !view) return make_error(ErrorCode::CORRUPT_DATA, "trigger {}: its relation", o.name);
        Trigger tr;
        tr.oid = oid;
        const auto colon = o.name.find(':');
        tr.name = colon == std::string::npos ? o.name : o.name.substr(colon + 1);
        tr.fn = o.refs.size() > 2 ? o.refs[2] : 0;
        tr.timing = char(o.trig[0]);
        tr.events = uint8_t(o.trig[1]);
        tr.row = o.trig[2];
        tr.enabled = char(o.trig[3]);
        tr.parent = o.tgparent;   // P1c3
        for (size_t i = 0; i < o.trig[4]; i++) {
            tr.update_cols.push_back(int16_t(o.trig[5 + i]));
            if (t && column_at(*t, tr.update_cols.back()) < 0) return bad();
        }
        LOGOS_TRY(auto stmts, parse_sql(o.sql));
        if (stmts.size() != 1 || stmts[0]->kind != SK::create_trigger || !AttachedRef(*stmts[0]).has_trig()) return bad();
        const TriggerDef td = AttachedRef(*stmts[0]).trig();   // M4 B5e1
        tr.when = td.when_text;
        tr.when_expr = td.when;
        if (o.def && t) {
            // S5: WHEN by its tree, over the columns' names now.
            auto e = l3::ir::Expr::view(o.def.root_object());
            if (!e) return bad();
            LOGOS_TRY(tr.when_expr, l3::when_ast(*e, *t, &wcat()));
            LOGOS_TRY(tr.when, l3::stored_text(*tr.when_expr));
        }
        tr.args = td.args;
        if (o.refs.size() == 2) {
            // FTS2: a built-in trigger function's, by its name.
            tr.builtin = builtin_trigger_function(td.fn_schema, td.fn_name);
            if (!tr.builtin) return bad();
        }
        auto& trs = t ? t->triggers : view->triggers;
        auto at = std::ranges::lower_bound(trs, tr.name, {}, &Trigger::name);
        trs.insert(at, std::move(tr));
        return {};
    }

    std::shared_ptr<Table> wtable_of_rid(uint64_t rid)
    {
        for (auto& [k, t]: wcat().tables) {
            if (t->oid == rid) return wtable(k);
        }
        return nullptr;
    }

    // A foreign key's document onto its table (a load).
    Expected<void> attach_fkey(uint64_t oid, const ObjDoc& o)
    {
        auto bad = [&] { return make_error(ErrorCode::CORRUPT_DATA, "foreign key {}: its document", o.name); };
        if (o.refs.size() < 3 || o.fk.size() < 8) return bad();
        auto t = wtable_of_rid(o.refs[1]);
        std::shared_ptr<const Table> parent;
        for (const auto& [k, x]: wcat().tables) {
            if (x->oid == o.refs[2]) parent = x;
        }
        if (!t || !parent) return make_error(ErrorCode::CORRUPT_DATA, "foreign key {}: its tables", o.name);
        if (parent->oid == t->oid) parent = t;
        ForeignKey fk;
        fk.oid = oid;
        const auto colon = o.name.find(':');
        fk.name = colon == std::string::npos ? o.name : o.name.substr(colon + 1);
        fk.parent = o.refs[2];
        fk.match = char(o.fk[0]);
        fk.on_delete = char(o.fk[1]);
        fk.on_update = char(o.fk[2]);
        fk.deferrable = o.fk[3];
        fk.deferred = o.fk[4];
        fk.validated = o.fk[5] & 1;
        fk.enforced = !(o.fk[5] & 2);
        const size_t n = o.fk[6];
        if (o.fk.size() < 8 + 2 * n) return bad();
        for (size_t i = 0; i < n; i++) {
            fk.cols.push_back(int16_t(o.fk[7 + i]));
            fk.parent_cols.push_back(int16_t(o.fk[7 + n + i]));
            if (column_at(*t, fk.cols.back()) < 0 || column_at(*parent, fk.parent_cols.back()) < 0) return bad();
        }
        const size_t m = o.fk[7 + 2 * n];
        if (o.fk.size() != 8 + 2 * n + m) return bad();
        for (size_t i = 0; i < m; i++) fk.delete_set_cols.push_back(int16_t(o.fk[8 + 2 * n + i]));
        fk.sql = o.sql;
        fk.parent_fk = o.fkparent;   // P1c4
        apply_fkparts(fk, o.fkparts);
        t->fkeys.push_back(std::move(fk));
        return {};
    }

    Expected<ObjDoc> object(uint64_t oid)
    {
        std::vector<uint8_t> bytes;
        LOGOS_TRY(auto c, objs(oid));
        LOGOS_TRY(bool found, catch_as_error([&]{
            return c.objects->read(c.rid, [&](std::span<const uint8_t> row) { bytes.assign(row.begin(), row.end()); });
        }));
        if (!found) {
            return make_error(ErrorCode::CORRUPT_DATA, "no catalog object of OID {}", oid);
        }
        return decode(bytes);
    }

    // G7: a role's document fields: role_ints' (flags: super, inherit,
    // createrole, createdb, login, replication, bypassrls, a password, a valid
    // until; the connection limit + 1; the valid until), members (member,
    // grantor, admin | inherit << 1 | set << 2, OID).
    static std::vector<uint64_t> role_ints(const Role& r)
    {
        const uint64_t flags = uint64_t(r.super) | uint64_t(r.inherit) << 1 | uint64_t(r.createrole) << 2 | uint64_t(r.createdb) << 3
                             | uint64_t(r.login) << 4 | uint64_t(r.replication) << 5 | uint64_t(r.bypassrls) << 6
                             | uint64_t(r.password.has_value()) << 7 | uint64_t(r.valid_until.has_value()) << 8;
        return {flags, uint64_t(int64_t(r.connlimit) + 1), uint64_t(r.valid_until.value_or(0))};
    }

    static ObjDoc role_doc(const Role& r)
    {
        ObjDoc o{.kind = "role", .name = r.name};
        o.role = role_ints(r);
        o.password = r.password.value_or("");
        for (const auto& c: r.config) o.config += (o.config.empty() ? "" : "\n") + c;
        for (const auto& m: r.members) {
            o.members.insert(o.members.end(), {m.member, m.grantor, uint64_t(m.admin) | uint64_t(m.inherit) << 1 | uint64_t(m.set) << 2, m.pg_oid});
        }
        return o;
    }

    // CL5: a database's attributes as their document: the owner, the ACL in
    // the object's fields; flags (allow connections 1, template 2) and the
    // connection limit as `role`'s; the settings '\n' between, a role's
    // "<RID>\t" before.
    static ObjDoc dbattr_doc(const DbAttrs& a)
    {
        ObjDoc o{.kind = "dbattr", .name = std::to_string(a.datoid)};
        o.datoid = a.datoid;
        o.rolowner = a.owner;
        if (a.acl) doc_of_acl(o, *a.acl);
        o.role = {uint64_t(a.allowconn) | uint64_t(a.istemplate) << 1, uint64_t(int64_t(a.connlimit))};
        auto line = [&](std::string s) { o.config += (o.config.empty() ? "" : "\n") + s; };
        for (const auto& c: a.config) line(c);
        for (const auto& [r, cs]: a.role_config) {
            for (const auto& c: cs) line(std::format("{}\t{}", r, c));
        }
        return o;
    }

    static Expected<DbAttrsP> dbattr_of_doc(uint64_t rid, const ObjDoc& o)
    {
        if (o.role.size() != 2) return make_error(ErrorCode::CORRUPT_DATA, "database attributes {}: their fields", o.name);
        auto a = std::make_shared<DbAttrs>();
        a->rid = rid;
        a->datoid = o.datoid;
        a->owner = o.rolowner;
        a->acl = acl_of_doc(o);
        a->allowconn = o.role[0] & 1;
        a->istemplate = o.role[0] & 2;
        a->connlimit = int32_t(int64_t(o.role[1]));
        std::string_view s = o.config;
        while (!s.empty()) {
            const auto nl = s.find('\n');
            std::string_view l = s.substr(0, nl);
            s = nl == s.npos ? std::string_view{} : s.substr(nl + 1);
            if (const auto tab = l.find('\t'); tab != l.npos) {
                uint64_t r = 0;
                std::from_chars(l.data(), l.data() + tab, r);
                a->role_config[r].emplace_back(l.substr(tab + 1));
            }
            else {
                a->config.emplace_back(l);
            }
        }
        return DbAttrsP(std::move(a));
    }

    static Expected<RoleP> role_of_doc(uint64_t rid, const ObjDoc& o)
    {
        if (o.role.size() < 3 || o.members.size() % 4) return make_error(ErrorCode::CORRUPT_DATA, "role {}: its attributes", o.name);
        auto r = std::make_shared<Role>();
        r->name = o.name;
        r->oid = rid;
        const uint64_t f = o.role[0];
        r->super = f & 1;
        r->inherit = f & 2;
        r->createrole = f & 4;
        r->createdb = f & 8;
        r->login = f & 16;
        r->replication = f & 32;
        r->bypassrls = f & 64;
        if (f & 128) r->password = o.password;
        r->connlimit = int32_t(int64_t(o.role[1]) - 1);
        if (f & 256) r->valid_until = int64_t(o.role[2]);
        for (size_t at = 0; at < o.config.size();) {
            const auto nl = o.config.find('\n', at);
            r->config.push_back(o.config.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
            at = nl == std::string::npos ? o.config.size() : nl + 1;
        }
        for (size_t i = 0; i < o.members.size(); i += 4) {
            Role::Member m;
            m.member = o.members[i];
            m.grantor = o.members[i + 1];
            m.admin = o.members[i + 2] & 1;
            m.inherit = o.members[i + 2] & 2;
            m.set = o.members[i + 2] & 4;
            m.pg_oid = uint32_t(o.members[i + 3]);
            r->members.push_back(m);
        }
        return RoleP(r);
    }

    // An object dropped: its document, its name, its references' reverse entries.
    Expected<void> remove_object(uint64_t oid)
    {
        LOGOS_TRY(auto o, object(oid));
        LOGOS_TRY(auto c, wobjs(oid));
        LOGOS_TRY_VOID(put_derived(oid, &o, nullptr));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.objects->remove(c.rid); }));
        if (rec && !temp_id(oid)) rec->no_document(oid);
        wcat().owners.erase(oid);
        wcat().acls.erase(oid);
        wcat().comments.erase(oid);
        if (auto it = wcat().pg_of.find(oid); it != wcat().pg_of.end()) {
            wcat().rid_of.erase(it->second);
            wcat().pg_of.erase(it);
        }
        return {};
    }

    // PostgreSQL's OIDs (docs/sql-pg-compat-design.md, P4): 32 bits, apart
    // from the RIDs; the next after the last given, wrapping around past 2^32
    // to FirstNormalOid, the OIDs in use skipped (PostgreSQL's GetNewOid).
    // A document's keys: (kind, name, OID).
    static Expected<std::vector<std::tuple<char, std::string, uint32_t>>> keys_of(const ObjDoc& o)
    {
        std::vector<std::tuple<char, std::string, uint32_t>> r;
        size_t at = 0;
        for (size_t i = 0; i + 1 < o.keys.size(); i += 2) {
            const size_t colon = o.key_names.find(':', at);
            if (colon == std::string::npos) return make_error(ErrorCode::CORRUPT_DATA, "object {}: its keys' names", o.name);
            size_t len = 0;
            for (size_t j = at; j < colon; j++) len = len * 10 + size_t(o.key_names[j] - '0');
            if (colon + 1 + len > o.key_names.size()) return make_error(ErrorCode::CORRUPT_DATA, "object {}: its keys' names", o.name);
            r.emplace_back(char(o.keys[i]), o.key_names.substr(colon + 1, len), uint32_t(o.keys[i + 1]));
            at = colon + 1 + len;
        }
        return r;
    }

    // The keys a relation has (catalog_relations.cpp names them so): its row
    // type and array type; a table's unique keys' constraints (and index, when
    // no index object is), CHECKs, NOT NULLs, defaults.
    // In the order PostgreSQL makes them (their OIDs order what depends on an object, S9b).
    std::vector<std::pair<char, std::string>> wanted_keys(const Table* t, const UserType* u = nullptr)
    {
        std::vector<std::pair<char, std::string>> r{{'a', ""}, {'t', ""}};
        if (u && u->kind == 'r') {
            // G14: a range's multirange type and its array's ('M' < 'a' < 'm' < 't').
            r = {{'M', ""}, {'a', ""}, {'m', ""}, {'t', ""}};
        }
        if (u && u->kind == 'd') {   // S9b: a domain's constraints
            if (u->not_null) r.emplace_back('n', u->name + "_not_null");
            for (const auto& k: u->checks) r.emplace_back('c', k.name);
        }
        if (!t) return r;
        for (size_t i = 0; i < t->cols.size(); i++) {
            // An identity's: none (SQ3); a generated column's expression's (G4).
            if ((t->cols[i].default_ && !t->cols[i].identity) || t->cols[i].generated) r.emplace_back('d', t->cols[i].name);
        }
        for (const auto& k: t->checks) r.emplace_back('c', k.name);
        std::vector<bool> nn(t->cols.size());
        for (size_t i = 0; i < t->cols.size(); i++) nn[i] = t->cols[i].not_null;
        for (const auto& u: t->uniques) {
            if (!u.primary) continue;
            for (int col: u.cols) nn[size_t(col)] = true;
        }
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (nn[i]) r.emplace_back('n', t->cols[i].nn_name.empty() ? std::format("{}_{}_not_null", t->name, t->cols[i].name) : t->cols[i].nn_name);
        }
        for (const auto& u: t->uniques) {
            r.emplace_back('c', u.name);
            if (!wcat().indexes.contains(rel_key(t->schema, u.name))) r.emplace_back('i', u.name);
        }
        return r;
    }

    // The OIDs of the relation's keys, as the catalog has them, to its document.
    Expected<void> write_keys(uint64_t rid)
    {
        LOGOS_TRY(auto o, object(rid));
        o.keys.clear();
        o.key_names.clear();
        const auto& all = cat().key_oids;
        for (auto it = all.lower_bound({rid, '\0', std::string()}); it != all.end() && std::get<0>(it->first) == rid; ++it) {
            const auto& name = std::get<2>(it->first);
            o.keys.push_back(uint64_t(uint8_t(std::get<1>(it->first))));
            o.keys.push_back(it->second);
            o.key_names += std::format("{}:{}", name.size(), name);
        }
        LOGOS_TRY(auto bytes, encode(o));
        return obj_update(rid, bytes);
    }

    // Before a commit that changed the catalog: every relation's keys given
    // OIDs (kept for the keys it had), written to its document; a dropped
    // one's forgotten.
    Expected<void> assign_keys()
    {
        auto& c = wcat();
        std::set<uint64_t> live;
        auto one = [&](uint64_t rid, const Table* t, const UserType* u = nullptr) -> Expected<void> {
            live.insert(rid);
            const auto made = wanted_keys(t, u);
            // Sorted: compared with the catalog's, in its order (S-R3).
            auto want = made;
            std::ranges::sort(want);
            want.erase(std::unique(want.begin(), want.end()), want.end());
            auto lo = c.key_oids.lower_bound({rid, '\0', std::string()});
            std::vector<std::pair<char, std::string>> have;
            for (auto it = lo; it != c.key_oids.end() && std::get<0>(it->first) == rid; ++it) {
                have.emplace_back(std::get<1>(it->first), std::get<2>(it->first));
            }
            if (have == want) return {};
            std::map<std::pair<char, std::string>, uint32_t> next;
            for (auto it = lo; it != c.key_oids.end() && std::get<0>(it->first) == rid;) {
                std::pair<char, std::string> k{std::get<1>(it->first), std::get<2>(it->first)};
                if (std::ranges::binary_search(want, k)) next.emplace(std::move(k), it->second);
                else c.key_oid_set.erase(it->second);
                it = c.key_oids.erase(it);
            }
            for (const auto& k: made) {
                if (next.contains(k)) continue;
                LOGOS_TRY(uint32_t pg, alloc_pg_oid(temp_id(rid)));
                c.key_oid_set.insert(pg);
                next.emplace(k, pg);
            }
            for (const auto& [k, pg]: next) c.key_oids[{rid, k.first, k.second}] = pg;
            return write_keys(rid);
        };
        for (const auto& [k, t]: c.tables) {
            LOGOS_TRY_VOID(one(t->oid, t.get()));
        }
        for (const auto& [k, v]: c.views) {
            LOGOS_TRY_VOID(one(v.oid, nullptr));
        }
        for (const auto& [k, u]: c.types) {   // G3: its array type's
            LOGOS_TRY_VOID(one(u->oid, nullptr, u.get()));
        }
        for (auto it = c.key_oids.begin(); it != c.key_oids.end();) {
            if (live.contains(std::get<0>(it->first))) { ++it; continue; }
            c.key_oid_set.erase(it->second);
            it = c.key_oids.erase(it);
        }
        // The OID counter (S-R9): the database object's (RID 1), when the
        // database is written (T-R1: a statement of temporary relations only
        // has no writer of it; their OIDs are the session's range, not the
        // counter, and a catalog read again after a ROLLBACK has a counter
        // the object of a new database does not keep yet).
        if (c.next_pg != c.written_next_pg && writing()) {
            LOGOS_TRY(auto o, object(1));
            o.next_oid = c.next_pg;
            LOGOS_TRY(auto bytes, encode(o));
            LOGOS_TRY_VOID(obj_update(DatabaseOid, bytes));
            c.written_next_pg = c.next_pg;
        }
#ifndef NDEBUG
        for (const bool tmp: {false, true}) {
            if (!(tmp ? twriting() : writing())) continue;
            LOGOS_TRY(const auto diff, derived_diff(tmp));
            if (!diff.empty()) terminate(diff.c_str());
        }
#endif
        return {};
    }

    // RD2 (docs/replication-ddl-design.md): what `Names` and `Depends` have that the
    // objects' documents do not give, or lack; empty: they follow from the documents.
    // The database's, or the session store's (`tmp`). Of a large catalog not each time:
    // DerivedChecked objects are looked at for each call, on average.
    static constexpr uint64_t DerivedChecked = 500;
    uint64_t derived_due[2]{};
    Expected<std::string> derived_diff(bool tmp);

    Expected<uint32_t> alloc_pg_oid(bool tmp = false)
    {
        std::lock_guard lock(key_mutex);
        if (tmp) {
            // The session's range (SS-2): the database's counter is far below it.
            auto* s = ts();
            for (uint32_t tries = 0; s && tries < s->pg_end - s->pg_first; tries++) {
                const uint32_t o = s->next_pg;
                s->next_pg = s->next_pg + 1 == s->pg_end ? s->pg_first : s->next_pg + 1;
                if (!wcat().rid_of.contains(o) && !key_of.contains(o) && !wcat().key_oid_set.contains(o)) return o;
            }
            return sql_error("54000", "no OID is free for the session's temporary objects");
        }
        for (uint64_t tries = 0; tries < (uint64_t(1) << 32); tries++) {
            const uint32_t o = wcat().next_pg;
            wcat().next_pg = wcat().next_pg == UINT32_MAX ? FirstNormalOid : wcat().next_pg + 1;
            if (o >= FirstNormalOid && !wcat().rid_of.contains(o) && !key_of.contains(o) && !wcat().key_oid_set.contains(o)) return o;
        }
        return sql_error("54000", std::format("no OID is free: {} objects", (uint64_t(1) << 32) - FirstNormalOid));
    }

    void name_pg_oid(uint64_t rid, uint32_t pg)
    {
        wcat().pg_of[rid] = pg;
        wcat().rid_of[pg] = rid;
    }

    // The containers an object's document records: the next number after them.
    void saw_containers(const ObjDoc& o)
    {
        for (uint64_t c: o.containers) {
            wcat().next_ctr = std::max(wcat().next_ctr, c + 1);
        }
    }

    // The catalog from the snapshot's container; of `only`: these objects as they are now, the rest of the draft as it is
    // (none of them is what one that stays was made of).
    using ObjDocs = std::map<uint64_t, ObjDoc>;
    Expected<void> load(ObjDocs* only = nullptr);
    // The objects out of the draft, before they are read again.
    void forget(const ObjDocs& objs);
};
namespace storage_impl {

SWMRParams store_params(SWMRParams p = {});
}   // namespace storage_impl

bool store_no_sync_points() noexcept;
bool store_no_sync() noexcept;
// S3, S4 (docs/sql-stored-expressions-design.md): an index's, a table's, a domain's
// definition as its object keeps it (databases.cpp, catalog.cpp).
Expected<lw::WritCtr> index_def_of(const Index& ix, const Table& t, const Catalog& c);
Expected<lw::WritCtr> table_def_of(const Table& t, const Catalog& c);
Expected<lw::WritCtr> domain_def_of(const UserType& u, const Catalog& c);
namespace storage_impl {

void finish_resets(Storage::Impl& m);
int32_t describe_type(const UserType& u, uint32_t oid, uint32_t array_oid, std::string_view schema_name,
                      uint32_t mr_oid = 0, uint32_t mr_array_oid = 0, std::string_view mr_schema_name = {});
bool retype(SqlType& t, TypeId kind, int32_t from, int32_t to) noexcept;
// S4b (docs/sql-stored-expressions-design.md): the definitions of the tables, indexes
// and domains before a rename of an object their expressions may name by RID; after it,
// those whose expressions read otherwise made again from them, their objects written
// (their SQL stale).
struct DefsBefore {
    struct Def {
        uint64_t rid;
        lw::WritCtr def;
        std::vector<std::string> texts;   // l3::expression_texts before
    };
    std::vector<Def> tables, indexes, domains;
    // S8: the triggers' WHEN: the trigger's RID, its table's.
    struct When {
        uint64_t rid, table;
        lw::WritCtr def;
    };
    std::vector<When> whens;
    // S9: the functions' arguments' DEFAULTs.
    struct Defaults {
        uint64_t rid;
        lw::WritCtr def;
    };
    std::vector<Defaults> functions;
};
// `only`: of the objects of these RIDs (null: all).
DefsBefore defs_before(const Catalog& c, const std::set<uint64_t>* only = nullptr);
// S10: the functions' arguments and results of a type described anew (`retyped` a type's
// change; whether it is one), and of the row type of the table `row` (0: none).
void retype_functions(Catalog& c, const std::function<bool (SqlType&)>& retyped, uint64_t row = 0);
Expected<void> reread_dependents(Storage::Impl& m, const DefsBefore& b);
// M3 Q3: each view with a tree, its query made from the tree and its text's query
// printed from it (the names now); written where the text changed.
// `only`: the definitions of these RIDs, but those that cannot be read (null: all).
Expected<void> reread_views(Storage::Impl& m, const std::set<uint64_t>* only = nullptr);
// A tree copied into a document of its own (declared above).
// ---- transactions.cpp

void finish_resets(Storage::Impl& m);
// ---- cluster.cpp

// Tests' crash points of a two-phase commit (Database::set_two_phase_hook).
inline std::function<void (int)> two_phase_hook;
size_t catalog_role_references(const Storage::Shared& sh, uint64_t rid);
size_t catalog_role_references(const Storage::Shared& sh, uint64_t rid);
// ---- databases.cpp

// A nextval's step from a state (its value, or 2200H), PostgreSQL's.
template <typename State>
Expected<int64_t> advance(const Sequence& q, State& st)
{
    int64_t v;
    if (!st.called) {
        v = st.last;
    }
    else if (q.increment > 0) {
        if (__builtin_add_overflow(st.last, q.increment, &v) || v > q.max) {
            if (!q.cycle) {
                return sql_error("2200H", std::format("nextval: reached maximum value of sequence \"{}\" ({})", q.name, q.max));
            }
            v = q.min;
        }
    }
    else {
        if (__builtin_add_overflow(st.last, q.increment, &v) || v < q.min) {
            if (!q.cycle) {
                return sql_error("2200H", std::format("nextval: reached minimum value of sequence \"{}\" ({})", q.name, q.min));
            }
            v = q.max;
        }
    }
    st.last = v;
    st.called = true;
    return v;
}
std::string quote_ident(std::string_view name);
}   // namespace storage_impl

std::string expr_sql_text(ExprRef e);   // catalog_relations.cpp
std::string expr_sql_pretty(ExprRef e);
std::string index_key_names(const Index& ix, const Table& t);
namespace storage_impl {

// The table references of a query that name relations (not CTEs, not functions).
void table_refs_of(QueryRef q, std::vector<RangeRef>& out, std::vector<std::string>& ctes);
std::string quote_ident(std::string_view name);

}   // namespace storage_impl

std::string rel_key(uint64_t schema, std::string_view name);
uint64_t key_schema(std::string_view key) noexcept;
// ---- inspection.cpp

const PredefinedRole* predefined_role(std::string_view name) noexcept;
const PredefinedRole* predefined_role_of_oid(uint32_t oid) noexcept;
}   // namespace memoria::sql

