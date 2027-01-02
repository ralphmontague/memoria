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

// The table model (docs/sql-architecture-design.md, M1): statements and transactions.

#include "internal.hpp"

namespace memoria::sql {

// ---- statements and transactions

void Storage::tell(std::unique_ptr<CommandSink> to)
{
    if (!impl_->is_oltp() || impl_->rec) terminate("Storage::tell: not an OLTP store, or within a transaction");
    impl_->sh->sink = std::move(to);
}

// ---- a database that has copies on other servers (docs/msqld-copies-design.md)

namespace {
Storage::StoreHost::Copied& copied(Storage::Impl& m)
{
    if (!m.copied() || !m.on_home()) terminate("a database that has no copies, or another thread than its own");
    return *m.copied();
}
}

void Storage::set_point_shown_hook(std::function<void ()> fn)
{
    point_shown_hook = std::move(fn);
}

CopyRole Storage::copy_role() const noexcept { return impl_->copied() ? impl_->copied()->role.load() : CopyRole::alone; }
SWMRPlace Storage::last_place() const noexcept { return impl_->copied() ? impl_->copied()->place : SWMRPlace{}; }

SWMRPlace Storage::next_place() const noexcept
{
    const auto* c = impl_->copied();
    return c ? SWMRPlace{c->term, c->place.number + 1} : SWMRPlace{};
}

std::optional<SWMRPlace> Storage::place_before() const
{
    auto& c = copied(*impl_);
    if (!c.doubt) return std::nullopt;
    auto p = impl_->sh->oltp->open_confirmed();
    return p ? std::optional((*p)->place()) : std::nullopt;
}

bool Storage::doubt() const noexcept { return impl_->copied() && impl_->copied()->doubt; }

Expected<void> Storage::settle_doubt(bool confirmed)
{
    auto& m = *impl_;
    auto& c = copied(m);
    if (!c.doubt) return make_error(ErrorCode::CONFLICT, "the last commit of {} is known to be confirmed", m.sh->path);
    if (confirmed) {
        LOGOS_TRY_VOID(m.sh->oltp->confirm(m.sh->durable_view->snapshot_id()));
        c.doubt = false;
        c.on_disk = c.place;
        return m.show_head();
    }
    // The catalog was read from what is taken back.
    if (m.open() || explicit_) return make_error(ErrorCode::CONFLICT, "a transaction reads what is to be taken back");
    m.sh->durable_view.reset();
    LOGOS_TRY_VOID(m.sh->oltp->go_back());
    c.doubt = false;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->durable_view = m.sh->open_head(); }));
    c.place = m.sh->durable_view->place();
    LOGOS_TRY_VOID(m.open_view());
    auto r = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(r));
    m.keep_committed(catalog_->version);
    return {};
}

Expected<void> Storage::lead(uint64_t term, std::shared_ptr<const LeadProof> proof)
{
    auto& m = *impl_;
    auto& c = copied(m);
    if (c.waits) return make_error(ErrorCode::CONFLICT, "a COMMIT of the last lead has not ended yet");
    // A term is led once, but by a server that closed the database meanwhile and opened it again.
    if (c.doubt || c.leads() || !c.under.empty() || term < c.place.term || (term == c.place.term && c.term == term)) {
        return make_error(ErrorCode::CONFLICT, "{} can't be led in term {}: its last commit is {} of term {}{}", m.sh->path, term,
                          c.place.number, c.place.term, c.doubt ? ", and nobody knows whether it is confirmed" : "");
    }
    LOGOS_TRY_VOID(m.show_head());
    c.term = term;
    set_leader("");
    if (c.proof != proof) c.proof = std::move(proof);
    c.proves = c.proof ? term : 0;      // before the role: whoever finds that it leads finds this too
    c.role = CopyRole::leads;
    return {};
}

void Storage::agreed(uint64_t number)
{
    auto& c = copied(*impl_);
    c.agreed = std::max(c.agreed, SWMRPlace{c.term, number});
    std::lock_guard lk(impl_->sh->fiber_mutex);
    impl_->sh->fiber_cv.notify_all();
}

Expected<void> Storage::show_agreed()
{
    auto& m = *impl_;
    auto& c = copied(m);
    const uint64_t seq = c.agreed_seq(m.sh->durable);
    return seq > m.sh->durable && !m.sh->flushing ? m.wait_agreed(seq) : Expected<void>{};
}

void Storage::stop_leading()
{
    auto& c = copied(*impl_);
    if (c.leads()) c.sure = c.agreed_seq(impl_->sh->durable);
    c.role = CopyRole::waits;
    c.proves = 0;
    impl_->sh->changes->end_all(ChangesEar::End::led_elsewhere);
}

void Storage::abandon()
{
    auto& c = copied(*impl_);
    c.role = CopyRole::waits;
    c.proves = 0;
    c.sure = impl_->sh->durable;
    impl_->sh->changes->end_all(ChangesEar::End::led_elsewhere);
    std::lock_guard lk(impl_->sh->fiber_mutex);
    impl_->sh->fiber_cv.notify_all();
}

bool Storage::all_shown() const noexcept
{
    const auto* c = impl_->copied();
    return !c || c->agreed_seq(impl_->sh->durable) == impl_->sh->durable;
}

SWMRPlace Storage::shown_place() const noexcept { return impl_->sh->durable_view ? impl_->sh->durable_view->place() : SWMRPlace{}; }
SWMRPlace Storage::on_disk_place() const noexcept { return impl_->copied() ? impl_->copied()->on_disk : SWMRPlace{}; }

bool Storage::commits_wait() const noexcept { return impl_->copied() && impl_->copied()->waits; }

Expected<void> Storage::still_writes()
{
    auto& m = *impl_;
    if (const auto* c = m.copied(); c && !c->leads()) {
        return sql_error("40001", "the transaction was rolled back: this server does not lead the group any more");
    }
    if (m.interrupt && m.interrupt->requested()) {
        m.interrupt->clear();
        return sql_error("57014", "canceling statement due to user request");
    }
    return {};
}

void Storage::set_leader(std::string who)
{
    auto& c = copied(*impl_);
    const std::lock_guard lk(c.leader_mutex);
    c.leader = std::move(who);
}

bool Storage::stands_by() const noexcept
{
    const auto r = copy_role();
    return r != CopyRole::alone && r != CopyRole::leads;
}

bool Storage::reads_as_standby() const noexcept
{
    const auto& m = *impl_;
    return stands_by() || (m.oview && !m.owriter && !m.view_term && m.term_to_prove());
}

Unexpected Storage::standby_error(std::string_view what) const { return impl_->not_ours_error(what); }

bool Storage::can_go_back() const { return !impl_->sh->flushing && !writers_busy(); }

Expected<void> Storage::go_back()
{
    auto& m = *impl_;
    auto& c = copied(m);
    if (c.leads() || c.doubt || !can_go_back()) {
        return make_error(ErrorCode::CONFLICT, "commits can't be taken back while the server leads, or somebody writes");
    }
    if (!c.under.empty()) {
        m.sh->flushing = true;   // no point is made by who waits
        auto r = [&]() -> Expected<void> {
            for (const auto& x: c.under) {
                if (x.seq == c.sure) { LOGOS_TRY_VOID(m.sh->oltp->confirm(x.id)); }
            }
            StackSuspend suspend;
            LOGOS_TRY(const bool any, m.sh->oltp->go_back());
            (void)any;
            return {};
        }();
        m.sh->flushing = false;
        LOGOS_TRY_VOID(std::move(r));
        c.under.clear();
        m.look_at_point();
        m.sh->changes->taken_back(c.sure);
        LOGOS_TRY_VOID(m.show_head());
        c.place = m.sh->durable_view->place();
    }
    m.sh->keeper.reset();   // the views' circuit has what was taken back
    return {};
}

std::string Storage::writers_refused() const
{
    const auto& sh = *impl_->sh;
    std::string why = sh.oltp ? sh.oltp->writers_refused() : sh.swmr ? sh.swmr->writers_refused() : std::string();
    if (const auto* c = impl_->copied(); c && why.empty()) why = c->disk;
    return why;
}

std::string Storage::damaged() const
{
    const auto& sh = *impl_->sh;
    std::string r;
    auto looked = catch_as_error([&] { r = sh.oltp ? sh.oltp->damaged() : sh.swmr ? sh.swmr->damaged() : std::string(); });
    (void)looked;                       // it is closed
    return r;
}

void Storage::meet_damage(std::string why)
{
    impl_->sh->oltp->reader_hub()->damage()->note({.why = std::move(why)});
}

void Storage::follow() noexcept
{
    auto& c = copied(*impl_);
    if (!c.leads() && c.under.empty() && !c.doubt) c.role = CopyRole::follows;
}

Expected<void> Storage::show_applied() { return impl_->show_head(); }
Expected<bool> Storage::make_point() { return impl_->make_point(); }
Expected<void> Storage::checkpoint() { return impl_->checkpoint_copied(); }

bool Storage::point_lags() const noexcept
{
    const auto* c = impl_->copied();
    if (!c) return false;
    // The last one may have had a commit that was taken back, and is of no use then: the file has the one before it.
    return c->point_commits != impl_->sh->commits || (c->under.empty() && !c->point_waits && c->on_disk != c->place);
}

