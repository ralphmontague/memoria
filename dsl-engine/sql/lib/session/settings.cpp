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

// The session (docs/sql-architecture-design.md, M1): statements' shared declarations; the session's roles, SET and SHOW, advisory locks, NOTIFY.

#include "internal.hpp"

namespace memoria::sql {

namespace session_impl {

// A CALL's result: the procedure's OUT arguments (none: no rows).
void call_shape(const Function& f, std::vector<std::string>& names, std::vector<SqlType>& types)
{
    names.clear();
    types.clear();
    if (f.cols.empty() && !(f.ret.id != TypeId::record && !f.ret_void)) return;
    if (f.ret.id == TypeId::record && !f.cols.empty()) {
        for (const auto& [n, t]: f.cols) {
            names.push_back(n);
            types.push_back(t);
        }
    }
    else {
        names.push_back(f.cols.empty() ? f.name : f.cols[0].first);
        types.push_back(f.ret);
    }
}

std::string lower_ascii(std::string_view s)
{
    std::string r(s);
    for (auto& c: r) c = char(std::tolower(uint8_t(c)));
    return r;
}

// The session's settings (settings.hpp): search_path the storage's, the
// others the engine's texts.
Expected<std::string> show_setting(const Engine& e, std::string_view name)
{
    if (lower_ascii(name) == "search_path") {
        // PostgreSQL's text of the list: its names quoted where they must be.
        std::string text;
        for (const auto& n: e.st->catalog().search_path()) {
            text += (text.empty() ? "" : ", ") + sql_ident(n);
        }
        return text;
    }
    const ParamDef* def = find_param(name);
    if (!def) {
        return sql_error("42704", std::format("unrecognized configuration parameter \"{}\"", name));
    }
    const auto key = lower_ascii(def->name);
    if (e.st && e.st->stands_by() && (key == "transaction_read_only" || key == "in_hot_standby")) [[unlikely]] return "on";
    auto it = e.settings.find(key);
    if (it != e.settings.end()) return it->second;
    // A transaction's mode not set: its default_ parameter's (Q-R27).
    if (key.starts_with("transaction_")) {
        if (auto d = e.settings.find("default_" + key); d != e.settings.end()) return d->second;
    }
    return std::string(param_default(*def));
}

// A transaction's mode changed in it: PostgreSQL's checks (check_transaction_
// read_only, _isolation, _deferrable; review Q-R5). `value`: the new one.
Expected<void> check_transaction_mode(Engine& e, std::string_view key, std::string_view value)
{
    if (!e.st->in_transaction()) return {};
    auto current = [&](std::string_view k, std::string_view def) {
        auto it = e.settings.find(std::string(k));
        return it != e.settings.end() ? it->second : std::string(def);
    };
    const bool sub = !e.sp_settings.empty();
    if (key == "transaction_read_only") {
        if (value == "off" && e.st->stands_by()) return sql_error("0A000", "cannot set transaction read-write mode during recovery");
        if (current(key, "off") == "on" && value == "off") {
            if (sub) return sql_error("25001", "cannot set transaction read-write mode inside a read-only transaction");
            if (e.txn_queried) return sql_error("25001", "transaction read-write mode must be set before any query");
        }
    }
    else if (key == "transaction_isolation") {
        if (current(key, "serializable") != value) {
            if (e.txn_queried) return sql_error("25001", "SET TRANSACTION ISOLATION LEVEL must be called before any query");
            if (sub) return sql_error("25001", "SET TRANSACTION ISOLATION LEVEL must not be called in a subtransaction");
        }
    }
    else if (key == "transaction_deferrable") {
        if (sub) return sql_error("25001", "SET TRANSACTION [NOT] DEFERRABLE cannot be called within a subtransaction");
        if (e.txn_queried) return sql_error("25001", "SET TRANSACTION [NOT] DEFERRABLE must be called before any query");
    }
    return {};
}

// ---- G7 (docs/sql-pg-gaps-design.md): the session's roles

std::string setting_or_default(const Engine& e, std::string_view key)
{
    if (auto it = e.settings.find(std::string(key)); it != e.settings.end()) return it->second;
    const ParamDef* d = find_param(key);
    return d ? std::string(d->value) : std::string();
}

// The user the session started as (its startup's; the engine's default).
std::string login_user(const Engine& e)
{
    if (e.session) {
        if (auto it = e.session->reset_values.find("session_authorization"); it != e.session->reset_values.end()) return it->second;
    }
    return std::string(find_param("session_authorization")->value);
}

std::string session_user_of(const Engine& e) { return setting_or_default(e, "session_authorization"); }

std::string current_user_of(const Engine& e)
{
    auto r = setting_or_default(e, "role");
    return r.empty() || r == "none" ? session_user_of(e) : r;
}

// R1: the bootstrap superuser's name: the session's starting user when no
// role of the database has it.
std::string bootstrap_name(const Engine& e)
{
    return e.st->catalog().bootstrap_name(login_user(e));
}

Who who_named(const Storage& st, std::string name)
{
    Who w;
    w.role = st.catalog().role(name);
    w.name = std::move(name);
    w.rid = w.role ? w.role->oid : 0;
    w.super = !w.role || w.role->super;
    return w;
}

Who current_who(const Engine& e) { return who_named(*e.st, current_user_of(e)); }
Who session_who(const Engine& e) { return who_named(*e.st, session_user_of(e)); }

std::string role_name_of(const Engine& e, uint64_t rid)
{
    if (!rid) return bootstrap_name(e);
    auto r = e.st->catalog().role_by_rid(rid);
    return r ? r->name : std::format("unknown (OID={})", rid);
}

// `rid` is `of` or its member through grants of it ('m': any; 'u': whose
// INHERIT option is set, its privileges; 's': whose SET option is).
bool member_of(const Storage& st, uint64_t rid, uint64_t of, char how)
{
    if (rid == of) return true;
    if (of == PgDatabaseOwner) [[unlikely]] {
        // CL7: the current database's owner is its member, implicitly (it has
        // no explicit members).
        const uint64_t owner = st.catalog().owner_of(db_rid(st.catalog().database_oid()));
        return owner != PgDatabaseOwner && member_of(st, rid, owner, how);
    }
    const auto roles = st.catalog().roles();
    std::vector<uint64_t> todo{rid};
    std::set<uint64_t> seen{rid};
    while (!todo.empty()) {
        const uint64_t x = todo.back();
        todo.pop_back();
        for (const auto& r: roles) {
            for (const auto& m: r->members) {
                if (m.member != x || (how == 'u' && !m.inherit) || (how == 's' && !m.set)) continue;
                if (r->oid == of) return true;
                if (seen.insert(r->oid).second) todo.push_back(r->oid);
            }
        }
    }
    return false;
}

// PostgreSQL's has_privs_of_role, member_can_set_role, is_admin_of_role.
bool has_privs_of(const Storage& st, const Who& w, uint64_t of) { return w.super || member_of(st, w.rid, of, 'u'); }
bool can_set_role(const Storage& st, const Who& w, uint64_t of) { return w.super || member_of(st, w.rid, of, 's'); }
bool admin_of(const Storage& st, const Who& w, uint64_t of)
{
    if (w.super) return true;
    auto r = st.catalog().role_by_rid(of);
    if (!r) return false;
    for (const auto& m: r->members) {
        if (m.admin && member_of(st, w.rid, m.member, 'm')) return true;
    }
    return false;
}

// A role as written (CURRENT_USER and the rest marked by the lowering): its
// RID (0: the bootstrap superuser) and name.
Expected<std::pair<uint64_t, std::string>> role_of_spec(const Engine& e, const std::string& spec)
{
    if (spec == "\x01public") return sql_error("42704", "role \"public\" does not exist");
    const bool special = spec == "\x01current_user" || spec == "\x01session_user";
    std::string name = spec == "\x01current_user" ? current_user_of(e) : spec == "\x01session_user" ? session_user_of(e) : spec;
    if (auto r = e.st->catalog().role(name)) return std::pair{r->oid, name};
    if (special || name == bootstrap_name(e)) return std::pair{uint64_t(0), name};
    return sql_error("42704", std::format("role \"{}\" does not exist", name));
}

// SET ROLE's and SET SESSION AUTHORIZATION's checks (PostgreSQL's check_role,
// check_session_authorization).
Expected<void> check_role_setting(Engine& e, std::string_view key, const std::string& v)
{
    if (e.definer_depth) {
        return sql_error("42501", std::format("cannot set parameter \"{}\" within security-definer function", key));
    }
    if (key == "role") {
        if (v == "none") return {};
        auto r = e.st->catalog().role(v);
        if (!r && v != bootstrap_name(e)) return sql_error("22023", std::format("role \"{}\" does not exist", v));
        if (!can_set_role(*e.st, session_who(e), r ? r->oid : 0)) {
            return sql_error("42501", std::format("permission denied to set role \"{}\"", v));
        }
        return {};
    }
    // Before the startup's user is set, anything (the server authenticated it).
    if (!e.session || !e.session->reset_values.contains("session_authorization")) return {};
    auto r = e.st->catalog().role(v);
    if (!r && v != bootstrap_name(e)) return sql_error("22023", std::format("role \"{}\" does not exist", v));
    const auto login = login_user(e);
    if (v != login && !who_named(*e.st, login).super) {
        return sql_error("42501", std::format("permission denied to set session authorization \"{}\"", v));
    }
    return {};
}

Expected<void> set_setting(Engine& e, std::string_view name, const std::vector<std::string>& values)
{
    if (values.empty() && e.session) {
        // A startup's value is the session's default.
        const ParamDef* d = lower_ascii(name) == "search_path" ? nullptr : find_param(name);
        const auto k = d ? lower_ascii(d->name) : lower_ascii(name);
        if (auto it = e.session->reset_values.find(k); it != e.session->reset_values.end()) {
            const std::string v = it->second;
            return set_text(e, name, v);
        }
    }
    if (lower_ascii(name) == "search_path") {
        e.st->set_search_path(values.empty() ? std::vector<std::string>{"$user", "public"} : values);
        return {};
    }
    const ParamDef* def = find_param(name);
    if (!def && !values.empty() && lower_ascii(name).starts_with("pg_trgm.") && e.st->catalog().extension("pg_trgm")) {
        // N-R1: the loaded module's prefix (MarkGUCPrefixReserved): no placeholder in it.
        return sql_error_detail_hint("42602", std::format("invalid configuration parameter name \"{}\"", name),
                                     "\"pg_trgm\" is a reserved prefix.", "");
    }
    if (!def && !values.empty()) def = custom_param(name);   // G16: a custom option made
    if (!def) {
        return sql_error("42704", std::format("unrecognized configuration parameter \"{}\"", name));
    }
    const auto key = lower_ascii(def->name);
    if (def->sighup) return sql_error("55P02", std::format("parameter \"{}\" cannot be changed now", def->name));   // PB5
    if (values.empty()) {
        if (def->kind == ParamDef::Kind::fixed) {
            return sql_error("55P02", std::format("parameter \"{}\" cannot be changed", def->name));
        }
        // GUC_NO_RESET (Q-R27: taken).
        if (key == "transaction_isolation" || key == "transaction_read_only" || key == "transaction_deferrable") {
            return sql_error("0A000", std::format("parameter \"{}\" cannot be reset", def->name));
        }
        e.settings.erase(key);
        e.identity_stale = true;
        if (key == "session_authorization" || key == "role") e.st->user_changed();
        return {};
    }
    // A list only for a list's parameter (Q-R27: `SET application_name = a, b`).
    if (values.size() > 1 && key != "datestyle") {
        return sql_error("42601", std::format("SET {} takes only one argument", def->name));
    }
    std::string text;
    for (const auto& v: values) text += (text.empty() ? "" : ", ") + v;
    LOGOS_TRY(auto v, check_setting(*def, text, e.st ? &e.st->catalog().ts() : nullptr));
    // A transaction's mode outside one: no effect (PostgreSQL's: the
    // statement's own transaction has it; Q-R9: it stuck to the session).
    if ((key == "transaction_read_only" || key == "transaction_isolation" || key == "transaction_deferrable")
        && (!e.st->in_transaction())) {
        return {};
    }
    LOGOS_TRY_VOID(check_transaction_mode(e, key, v));
    if (key == "role" || key == "session_authorization") {
        LOGOS_TRY_VOID(check_role_setting(e, key, v));
        if (key == "session_authorization") e.settings.erase("role");   // SetSessionAuthorization: the role none
    }
    e.settings[key] = std::move(v);
    e.identity_stale = true;
    if (key == "session_authorization" || key == "role") e.st->user_changed();
    return {};
}

// SET's text form: search_path's list split as SET's.
Expected<void> set_text(Engine& e, std::string_view name, std::string_view value)
{
    if (lower_ascii(name) == "search_path") {
        // PostgreSQL's SplitIdentifierString (Q-R27: an empty text was RESET,
        // names not folded, `a b` taken as ab): names at commas, spaces
        // around them; unquoted ones in lower case, quoted ones with "" a
        // quote; each cut to 63 bytes. An empty text: an empty path.
        auto bad = [&] {
            return sql_error_detail("22023", std::format("invalid value for parameter \"search_path\": \"{}\"", value),
                                    "List syntax is invalid.");
        };
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
        std::vector<std::string> path;
        size_t i = 0;
        while (i < value.size() && space(value[i])) i++;
        if (i < value.size()) {
            while (true) {
                std::string cur;
                if (value[i] == '"') {
                    i++;
                    while (true) {
                        if (i >= value.size()) return bad();
                        if (value[i] == '"') {
                            if (i + 1 < value.size() && value[i + 1] == '"') {
                                cur += '"';
                                i += 2;
                                continue;
                            }
                            i++;
                            break;
                        }
                        cur += value[i++];
                    }
                }
                else {
                    const size_t from = i;
                    while (i < value.size() && value[i] != ',' && !space(value[i])) cur += char(std::tolower(uint8_t(value[i++])));
                    if (i == from) return bad();
                }
                if (cur.size() > 63) {
                    size_t n = 63;
                    while (n > 0 && (uint8_t(cur[n]) & 0xC0) == 0x80) n--;
                    cur.resize(n);
                }
                path.push_back(std::move(cur));
                while (i < value.size() && space(value[i])) i++;
                if (i == value.size()) break;
                if (value[i] != ',') return bad();
                i++;
                while (i < value.size() && space(value[i])) i++;
            }
        }
        e.st->set_search_path(std::move(path));
        return {};
    }
    return set_setting(e, name, {std::string(value)});
}

// The session's cursor of that name (34000 when there is none).
Expected<Cursor*> find_cursor(Engine& e, const std::string& name)
{
    if (e.cursors) {
        if (auto it = e.cursors->by_name.find(name); it != e.cursors->by_name.end()) return it->second.get();
    }
    return sql_error("34000", std::format("cursor \"{}\" does not exist", name));
}

// The session's prepared statement of that name (26000 when there is none).
Expected<std::shared_ptr<Prepared>> find_prepared(Engine& e, std::string_view name)
{
    if (e.prepared) {
        if (auto it = e.prepared->by_name.find(name); it != e.prepared->by_name.end()) return it->second.p;
    }
    return sql_error("26000", std::format("prepared statement \"{}\" does not exist", name));
}

// The session's entry in the registry, made on the first need (embedded: the
// process's ID).
int64_t wall_clock_tstz()
{
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch());
    return int64_t(us.count()) - int64_t(946684800) * 1000000;   // from 2000-01-01, PostgreSQL's epoch
}

SessionEntry& session_of(Engine& e)
{
    if (!e.session) new_session(e, int32_t(::getpid()), {});
    return *e.session;
}
// All that the other sessions read without its lock is there before it is registered.
void new_session(Engine& e, int32_t pid, std::function<void()> wake)
{
    auto s = std::make_shared<SessionEntry>();
    s->pid = pid;
    s->wake = std::move(wake);
    s->backend_start = wall_clock_tstz();
    s->state_change = s->backend_start;
    e.session = std::move(s);
    e.registry->add(e.session);
}
namespace adv {

// A request of `me` (excl or shared, waiting at `seq`; none: UINT64_MAX)
// conflicts with another session's hold of a conflicting mode or its earlier wait.
bool conflicts(const AdvisoryLock& l, const SessionEntry* me, bool excl, uint64_t seq)
{
    for (const auto& h: l.holds) {
        if (h.who != me && (excl || h.excl)) return true;
    }
    for (const auto& w: l.waits) {
        if (w.who != me && w.seq < seq && (excl || w.excl)) return true;
    }
    return false;
}

bool take(SessionRegistry& r, const SessionEntry& me, AdvisoryKey k, bool excl, bool xact, bool wait)
{
    std::lock_guard lk(r.mutex);
    auto& l = r.advisory[k];
    auto mine = std::ranges::find_if(l.waits, [&](const auto& w) { return w.who == &me; });
    if (conflicts(l, &me, excl, mine != l.waits.end() ? mine->seq : UINT64_MAX)) {
        if (wait && mine == l.waits.end()) l.waits.push_back({&me, me.pid, excl, ++r.advisory_seq, wall_clock_tstz()});
        return false;
    }
    if (mine != l.waits.end()) l.waits.erase(mine);
    auto h = std::ranges::find_if(l.holds, [&](const auto& x) { return x.who == &me && x.excl == excl; });
    if (h == l.holds.end()) {
        l.holds.push_back({&me, me.pid, excl, 0, 0});
        h = std::prev(l.holds.end());
    }
    (xact ? h->xact : h->session)++;
    return true;
}

void unwait(SessionRegistry& r, const SessionEntry& me, AdvisoryKey k)
{
    std::lock_guard lk(r.mutex);
    auto it = r.advisory.find(k);
    if (it == r.advisory.end()) return;
    std::erase_if(it->second.waits, [&](const auto& w) { return w.who == &me; });
    if (it->second.holds.empty() && it->second.waits.empty()) r.advisory.erase(it);
}

// One hold released: a session's (`xact` false) or a transaction's. False: none.
bool release(SessionRegistry& r, const SessionEntry& me, AdvisoryKey k, bool excl, bool xact)
{
    std::lock_guard lk(r.mutex);
    auto it = r.advisory.find(k);
    if (it == r.advisory.end()) return false;
    auto& hs = it->second.holds;
    auto h = std::ranges::find_if(hs, [&](const auto& x) { return x.who == &me && x.excl == excl; });
    if (h == hs.end() || (xact ? h->xact : h->session) == 0) return false;
    (xact ? h->xact : h->session)--;
    if (h->session == 0 && h->xact == 0) hs.erase(h);
    if (hs.empty() && it->second.waits.empty()) r.advisory.erase(it);
    return true;
}

// Every hold of `me` of the kinds asked, and its waits.
void release_all(SessionRegistry& r, const SessionEntry& me, bool session, bool xact)
{
    std::lock_guard lk(r.mutex);
    for (auto it = r.advisory.begin(); it != r.advisory.end();) {
        auto& l = it->second;
        for (auto& h: l.holds) {
            if (h.who != &me) continue;
            if (session) h.session = 0;
            if (xact) h.xact = 0;
        }
        std::erase_if(l.holds, [](const auto& h) { return h.session == 0 && h.xact == 0; });
        if (session && xact) std::erase_if(l.waits, [&](const auto& w) { return w.who == &me; });
        if (l.holds.empty() && l.waits.empty()) it = r.advisory.erase(it);
        else ++it;
    }
}

const char* mode(bool excl) { return excl ? "ExclusiveLock" : "ShareLock"; }

// The waits-for cycle through `me`'s wait (DeadLockCheck's, for advisory
// locks): its lines, PostgreSQL's DETAIL; empty: none. An explicit stack
// (the sessions may be many).
std::string deadlock(SessionRegistry& r, const SessionEntry& me, uint32_t db)
{
    // CC2: a wait for the writer names its holder by its entry, which may
    // have ended since: followed only to a live one (kept alive here, let go
    // of after the registry's lock).
    std::vector<std::shared_ptr<SessionEntry>> live = r.live();
    std::lock_guard lk(r.mutex);
    struct Edge {
        const SessionEntry* to;
        std::string line;
    };
    auto alive = [&](const SessionEntry* s) {
        return std::ranges::any_of(live, [&](const auto& e) { return e.get() == s; });
    };
    auto edges_of = [&](const SessionEntry* s) {
        std::vector<Edge> out;
        // CC2: the branch's writer (a server's database: its lock).
        if (s->waits_for && alive(s->waits_for)) {
            out.push_back({s->waits_for, std::format("Process {} waits for ExclusiveLock on the writer of database {}; blocked by process {}.",
                                                     s->pid.load(), db, s->waits_for->pid.load())});
        }
        for (const auto& [k, l]: r.advisory) {
            auto w = std::ranges::find_if(l.waits, [&](const auto& x) { return x.who == s; });
            if (w == l.waits.end()) continue;
            auto add = [&](const SessionEntry* b, int32_t pid) {
                out.push_back({b, std::format("Process {} waits for {} on advisory lock [{},{},{},{}]; blocked by process {}.", w->pid,
                                              mode(w->excl), db, k.f2, k.f3, k.f4, pid)});
            };
            for (const auto& h: l.holds) {
                if (h.who != s && (w->excl || h.excl)) add(h.who, h.pid);
            }
            for (const auto& x: l.waits) {
                if (x.who != s && x.seq < w->seq && (w->excl || x.excl)) add(x.who, x.pid);
            }
            break;   // a session waits for one lock
        }
        return out;
    };
    struct Frame {
        std::vector<Edge> edges;
        size_t next{};
    };
    std::vector<Frame> stack;
    std::vector<std::string> path;
    std::set<const SessionEntry*> seen{&me};
    stack.push_back({edges_of(&me)});
    while (!stack.empty()) {
        auto& f = stack.back();
        if (f.next == f.edges.size()) {
            stack.pop_back();
            if (!path.empty()) path.pop_back();
            continue;
        }
        const Edge e = f.edges[f.next++];
        if (e.to == &me) {
            std::string r2;
            for (const auto& x: path) r2 += x + "\n";
            return r2 + e.line;
        }
        if (!seen.insert(e.to).second) continue;
        path.push_back(e.line);
        stack.push_back({edges_of(e.to)});
    }
    return {};
}
}   // namespace adv

}   // namespace session_impl

