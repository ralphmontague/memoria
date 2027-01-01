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

// The table model (docs/sql-architecture-design.md, M1): the cluster's system database (docs/msqld-cluster-design.md, CL3).

#include "internal.hpp"

namespace memoria::sql {

// ---- CL3: the cluster's system database (docs/msqld-cluster-design.md, C2, C3)

Expected<void> Storage::set_cluster(const Storage& cluster)
{
    if (explicit_ || cluster.explicit_ || impl_->open()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a cluster is set outside a transaction");
    }
    // The system database is prepared in two phases (an OLTP store's); a
    // database in a memory store commits after it (no durable decision).
    if (!cluster.impl_->sh->oltp) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "a cluster's system database is an OLTP store");
    }
    if (cluster.impl_->cl) return make_error(ErrorCode::INVALID_ARGUMENT, "a cluster's system database has no cluster of its own");
    {
        // H-R15: a database of another store with this one's OID (files made
        // alone have OID 5): the cluster keeps the databases' attributes by OID,
        // so the two had one owner, one ACL (CONNECT), one ALLOW_CONNECTIONS.
        // This one gets a new OID. A server numbers its databases itself (msqld's
        // L3, before they join).
        auto& csh = *cluster.impl_->sh;
        std::vector<std::shared_ptr<Shared>> others;
        if (!csh.runner) {
            std::lock_guard lk(csh.joined_mutex);
            for (const auto& w: csh.joined) {
                if (auto x = w.lock(); x && x->host != impl_->sh->host) others.push_back(std::move(x));
            }
        }
        auto oid_of = [](const Shared& x) -> uint32_t {
            auto c = x.catalog.load();
            return c && c->database_oid ? c->database_oid : 5;
        };
        const uint32_t mine = catalog().database_oid();
        if (std::ranges::any_of(others, [&](const auto& x) { return oid_of(*x) == mine; })) {
            uint32_t next = 16384;   // PostgreSQL's FirstNormalObjectId
            for (const auto& x: others) next = std::max(next, oid_of(*x) + 1);
            for (const auto& [d, a]: cluster.impl_->cat().dbattrs) next = std::max(next, d + 1);
            LOGOS_TRY_VOID(set_database_oid(next));
            std::fprintf(stderr, "memoria: database %s had the OID %u of another of its cluster, now %u\n",
                         std::filesystem::path(impl_->sh->path).stem().c_str(), mine, next);
        }
    }
    impl_->cl = cluster.session();
    impl_->sc.cluster = &impl_->cl->catalog();
    impl_->cl->set_lock_timeout(impl_->lock_timeout, impl_->stmt_timeout);
    {
        auto& csh = *cluster.impl_->sh;
        std::lock_guard lk(csh.joined_mutex);
        std::erase_if(csh.joined, [&](const auto& w) { return w.expired() || w.lock() == impl_->sh; });
        csh.joined.push_back(impl_->sh);
    }
    impl_->bump(catalog_->version);
    return {};
}


Expected<std::unique_ptr<Storage>> Storage::open_cluster(std::string path, std::function<bool (const UUID&)> decided)
{
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return create(std::move(path), false, StoreKind::oltp);
    static std::once_flag init;
    std::call_once(init, []{ InitMemoriaExplicit(); });
    LOGOS_TRY(bool is_oltp, catch_as_error([&]{ return is_oltp_store(U8String(path)); }));
    if (!is_oltp) return make_error(ErrorCode::INVALID_ARGUMENT, "{} is damaged, or no system database", path);
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Storage::Shared::make()); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
    auto& m = *s->impl_;
    m.sh->path = std::move(path);
    bool kept = false;   // a head in doubt kept: its mark cleared below
    LOGOS_TRY_VOID(catch_as_error([&]{
        SWMRParams params;
        if (decided) {
            params.resolve_in_doubt([&kept, fn = std::move(decided)](const UUID& mark) {
                kept = fn(mark);
                return kept;
            });
        }
        m.sh->oltp = open_oltp_store(U8String(m.sh->path), store_params(params));
        m.sh->oltp->set_async(false);
        m.sh->hub = m.sh->oltp->reader_hub();
        m.sh->fiber_waits = true;
        m.sh->durable_view = m.sh->open_head();
    }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "{} is a Memoria store with no SQL catalog", m.sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->catalog_->version);
    if (kept) {
        // C3's step 4 after a crash: an empty consistency point over the
        // kept head, the mark gone (the next open asks nothing).
        LOGOS_TRY_VOID(s->begin());
        auto w = [&]() -> Expected<void> {
            LOGOS_TRY_VOID(s->writing());
            return catch_as_error([&]{ store::internal::commit(m.owriter, ConsistencyPoint::YES); });
        }();
        (void)s->rollback();
        LOGOS_TRY_VOID(std::move(w));
    }
    return std::move(s);
}   // namespace storage_impl