uint64_t Storage::bytes_since_point() const noexcept { return impl_->sh->oltp ? impl_->sh->oltp->blocks_since_point() * 4096 : 0; }

bool Storage::reads_fresh() const
{
    const auto& m = *impl_;
    if (!m.copied() || !m.settings) [[likely]] return false;
    const auto it = m.settings->find("follower_reads");
    return it != m.settings->end() && it->second == "fresh";
}

Expected<void> Storage::begin_statement(bool write, bool data)
{
    auto& m = *impl_;
#ifndef NDEBUG
    if (!m.open()) mirror_swaps(m);
#endif
    if (!m.open()) {
        // A write takes the branch before it reads the catalog: what it
        // waited for is in what it reads.
        if (write) {
            if (MMA_UNLIKELY(m.sh->pinned)) return m.point_read_only();
            LOGOS_TRY_VOID(m.acquire_writer());
        }
        // One that leads proves that its snapshot is not old. If it turns out that it led no more when that was taken, nobody has looked.
        const bool fresh = !write && data && reads_fresh(), leads = fresh && m.term_to_prove();
        if (fresh && !leads && m.hooks.fresh) { LOGOS_TRY_VOID(m.hooks.fresh()); }
        auto rf = refresh();
        auto r = rf ? m.open_view() : Expected<void>(std::unexpected(std::move(rf.error())));
        if (r && leads && !m.pending_term) r = m.leads_no_more();
        if (!r) {
            if (m.open()) m.drop_branch(!explicit_);   // a view whose catalog was not read
            m.release_writer();
            return r;
        }
    }
    set_default_ctype_utf8(m.cat().ctype_utf8);   // L1: the statement's database's ctype
    set_public_on_search_path(std::ranges::contains(m.path, std::string("public")));
    if (write) {
        auto r = m.writer(&catalog_->version);
        set_default_ctype_utf8(m.cat().ctype_utf8);
        return r;
    }
    return {};
}

void Storage::set_lock_timeout(std::chrono::milliseconds lock, std::chrono::milliseconds statement) noexcept
{
    impl_->lock_timeout = lock;
    impl_->stmt_timeout = statement;
    if (impl_->cl) impl_->cl->set_lock_timeout(lock, statement);
}

void Storage::set_wait_hooks(WaitHooks hooks)
{
    impl_->hooks = std::move(hooks);
}

const void* Storage::writer_holder() const
{
    auto& m = *impl_;
    return m.sh ? m.sh->writer_tag.load(std::memory_order_relaxed) : nullptr;
}

void Storage::set_interrupt(Interrupt* i) noexcept
{
    impl_->interrupt = i;
}

Expected<void> Storage::writing()
{
    return impl_->writer();
}

void Storage::release_view() noexcept
{
    auto& m = *impl_;
    if (!m.is_oltp() || m.owriter || m.draft_) return;
    // A head taken for a statement that did not open it (its error before).
    m.pending_head.reset();
    if (!m.oview) return;
    auto r = catch_as_error([&]{ m.drop_branch(false); });
    (void)r;
}

std::optional<store::DomainCacheStats> Storage::domain_cache_stats(int key) const
{
    if (!impl_->sh->hub || key < 0) return std::nullopt;
    return impl_->sh->hub->domain_stats(key);
}

Expected<bool> Storage::refresh()
{
    auto& m = *impl_;
    // CL3: the cluster's roles as its last commit has them (another
    // session's role statements: plans bound again).
    bool cl_changed = false;
    if (m.cl && !explicit_ && !m.open()) [[unlikely]] {
        Storage& c = *m.cl;
        if (!c.explicit_ && !c.impl_->open() && c.impl_->sh->catalog.load() != c.impl_->pub_) {
            c.impl_->restore_committed();
            c.catalog_->version++;
            c.impl_->committed_version = c.catalog_->version;
            m.bump(catalog_->version);
            cl_changed = true;
        }
    }
    if (!m.on_home()) {
        // P3.2: the catalog version and the head together.
        if (m.open() || explicit_) return cl_changed;
        LOGOS_TRY(auto c, m.remote_pair());
        if (c == m.pub_ && !m.draft_) return cl_changed;
        m.draft_.reset();
        m.pub_ = std::move(c);
        m.cat_ = m.with_temp(m.pub_);
        m.catalog_touched = false;
        m.seen_generation = m.pub_->generation;
        catalog_->version++;
        m.committed_version = catalog_->version;
        return true;
    }
    if (m.open() || explicit_ || m.seen_generation == m.sh->generation) return cl_changed;
    m.restore_committed();
    catalog_->version++;
    m.committed_version = catalog_->version;
    return true;
}

bool Storage::oltp() const noexcept { return impl_->is_oltp(); }

// X2 (docs/sql-fts-extensions-design.md 8).
Expected<std::string> Storage::export_snapshot(std::string_view isolation, bool read_only)
{
    auto& m = *impl_;
    if (!m.open()) {
        LOGOS_TRY_VOID(begin_statement());
    }
    auto e = std::make_shared<SnapshotExport>();
    e->db = m.sh.get();
    e->isolation = std::string(isolation);
    e->read_only = read_only;
    // The view the transaction reads; one that wrote, the view before it.
    const bool wrote = m.writing();
    e->catalog = wrote ? m.read_before.pub : m.pub_;
    e->commits = wrote ? m.read_before.commits : m.view_commits;
    if (in_subtransaction()) return sql_error("0A000", "cannot export a snapshot from a subtransaction");
    if (m.is_oltp()) {
        e->oview = wrote ? m.read_before.oview : m.oview;
        e->point = wrote ? m.read_before.point : m.oview_point;
        if (e->oview && !e->point && m.on_home()) e->point = m.home_point(e->oview);
        if (e->point && e->point->sequence != e->oview->sequence_id()) e->point.reset();
        e->thread = std::this_thread::get_id();
        if (e->point) e->pin = m.sh->hub->pin(e->point->sequence);
    }
    else {
        e->view = wrote ? m.read_before.view : m.view;
        e->base = wrote ? m.read_before.base : m.base;
        if (e->view) {
            auto sh = m.sh;
            const auto base = e->base;
            sh->hold_branch(base);
            e->end_hold = [sh, base] { sh->end_branch(base); };
        }
    }
    if ((!e->oview && !e->view) || !e->catalog) {
        return sql_error("0A000", "cannot export the snapshot of this transaction: it has none of its own (it writes the head from its start)");
    }
    e->id = std::format("{:08X}-{:08X}-1", uint32_t(::getpid()), exports_made.fetch_add(1, std::memory_order_relaxed) + 1);
    {
        std::lock_guard lk(exports_mutex);
        exports_by_id.emplace(e->id, e);
    }
    m.exports.push_back(e);
    return e->id;
}