Engine::~Engine()
{
    if (session && (adv_session || !adv_xact.empty())) adv::release_all(*registry, *session, true, true);
}
namespace session_impl {

// The transaction's advisory holds released at its end (G13).
void advisory_at_end(Engine& e)
{
    if (e.adv_xact.empty()) [[likely]] return;
    adv::release_all(*e.registry, session_of(e), false, true);
    e.adv_xact.clear();
}

// The session's user and application_name, as its entry shows them
// (pg_stat_activity). The user is the one it logged in as (PostgreSQL's
// st_userid and MyProc->roleId; H-R15: it was session_authorization's, and a
// superuser's session under SET SESSION AUTHORIZATION was a non-superuser's
// to cancel and terminate).
void note_identity(Engine& e, SessionEntry& me)
{
    e.identity_stale = false;
    auto value = [&](std::string_view key) -> std::string_view {
        if (auto it = e.settings.find(std::string(key)); it != e.settings.end()) return it->second;
        const ParamDef* d = find_param(key);
        return d ? d->value : std::string_view{};
    };
    std::lock_guard lk(me.mutex);
    if (auto u = login_user(e); me.user != u) me.user = std::move(u);
    if (auto a = value("application_name"); me.application != a) me.application = a;
}

// A NOTIFY of the transaction (PostgreSQL's limits; one of a channel and
// payload already sent in it: sent once).
Expected<void> queue_notify(Engine& e, std::string_view channel, std::string_view payload)
{
    if (channel.empty()) return sql_error("22023", "channel name cannot be empty");
    if (channel.size() >= 64) return sql_error("22023", "channel name too long");
    if (payload.size() >= 8000) return sql_error("22023", "payload string too long");
    if (e.st->stands_by()) return e.st->standby_error("execute NOTIFY");
    session_of(e);
    std::pair<std::string, std::string> n{std::string(channel), std::string(payload)};
    if (!e.note_set.insert(n).second) return {};
    e.notes.push_back(std::move(n));
    return {};
}

void notify_at_end(Engine& e, bool committed)
{
    auto notes = std::exchange(e.notes, {});
    auto listens = std::exchange(e.listens, {});
    e.note_set.clear();
    e.sp_notify.clear();
    e.sp_cursors.clear();
    e.sp_sub.clear();
    e.created_in.clear();
    e.truncated_in.clear();
    e.top_sub = ++e.sub_seq;
    advisory_at_end(e);
    actors_at_end(e, committed);
    if (!committed || (notes.empty() && listens.empty())) return;
    deliver(e, listens, notes);
}

// A committed transaction's LISTEN operations applied, its NOTIFYs delivered.
void deliver(Engine& e, const std::vector<std::pair<char, std::string>>& listens,
             const std::vector<std::pair<std::string, std::string>>& notes)
{
    auto& me = session_of(e);
    {
        std::lock_guard lk(me.mutex);
        for (auto& [op, ch]: listens) {
            if (op == 'l') me.channels.insert(ch);
            else if (ch.empty()) me.channels.clear();
            else if (auto it = me.channels.find(ch); it != me.channels.end()) me.channels.erase(it);
        }
    }
    if (notes.empty()) return;
    std::vector<std::function<void()>> woken;
    for (auto& t: e.registry->live()) {
        std::lock_guard lk(t->mutex);
        bool got = false;
        for (const auto& [ch, pl]: notes) {
            if (!t->channels.contains(ch)) continue;
            t->inbox.push_back(Notification{me.pid, ch, pl});
            t->pending.store(true, std::memory_order_release);
            got = true;
        }
        if (got && t->wake) woken.push_back(t->wake);
    }
    // Outside the entries' locks: a wake may post to another thread.
    for (auto& w: woken) w();
}

void forget_after(Engine& e, uint64_t mark)
{
    for (; !e.at_commit.empty() && e.at_commits > mark; e.at_commits--) {
        if (!e.at_commit.back().type.empty()) e.actor_sent.erase(e.at_commit.back().actor);      // it will not be made
        e.at_commit.pop_back();
    }
}

// ROLLBACK TO: the work after savepoint `i` dropped.
void notify_rollback_to(Engine& e, size_t i)
{
    if (i >= e.sp_notify.size()) return;
    const auto [n, l, m] = e.sp_notify[i];
    forget_after(e, m);
    e.notes.resize(std::min(n, e.notes.size()));
    e.listens.resize(std::min(l, e.listens.size()));
    e.note_set = {e.notes.begin(), e.notes.end()};
}

void remember_session_set(Engine& e, std::string_view name, bool local)
{
    const bool path = lower_ascii(name) == "search_path";
    const ParamDef* def = path ? nullptr : find_param(name);
    // A custom option set for the first time (set_setting makes it after this):
    // SET LOCAL's and set_config(..., true)'s value ends with the transaction too.
    if (!def && !path && local) def = custom_param(name);
    const std::string key = def ? lower_ascii(def->name) : std::string();
    if (local) {
        // H-R5: a setting a call puts back at its end is not the
        // transaction's: SET LOCAL of it inside lasts until the call's end
        // (PostgreSQL's GUC nest level). Remembered here, the statement's end
        // would put back the call's value (a SECURITY DEFINER's role).
        const std::string held = path ? std::string("search_path") : key;
        if (!held.empty() && std::ranges::any_of(e.fn_frames, [&](const FnFrame* f) { return f->holds(held); })) return;
        if (path && !e.local_search_path) e.local_search_path = e.st->catalog().search_path();
        if (def && !e.local_saved.contains(key)) {
            const auto it = e.settings.find(key);
            e.local_saved[key] = it == e.settings.end() ? std::nullopt : std::optional<std::string>(it->second);
        }
    }
    else {
        if (path) e.local_search_path.reset();
        if (def) e.local_saved.erase(key);
        // G7c: a plain SET in a function outlives its call (a SET clause's
        // value is put back only when nothing set it since).
        if (!e.fn_frames.empty()) fn_frames_forget(e, path ? std::string("search_path") : key);
    }
}
}   // namespace session_impl

}   // namespace memoria::sql