void Storage::set_two_phase_hook(std::function<void (int step)> fn)
{
    two_phase_hook = std::move(fn);
}


// The cluster's session in the transaction, its writer taken (a role
// statement's write): it waits for another session's role statements as a
// database's writer does (lock_timeout).
Expected<void> Storage::on_cluster(const std::function<Expected<void> ()>& fn)
{
    Storage& c = *impl_->cl;
    auto& run = c.impl_->sh->runner;
    if (!run || c.impl_->on_home()) return fn();
    std::optional<Expected<void>> r;
    run([&] {
        c.adopt_writers();
        r = fn();
    });
    if (!r) return make_error(ErrorCode::INVALID_ARGUMENT, "the cluster's operation did not run");
    return std::move(*r);
}

Expected<void> Storage::lock_roles()
{
    if (!impl_->cl) return {};
    return on_cluster([&]() -> Expected<void> {
        LOGOS_TRY(Storage* c, cluster_writing());
        (void)c;
        impl_->cl_writes--;   // a hold, not a write (a savepoint's check)
        return {};
    });
}

namespace storage_impl { Storage::WaitHooks cluster_hooks(const Storage::WaitHooks& h); }

Expected<void> Storage::start_on_cluster()
{
    auto& m = *impl_;
    if (!m.cl || m.cl->explicit_) return {};
    LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
        Storage& c = *m.cl;
        c.impl_->interrupt = m.interrupt;
        c.impl_->hooks = cluster_hooks(m.hooks);
        auto r = c.begin(true);
        if (!r) (void)c.end_statement_local(false, false);   // no old view is left to the next one
        return r;
    }));
    m.bump(catalog_->version);
    return {};
}

void Storage::set_cluster_runner(std::function<void (const std::function<void ()>&)> run)
{
    impl_->sh->runner = std::move(run);
}

Expected<void> Storage::set_cluster_superuser(std::string name)
{
    if (in_transaction()) return make_error(ErrorCode::INVALID_ARGUMENT, "the cluster's superuser is set outside a transaction");
    LOGOS_TRY_VOID(begin_statement(true));
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        auto& m = *impl_;
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.superuser = name;
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().superuser = std::move(name);
        catalog_->version++;
        return {};
    }();
    LOGOS_TRY_VOID(end_statement(bool(r)));
    return r;
}




   // namespace storage_impl

size_t Storage::role_references(uint64_t rid) const
{
    return catalog_role_references(*impl_->sh, rid);
}

std::vector<uint32_t> Storage::databases_with_attrs() const
{
    std::vector<uint32_t> r;
    if (const auto c = impl_->sh->catalog.load()) for (const auto& [oid, a]: c->dbattrs) r.push_back(oid);
    return r;
}

namespace storage_impl {

size_t catalog_role_references(const Storage::Shared& sh, uint64_t rid)
{
    auto c = sh.catalog.load();
    if (!c) return 0;
    std::unordered_set<uint64_t> objs;
    for (const auto& [o, owner]: c->owners) {
        if (owner == rid) objs.insert(o);
    }
    auto names = [&](const std::vector<AclItem>& v) {
        return std::ranges::any_of(v, [&](const AclItem& a) { return a.grantee == rid || a.grantor == rid; });
    };
    for (const auto& [o, acl]: c->acls) {
        if (!acl) continue;
        bool hit = acl->obj && names(*acl->obj);
        for (const auto& [n, v]: acl->cols) hit = hit || names(v);
        if (hit) objs.insert(o);
    }
    size_t n = objs.size();
    for (const auto& d: c->default_acls) {
        if (d.role == rid || names(d.items)) n++;
    }
    for (const auto& [k, t]: c->tables) {
        for (const auto& p: t->policies) {
            if (std::ranges::find(p.roles, rid) != p.roles.end()) n++;
        }
    }
    return n;
}
// CC2: the cluster's writer is held by sessions of other databases (other
// registries' entries): a wait for it shows in pg_stat_activity and makes
// no edge of this database's graph.
Storage::WaitHooks cluster_hooks(const Storage::WaitHooks& h)
{
    Storage::WaitHooks c;
    if (h.waiting) c.waiting = [f = h.waiting](bool on, const void*) { f(on, nullptr); };
    c.tag = h.tag;
    return c;
}
}   // namespace storage_impl