Expected<void> Storage::import_snapshot(std::string_view id, bool serializable, bool read_only)
{
    auto& m = *impl_;
    if (id.find_first_not_of("0123456789ABCDEF-") != std::string_view::npos) {
        return sql_error("22023", std::format("invalid snapshot identifier: \"{}\"", id));
    }
    std::shared_ptr<SnapshotExport> e;
    SharedPtr<ISWMRStoreReadOnlySnapshot<P>> same_thread;
    {
        std::lock_guard lk(exports_mutex);
        if (auto it = exports_by_id.find(id); it != exports_by_id.end()) {
            e = it->second;
            if (e->oview && e->thread == std::this_thread::get_id()) same_thread = e->oview;
        }
    }
    if (!e) return sql_error("22023", std::format("snapshot \"{}\" does not exist", id));
    if (serializable) {
        if (e->isolation != "serializable") {
            return sql_error("0A000", "a serializable transaction cannot import a snapshot from a non-serializable transaction");
        }
        if (e->read_only && !read_only) {
            return sql_error("0A000", "a non-read-only serializable transaction cannot import a snapshot from a read-only transaction");
        }
    }
    if (e->db != m.sh.get()) return sql_error("0A000", "cannot import a snapshot from a different database");
    if (m.writing()) {
        return sql_error_detail("0A000", "cannot import a snapshot into a transaction that writes the head from its start",
                                "BEGIN READ WRITE begins the database's writer: a snapshot is imported by a transaction that has not.");
    }
    if (m.is_oltp() && !same_thread && !e->point) {
        return sql_error_detail("0A000", std::format("snapshot \"{}\" is read on another thread of the server only", id),
                                "Its transaction reads a head that is not a published consistency point; a session of its thread imports it.");
    }
    if (!m.open()) {
        LOGOS_TRY_VOID(begin_statement());
    }
    LOGOS_TRY_VOID(catch_as_error([&]{
        if (m.is_oltp()) {
            SharedPtr<ISWMRStoreReadOnlySnapshot<P>> v = std::move(same_thread);
            // Another thread's: its published point, pinned by the export
            // until it is opened here.
            if (!v) v = thread_reader(m.sh->hub)->ctx->open_at(*e->point);
            m.check_head_thread();
            m.oview = std::move(v);
            m.oview_point = e->point;
            m.head_thread = std::this_thread::get_id();
        }
        else {
            m.sh->hold_branch(e->base);
            if (m.view) {
                m.view = {};
                m.sh->end_branch(m.base);
            }
            m.view = e->view;
            m.base = e->base;
        }
        m.heaps.clear();
        m.clustereds.clear();
        m.index_ctrs.clear();
        m.find_catalog();
    }));
    // The catalog read with it (the session's temporary relations its own).
    m.draft_.reset();
    m.pub_ = e->catalog;
    m.cat_ = m.with_temp(m.pub_);
    m.seen_generation = m.pub_->generation;
    m.view_commits = e->commits;
    m.catalog_touched = false;
    catalog_->version++;
    m.committed_version = catalog_->version;
    return {};
}
namespace storage_impl {

[[gnu::cold]] Unexpected no_branches()
{
    return sql_error_detail("0A000", "this database has no branches",
                            "Branches are a store of branches' (a database made with --store swmr, StoreKind::swmr).");
}

[[gnu::cold]] Unexpected branch_goes(std::string_view name)
{
    return sql_error("55006", std::format("branch \"{}\" is being deleted or reset", name));
}

// A branch's name: a database name's part after '/' (docs/sql-branches-design.md 4.1).
Expected<void> check_branch_name(std::string_view name)
{
    if (name.empty() || name.size() > 63) {
        return sql_error("22023", std::format("invalid branch name \"{}\": 1 to 63 bytes", name));
    }
    for (char c: name) {
        if (c == '/' || c == '@' || static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {   // G-R6: DEL too
            return sql_error_detail("22023", std::format("invalid branch name \"{}\"", name),
                                    "A branch's name has no '/', '@' or control characters (they name a branch and a point in a database's name).");
        }
    }
    return {};
}

bool has_branch(ISWMRStore<P>& store, std::string_view name)
{
    for (const auto& b: store.branches()) {
        if (std::string_view(b.data(), b.size()) == name) return true;
    }
    return false;
}
}   // namespace storage_impl

bool Storage::has_branches() const noexcept { return bool(impl_->sh->swmr); }

bool Storage::in_block() const noexcept
{
    // G-R1: a server's implicit transaction (an extended protocol's batch)
    // is no block until it writes.
    return explicit_ && !(implicit_ && !impl_->txn_wrote && !impl_->holds_writer);
}

const std::string& Storage::branch() const noexcept { return impl_->sh->branch; }

Expected<std::unique_ptr<Storage>> Storage::open_branch(std::string_view name) const
{
    auto& m0 = *impl_;
    if (!m0.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m0.on_home())) {
        return sql_error("0A000", "a branch is opened on its database's own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    LOGOS_TRY_VOID(check_branch_name(name));
    // One Shared a branch: its catalog's versions are its sessions' all.
    if (m0.sh->host->deleting.contains(name)) return branch_goes(name);
    for (auto& b: m0.sh->open_branches()) {
        if (b->branch == name && !b->removed && !b->pinned) {
            std::unique_ptr<Storage> s(new Storage());
            s->impl_ = std::make_unique<Impl>(std::move(b)); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
            s->impl_->restore_committed();
            s->impl_->committed_version = s->catalog_->version;
            return std::move(s);
        }
    }
    LOGOS_TRY(bool there, catch_as_error([&]{ return has_branch(*m0.sh->swmr, name); }));
    if (!there) {
        return sql_error("3D000", std::format("branch \"{}\" does not exist", name));
    }
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(Shared::make(m0.sh->host, std::string(name))); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->durable_view = m.sh->open_head(); }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "branch {} of {} has no SQL catalog", name, m.sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->catalog_->version);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}
namespace storage_impl {

// The history as the SQL functions see it (BR3): every snapshot's info by
// its ID's text, the branches' heads. A point is a persistent snapshot or a
// branch's head (a transient one waits for its eviction).
struct HistoryView {
    std::vector<SWMRSnapshotInfo<P>> infos;
    std::unordered_map<std::string, size_t> by_id;      // by the snapshot's ID's text
    std::unordered_map<std::string, size_t> by_point;   // by its sequence's (a point's name)
    std::map<std::string, size_t> heads;   // by branch

    explicit HistoryView(ISWMRStore<P>& store)
    {
        infos = store.history_info();
        for (size_t i = 0; i < infos.size(); i++) {
            by_id[infos[i].snapshot_id.to_u8().to_std_string()] = i;
            by_point[std::to_string(infos[i].sequence_id)] = i;
        }
        // A branch's head: its latest snapshot not the store's own (a
        // flush's consistency point is a system snapshot over the head: the
        // same rows, not a commit).
        for (const auto& b: store.branches()) heads[b.to_std_string()] = SIZE_MAX;
        for (size_t i = 0; i < infos.size(); i++) {
            if (infos[i].system) continue;
            auto it = heads.find(infos[i].branch.to_std_string());
            if (it == heads.end()) continue;
            if (it->second == SIZE_MAX || infos[it->second].sequence_id < infos[i].sequence_id) it->second = i;
        }
        std::erase_if(heads, [](const auto& kv) { return kv.second == SIZE_MAX; });
    }
    bool is_head(size_t i) const
    {
        for (const auto& [b, h]: heads) {
            if (h == i) return true;
        }
        return false;
    }
    bool is_point(size_t i) const { return !infos[i].system && (!infos[i].transient || is_head(i)); }
    std::optional<size_t> parent(size_t i) const
    {
        if (!infos[i].parent_id) return std::nullopt;
        auto it = by_id.find(infos[i].parent_id->to_u8().to_std_string());
        if (it == by_id.end()) return std::nullopt;
        return it->second;
    }
    // A point by its name: its sequence number.
    std::optional<size_t> find(std::string_view point) const
    {
        auto it = by_point.find(std::string(point));
        if (it == by_point.end()) return std::nullopt;
        return it->second;
    }
    std::string name(size_t i) const { return std::to_string(infos[i].sequence_id); }
};

// microseconds since 1970 of a timestamptz's (since 2000).
constexpr int64_t UnixOf2000 = 946684800LL * 1000000LL;

// `at` (docs/sql-branches-design.md 4.2): a branch's name (its head), a
// point's ID, or a time (the newest point of `branch`'s ancestry committed
// at or before it). The point's index in `h`.
Expected<size_t> resolve_at(const HistoryView& h, std::string_view branch, std::string_view at)
{
    if (auto it = h.heads.find(std::string(at)); it != h.heads.end()) return it->second;
    if (auto i = h.find(at)) {
        if (h.is_point(*i)) return *i;
        return sql_error("22023", std::format("point \"{}\" is not kept (past the history's retention)", at));
    }
    auto ts = parse_timestamp(at, true);
    if (!ts) {
        return sql_error_detail("22023", std::format("\"{}\" names no branch, point or time", at),
                                "A branch's name, a point's ID (memoria_points.point) or a timestamp.");
    }
    const int64_t unix_us = *ts + UnixOf2000;
    auto head = h.heads.find(std::string(branch));
    if (head == h.heads.end()) return sql_error("22023", std::format("branch \"{}\" does not exist", branch));
    for (std::optional<size_t> i = head->second; i; i = h.parent(*i)) {
        if (h.is_point(*i) && h.infos[*i].timestamp && int64_t(h.infos[*i].timestamp) <= unix_us) return *i;
    }
    return sql_error("22023", std::format("branch \"{}\" has no point at or before {}", branch, at));
}

// A commit of the store (a branch made, deleted, reset): the store's one
// writer, a point at once; every open branch's view after it.
template <typename Fn>
Expected<void> store_commit(Storage::Impl& m, Fn&& fn)
{
    // Inside a statement that writes (a function's INSERT, a writing
    // function's call): the store's writer is the transaction's (G-R1: the
    // store refused a second one, XX000).
    if (m.holds_writer || m.writing()) {
        return sql_error_detail("25001", "a branch's operation cannot run in a statement that writes",
                                "It is a commit of the store of its own: call it in a statement (or function) that only reads.");
    }
    // A wait for the writer as a write's: lock_timeout, statement_timeout (G-R1: it waited forever).
    m.timeouts_from_settings();
    LOGOS_TRY_VOID(m.acquire_writer());
    StackSuspend suspend;
    auto r = catch_as_error([&]{ fn(); });
    if (r) {
        const uint64_t seq = ++m.sh->commits;
        auto h = catch_as_error([&]{ return m.sh->open_heads(); });
        if (h) m.sh->set_durable(seq, std::move(*h));
        else r = std::unexpected(std::move(h.error()));
    }
    m.release_writer();
    {
        std::lock_guard lk(m.sh->fiber_mutex);
        m.sh->fiber_cv.notify_all();
    }
    return r;
}

template <typename W>
void commit_point(W& w)
{
    try {
        store::internal::commit(w, ConsistencyPoint::YES);
    }
    catch (...) {
        if (w->is_active()) store::internal::rollback(w);
        throw;
    }
}

// A branch's operation is the store's: its thread's (G-R1: a function that
// called memoria_branch ran on another thread and used the store there).
[[gnu::cold]] Unexpected branch_off_home(const char* fn)
{
    return sql_error_detail("0A000", std::format("{} runs on its database's own thread", fn),
                            "A server runs a statement that names memoria_ or calls a function that does there "
                            "(docs/msqld-parallelism-design.md, P3.2).");
}
}   // namespace storage_impl

