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

// The session (docs/sql-architecture-design.md, M1): the API: Database, Statement.

#include "internal.hpp"
#include "../storage/keeper.hpp"

#include <memoria/sql/datalog.hpp>

namespace memoria::sql {

namespace session_impl {

// G16: the session's hook of Storage::keys_hidden.
std::function<bool (uint64_t)> keys_hook(Engine& e)
{
    return [ep = &e](uint64_t rid) {
        auto t = ep->st->catalog().table_of_rid(rid);
        if (!t || !t->rls) return false;
        auto on = rls_applies_for(*ep, rid, std::nullopt, true);
        return on && *on;
    };
}
}   // namespace session_impl

// A session's waits for the branch's writer (CC2): pg_stat_activity's
// wait_event, the waits-for graph's edge to the holder, the cycle through it.
Storage::WaitHooks wait_hook(Engine& e)
{
    Storage::WaitHooks h;
    h.waiting = [&e](bool on, const void* holder) {
        auto& me = session_of(e);
        {
            std::lock_guard lk(me.mutex);
            if (on) {
                me.wait_event_type = "Lock";
                me.wait_event = "transactionid";
            }
            else {
                me.wait_event_type.clear();
                me.wait_event.clear();
            }
        }
        std::lock_guard lk(e.registry->mutex);
        const auto* to = static_cast<const SessionEntry*>(holder);
        me.waits_for = on && to != &me ? to : nullptr;
        if (on && !me.waits_since) me.waits_since = wall_clock_tstz();
        if (!on) me.waits_since = 0;
    };
    h.deadlock = [&e] { return adv::deadlock(*e.registry, session_of(e), e.st->catalog().database_oid()); };
    h.deadlock_after = [&e] {
        auto it = e.settings.find("deadlock_timeout");
        return timeout_of(it == e.settings.end() ? std::string_view("1s") : std::string_view(it->second));
    };
    h.tag = [&e]() -> const void* { return &session_of(e); };
    h.fresh = [&e] { return wait_for_fresh(e); };
    return h;
}

Expected<Database> Database::open()
{
    if (const char* k = std::getenv("MEMORIA_SQL_STORE"); k && (std::string_view(k) == "oltp" || std::string_view(k) == "swmr")) {
        static std::atomic<uint64_t> n{0};
        const char* dir = std::getenv("TMPDIR");
        const std::string_view kn(k);
        const std::string path = std::format("{}/memoria-sql-{}-{}.{}", dir && *dir ? dir : "/tmp", ::getpid(), n++, kn);
        if (jsonb_supported()) {
            LOGOS_TRY_VOID(register_writ_numeric());
        }
        auto e = std::make_shared<Engine>(std::make_shared<Core>());
        LOGOS_TRY(e->st, Storage::create(path, true, kn == "swmr" ? StoreKind::swmr : StoreKind::oltp));
        e->st->set_settings_source(&e->settings);
        e->st->set_interrupt(e->interrupt.get());
        e->st->set_wait_hooks(wait_hook(*e));
        e->st->keys_hidden = keys_hook(*e);
        return Database(std::move(e));
    }
    return DatabaseAccess::memory();
}

Expected<Database> DatabaseAccess::memory()
{
    auto e = std::make_shared<Engine>(std::make_shared<Core>());
    LOGOS_TRY(e->st, Storage::create());
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hooks(wait_hook(*e));
    e->st->keys_hidden = keys_hook(*e);
    return Database(std::move(e));
}

Expected<Database> Database::open(std::string_view path)
{
    return open(path, StoreKind::memory);
}

Expected<Database> Database::open(std::string_view path, StoreKind kind) { return DatabaseAccess::open(path, kind, false); }

Expected<Database> DatabaseAccess::open(std::string_view path, StoreKind kind, bool copied)
{
    // jsonb's numbers in the file's values and keys (Q-R23).
    if (jsonb_supported()) {
        LOGOS_TRY_VOID(register_writ_numeric());
    }
    auto e = std::make_shared<Engine>(std::make_shared<Core>());
    LOGOS_TRY(e->st, Storage::open(std::string(path), kind, copied));
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hooks(wait_hook(*e));
    e->st->keys_hidden = keys_hook(*e);
    Database db(std::move(e));
    if (copied) return db;      // it is not known yet who writes it
    // The temporary schemas a process left (it ended before its sessions did).
    for (const auto& [name, oid]: db.e_->st->catalog().contents().schemas) {
        if (SessionCatalog::is_temp_schema(name)) {
            LOGOS_TRY_VOID(db.exec(std::format("DROP SCHEMA {} CASCADE", sql_ident(name))));
        }
    }
    return db;
}

StoreKind Database::store_kind() const
{
    return e_->st->kind();
}

Database Database::session() const
{
    auto e = std::make_shared<Engine>(e_->core, e_->st->session());
    e->plans->budget(e_->plans->budget());
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hooks(wait_hook(*e));
    e->st->keys_hidden = keys_hook(*e);
    return Database(std::move(e));
}

Expected<Database> Database::branch(std::string_view name) const
{
    StackAnchor anchor;
    LOGOS_TRY(auto st, e_->st->open_branch(name));
    auto core = std::make_shared<Core>();
    core->server_files = e_->core->server_files;
    core->domains = e_->core->domains;
    core->service_peers = e_->core->service_peers;
    core->library = e_->core->library;
    auto e = std::make_shared<Engine>(std::move(core));
    e->st = std::move(st);
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hooks(wait_hook(*e));
    e->st->keys_hidden = keys_hook(*e);
    return Database(std::move(e));
}

std::string Database::branch_name() const { return e_->st->branch(); }

Expected<Database> Database::at(std::string_view at) const
{
    StackAnchor anchor;
    LOGOS_TRY(auto st, e_->st->open_point(at));
    auto core = std::make_shared<Core>();
    core->server_files = e_->core->server_files;
    core->domains = e_->core->domains;
    core->service_peers = e_->core->service_peers;
    core->library = e_->core->library;
    auto e = std::make_shared<Engine>(std::move(core));
    e->st = std::move(st);
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hooks(wait_hook(*e));
    e->st->keys_hidden = keys_hook(*e);
    return Database(std::move(e));
}

void Database::set_history_retention(std::chrono::seconds s) { e_->st->set_history_retention(s); }

bool Database::pinned() const { return e_->st->pinned(); }

void Database::set_implicit_transaction(bool on) { e_->st->set_implicit(on); }

std::string Database::point_id() const { return e_->st->point(); }

std::optional<std::string> Database::take_checkout()
{
    return std::exchange(e_->checkout_to, std::nullopt);
}

bool Database::has_branches() const { return e_->st->has_branches(); }

Expected<void> Database::checkpoint()
{
    // A server's call outside a statement: one of the thread's (A-R1: a
    // StackSuspend inside, unanchored, put back another session's stack top).
    StackAnchor anchor;
    return e_->st->save();
}

Expected<std::optional<int64_t>> Database::tick(std::optional<int64_t> now)
{
    StackAnchor anchor;
    Storage& st = *e_->st;
    TextPool pool;
    std::vector<Value> params;
    Ctx ctx{&st, pool, params, {}, {}, {}};
    struct Polled {
        Storage& st;
        ~Polled() { st.set_poll({}); }
    } polled{st};
    st.set_poll([&ctx] { return ctx.poll_interrupt(); });
    LOGOS_TRY_VOID(arm_interrupt(*e_, ctx));
    return st.tick_views(now ? *now : view_clock());
}

void Database::set_view_clock(int64_t (*clock)()) noexcept { sql::set_view_clock(clock); }

Expected<void> Database::close()
{
    StackAnchor anchor;
    // SS6c: a statement's producer drained (its statement ends; its rows stay readable).
    if (e_->lazy) drain_producer(*e_->lazy);
    auto& st = *e_->st;
    e_->closed = true;
    if (!st.path().empty() && st.in_transaction()) (void)st.rollback();
    // The session's temporary relations go with its store (docs/session-store-design.md, SS-1).
    if (!st.in_transaction()) drop_session_store();
    if (st.path().empty()) return {};
    if (!st.dirty()) return {};
    return st.save();
}

void Database::drop_session_store()
{
    auto& st = *e_->st;
    if (!st.catalog().temp() || st.in_transaction()) return;
    // Its relations, their ON COMMIT actions and the store go.
    st.set_temp(nullptr);
}

uint64_t Database::spills_made() const noexcept
{
    return e_->st->spills_made();
}

uint64_t Database::spills_alive() const noexcept
{
    return e_->st->spills_alive();
}

void Database::close_thread_results() noexcept
{
    e_->st->close_thread_results();
}

uint64_t Database::row_tables_alive() const noexcept
{
    return e_->st->row_tables_alive();
}

void Database::set_temp_dir(std::string dir)
{
    Storage::set_temp_dir(std::move(dir));
}

void Database::set_tsearch_data(std::string dir)
{
    pg_port::set_tsearch_data_dir(std::move(dir));
}

std::string Database::temp_dir()
{
    return Storage::temp_dir();
}

size_t Database::remove_dead_session_files(const std::string& dir)
{
    return Storage::remove_dead_session_files(dir);
}

bool Database::in_transaction() const
{
    return e_->st->in_transaction();
}

bool Database::portable() const
{
    const auto& t = e_->st->catalog().temp();
    return !e_->st->in_transaction() && !(t && !t->name.empty());
}

bool Database::dirty() const
{
    return e_->st->dirty();
}

void Database::set_fiber_sessions()
{
    e_->st->set_fiber_sessions();
}

bool Database::writing() const
{
    return e_->st->writers_busy();
}

bool Database::views_write_sequences() const
{
    return e_->st->views_write_sequences();
}

bool Database::calls_writing_function(std::string_view text) const
{
    return sql::calls_writing_function(*e_->st, text);
}
bool Database::ends_transactions(std::string_view text) const
{
    return sql::ends_transactions(*e_->st, text);
}

void Database::adopt() noexcept
{
    if (e_ && e_->st) e_->st->adopt_writers();
}

void Statement::adopt() noexcept
{
    if (p_ && p_->engine && p_->engine->st) p_->engine->st->adopt_writers();
}

void Database::settle_rows(bool keep) noexcept
{
    Prepared* q = e_->lazy;
    if (!q) return;
    StackAnchor anchor;
    if (q->cursor || keep) drain_producer(*q);
    else stop_producer(*q);
}

void Database::release_view() noexcept
{
    if (in_transaction() || !e_->st) return;
    e_->st->release_view();
}

void Database::release_thread_reads() noexcept
{
    Storage::release_thread_reads();
}

void Database::close_thread_reads_of() const noexcept
{
    e_->st->close_thread_reads_of();
}

Expected<void> Database::copy_to(const std::string& path)
{
    StackAnchor anchor;
    return e_->st->copy_to(path);
}

void Database::set_no_sync(bool on, bool points) noexcept
{
    set_store_no_sync(on, points);
}

void Database::set_commit_flushes(int n) noexcept
{
    set_store_commit_flushes(n);
}

std::string Database::writers_refused() const { return e_->st->writers_refused(); }
std::string Database::damaged() const { return e_->st->damaged(); }

std::string Database::dropped_point() const
{
    return e_->st->dropped_point();
}

Database::CacheBounds Database::default_cache_bounds() noexcept
{
    CacheBounds b;
    Storage::default_cache_bounds(b.writer, b.domain, b.reader);
    return b;
}

Expected<bool> Database::set_cache_bounds(const CacheBounds& bounds)
{
    StackAnchor anchor;
    return e_->st->set_cache_bounds(bounds.writer, bounds.domain, bounds.reader);
}

std::optional<uint64_t> Database::device_reads() const
{
    return e_->st->device_reads();
}

std::optional<uint64_t> Database::cache_resident_bytes() const
{
    return e_->st->cache_resident_bytes();
}

void Database::close_thread_reads() noexcept
{
    Storage::close_thread_reads();
}

void Database::fail_transaction()
{
    if (e_->st->in_transaction()) e_->st->abort();
}

void Database::set_implicit_block(bool on, bool warn)
{
    e_->implicit_block = on;
    e_->implicit_warn = on && warn;
}

void Database::end_implicit_block()
{
    e_->implicit_block = e_->implicit_warn = false;
    restore_locals(*e_);
}

bool Database::transaction_released() const
{
    return e_->st->in_transaction() && e_->st->aborted_released();
}

char Database::transaction_status() const
{
    if (!e_->st->in_transaction()) return 'I';
    return e_->st->aborted() ? 'E' : 'T';
}

bool Database::Settings::has_temp() const
{
    return temp && !temp->name.empty();
}

Database::Settings Database::settings() const
{
    return Settings{e_->st->catalog().search_path(), e_->settings, e_->cursors, e_->prepared, e_->st->catalog().temp(), e_->session,
                    e_->local_saved, e_->local_search_path, e_->registry, e_->st->catalog().database_oid()};
}

void Database::set_settings(Settings s)
{
    if (s.search_path != e_->st->catalog().search_path()) e_->st->set_search_path(std::move(s.search_path));
    auto user = [](const std::map<std::string, std::string>& m) {
        auto it = m.find("session_authorization");
        return it == m.end() ? std::string_view() : std::string_view(it->second);
    };
    const bool other_user = user(e_->settings) != user(s.values);
    e_->settings = std::move(s.values);
    e_->identity_stale = true;
    if (other_user) e_->st->user_changed();
    e_->cursors = std::move(s.cursors);
    e_->prepared = std::move(s.prepared);
    e_->st->set_temp(std::move(s.temp));
    e_->session = std::move(s.session);
    e_->local_saved = std::move(s.local_saved);
    e_->local_search_path = std::move(s.local_search_path);
}

bool Database::begin_anew(const Settings& first)
{
    Engine& e = *e_;
    if (!portable()) return false;
    if (e.session) {
        std::lock_guard lk(e.session->mutex);
        if (!e.session->channels.empty()) return false;
    }
    if (e.cursors) e.cursors->by_name.clear();
    if (e.prepared) e.prepared->by_name.clear();
    if (e.adv_session) adv::release_all(*e.registry, session_of(e), true, false);
    e.adv_session = false;
    e.st->forget_sequences();
    if (auto now = settings(); now.values != first.values || now.search_path != first.search_path || !now.local_saved.empty()) {
        now.values = first.values;
        now.search_path = first.search_path;
        now.local_saved.clear();
        now.local_search_path.reset();
        set_settings(std::move(now));
    }
    e.interrupt->clear();
    return true;
}

void Database::set_session(int32_t pid, std::function<void()> wake)
{
    if (!e_->session) return new_session(*e_, pid, std::move(wake));
    std::lock_guard lk(e_->session->mutex);
    e_->session->pid = pid;
    e_->session->wake = std::move(wake);
}

std::vector<Notification> Database::take_notifications()
{
    if (!e_->session) return {};
    std::lock_guard lk(e_->session->mutex);
    auto& in = e_->session->inbox;
    std::vector<Notification> r(std::make_move_iterator(in.begin()), std::make_move_iterator(in.end()));
    in.clear();
    e_->session->pending.store(false, std::memory_order_relaxed);
    return r;
}

std::vector<Notification> Database::Settings::take_notifications() const
{
    if (!session) return {};
    std::lock_guard lk(session->mutex);
    std::vector<Notification> r(std::make_move_iterator(session->inbox.begin()), std::make_move_iterator(session->inbox.end()));
    session->inbox.clear();
    session->pending.store(false, std::memory_order_relaxed);
    return r;
}

bool Database::Settings::has_notifications() const noexcept
{
    return session && session->pending.load(std::memory_order_acquire);
}

std::string Database::Settings::deadlock_cycle() const
{
    if (!session || !registry) return {};
    return adv::deadlock(*registry, *session, database_oid);
}

bool Database::Settings::waiting() const
{
    if (!session) return false;
    std::lock_guard lk(session->mutex);
    return session->wait_event_type == "Lock";
}

void Database::Settings::set_waiting(bool on, bool acquired, const Settings* holder) const
{
    if (!session) return;
    auto& s = *session;
    const int64_t now = wall_clock_tstz();
    if (registry) {
        // CC2: the edge to the holder (none to itself), under the registry's mutex.
        std::lock_guard rl(registry->mutex);
        const SessionEntry* to = on && holder && holder->session ? holder->session.get() : nullptr;
        s.waits_for = to != &s ? to : nullptr;
        if (on && !s.waits_since) s.waits_since = now;
        if (!on) s.waits_since = 0;
    }
    std::lock_guard lk(s.mutex);
    if (on) {
        if (s.wait_event_type == "Lock") return;   // another holder: the edge only
        s.state = SessionEntry::State::active;
        if (!s.xact_start) s.xact_start = now;
        s.query = s.client_query;
        s.query_start = s.state_change = now;
        s.wait_event_type = "Lock";
        s.wait_event = "transactionid";
        return;
    }
    s.wait_event_type.clear();
    s.wait_event.clear();
    if (!acquired) {
        s.state = SessionEntry::State::idle;
        s.xact_start = 0;
        s.state_change = now;
    }
}

void Database::Settings::set_client_query(std::string text) const
{
    if (!session) return;
    // pg_stat_activity.query: track_activity_query_size's 1024 less the NUL,
    // cut at a character's start (Q-R32: a 4 MB text kept whole).
    constexpr size_t Max = 1023;
    if (text.size() > Max) {
        size_t n = Max;
        while (n > 0 && (uint8_t(text[n]) & 0xC0) == 0x80) n--;
        text.resize(n);
        text.shrink_to_fit();
    }
    std::lock_guard lk(session->mutex);
    session->client_query = std::move(text);
}

void Database::Settings::end_session() const
{
    if (!session) return;
    std::function<void()> wake;
    {
        std::lock_guard lk(session->mutex);
        session->ended = true;
        wake = std::move(session->wake);   // destroyed outside the lock
        session->wake = {};
        session->channels.clear();
        session->inbox.clear();
        session->pending.store(false, std::memory_order_relaxed);
    }
}

Expected<void> Database::add_prepared(std::string_view name, const Statement& st)
{
    if (e_->prepared && e_->prepared->by_name.contains(name)) {
        return sql_error("42P05", std::format("prepared statement \"{}\" already exists", name));
    }
    if (!e_->prepared) e_->prepared = std::make_shared<NamedStatements>();
    e_->prepared->by_name.emplace(std::string(name), NamedStatement{st.p_, false});
    return {};
}

std::optional<Statement> Database::find_prepared(std::string_view name) const
{
    if (!e_->prepared) return std::nullopt;
    auto it = e_->prepared->by_name.find(name);
    if (it == e_->prepared->by_name.end()) return std::nullopt;
    return Statement(it->second.p, e_);
}

bool Database::drop_prepared(std::string_view name)
{
    if (!e_->prepared) return false;
    if (name.empty()) {
        const bool any = !e_->prepared->by_name.empty();
        e_->prepared->by_name.clear();
        return any;
    }
    auto it = e_->prepared->by_name.find(name);
    if (it == e_->prepared->by_name.end()) return false;
    e_->prepared->by_name.erase(it);
    return true;
}

Expected<void> Database::set(std::string_view name, std::string_view value)
{
    LOGOS_TRY_VOID(set_text(*e_, name, value));
    if (e_->session) note_identity(*e_, *e_->session);   // a startup's user and application
    return {};
}

void Database::set_server_parameter(std::string_view name, std::string value)
{
    set_server_default(name, std::move(value));
}

Expected<void> Database::set_startup(std::string_view name, std::string_view value)
{
    LOGOS_TRY_VOID(set(name, value));
    const ParamDef* d = lower_ascii(name) == "search_path" ? nullptr : find_param(name);
    auto& me = session_of(*e_);
    me.reset_values[d ? lower_ascii(d->name) : lower_ascii(name)] = std::string(value);
    // G7c: its user shown at once (another login's CONNECTION LIMIT counts it).
    if (d && lower_ascii(d->name) == "session_authorization") note_identity(*e_, me);
    return {};
}

Expected<std::string> Database::show(std::string_view name) const
{
    return show_setting(*e_, name);
}

Expected<void> Database::refresh()
{
    LOGOS_TRY_VOID(e_->st->refresh());
    return {};
}

std::optional<Database::LoginRole> Database::login_role(std::string_view user) const
{
    auto r = e_->st->catalog().role(user);
    if (!r) return std::nullopt;
    LoginRole l;
    l.login = r->login;
    l.super = r->super;
    l.password = r->password;
    l.connlimit = r->connlimit;
    l.expired = r->valid_until && *r->valid_until < wall_clock_tstz();
    return l;
}

Expected<bool> Database::may_connect(std::string_view user)
{
    std::string lit = "'";
    for (char c: user) {
        lit.push_back(c);
        if (c == '\'') lit.push_back(c);
    }
    lit.push_back('\'');
    LOGOS_TRY(auto st, prepare(std::format("SELECT has_database_privilege({}, current_database(), 'CONNECT')", lit)));
    LOGOS_TRY(bool row, st.step());
    if (!row) return false;
    return format(st.column(0)).value_or("f") == "t";
}

size_t Database::sessions_of(std::string_view user) const
{
    if (!e_->registry) return 0;
    const int32_t me = e_->session ? e_->session->pid.load() : 0;
    size_t n = 0;
    for (const auto& s: e_->registry->live()) {
        if (s->pid == me) continue;
        std::lock_guard lk(s->mutex);
        if (s->user == user) n++;
    }
    return n;
}

bool Database::role_member(std::string_view user, std::string_view role) const
{
    const Storage& st = *e_->st;
    auto u = st.catalog().role(user);
    auto r = st.catalog().role(role);
    return u && r && member_of(st, u->oid, r->oid, 'm');
}

Database::LoginDatabase Database::login_database() const
{
    LoginDatabase l;
    if (auto a = e_->st->catalog().db_attrs(e_->st->catalog().database_oid())) {
        l.allow = a->allowconn;
        l.connlimit = a->connlimit;
    }
    if (e_->registry) {
        const int32_t me = e_->session ? e_->session->pid.load() : 0;
        for (const auto& s: e_->registry->live()) l.sessions += s->pid != me;
    }
    return l;
}

std::vector<std::pair<std::string, std::string>> Database::login_settings(std::string_view user) const
{
    std::vector<std::pair<std::string, std::string>> r;
    auto put = [&](const std::vector<std::string>& cfg) {
        for (const auto& c: cfg) {
            const auto eq = c.find('=');
            if (eq != c.npos) r.emplace_back(c.substr(0, eq), c.substr(eq + 1));
        }
    };
    const Storage& st = *e_->st;
    auto role = st.catalog().role(user);
    auto all = st.catalog().db_attrs(0);
    auto db = st.catalog().db_attrs(st.catalog().database_oid());
    if (all) put(all->config);
    if (db) put(db->config);
    if (role) {
        put(role->config);
        if (db) {
            if (auto it = db->role_config.find(role->oid); it != db->role_config.end()) put(it->second);
        }
    }
    return r;
}

std::shared_ptr<Interrupt> Database::interrupt() const
{
    return e_->interrupt;
}
namespace session_impl {

// The reported parameters and their keys, found once.
const std::vector<std::pair<const ParamDef*, std::string>>& reported_params()
{
    static const auto r = [] {
        std::vector<std::pair<const ParamDef*, std::string>> v;
        for (const auto& p: params()) {
            if (p.reported) v.emplace_back(&p, lower_ascii(p.name));
        }
        return v;
    }();
    return r;
}

template <typename Fn>
void each_reported_of(const std::map<std::string, std::string>& values, const std::vector<std::string>& path, Fn&& fn, bool stands_by = false)
{
    for (const auto& [p, key]: reported_params()) {
        if (stands_by && key == "in_hot_standby") {
            fn(p->name, std::string_view("on"));
            continue;
        }
        auto it = values.find(key);
        fn(p->name, it != values.end() ? std::string_view(it->second) : p->value);
    }
    std::string text;
    for (const auto& n: path) text += (text.empty() ? "" : ", ") + sql_ident(n);
    fn("search_path", text);
}
}   // namespace session_impl

std::vector<std::pair<std::string, std::string>> Database::reported() const
{
    std::vector<std::pair<std::string, std::string>> r;
    each_reported_of(e_->settings, e_->st->catalog().search_path(), [&](std::string_view k, std::string_view v) { r.emplace_back(k, v); }, e_->st->stands_by());
    return r;
}

std::vector<std::pair<std::string, std::string>> Database::reported(const Settings& s)
{
    std::vector<std::pair<std::string, std::string>> r;
    each_reported_of(s.values, s.search_path, [&](std::string_view k, std::string_view v) { r.emplace_back(k, v); });
    return r;
}

void Database::each_reported(const Settings& s, const std::function<void(std::string_view, std::string_view)>& fn)
{
    each_reported_of(s.values, s.search_path, fn);
}

void Database::each_reported(const std::function<void(std::string_view, std::string_view)>& fn) const
{
    each_reported_of(e_->settings, e_->st->catalog().search_path(), fn, e_->st->stands_by());
}

Expected<void> Database::attach(std::string name, std::shared_ptr<const tables::Relation> rel)
{
    LOGOS_TRY(auto e, make_external(std::move(name), std::move(rel)));
    LOGOS_TRY_VOID(e_->st->attach(std::move(e)));
    // Bound plans may name a relation of that name no longer (a view's, a table's):
    // nothing to invalidate, as a name taken is refused.
    return {};
}

namespace {

// `s` bound against the catalog committed now: the session's plan of it, or a new one.
Expected<std::shared_ptr<Prepared>> prepare_parsed(Engine& e, const StmtP& s, std::string_view text, std::span<const SqlType> declared)
{
    LOGOS_TRY_VOID(e.st->refresh());
    const auto fresh = [&]() -> Expected<std::shared_ptr<Prepared>> {
        auto p = std::make_shared<Prepared>();
        p->engine = &e;
        p->stmt = s;
        p->text = std::string(text);
        p->declared.assign(declared.begin(), declared.end());
        LOGOS_TRY_VOID(bind(*p));
        return p;
    };
    if (auto p = e.plans->take(s, declared, e.st->version(), e.settings)) {
        p->text = text;
        if (PlanCache::on_lend) [[unlikely]] {
            LOGOS_TRY(auto again, fresh());
            PlanCache::on_lend(*p, *again);
        }
        return p;
    }
    auto p = fresh();
    if (!p && !e.st->in_transaction() && e.st->reads_fresh()) [[unlikely]] {
        // What it names may be there, and this server not know of it yet.
        const uint64_t version = e.st->version();
        LOGOS_TRY_VOID(wait_for_fresh(e));
        LOGOS_TRY_VOID(e.st->refresh());
        if (e.st->version() != version) p = fresh();
    }
    if (!p) return std::unexpected(std::move(p.error()));
    return e.plans->keep(std::move(*p), e.settings);
}

}   // namespace

Expected<std::vector<StmtP>> Database::parse(std::string_view sql)
{
    return e_->plans->parse(sql);
}

void Database::set_plan_cache(size_t texts)
{
    e_->plans->limit(texts);
}

void Database::set_plan_budget(std::shared_ptr<PlanBudget> b)
{
    e_->plans->budget(std::move(b));
}

void Database::drop_unused_plans()
{
    e_->plans->drop_unused();
}

uint64_t Database::plans_reused() const noexcept
{
    return e_->plans->lent();
}

Expected<Statement> Database::prepare(const StmtP& s, std::span<const SqlType> declared, std::string_view source)
{
    // A script's later statement: its places and its ?'s numbers are the script's.
    if (source.empty() && s->pos != 0) return prepare(s->text, declared);
    StackAnchor anchor;   // the recursions' depth is measured from here (Q-R9)
    auto p = prepare_parsed(*e_, s, source.empty() ? std::string_view(s->text) : source, declared);
    if (!p) {
        if (e_->st->in_transaction()) e_->st->abort();   // as below
        return std::unexpected(std::move(p.error()));
    }
    return Statement(std::move(*p), e_);
}

Expected<Statement> Database::prepare(std::string_view sql, std::span<const SqlType> declared)
{
    StackAnchor anchor;   // the recursions' depth is measured from here (Q-R9)
    auto r = [&]() -> Expected<Statement> {
        LOGOS_TRY(auto stmts, e_->plans->parse(sql));
        if (stmts.size() != 1) {
            return sql_error("42601", stmts.empty() ? "an empty statement" : "cannot prepare more than one statement");
        }
        LOGOS_TRY(auto p, prepare_parsed(*e_, stmts[0], sql, declared));
        return Statement(std::move(p), e_);
    }();
    // PostgreSQL's: an error in a transaction, a statement's parse or bind's
    // too, aborts it.
    if (!r && e_->st->in_transaction()) e_->st->abort();
    return r;
}

Expected<void> Database::exec(std::string_view sql)
{
    StackAnchor anchor;   // the recursions' depth is measured from here (Q-R9)
    auto parsed = e_->plans->parse(sql);
    if (!parsed) {
        fail_transaction();
        return std::unexpected(std::move(parsed.error()));
    }
    auto stmts = std::move(*parsed);
    for (auto& s: stmts) {
        // Bound against the catalog committed now, as prepare()'s (a session
        // made before another's DDL bound against the catalog it began with:
        // 42P01 for a table made since).
        auto p = prepare_parsed(*e_, s, s->text, {});
        if (!p) {
            // As prepare(): an error in a transaction aborts it.
            if (e_->st->in_transaction()) e_->st->abort();
            return std::unexpected(std::move(p.error()));
        }
        Statement st(std::move(*p), e_);
        if (auto r = st.require_no_params(); !r) {
            fail_transaction();
            return r;
        }
        // Its rows not kept (SS6c: nor made by a fiber).
        LOGOS_TRY_VOID(st.stream([]() -> Expected<void> { return {}; }));
    }
    return {};
}

Expected<void> Statement::bind(int index, const Value& v)
{
    if (index < 1) {
        return sql_error("08P01", std::format("there is no parameter ${}", index));
    }
    auto& p = *p_;
    const size_t i = size_t(index - 1);
    if (p.params.size() <= i) p.params.resize(i + 1);
    SqlType t = i < p.param_types.size() ? p.param_types[i] : SqlType{};
    Value x = v;
    // The value's bytes copied: a string's, bytea's, an untyped literal's
    // (the caller's buffer may go before the statement runs).
    if (!x.null && has_bytes(x.type)) {
        x.s = p.param_pool.keep(std::string(x.s));
    }
    LOGOS_TRY(p.params[i], param_value(x, t, p.param_pool));
    return {};
}

void Statement::clear_bindings()
{
    p_->params.clear();
    p_->param_pool.clear();
}

Expected<bool> Statement::step()
{
    StackAnchor anchor;   // the recursions' depth is measured from here (Q-R9)
    auto& p = *p_;
    if (!p.executed) {
        p.executed = true;
        p.streamed = 0;
        // SS6c: a query's rows made by a fiber as they are taken.
        if (lazy_kind(p)) {
            start_producer(p);
        }
        else {
            LOGOS_TRY_VOID(execute_prepared(p));
        }
    }
    if (p.producer) {
        LOGOS_TRY(bool more, producer_next(p));
        if (more) set_extra_float_digits(p.float_digits);
        return more;
    }
    if (p.next < p.rows.size()) {
        p.current.resize(p.rows.arity());
        p.rows.decode(p.next++, p.current);
        // Its rows read as the session's (another session's statement may have run between).
        set_extra_float_digits(p.float_digits);
        return true;
    }
    return false;
}

Expected<void> Statement::stream(const RowSink& sink)
{
    StackAnchor anchor;
    auto& p = *p_;
    if (!p.executed) {
        p.executed = true;
        p.streamed = 0;
        p.sink = &sink;
        auto r = execute_prepared(p);
        p.sink = nullptr;
        if (!r) return r;
    }
    // SS6c: a producer that step()s started: the rest of its rows.
    if (p.producer) {
        while (true) {
            LOGOS_TRY(bool more, step());
            if (!more) return {};
            LOGOS_TRY_VOID(sink());
        }
    }
    // Rows kept: another statement's, or those left after step()s.
    while (p.next < p.rows.size()) {
        p.current.resize(p.rows.arity());
        p.rows.decode(p.next++, p.current);
        set_extra_float_digits(p.float_digits);
        LOGOS_TRY_VOID(sink());
    }
    return {};
}

static_assert(sizeof(StackSuspend) <= 128 && alignof(StackSuspend) <= 16, "Statement::Suspension's storage holds a StackSuspend");

Statement::Suspension::Suspension() noexcept
{
    new (state_) StackSuspend();
}

Statement::Suspension::~Suspension() noexcept
{
    std::launder(reinterpret_cast<StackSuspend*>(state_))->~StackSuspend();
}

void Statement::reset()
{
    if (p_->producer) {
        StackAnchor anchor;
        stop_producer(*p_);
    }
    p_->executed = false;
    p_->streamed = 0;
    p_->rows.clear();
    p_->current.clear();
    p_->next = 0;
}

size_t Statement::column_count() const
{
    describe_dml(*p_);
    return p_->types.size();
}
bool Statement::listens() const { return p_->listens || (p_->copy_inner && p_->copy_inner->listens) || (p_->exec_target && p_->exec_target->listens); }
bool Statement::returns_rows() const
{
    describe_dml(*p_);
    // G2: a query of no columns (a table's of none, `SELECT FROM t`) gives rows too.
    return !p_->types.empty() || (p_->stmt && p_->stmt->kind == SK::select && p_->plan);
}
const std::string& Statement::column_name(size_t i) const { return p_->names[i]; }
SqlType Statement::column_type(size_t i) const { return p_->types[i]; }
ColumnOrigin Statement::column_origin(size_t i) const
{
    // A SELECT's plan (a DML statement's RETURNING: none).
    const auto& p = p_->plan;
    return p && p_->stmt && p_->stmt->kind == SK::select && i < p->origins.size() ? p->origins[i] : ColumnOrigin{};
}
const Value& Statement::column(size_t i) const { return p_->current[i]; }
const std::vector<Notice>& Statement::notices() const { return p_->notices; }
int64_t Statement::changes() const { return p_->changes; }
void Statement::move_to(const Database& d)
{
    reset();
    p_->engine = d.e_.get();
    p_->version = ~uint64_t(0);   // re-planned at its next use, in d's catalog
    owner_ = d.e_;
}

void Database::adopt_prepared(Database& from)
{
    if (!from.e_->prepared) return;
    for (auto& [name, n]: from.e_->prepared->by_name) {
        Statement(n.p, from.e_).move_to(*this);
    }
    e_->prepared = std::move(from.e_->prepared);
}

void Statement::fix_result_shape()
{
    p_->fixed_shape = true;
    if (p_->stmt->kind == SK::select && p_->shape.empty()) {
        p_->shape = p_->types;
        p_->shape_names = p_->names;
    }
}

Expected<void> Statement::require_no_params() const
{
    const size_t n = param_count();
    if (n == 0) return {};
    return sql_error("42P02", std::format("there is no parameter ${}", n));
}

size_t Statement::param_count() const
{
    describe_dml(*p_);
    return p_->param_types.size();
}
SqlType Statement::param_type(size_t i) const
{
    describe_dml(*p_);
    if (i >= p_->param_types.size() || p_->param_types[i].id == TypeId::unknown) return SqlType{TypeId::text};
    return p_->param_types[i];
}
const std::string& Statement::tag() const { return p_->tag; }
bool Statement::writes_sequences() const
{
    return p_->writes_sequences;
}
bool Statement::writes_in_with() const
{
    return p_->stmt && sql::writes_in_with(*p_->stmt);
}

const std::string& Statement::text() const { return p_->text; }

void Statement::copy_streams(CopyStreams s) { p_->copy_io = std::move(s); }

CopyDir Statement::copy_direction() const
{
    const Stmt& s = *p_->stmt;
    if (s.kind != SK::copy || !CopyRef(s).stdio()) return CopyDir::none;
    return CopyRef(s).from() ? CopyDir::in : CopyDir::out;
}

bool Statement::copy_binary() const { return p_->copy_opts.format == CopyFormat::binary; }

size_t Statement::copy_column_count() const
{
    // A client's CopyInResponse or CopyOutResponse goes before the run: the
    // columns of the catalog now (Q-R21). A rebind's error is the run's.
    (void)p_->engine->st->refresh();   // its error is the run's
    if (p_->version != p_->engine->st->version()) (void)rebind(*p_);
    return p_->copy_opts.format == CopyFormat::json ? 1 : p_->copy_names.size();
}

void Database::allow_server_files(bool on) { e_->server_files = on; }

void Database::set_server_hooks(ServerHooks hooks)
{
    e_->domains = std::make_shared<const ServerHooks>(std::move(hooks));
}

void Database::set_waiting(std::function<void(bool)> fn) { e_->waiting = std::move(fn); }
void Database::set_service_peers(ServicePeers peers) { e_->core->service_peers = std::move(peers); }
void Database::set_library(DatalogLibrary library) { e_->core->library = library.text ? std::make_shared<const DatalogLibrary>(std::move(library)) : nullptr; }

void Database::set_name(std::string name)
{
    e_->st->set_name(std::move(name));
}

std::string Database::name() const
{
    return database_name(*e_->st);
}

Expected<Database> Database::open_cluster(std::string_view path, std::function<bool (const UUID&)> decided)
{
    if (jsonb_supported()) {
        LOGOS_TRY_VOID(register_writ_numeric());
    }
    auto e = std::make_shared<Engine>(std::make_shared<Core>());
    LOGOS_TRY(e->st, Storage::open_cluster(std::string(path), std::move(decided)));
    e->st->set_settings_source(&e->settings);
    e->st->set_interrupt(e->interrupt.get());
    e->st->set_wait_hooks(wait_hook(*e));
    e->st->keys_hidden = keys_hook(*e);
    return Database(std::move(e));
}
namespace session_impl {

bool same_role_attributes(const Role& a, const Role& b)
{
    return a.super == b.super && a.inherit == b.inherit && a.createrole == b.createrole && a.createdb == b.createdb
        && a.login == b.login && a.replication == b.replication && a.bypassrls == b.bypassrls && a.connlimit == b.connlimit
        && a.valid_until == b.valid_until && a.password == b.password && a.config == b.config;
}

// CL8 (docs/msqld-cluster-design.md, section 5): a database joined with roles
// of its own (a file from before the cluster, or one the embedded engine
// made) has them taken into the cluster in one transaction (two phases): a
// role of a name the cluster has is the cluster's (its attributes kept, a
// difference written to stderr), the bootstrap superuser's name the
// bootstrap superuser, another made; then their members; every owner, ACL
// item, default privilege, policy's role and the database's attributes
// rewritten to the cluster's RIDs; the own roles' objects removed.
Expected<void> take_own_roles(Engine& e, uint32_t joined_as)
{
    Storage& st = *e.st;
    const auto own = st.catalog().own_roles();
    const auto attrs = st.catalog().own_db_attrs();
    if (own.empty() && attrs.empty()) return {};
    const std::string db = database_name(st);
    auto log = [&](const std::string& m) { std::fprintf(stderr, "memoria: database %s: %s\n", db.c_str(), m.c_str()); };
    LOGOS_TRY_VOID(st.begin_statement(true));
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(st.writing());
        const std::string boot = st.catalog().bootstrap_name("");
        std::unordered_map<uint64_t, uint64_t> map;   // own RID: the cluster's
        for (const auto& x: own) {
            if (is_predef_rid(x->oid)) {
                map[x->oid] = x->oid;
                continue;
            }
            if (x->name == boot) {
                map[x->oid] = 0;
                log(std::format("role \"{}\" is the cluster's bootstrap superuser", x->name));
                continue;
            }
            if (auto c = st.catalog().role(x->name)) {
                map[x->oid] = c->oid;
                if (!same_role_attributes(*c, *x)) log(std::format("role \"{}\": the cluster's attributes kept (this database's differ)", x->name));
                continue;
            }
            Role n = *x;
            n.oid = 0;
            n.members.clear();
            LOGOS_TRY(map[x->oid], st.create_role(std::move(n)));
        }
        auto to = [&](uint64_t rid) {
            if (rid == 0 || rid == AclPublic || is_db_rid(rid)) return rid;
            auto it = map.find(rid);
            return it == map.end() ? rid : it->second;
        };
        // The members, by the cluster's RIDs (those it has kept).
        for (const auto& x: own) {
            const uint64_t target = map.at(x->oid);
            if (x->members.empty() || !target) continue;
            auto c = st.catalog().role_by_rid(target);
            if (!c) continue;
            Role n = *c;
            for (Role::Member m: x->members) {
                m.member = to(m.member);
                m.grantor = to(m.grantor);
                m.pg_oid = 0;
                if (m.member == target) continue;
                if (std::ranges::any_of(n.members, [&](const Role::Member& y) { return y.member == m.member && y.grantor == m.grantor; })) continue;
                // H-R15: a membership that closes a loop with the cluster's (or
                // another file's taken before) is not taken (AddRoleMems' check:
                // the role already a member of its new member). Each file was
                // loop-free alone; together they made one.
                if (member_of(st, target, m.member, 'm')) {
                    auto mr = st.catalog().role_by_rid(m.member);
                    const std::string mn = mr ? mr->name : std::to_string(m.member);
                    log(std::format("role \"{}\" not made a member of role \"{}\": \"{}\" is a member of \"{}\"", mn, c->name, c->name, mn));
                    continue;
                }
                n.members.push_back(m);
            }
            if (n.members.size() != c->members.size()) { LOGOS_TRY_VOID(st.replace_role(std::move(n))); }   // before the next role's check
        }
        // ACL items rewritten; two of one grantee and grantor now (two roles
        // taken as one) merged.
        auto items = [&](std::vector<AclItem>& v) {
            bool changed = false;
            std::vector<AclItem> out;
            for (AclItem a: v) {
                const uint64_t g = to(a.grantee), by = to(a.grantor);
                changed |= g != a.grantee || by != a.grantor;
                a.grantee = g;
                a.grantor = by;
                auto same = std::ranges::find_if(out, [&](const AclItem& y) { return y.grantee == g && y.grantor == by; });
                if (same != out.end()) {
                    same->privs |= a.privs;
                    same->grants |= a.grants;
                }
                else {
                    out.push_back(a);
                }
            }
            v = std::move(out);
            return changed;
        };
        for (const auto& [rid, owner]: st.catalog().owners()) {
            if (to(owner) != owner) { LOGOS_TRY_VOID(st.set_owner(rid, to(owner))); }
        }
        // SV1: the user mappings, found by their roles: made anew, after all with other
        // roles are gone (a role's new RID may be another's old one).
        std::vector<std::shared_ptr<UserMapping>> mappings;
        for (const auto& s: st.catalog().servers()) {
            for (const auto& x: st.catalog().user_mappings(s->oid)) {
                if (to(x->role) == x->role) continue;
                mappings.push_back(std::make_shared<UserMapping>(*x));
            }
        }
        for (const auto& x: mappings) { LOGOS_TRY_VOID(st.drop_user_mapping(x->oid)); }
        for (auto& x: mappings) {
            x->role = to(x->role);
            x->oid = 0;
            if (st.catalog().user_mapping(x->server, x->role)) {   // two roles taken as one
                log(std::format("server \"{}\": one user mapping of two kept for role \"{}\"", st.catalog().server_by_rid(x->server)->name, role_name_of(e, x->role)));
                continue;
            }
            LOGOS_TRY_VOID(st.put_user_mapping(std::move(x)));
        }
        for (uint64_t rid: st.catalog().acl_objects()) {
            if (is_db_rid(rid)) continue;
            auto a = st.catalog().acl_of(rid);
            if (!a) continue;
            Acl n = *a;
            bool changed = false;
            if (n.obj) changed |= items(*n.obj);
            for (auto& [at, v]: n.cols) changed |= items(v);
            if (changed) { LOGOS_TRY_VOID(st.set_acl(rid, std::move(n))); }
        }
        {
            auto d = st.catalog().default_acls();
            bool changed = false;
            for (auto& x: d) {
                const uint64_t r2 = to(x.role);
                changed |= r2 != x.role;
                x.role = r2;
                changed |= items(x.items);
            }
            if (changed) { LOGOS_TRY_VOID(st.set_default_acls(std::move(d))); }
        }
        std::vector<std::pair<std::string, Policy>> policies;
        for (const auto& t: st.catalog().contents().tables) {
            for (const auto& pol: t->policies) policies.emplace_back(rel_key(t->schema, t->name), pol);
        }
        for (auto& [key, pol]: policies) {
            Policy n = pol;
            bool changed = false;
            std::vector<uint64_t> roles;
            for (uint64_t x: n.roles) {
                const uint64_t y = x ? to(x) : 0;   // 0: PUBLIC
                changed |= y != x;
                if (x && !y) {
                    log(std::format("policy {}: the bootstrap superuser dropped from its roles", n.name));
                    continue;
                }
                roles.push_back(y);
            }
            if (!changed) continue;
            n.roles = std::move(roles);
            const std::string name = n.name;
            LOGOS_TRY_VOID(st.replace_policy(key, name, n));
        }
        // The database's attributes (and ALTER ROLE ALL's): the cluster's
        // when it has some already.
        for (const auto& a: attrs) {
            if (st.catalog().db_attrs(a->datoid == joined_as ? st.catalog().database_oid() : a->datoid)) {
                log(std::format("the attributes of database OID {}: the cluster's kept", a->datoid));
                continue;
            }
            DbAttrs n = *a;
            n.rid = 0;
            if (n.datoid == joined_as) n.datoid = st.catalog().database_oid();   // H-R15: renumbered at the join
            n.owner = to(n.owner);
            if (n.acl) {
                Acl x = *n.acl;
                if (x.obj) items(*x.obj);
                n.acl = std::make_shared<const Acl>(std::move(x));
            }
            decltype(n.role_config) rc;
            for (auto& [rid, cfg]: n.role_config) rc[to(rid)] = std::move(cfg);
            n.role_config = std::move(rc);
            LOGOS_TRY_VOID(st.set_db_attrs(std::move(n)));
        }
        LOGOS_TRY_VOID(st.forget_own_roles());
        log(std::format("{} role{} taken into the cluster", own.size(), own.size() == 1 ? "" : "s"));
        return {};
    }();
    LOGOS_TRY_VOID(st.end_statement(bool(r)));
    return r;
}
}   // namespace session_impl