Expected<Storage*> Storage::cluster_writing()
{
    auto& m = *impl_;
    Storage& c = *m.cl;
    if (!c.explicit_) {
        // The cluster's transaction follows this one's: begun now, ended by
        // this one's end (end_with_cluster).
        c.impl_->interrupt = m.interrupt;
        c.impl_->hooks = cluster_hooks(m.hooks);
        LOGOS_TRY_VOID(c.begin());
    }
    if (!c.impl_->writing()) {
        LOGOS_TRY_VOID(c.writing());
    }
    m.cl_writes++;
    return &c;
}
namespace storage_impl {

// The roles a catalog refers to (owners, ACL items, default privileges,
// policies): the bootstrap superuser (0) and PUBLIC not among them.
void role_refs(const Catalog& c, std::unordered_set<uint64_t>& out)
{
    auto add = [&](uint64_t r) { if (r && r != AclPublic) out.insert(r); };
    for (const auto& [rid, owner]: c.owners) add(owner);
    auto items = [&](const std::vector<AclItem>& v) { for (const auto& a: v) { add(a.grantee); add(a.grantor); } };
    for (const auto& [rid, acl]: c.acls) {
        if (!acl) continue;
        if (acl->obj) items(*acl->obj);
        for (const auto& [n, v]: acl->cols) items(v);
    }
    for (const auto& d: c.default_acls) {
        add(d.role);
        items(d.items);
    }
    for (const auto& [k, t]: c.tables) {
        for (const auto& p: t->policies) for (uint64_t r: p.roles) add(r);
    }
}
}   // namespace storage_impl

// C3: a commit that newly refers to a role checks that the role is in the
// cluster's last commit, holding the cluster's writer through its own commit
// (a DROP ROLE holds it through its checks and commit): no reference
// outlives its role.
Expected<void> Storage::check_new_role_refs()
{
    auto& m = *impl_;
    if (!m.draft_ || !m.pub_) return {};
    std::unordered_set<uint64_t> now, before;
    role_refs(*m.draft_, now);
    if (now.empty()) return {};
    role_refs(*m.pub_, before);
    bool fresh = false;
    for (uint64_t r: now) {
        if (!before.contains(r)) { fresh = true; break; }
    }
    if (!fresh) return {};
    Storage& c = *m.cl;
    if (!c.explicit_) {
        c.impl_->interrupt = m.interrupt;
        c.impl_->hooks = cluster_hooks(m.hooks);
        LOGOS_TRY_VOID(c.begin());
    }
    if (!c.impl_->writing()) {
        LOGOS_TRY_VOID(c.writing());
    }
    for (uint64_t r: now) {
        if (before.contains(r)) continue;
        if (!c.catalog().role_by_rid(r)) {
            return role_dropped(r);
        }
    }
    return {};
}

Expected<void> Storage::end_statement(bool ok, bool wrote)
{
    // X2: a transaction's exported snapshots end with it.
    if (!explicit_) impl_->drop_exports();
    auto r = MMA_UNLIKELY(bool(impl_->cl)) && !explicit_ ? end_with_cluster(ok, wrote) : end_statement_local(ok, wrote);
    // A transaction's end: what its writer saw is published (a commit's own
    // wait covers it; a rollback, an error's end wait here).
    if (!explicit_ && impl_->writer_seen) {
        auto w = impl_->see_durable(ok);
        if (r && !w) return w;
    }
    return r;
}