namespace storage_impl {
// A branch's or a point's removal by another session, while this one waited: told as what is not there.
Expected<void> or_gone(Storage::Impl& m, std::string_view branch, std::string_view at, Expected<void> r)
{
    if (r) return r;
    LOGOS_TRY(auto h, catch_as_error([&]{ return HistoryView(*m.sh->swmr); }));
    LOGOS_TRY_VOID(resolve_at(h, branch, at));
    return r;
}
}   // namespace storage_impl

Expected<void> Storage::create_branch(std::string_view name, std::string_view at)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m.on_home())) return branch_off_home("memoria_branch");
    if (in_block()) {
        return sql_error("25001", "memoria_branch cannot run inside a transaction block");
    }
    LOGOS_TRY_VOID(check_branch_name(name));
    if (m.sh->host->deleting.contains(name)) return branch_goes(name);
    LOGOS_TRY(bool taken, catch_as_error([&]{ return has_branch(*m.sh->swmr, name); }));
    if (taken) {
        return sql_error("42710", std::format("branch \"{}\" already exists", name));
    }
    // Where: `at`, else what the session reads (its point, its branch's head).
    std::string where(at);
    if (where.empty()) where = m.sh->pinned ? m.sh->point : m.sh->branch;
    LOGOS_TRY(auto h, catch_as_error([&]{ return HistoryView(*m.sh->swmr); }));
    LOGOS_TRY(size_t i, resolve_at(h, m.sh->branch, where));
    const auto source = h.infos[i].snapshot_id;
    const bool by_name = h.heads.contains(where);
    return or_gone(m, m.sh->branch, where, store_commit(m, [&] {
        auto w = by_name ? store::internal::branch_from(*m.sh->swmr, U8StringView(where), U8StringView(name))
                         : store::internal::branch_from(*m.sh->swmr, source, U8StringView(name));
        m.sh->keep_point(*w);
        commit_point(w);
    }));
}
namespace storage_impl {

Expected<void> check_branch_removable(Storage::Impl& m, std::string_view name, const char* fn)
{
    if (name == "main") {
        return sql_error("0A000", std::format("{}: the branch main cannot be deleted or reset", fn));
    }
    if (name == m.sh->branch) {
        return sql_error("55006", std::format("{}: \"{}\" is the session's branch", fn, name));
    }
    // First: one that is reset is not there for two of the reset's commits.
    if (m.sh->host->deleting.contains(name)) return branch_goes(name);
    LOGOS_TRY(bool there, catch_as_error([&]{ return has_branch(*m.sh->swmr, name); }));
    if (!there) {
        return sql_error("22023", std::format("branch \"{}\" does not exist", name));
    }
    return {};
}

// BR-L6: a branch with sessions (a server's, told by `close`; else the
// open Storage of it) is not deleted or reset. While it is `deleting`: what
// closed it is not opened again before the branch is gone, or another.
Expected<void> close_branch(Storage::Impl& m, std::string_view name, const Storage::CloseBranch& close)
{
    const std::optional<bool> closed = close ? close() : std::nullopt;
    bool open = !closed.value_or(true);
    if (!closed) {
        for (auto& b: m.sh->open_branches()) {
            // A point's sessions read what stays (the points are held).
            if (b->branch == name && !b->removed && !b->pinned && b->branch_sessions > 0) open = true;
        }
    }
    if (open) {
        return sql_error_detail("55006", std::format("branch \"{}\" is being accessed by other users", name),
                                "Its sessions end first (a server's: pg_terminate_backend).");
    }
    return {};
}

// The removal is a commit of the writer on main (a writer cannot remove its
// own branch): an empty transient snapshot of main.
void remove_branch_now(Storage::Impl& m, std::string_view name)
{
    auto w = store::internal::begin(*m.sh->swmr, U8StringView("main"));
    try {
        w->remove_branch(U8StringView(name));
        // A commit of main, its head: a point as any (G-R9: transient, it
        // was listed and memoria_snapshot() named it, and `db@` it failed).
        m.sh->keep_point(*w);
    }
    catch (...) {
        if (w->is_active()) store::internal::rollback(w);
        throw;
    }
    commit_point(w);
    for (auto& b: m.sh->open_branches()) {
        if (b->branch == name && !b->pinned) b->removed = true;
    }
}

struct Deleting {
    Storage::StoreHost& h;
    std::string n;
    Deleting(Storage::StoreHost& host, std::string_view name): h(host), n(name) { h.deleting.insert(n); }
    Deleting(const Deleting&) = delete;
    ~Deleting() { h.deleting.erase(n); }
};

// G-R5: a reset a crash broke off is finished at the store's open: its
// holding branch (made first, removed last) left means the branch was
// removed or not; made again at the held point, the holding one removed.
void finish_resets(Storage::Impl& m)
{
    constexpr std::string_view prefix = "\x01reset ";
    std::vector<std::string> holds;
    for (const auto& b: m.sh->swmr->branches()) {
        std::string_view n(b.data(), b.size());
        if (n.starts_with(prefix)) holds.emplace_back(n);
    }
    for (const auto& hold: holds) {
        const std::string name = hold.substr(prefix.size());
        if (!has_branch(*m.sh->swmr, name)) {
            auto w = store::internal::branch_from(*m.sh->swmr, U8StringView(hold), U8StringView(name));
            m.sh->keep_point(*w);
            commit_point(w);
        }
        remove_branch_now(m, hold);
    }
}
}   // namespace storage_impl

Expected<void> Storage::delete_branch(std::string_view name, const CloseBranch& close)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m.on_home())) return branch_off_home("memoria_branch_delete");
    if (in_block()) {
        return sql_error("25001", "memoria_branch_delete cannot run inside a transaction block");
    }
    LOGOS_TRY_VOID(check_branch_removable(m, name, "memoria_branch_delete"));
    Deleting deleting(*m.sh->host, name);
    LOGOS_TRY_VOID(close_branch(m, name, close));
    return store_commit(m, [&] { remove_branch_now(m, name); });
}

Expected<void> Storage::reset_branch(std::string_view name, std::string_view at, const CloseBranch& close)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m.on_home())) return branch_off_home("memoria_branch_reset");
    if (in_block()) {
        return sql_error("25001", "memoria_branch_reset cannot run inside a transaction block");
    }
    LOGOS_TRY_VOID(check_branch_removable(m, name, "memoria_branch_reset"));
    LOGOS_TRY(auto h, catch_as_error([&]{ return HistoryView(*m.sh->swmr); }));
    LOGOS_TRY(size_t i, resolve_at(h, name, at));
    const auto source = h.infos[i].snapshot_id;
    Deleting deleting(*m.sh->host, name);
    LOGOS_TRY_VOID(close_branch(m, name, close));
    // A branch is made at a persistent point only, and the removal makes
    // the branch's points transient: a branch of the store's own (its name
    // has a control character: no user's) holds the point meanwhile. Four
    // commits; a crash between them is finished at the next open
    // (finish_resets, G-R5).
    const std::string hold = std::string("\x01reset ") + std::string(name);
    for (const auto& b: m.sh->open_branches()) {
        if (b->branch == name) {
            b->keeper.reset();   // V-b: its tables are others
            b->changes->end_all();
        }
    }
    return or_gone(m, name, at, store_commit(m, [&] {
        if (has_branch(*m.sh->swmr, hold)) remove_branch_now(m, hold);
        {
            auto w = store::internal::branch_from(*m.sh->swmr, source, U8StringView(hold));
            commit_point(w);
        }
        remove_branch_now(m, name);
        {
            auto w = store::internal::branch_from(*m.sh->swmr, U8StringView(hold), U8StringView(name));
            m.sh->keep_point(*w);
            commit_point(w);
        }
        remove_branch_now(m, hold);
    }));
}

Expected<std::vector<Storage::BranchRow>> Storage::branches()
{
    auto& m = *impl_;
    if (!m.sh->swmr) return std::vector<BranchRow>{};
    if (MMA_UNLIKELY(!m.on_home())) {
        return sql_error("0A000", "a database's branches are listed on its own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    return catch_as_error([&]{
        HistoryView h(*m.sh->swmr);
        std::vector<BranchRow> rows;
        for (const auto& [name, hi]: h.heads) {
            if (name.starts_with('\x01')) continue;   // the store's own (reset_branch's)
            BranchRow r;
            r.name = name;
            const auto& head = h.infos[hi];
            r.head = h.name(hi);
            r.sequence = head.sequence_id;
            r.time = head.timestamp ? int64_t(head.timestamp) - UnixOf2000 : 0;
            // Where it was made: the first of its snapshots' parent (on
            // another branch).
            size_t first = hi;
            while (auto p = h.parent(first)) {
                if (h.infos[*p].branch != h.infos[first].branch && !h.infos[*p].branch.to_std_string().starts_with('\x01')) {
                    r.made_from = h.infos[*p].branch.to_std_string();
                    r.made_at = h.name(*p);
                    break;
                }
                first = *p;
            }
            rows.push_back(std::move(r));
        }
        return rows;
    });
}