Expected<void> Database::set_cluster(const Database& cluster)
{
    StackAnchor anchor;
    const uint32_t before = e_->st->catalog().database_oid();
    LOGOS_TRY_VOID(e_->st->set_cluster(*cluster.e_->st));
    return take_own_roles(*e_, before);
}

bool Database::decided(const UUID& mark) const
{
    return e_->st->catalog().decided(mark);
}

void Database::set_two_phase_hook(std::function<void (int step)> fn)
{
    Storage::set_two_phase_hook(std::move(fn));
}

void Database::set_cluster_runner(std::function<void (const std::function<void ()>&)> run)
{
    e_->st->set_cluster_runner(std::move(run));
}

Expected<void> Database::set_cluster_superuser(std::string name)
{
    StackAnchor anchor;
    return e_->st->set_cluster_superuser(std::move(name));
}

std::string Database::cluster_superuser() const
{
    return e_->st->catalog().cluster_superuser();
}

std::vector<uint32_t> Database::cluster_databases() const
{
    return e_->st->databases_with_attrs();
}

size_t Database::role_references(uint64_t rid) const
{
    return e_->st->role_references(rid);
}

uint32_t Database::database_oid() const
{
    return e_->st->catalog().database_oid();
}

Expected<void> Database::set_database_oid(uint32_t oid)
{
    StackAnchor anchor;
    // The write's entry in the registry (its writer's wait) is no session's: dropped.
    const bool had = bool(e_->session);
    auto r = e_->st->set_database_oid(oid);
    if (!had) e_->session.reset();
    return r;
}

std::string Database::locale() const
{
    return e_->st->catalog().ctype_utf8() ? "C.UTF-8" : "C";
}

Expected<void> Database::set_locale(std::string_view locale)
{
    StackAnchor anchor;
    const bool had = bool(e_->session);   // as set_database_oid's
    auto r = e_->st->set_locale(locale);
    if (!had) e_->session.reset();
    return r;
}

}   // namespace memoria::sql