// C3: the transaction's end with a cluster: this database's alone, the
// cluster's alone, or both in two phases (the cluster prepared, this
// database's commit recording the decision, the cluster's commit).
Expected<void> Storage::end_with_cluster(bool ok, bool wrote)
{
    auto& m = *impl_;
    Storage& c = *m.cl;
    auto& cm = *c.impl_;
    m.cl_sps.clear();
    m.cl_writes = 0;
    m.cl_mark = UUID();
    // A role statement takes this database's writer (a DDL statement's) and
    // may write nothing here: with the cluster written, the transaction's
    // own writes of this store (write_on's) decide.
    const bool db_writes = m.writing() && (m.db_writes > 0 || m.seq_changed);
    m.db_writes = 0;
    // The cluster's transaction ended (on its thread, CL4).
    auto cl_rollback = [&] {
        if (!c.explicit_) return;
        auto r = on_cluster([&]() -> Expected<void> {
            if (cm.owriter && !cm.owriter->is_active() && !cm.owriter->is_committed()) {
                // A prepared writer: rolled back (its header slot invalidated, CL2).
                auto rb = catch_as_error([&]{ store::internal::rollback(cm.owriter); });
                (void)rb;
            }
            cm.tp_prepared = false;
            return c.rollback();
        });
        (void)r;
    };
    // Another session's commit of roles: the next statement binds again.
    auto refresh_cluster = [&]{
        if (c.explicit_ || cm.open()) return;
        if (cm.sh->catalog.load() == cm.pub_) return;
        cm.restore_committed();
        c.catalog_->version++;
        cm.committed_version = c.catalog_->version;
        m.bump(catalog_->version);
    };
    auto check_refs = [&]() -> Expected<void> {
        if (!(ok && m.writing() && m.catalog_changed(catalog_->version)) || m.applying) return {};      // else the server that leads did it
        return on_cluster([&] { return check_new_role_refs(); });
    };
    if (!c.explicit_) {
        // No role statement: the commit's check of the roles it newly refers to.
        if (auto k = check_refs(); !k) {
            (void)end_statement_local(false, wrote);
            cl_rollback();
            return k;
        }
        auto r = end_statement_local(ok, wrote);
        cl_rollback();   // the check's writer let go (nothing written)
        refresh_cluster();
        return r;
    }
    const bool cwrote = cm.writing() && cm.catalog_changed(c.catalog_->version);
    if (cwrote && !db_writes && !m.twriting()) wrote = false;
    if (!ok || !cwrote) {
        auto r = end_statement_local(ok, wrote);
        cl_rollback();
        refresh_cluster();
        return r;
    }
    if (auto k = check_refs(); !k) {
        (void)end_statement_local(false, wrote);
        cl_rollback();
        refresh_cluster();
        return k;
    }
    auto cl_commit = [&] {
        return on_cluster([&] {
            c.mark_written();
            auto r = c.commit();
            cm.tp_prepared = false;
            return r;
        });
    };
    if (!db_writes || !m.is_oltp() || m.sh->branch != "main") {
        // The cluster's alone, then this database's (its temporary relations,
        // or a memory store's commit: no durable decision to record, so no
        // two phases; a crash loses a memory store's commits anyway; a
        // branch's: a resolver at the start reads the main branch's decision
        // only, so a branch other than main commits after the cluster).
        auto r = cl_commit();
        if (!r) {
            (void)end_statement_local(false, wrote);
            refresh_cluster();
            return r;
        }
        m.bump(catalog_->version);
        return end_statement_local(ok, wrote);
    }
    if (m.copied()) {
        // One entry of the group's log has both, so neither needs the two phases. All that can fail but for the disk comes before the first commit.
        auto r = on_cluster([&]() -> Expected<void> {
            if (cm.not_ours()) return cm.not_ours_error();
            LOGOS_TRY_VOID(cm.assign_keys());
            LOGOS_TRY_VOID(cm.tell_end());
            cm.tp_prepared = true;
            return {};
        });
        if (!r) {
            (void)end_statement_local(false, wrote);
            cl_rollback();
            refresh_cluster();
            return r;
        }
        bool tried = false;
        m.joint = [&] {
            tried = true;
            CommandSink& mine = *m.sh->sink;
            CommandSink& theirs = *cm.sh->sink;
            // All that touches `theirs` is done while the cluster's writer is this transaction's: another database's may have it right after the commit.
            const bool with = m.rec && cm.rec && cm.rec->told_any() && m.rec->committed_with(theirs);
            if (with) m.rec.reset();
            r = cl_commit();
            // It may be confirmed all the same, if its commit was made: then the group says so of both.
            if (!r && with) mine.take_back(to_string(r.error()));
        };
        auto here = end_statement_local(true, true);
        m.joint = {};
        if (!tried) cl_rollback();
        refresh_cluster();
        m.bump(catalog_->version);
        return here ? std::move(r) : std::move(here);
    }
    // Two phases. 1: the cluster prepared, its mark this database's OID and a
    // random half.
    const UUID mark(catalog().database_oid(), UUID::make_random().lo());
    auto p = on_cluster([&]() -> Expected<void> {
        if (cm.catalog_changed(c.catalog_->version)) {
            LOGOS_TRY_VOID(cm.assign_keys());
        }
        LOGOS_TRY_VOID(cm.tell_end());   // a prepared writer writes no more
        LOGOS_TRY_VOID(catch_as_error([&]{ store::internal::prepare_two_phase(cm.owriter, mark); }));
        cm.tp_prepared = true;
        return {};
    });
    if (!p) {
        (void)end_statement_local(false, wrote);
        cl_rollback();
        refresh_cluster();
        return p;
    }
    if (two_phase_hook) [[unlikely]] two_phase_hook(1);
    // 2: this database's commit, a consistency point recording the mark.
    auto rec = [&]() -> Expected<void> {
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.twophase = {mark.hi(), mark.lo()};
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().twophase = mark;
        return {};
    }();
    Expected<void> r = rec ? Expected<void>{} : Expected<void>(std::unexpected(std::move(rec.error())));
    if (r) {
        m.cl_mark = mark;
        r = end_statement_local(true, true);
        m.cl_mark = UUID();
    }
    else {
        (void)end_statement_local(false, wrote);
    }
    if (!r) {
        // Not decided: the cluster's prepared head rolled back.
        cl_rollback();
        refresh_cluster();
        return r;
    }
    if (two_phase_hook) [[unlikely]] two_phase_hook(2);
    // 3: the cluster's commit (its head published; no IO).
    auto k = cl_commit();
    m.bump(catalog_->version);
    if (!k) {
        // Decided (recorded here) but not published in this process: the
        // cluster's reopen keeps it. The server's state is behind its store's.
        return sql_error_detail("XX000", "the cluster's commit after its decision failed",
                                to_string(k.error()));
    }
    // 4: the mark cleared, an empty consistency point over it: a head in
    // doubt is a two-phase commit's window only (a clean close leaves none).
    // A failure leaves it to a reopen's resolution.
    auto clear = on_cluster([&]() -> Expected<void> {
        auto w = [&]() -> Expected<void> {
            LOGOS_TRY_VOID(c.begin());
            LOGOS_TRY_VOID(c.writing());
            return catch_as_error([&]{ store::internal::commit(cm.owriter, ConsistencyPoint::YES); });
        }();
        (void)c.rollback();
        return w;
    });
    (void)clear;
    return {};
}

std::vector<std::pair<std::string, size_t>> Storage::joined_role_references(uint64_t rid) const
{
    std::vector<std::pair<std::string, size_t>> r;
    if (!impl_->cl) return r;
    auto& csh = *impl_->cl->impl_->sh;
    std::vector<std::shared_ptr<Shared>> dbs;
    {
        std::lock_guard lk(csh.joined_mutex);
        std::erase_if(csh.joined, [](const auto& w) { return w.expired(); });
        for (const auto& w: csh.joined) {
            if (auto x = w.lock(); x && x != impl_->sh) dbs.push_back(std::move(x));
        }
    }
    for (const auto& x: dbs) {
        if (const size_t n = catalog_role_references(*x, rid)) {
            r.emplace_back(std::filesystem::path(x->path).stem().string(), n);
        }
    }
    std::ranges::sort(r);
    return r;
}

}   // namespace memoria::sql