Expected<std::vector<Storage::PointRow>> Storage::points(bool ancestry)
{
    auto& m = *impl_;
    if (!m.sh->swmr) return std::vector<PointRow>{};
    if (MMA_UNLIKELY(!m.on_home())) {
        return sql_error("0A000", "a database's history is listed on its own thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    return catch_as_error([&]{
        HistoryView h(*m.sh->swmr);
        std::vector<PointRow> rows;
        auto row = [&](size_t i) {
            const auto& in = h.infos[i];
            PointRow r;
            r.point = h.name(i);
            // The parent point (the transient ones between skipped).
            for (auto p = h.parent(i); p; p = h.parent(*p)) {
                if (h.is_point(*p)) {
                    r.parent = h.name(*p);
                    break;
                }
            }
            r.branch = in.branch.to_std_string();
            r.sequence = in.sequence_id;
            r.time = in.timestamp ? int64_t(in.timestamp) - UnixOf2000 : 0;
            rows.push_back(std::move(r));
        };
        if (ancestry) {
            // From what the session reads: its point, or its branch's head.
            std::optional<size_t> i;
            if (m.sh->pinned) i = h.find(m.sh->point);
            else if (auto it = h.heads.find(m.sh->branch); it != h.heads.end()) i = it->second;
            for (; i; i = h.parent(*i)) {
                if (h.is_point(*i)) row(*i);
            }
        }
        else {
            for (size_t i = 0; i < h.infos.size(); i++) {
                if (i && h.is_point(i)) row(i);   // not the history's root (the store's creation)
            }
            std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.sequence > b.sequence; });
        }
        return rows;
    });
}

std::optional<std::string> Storage::current_point() const
{
    auto& m = *impl_;
    if (!m.sh->swmr) return std::nullopt;
    if (m.sh->pinned) return m.sh->point;
    auto r = catch_as_error([&]{
        const auto& v = m.oview ? m.oview : m.sh->durable_view;
        if (!v) return std::optional<std::string>{};
        if (!v->is_system_snapshot()) return std::optional<std::string>(std::to_string(v->sequence_id()));
        // A flush's consistency point over the head: the same rows as the
        // commit under it, the point (G-R7: its own number named no point).
        HistoryView h(*m.sh->swmr);
        auto it = h.by_id.find(v->snapshot_id().to_u8().to_std_string());
        for (std::optional<size_t> i = it == h.by_id.end() ? std::nullopt : std::optional<size_t>(it->second); i; i = h.parent(*i)) {
            if (!h.infos[*i].system) return std::optional<std::string>(h.name(*i));
        }
        return std::optional<std::string>{};
    });
    return r ? *r : std::nullopt;
}

bool Storage::pinned() const noexcept { return impl_->sh->pinned; }

const std::string& Storage::point() const noexcept { return impl_->sh->point; }

void Storage::set_history_retention(std::chrono::seconds s) noexcept { impl_->sh->host->retention = s; }

Expected<std::unique_ptr<Storage>> Storage::open_point(std::string_view at) const
{
    auto& m0 = *impl_;
    if (!m0.sh->swmr) return no_branches();
    if (MMA_UNLIKELY(!m0.on_home())) {
        return sql_error("0A000", "a point is opened on its database's thread (docs/msqld-parallelism-design.md, P3.2)");
    }
    LOGOS_TRY(auto h, catch_as_error([&]{ return HistoryView(*m0.sh->swmr); }));
    LOGOS_TRY(size_t i, resolve_at(h, m0.sh->branch, at));
    const auto id = h.infos[i].snapshot_id;
    const std::string text = h.name(i);
    for (auto& b: m0.sh->open_branches()) {
        if (b->pinned && b->point == text) {
            std::unique_ptr<Storage> s(new Storage());
            s->impl_ = std::make_unique<Impl>(std::move(b)); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
            s->impl_->restore_committed();
            s->impl_->committed_version = s->catalog_->version;
            return std::move(s);
        }
    }
    auto sh = Shared::make(m0.sh->host, h.infos[i].branch.to_std_string());
    sh->pinned = true;
    sh->point = text;
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(std::move(sh)); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
    auto& m = *s->impl_;
    LOGOS_TRY_VOID(catch_as_error([&]{ m.sh->durable_view = m.sh->swmr->open(id, true); }));
    LOGOS_TRY_VOID(m.open_view());
    if (!m.objects || !m.names || !m.depends) {
        m.drop_branch();
        return make_error(ErrorCode::INVALID_ARGUMENT, "point {} of {} has no SQL catalog", text, m.sh->path);
    }
    auto l = m.load();
    m.drop_branch();
    LOGOS_TRY_VOID(std::move(l));
    m.keep_committed(s->catalog_->version);
    LOGOS_TRY_VOID(attach_catalog_relations(*s));
    return std::move(s);
}

StoreKind Storage::kind() const noexcept
{
    return impl_->sh->swmr ? StoreKind::swmr : impl_->sh->oltp ? StoreKind::oltp : StoreKind::memory;
}

bool Storage::temp_touched() const noexcept { return impl_->temp_touched; }

bool Storage::session_store_made() const noexcept { return impl_->temp && impl_->temp->store; }


Expected<uint64_t> Storage::compare_copies(int64_t now)
{
    if (in_transaction()) return sql_error("25001", "copies can't be compared inside a transaction block");
    auto& m = *impl_;
    if (!m.copied()) return sql_error("55000", "the database has no copies on other servers");
    if (copy_role() != CopyRole::leads) return sql_error("25006", "copies are compared by the server that leads");
    LOGOS_TRY_VOID(begin_statement(true));
    uint64_t number = 0;
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.compared = std::max(now, o.compared + 1);
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().compared = o.compared;
        m.compares = true;
        catalog_->version++;        // as any change of a document it is shown by itself, and the writer is held till then
        number = next_place().number;
        return {};
    }();
    if (auto e = end_statement(bool(r)); r) r = std::move(e);
    if (!r) return std::unexpected(std::move(r.error()));
    return number;
}

Expected<int64_t> Storage::compared_at()
{
    LOGOS_TRY_VOID(begin_statement(false));
    const int64_t r = impl_->cat().compared;
    LOGOS_TRY_VOID(end_statement(true));
    return r;
}

void Storage::on_compare(std::function<void ()> fn) { impl_->copied()->on_compare = std::move(fn); }

Expected<void> Storage::set_database_oid(uint32_t oid)
{
    if (in_transaction()) return make_error(ErrorCode::INVALID_ARGUMENT, "the database's OID is set outside a transaction");
    LOGOS_TRY_VOID(begin_statement(true));
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        auto& m = *impl_;
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.datoid = oid;
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().database_oid = oid;
        catalog_->version++;
        return {};
    }();
    LOGOS_TRY_VOID(end_statement(bool(r)));
    return r;
}


Expected<void> Storage::set_locale(std::string_view locale)
{
    if (in_transaction()) return make_error(ErrorCode::INVALID_ARGUMENT, "the database's locale is set outside a transaction");
    const bool utf8 = locale == "C.UTF-8";
    if (!utf8 && locale != "C") return make_error(ErrorCode::INVALID_ARGUMENT, "a database's locale is C or C.UTF-8, not {}", locale);
    LOGOS_TRY_VOID(begin_statement(true));
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        auto& m = *impl_;
        LOGOS_TRY(auto o, m.object(DatabaseOid));
        o.locale = utf8 ? "C.UTF-8" : "";
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
        m.wcat().ctype_utf8 = utf8;
        catalog_->version++;
        return {};
    }();
    LOGOS_TRY_VOID(end_statement(bool(r)));
    return r;
}

const std::string& Storage::name() const noexcept
{
    return impl_->sh->name;
}

void Storage::set_name(std::string name)
{
    impl_->sh->name = std::move(name);
}

const std::string& Storage::path() const noexcept
{
    // A test's OLTP store in a file of its own is an in-memory database's.
    static const std::string none;
    return impl_->sh->oltp_temp ? none : impl_->sh->path;
}
bool Storage::dirty() const noexcept { return impl_->sh->dirty; }

void Storage::set_fiber_sessions() noexcept { impl_->sh->fiber_waits = true; }

bool Storage::writers_busy() const
{
    auto& sh = *impl_->sh;
    auto busy = [&] {
        if (sh.writer_waiters > 0) return true;
        for (const auto& [branch, w]: sh.writers) {
            if (w.owner) return true;
        }
        return false;
    };
    if (sh.fiber_waits) {
        std::lock_guard lk(sh.fiber_mutex);
        return busy();
    }
    std::lock_guard lk(sh.writer_mutex);
    return busy();
}

std::unique_ptr<Storage> Storage::session() const
{
    std::unique_ptr<Storage> s(new Storage());
    s->impl_ = std::make_unique<Impl>(impl_->sh); s->impl_->self = &*s; s->catalog_ = &s->impl_->sc;
    s->impl_->restore_committed();
    s->impl_->committed_version = s->catalog_->version;
    if (impl_->cl) {
        s->impl_->cl = impl_->cl->session();   // CL3: the cluster's session of its own
        s->impl_->sc.cluster = &s->impl_->cl->catalog();
    }
    return s;
}

// ---- V-b: the incremental views (docs/sql-datalog-views-design.md, 12)

namespace {
std::atomic<const ViewKeeping*> keeping{};
}
void set_view_keeping(const ViewKeeping* k) noexcept { keeping.store(k, std::memory_order_relaxed); }
const ViewKeeping* view_keeping() noexcept { return keeping.load(std::memory_order_relaxed); }

namespace {
std::atomic<int64_t (*)()> clock_of_views{};
}
void set_view_clock(int64_t (*clock)()) noexcept { clock_of_views.store(clock, std::memory_order_relaxed); }
int64_t view_clock()
{
    if (auto* const other = clock_of_views.load(std::memory_order_relaxed)) [[unlikely]] return other();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch());
    return int64_t(us.count()) - int64_t(946684800) * 1'000'000;   // from 2000-01-01
}

Expected<void> Storage::settle_views(ViewFill fill, std::optional<int64_t> now)
{
    auto& m = *impl_;
    if (!m.views_known(catalog_->version)) [[unlikely]] m.find_views(catalog_->version);
    if (!m.sh->keeper || !m.writing()) return {};
    return m.sh->keeper->settle(*this, fill, now);
}

Expected<std::optional<int64_t>> Storage::tick_views(int64_t now)
{
    auto& m = *impl_;
    if (in_transaction()) return sql_error("25001", "the views' clock cannot run inside a transaction block");
    const auto due = [&] {
        if (!m.views_known(catalog_->version)) m.find_views(catalog_->version);
        return m.views_on && m.sh->keeper && m.sh->keeper->due(now);
    };
    LOGOS_TRY_VOID(begin_statement());
    const bool is = due();
    LOGOS_TRY_VOID(end_statement(true, false));
    if (is) {
        LOGOS_TRY_VOID(begin_statement(true));
        // Another session's step may have been the one, while the writer was waited for.
        auto r = due() ? settle_views(ViewFill::due, now) : Expected<void>{};
        const bool wrote = r && m.sh->keeper && m.sh->keeper->unsaved();
        auto e = end_statement(bool(r), wrote);
        LOGOS_TRY_VOID(std::move(r));
        LOGOS_TRY_VOID(std::move(e));
    }
    return m.views_on && m.sh->keeper ? m.sh->keeper->next_due() : std::nullopt;
}

std::optional<StoreAccess::ViewCircuit> Storage::view_circuit() const
{
    // The database's thread writes it.
    return impl_->sh->keeper && impl_->on_home() ? impl_->sh->keeper->circuit() : std::nullopt;
}
size_t Storage::view_rows(uint64_t view) const { return impl_->sh->keeper ? impl_->sh->keeper->rows(view) : 0; }

ChangeListener* Storage::listen(ChangeListener* to) noexcept
{
    impl_->views_version = ~uint64_t{0};
    return std::exchange(impl_->listener, to);
}

Expected<std::shared_ptr<ChangesEar>> Storage::listen_changes(const Table& t, size_t most)
{
    auto& m = *impl_;
    if (m.sh->pinned) return sql_error("0A000", "a point of the history does not change: there is nothing for changes_of to tell");
    if (temp_id(t.oid)) return sql_error("0A000", "changes_of a temporary table is not supported");
    if (t.part_spec || t.partition()) return sql_error("0A000", std::format("changes_of a partitioned table is not supported: \"{}\"", t.name));
    if (!m.on_home()) return sql_error("0A000", "changes_of runs on the database's own thread");
    m.drop_branch();
    LOGOS_TRY_VOID(m.acquire_writer());
    auto ear = m.sh->changes->listen(t, most, m.sh->fiber_waits);
    const uint64_t last = m.sh->commits;
    m.release_writer();
    if (m.is_oltp()) { LOGOS_TRY_VOID(m.wait_durable(last)); }
    LOGOS_TRY_VOID(begin_statement(false));
    const auto now = catalog().table_of_rid(t.oid);
    if (!now || HeardShape(*now) != ear->shape()) {
        return sql_error("40001", std::format("\"{}\" was changed by another session as changes_of began", t.name));
    }
    ear->from(m.view_commits);
    return ear;
}
uint64_t Storage::view_number() const noexcept { return impl_->view_commits; }
void Storage::leave_view() noexcept { impl_->drop_branch(); }

bool Storage::keys_given(const Table& t) const noexcept { return impl_->listener && t.cluster >= 0 && impl_->listener->keys(t); }

size_t Storage::incremental_work_mem() const
{
    constexpr std::string_view name = "incremental_work_mem";
    std::optional<int64_t> kb;
    if (const auto* s = impl_->settings) {
        if (const auto it = s->find(std::string(name)); it != s->end()) kb = setting_integer(name, it->second);
    }
    if (!kb) kb = setting_integer(name, find_param(name)->value);
    return size_t(kb.value_or(0)) * 1024;
}

CatalogMark Storage::catalog_mark() const noexcept
{
    const auto& m = *impl_;
    return m.draft_ ? CatalogMark{nullptr, impl_.get(), catalog_->version} : CatalogMark{m.pub_ ? m.pub_.get() : m.cat_.get(), nullptr, 0};
}
std::shared_ptr<const void> Storage::catalog_held() const noexcept { return impl_->pub_ ? impl_->pub_ : impl_->cat_; }
const Catalog& Storage::committed_catalog() const noexcept { return impl_->pub_ ? *impl_->pub_ : *impl_->cat_; }
bool Storage::catalog_changed() const noexcept { return impl_->catalog_changed(catalog_->version); }
bool Storage::undoing() const noexcept { return impl_->undoing; }

// kb-anchor: sql.storage.end_statement
Expected<void> Storage::end_statement_local(bool ok, bool wrote)
{
    if (explicit_) {
        // A statement of a transaction block that changed the catalog: its
        // relations' keys' OIDs now, the ones its later reads and its commit
        // see (S-R10: given at the commit, a read before saw others).
        auto& m = *impl_;
        if (ok && (m.writing() || m.twriting()) && m.catalog_changed(catalog_->version) && m.keys_version != catalog_->version) {
            LOGOS_TRY_VOID(m.assign_keys());
            m.keys_version = catalog_->version;
        }
        return {};
    }
    auto& m = *impl_;
    const bool compares = std::exchange(m.compares, false);
    m.drop_undo();
    if (!m.open()) {
        m.read_before = {};   // of a writer that did not begin
        return {};
    }
    // A sequence's state changed: the transaction writes (S2).
    wrote = wrote || m.seq_changed;
    if (!wrote || !(m.writing() || m.twriting())) {
        m.seq_drop_cache();
        aborted_ = false;
        // The savepoints' snapshots too (P1 step 3: a block that only read
        // left them in the store's history, and in its file).
        m.drop_branch();
        m.drop_marks();
        return {};
    }
    aborted_ = false;
    // The transaction's cache of sequences' states to their rows, before the
    // commit (docs/sql-sequences-design.md, section 2); a failure is the
    // statement's, rolled back.
    std::optional<Error> seq_error;
    // What wrote the rows did it at its statement's end; the rest is here.
    if (ok && !m.tp_prepared && !m.applying) {
        auto w = settle_views();
        if (w && m.writing()) {
            if (m.sh->keeper) w = m.sh->keeper->keep(*this);
            else if (!m.views_on && m.catalog_changed(catalog_->version)) w = drop_view_state();   // the last such view may have gone
        }
        if (!w) {
            seq_error = std::move(w.error());
            ok = false;
        }
    }
    // The relations' keys' OIDs of a changed catalog (series 6 R1); a
    // cluster's prepared writer had them before its prepare (CL3), another
    // server's transaction where it was made: its counter is not to be written.
    if (ok && m.catalog_changed(catalog_->version) && !m.tp_prepared && !m.applying) {
        if (auto w = m.assign_keys(); !w) {
            seq_error = std::move(w.error());
            ok = false;
        }
    }
    if (ok) {
        auto w = m.seq_flush();
        // From here on it is asked for no more: the store's commit follows.
        if (w && m.writing() && m.not_ours()) [[unlikely]] {
            w = sql_error("40001", "the transaction was rolled back: this server does not lead the group any more");
        }
        if (w) w = m.tell_end();
        if (!w) {
            seq_error = std::move(w.error());
            ok = false;
        }
    }
    m.seq_drop_cache();
    if (!m.writing()) {
        // The session's temporary relations only (SS-2): the session store's
        // commit; the database's catalog is not published again.
        auto r = ok ? m.tcommit() : Expected<void>{};
        m.drop_branch();
        m.drop_marks();
        if (ok && r) {
            if (m.catalog_changed(catalog_->version)) m.keep_temp(catalog_->version);
            return {};
        }
        if (m.catalog_changed(catalog_->version)) {
            catalog_->version++;
            m.restore_committed();
            m.committed_version = catalog_->version;
        }
        if (!r) return r;
        if (seq_error) return std::unexpected(std::move(*seq_error));
        return {};
    }
    if (ok && m.is_oltp()) {
        // The OLTP store's commit (P4): one that changed the catalog is a
        // consistency point at once; one of rows only is made without, and
        // waits for the group's (wait_durable).
        const bool catalog = m.catalog_changed(catalog_->version);
        // --no-sync: a commit of rows only is made without a consistency
        // point, its head published to this thread's readers in memory, no
        // group commit's wait (a flusher waited there for another session's
        // open writer); the server's checkpoint writes the heads. The readers
        // of other threads open the points only (OLTPReaderHub): a server
        // of threads makes each commit one (no device flush: cheap).
        auto* const cp = m.copied();
        const bool no_sync = store_no_sync() && !cp;       // with copies a COMMIT waits for the group, whatever the file does
        // With copies a commit is shown when the group has confirmed it, at once if it comes from there, and points are made apart from that.
        const bool point = (catalog && !cp) || (no_sync && store_no_sync_points());
        const bool shows = (catalog || compares) && cp && m.applying;
        // P3.2: the readers of other threads wait while the head is
        // published before the catalog version that goes with it.
        struct Changing {
            std::atomic<bool>& flag;
            bool on;
            void done() { if (std::exchange(on, false)) flag.store(false, std::memory_order_seq_cst); }
            ~Changing() { done(); }
        } changing{m.sh->catalog_changing, catalog && (point || shows)};
        if (changing.on) m.sh->catalog_changing.store(true, std::memory_order_seq_cst);
        const auto id = m.owriter->snapshot_id();
        const SWMRPlace place = !cp ? SWMRPlace{} : m.applying ? m.applied_place : m.rec && m.rec->told_any() ? next_place() : cp->place;
        Expected<void> r = cp ? m.owriter->set_place(place) : Expected<void>{};
        if (r) {
            r = catch_as_error([&]{
                store::internal::commit(m.owriter, point ? ConsistencyPoint::YES : ConsistencyPoint::NO);
            });
        }
        const bool done = bool(r);
        const auto publish = [&] {
            if (!r) m.after_failed_commit(catalog_->version, done);
            else if (catalog) m.keep_committed(catalog_->version);
        };
        uint64_t seq = 0;
        if (done) {
            // Its number at once: another session's consistency point has it from here on, and says so to who listens.
            m.committed_now = true;
            seq = ++m.sh->commits;
            m.writer_seen = 0;      // its own wait is for that as well
            m.tell_changes(seq, catalog ? catalog_ : nullptr);
            if (cp) {
                cp->place = place;
                if (m.applying) {
                    r = m.sh->oltp->confirm(id);
                    if (r && shows) r = m.show_head();
                    if (r && compares) m.hold_compared();
                }
                else {
                    // Before anybody can hear of the commit: the wait for the cluster's (joint) lets another session show it, and its catalog with it.
                    if (catalog) {
                        cp->shows_seq = seq;
                        cp->shows = publish;
                    }
                    cp->under.push_back({seq, place, id});
                    r = m.tcommit();
                    if (m.joint) [[unlikely]] m.joint();
                    m.told(true);       // unless it was with the other one
                }
            }
            if (no_sync && !point) m.sh->dirty = true;
            if (point || no_sync) {
                auto h = catch_as_error([&]{ return m.sh->open_heads(); });
                if (h) {
                    m.sh->set_durable(seq, std::move(*h));
                }
                std::lock_guard lk(m.sh->fiber_mutex);
                m.sh->fiber_cv.notify_all();
            }
            // The session store's after the database's (SS-2). If it fails, the
            // database's commit is there all the same, and counts as any.
            if (!cp || m.applying) {
                if (auto t = m.tcommit(); r) r = std::move(t);
            }
        }
        // V-b: which of the two a failed commit left is not known here.
        else m.sh->keeper.reset();
        if (done && catalog && cp && !m.applying) {
            // Nobody writes, and nobody sees the catalog, until the group has it.
            auto w = m.wait_agreed(seq, true);
            cp->shows = nullptr;
            if (!w) m.after_failed_commit(catalog_->version, false);
            else if (compares) m.hold_compared();
            m.drop_branch();
            return w ? std::move(r) : std::move(w);
        }
        publish();
        changing.done();
        // Other sessions may run meanwhile: they see all of the commit, and do not write yet.
        m.told(done);
        m.drop_branch();
        if (!r) {
            if (done && !point && !no_sync && !(cp && m.applying)) (void)m.wait_durable(seq);
            return r;
        }
        if (point || no_sync || (cp && m.applying)) return {};
        return m.wait_durable(seq);
    }
    if (ok) {
        impl_->sh->dirty = true;
        // A transaction branched from a master another session's commit
        // replaced: refused (the branch's writer is held to the
        // transaction's end, so it is not expected).
        LOGOS_TRY(bool moved, catch_as_error([&]{ return m.base != m.store->master()->uuid(); }));
        if (moved) {
            m.drop_branch();
            m.drop_marks();
            if (m.catalog_changed(catalog_->version)) {
                catalog_->version++;
                m.restore_committed();
                m.committed_version = catalog_->version;
            }
            return sql_error("40001", "could not serialize access due to concurrent update");
        }
        bool done = false;
        auto r = catch_as_error([&]{
            // The history is not kept: the master before is dropped (not the
            // store's root), its blocks freed when no snapshot holds them,
            // and the transaction's savepoints' snapshots.
            auto before = m.marks.empty() ? m.snp->parent() : m.marks.front()->parent();
            store::internal::commit(m.snp);
            m.snp->set_as_master();
            m.sh->commits++;
            done = true;
            m.drop_marks();
            if (before && before->has_parent()) {
                // Another session's branch on it: dropped when that ends.
                m.sh->drop_replaced(m.base, std::move(before));
            }
        });
        if (r) {
            m.committed_now = true;
            m.tell_changes(m.sh->commits, m.catalog_changed(catalog_->version) ? catalog_ : nullptr);
            m.sh->changes->durable(m.sh->commits);
        }
        else m.sh->keeper.reset();
        if (r) r = m.tcommit();
        m.drop_branch();
        if (!r) {
            m.after_failed_commit(catalog_->version, done);
            return r;
        }
        if (m.catalog_changed(catalog_->version)) m.keep_committed(catalog_->version);
        return {};
    }
    m.drop_branch();
    m.drop_marks();
    if (m.catalog_changed(catalog_->version)) {
        catalog_->version++;
        m.restore_committed();
        m.committed_version = catalog_->version;
    }
    if (seq_error) return std::unexpected(std::move(*seq_error));
    return {};
}

bool Storage::in_subtransaction() const noexcept
{
    // OLTP's undo marks, the memory store's savepoint snapshots: PL/pgSQL's
    // EXCEPTION blocks' too (dropped at the transaction's end).
    return !impl_->osp.empty() || !impl_->savepoints.empty();
}

// kb-anchor: sql.storage.savepoint
Expected<void> Storage::savepoint(std::string_view name, bool internal)
{
    if (!explicit_ && !internal) {
        return sql_error("25P01", "SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(settle_views());
    if (m.cl) [[unlikely]] m.cl_sps.emplace_back(std::string(name), m.cl_writes);
    if (m.is_oltp()) {
        // One linear branch, no snapshot to go back to: an undo log of the
        // rows written from here (F4, docs/sql-functions-design.md 6).
        m.osp.push_back(Impl::OltpSavepoint{std::string(name), m.undo.size(), m.catalog_writes, m.ts() ? m.ts()->writes : 0,
                                            m.seq_cache, m.seq_changed});
        m.sp_paths.resize(m.osp.size() - 1);
        m.sp_paths.push_back(m.path);
        m.mark_views(m.sp_paths.size());
        return {};
    }
    LOGOS_TRY_VOID(m.writer());
    // The states changed so far are the savepoint's (a rollback to it keeps them).
    LOGOS_TRY_VOID(m.seq_flush());
    LOGOS_TRY_VOID(catch_as_error([&]{
        store::internal::commit(m.snp);
        auto mark = m.snp;
        m.marks.push_back(mark);
        m.savepoints.emplace_back(std::string(name), mark);
        m.sp_paths.resize(m.savepoints.size() - 1);
        m.sp_paths.push_back(m.path);
        m.mark_views(m.sp_paths.size());
        m.sp_twrites.resize(m.savepoints.size() - 1);
        m.sp_twrites.push_back(m.ts() ? m.ts()->writes : 0);
        m.snp = store::internal::branch(*mark);
    }));
    return m.reopen();
}

Expected<void> Storage::rollback_to(std::string_view name, bool internal)
{
    if (!explicit_ && !internal) {
        return sql_error("25P01", "ROLLBACK TO SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    if (m.cl) [[unlikely]] {
        // CL3: the cluster's catalog keeps no inverses (an OLTP store's DDL).
        auto it = std::find_if(m.cl_sps.rbegin(), m.cl_sps.rend(), [&](const auto& x) { return x.first == name; });
        if (it != m.cl_sps.rend()) {
            if (it->second != m.cl_writes) {
                return sql_error_detail("0A000", "rolling back role changes to a savepoint is not supported",
                                        "Roles are kept in the cluster's system database, whose catalog keeps no inverses of its "
                                        "changes; the role statements after the savepoint can only be rolled back with the "
                                        "transaction.");
            }
            m.cl_sps.erase(it.base(), m.cl_sps.end());
        }
    }
    if (m.is_oltp()) return oltp_rollback_to(name);
    auto it = std::find_if(m.savepoints.rbegin(), m.savepoints.rend(), [&](const auto& s) { return s.first == name; });
    if (it == m.savepoints.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    // The session store has no savepoints (SS-2): a temporary relation
    // written since this one can not go back to it.
    const size_t at = size_t(std::distance(m.savepoints.begin(), it.base())) - 1;
    if (m.ts() && at < m.sp_twrites.size() && m.sp_twrites[at] != m.ts()->writes) {
        return sql_error_detail("0A000", "rolling back temporary relations to a savepoint is not supported",
            "A temporary relation was written after the savepoint; temporary relations are kept in the "
            "session's store, which has no savepoints.");
    }
    // The temporary part as it is (none of it is after the savepoint).
    auto tpart = m.ts() ? Impl::temp_part(m.cat()) : nullptr;
    // The savepoint stays; the later ones go (their snapshots are marks).
    m.savepoints.erase(it.base(), m.savepoints.end());
    m.sp_twrites.resize(m.savepoints.size());
    m.seq_drop_cache();   // the rows are as the savepoint's snapshot
    m.sp_paths.resize(m.savepoints.size());
    m.path = m.sp_paths.back();
    auto mark = m.savepoints.back().second;
    // The transaction's branch replaced, its base kept (its marks are on it).
    m.sh->add_branch(m.base);
    m.drop_branch(false);
    LOGOS_TRY_VOID(catch_as_error([&]{ m.snp = store::internal::branch(*mark); }));
    LOGOS_TRY_VOID(m.reopen());
    catalog_->version++;
    aborted_ = false;
    LOGOS_TRY_VOID(m.load());
    if (tpart) Impl::add_part(m.wcat(), *tpart);
    m.views_back(*this, {});
    return {};
}

// OLTP's ROLLBACK TO (F4): the undo log applied backwards to the savepoint's
// mark; a heap row deleted comes back under a new RID, the entries before
// mapped to it.
Expected<void> Storage::oltp_rollback_to(std::string_view name)
{
    auto& m = *impl_;
    auto it = std::find_if(m.osp.rbegin(), m.osp.rend(), [&](const auto& s) { return s.name == name; });
    if (it == m.osp.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    auto& sp = *it;
    if (sp.version != m.catalog_writes) {
        const char* kn = m.sh->swmr ? "SWMR" : "OLTP";
        return sql_error_detail("0A000", std::format("rolling back DDL to a savepoint is not supported by this database's store ({})", kn),
                                std::format("The catalog was changed after the savepoint; an {} store keeps the rows' inverses, not the catalog's.", kn));
    }
    if (m.ts() && sp.twrites != m.ts()->writes) {
        return sql_error_detail("0A000", "rolling back temporary relations to a savepoint is not supported",
            "A temporary relation was written after the savepoint; temporary relations are kept in the "
            "session's store, which has no savepoints.");
    }
    const size_t mark = sp.mark;
    m.undoing = true;
    struct Done { Impl& m; ~Done() { m.undoing = false; } } done{m};
    std::map<std::pair<std::string, int64_t>, int64_t> moved;
    std::vector<ViewKeeper::Relocated> relocated;
    auto at = [&](const std::string& key, int64_t rid) {
        auto f = moved.find({key, rid});
        return f == moved.end() ? rid : f->second;
    };
    while (m.undo.size() > mark) {
        Impl::Undo u = std::move(m.undo.back());
        m.undo.pop_back();
        auto t = catalog().table(u.key);
        if (!t) return make_error(ErrorCode::INVALID_ARGUMENT, "ROLLBACK TO: table {} is gone", u.key);
        const int64_t rid = at(u.key, u.rid);
        if (!u.done) {
            // A write that failed half way: its index keys put back one by one
            // (adding a key is idempotent, removing a missing one does nothing);
            // the row itself was not written.
            LOGOS_TRY_VOID(m.repair(*t, u));
            continue;
        }
        if (u.op == 'i') {
            LOGOS_TRY_VOID(remove(*t, rid, u.nrow));
        }
        else if (u.op == 'u') {
            LOGOS_TRY(const int64_t back, put(*t, rid, u.row, &u.nrow));
            if (back != u.rid2) moved[{u.key, u.rid2}] = back;
        }
        else {
            LOGOS_TRY(const int64_t back, put(*t, std::nullopt, u.row, nullptr));
            if (back != u.rid) {
                moved[{u.key, u.rid}] = back;
                if (m.sh->keeper) relocated.push_back({t->oid, u.rid, back});
            }
        }
    }
    // The rows that came back under new RIDs: the entries that stay, for an
    // earlier savepoint, name them so.
    if (!moved.empty()) {
        for (auto& u: m.undo) {
            u.rid = at(u.key, u.rid);
            if (u.op == 'u') u.rid2 = at(u.key, u.rid2);
        }
    }
    m.seq_cache = sp.seqs;
    m.seq_changed = sp.seq_changed;
    // The savepoint stays; the later ones go.
    m.osp.erase(it.base(), m.osp.end());
    m.sp_paths.resize(m.osp.size());
    m.views_back(*this, relocated);
    if (m.path != m.sp_paths.back()) {
        m.path = m.sp_paths.back();
        rebind();
    }
    // The failed statement's writes undone with the rest: the block goes on.
    aborted_ = false;
    return {};
}

Expected<void> Storage::release(std::string_view name, bool internal)
{
    if (!explicit_ && !internal) {
        return sql_error("25P01", "RELEASE SAVEPOINT can only be used in transaction blocks");
    }
    auto& m = *impl_;
    if (m.cl) [[unlikely]] {
        auto it = std::find_if(m.cl_sps.rbegin(), m.cl_sps.rend(), [&](const auto& x) { return x.first == name; });
        if (it != m.cl_sps.rend()) m.cl_sps.erase(std::prev(it.base()), m.cl_sps.end());
    }
    if (m.is_oltp()) {
        auto it = std::find_if(m.osp.rbegin(), m.osp.rend(), [&](const auto& s) { return s.name == name; });
        if (it == m.osp.rend()) {
            return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
        }
        m.osp.erase(std::prev(it.base()), m.osp.end());
        m.sp_paths.resize(m.osp.size());
        // No savepoint left: the rows' inverses are not needed.
        if (m.osp.empty()) m.drop_undo();
        return {};
    }
    auto it = std::find_if(m.savepoints.rbegin(), m.savepoints.rend(), [&](const auto& s) { return s.first == name; });
    if (it == m.savepoints.rend()) {
        return sql_error("3B001", std::format("savepoint \"{}\" does not exist", name));
    }
    m.savepoints.erase(std::prev(it.base()), m.savepoints.end());
    m.sp_paths.resize(m.savepoints.size());
    m.sp_twrites.resize(m.savepoints.size());
    return {};
}

Expected<void> Storage::begin(bool write)
{
    if (explicit_) {
        // PostgreSQL warns and goes on.
        return {};
    }
    LOGOS_TRY_VOID(begin_statement(write));
    explicit_ = true;
    implicit_ = false;
    impl_->txn_wrote = false;
    impl_->temp_touched = false;
    impl_->txn_path = impl_->path;
    impl_->sp_paths.clear();
    impl_->sp_twrites.clear();
    impl_->drop_undo();
    return {};
}

Expected<void> Storage::commit()
{
    if (!explicit_) {
        return {};
    }
    explicit_ = false;
    implicit_ = false;
    const bool wrote = impl_->txn_wrote;
    impl_->txn_wrote = false;
    return end_statement(true, wrote);
}

void Storage::mark_written() noexcept
{
    impl_->txn_wrote = true;
}

bool Storage::aborted_released() const noexcept
{
    return aborted_ && !impl_->holds_writer && impl_->sp_paths.empty() && !impl_->tp_prepared;
}

void Storage::abort() noexcept
{
    aborted_ = explicit_;
    if (!aborted_) return;
    auto& m = *impl_;
    if (!m.holds_writer || !m.sp_paths.empty() || m.tp_prepared) return;
    const bool implicit = implicit_;
    (void)rollback();
    // The block stays (only its end runs; no snapshot needed for it).
    if (!begin()) explicit_ = true;
    set_implicit(implicit);
    aborted_ = true;
}

Expected<void> Storage::rollback()
{
    if (!explicit_) {
        return {};
    }
    explicit_ = false;
    implicit_ = false;
    aborted_ = false;       // also of one that has no snapshot any more: end_statement() ends nothing then
    if (impl_->path != impl_->txn_path) {
        impl_->path = impl_->txn_path;
        catalog_->version++;
    }
    impl_->txn_wrote = false;
    return end_statement(false);
}
}   // namespace memoria::sql

