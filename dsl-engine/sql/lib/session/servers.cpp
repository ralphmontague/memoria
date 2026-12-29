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

// SV1 (docs/reeve-services-design.md, 2): CREATE, ALTER and DROP SERVER and USER
// MAPPING (PostgreSQL's foreigncmds.c): services of the wrapper hrpc.

#include "internal.hpp"

#include "../reeve/services.hpp"

namespace memoria::sql {

namespace session_impl {

Expected<std::shared_ptr<const ForeignServer>> server_named(const Storage& st, std::string_view name)
{
    if (auto s = st.catalog().server(name)) return s;
    return sql_error("42704", std::format("server \"{}\" does not exist", name));
}

Expected<void> wrapper_named(std::string_view name)
{
    if (name == HrpcWrapper) return {};
    return sql_error_detail_hint("42704", std::format("foreign-data wrapper \"{}\" does not exist", name), "",
                                 "The one wrapper here is hrpc: a foreign server is a service that Reeve's modules call.");
}

std::string mapping_desc(Engine& e, const UserMapping& m)
{
    auto s = e.st->catalog().server_by_rid(m.server);
    return std::format("user mapping for {} on server {}", m.role == AclPublic ? "public" : role_name_of(e, m.role), s ? s->name : std::string("?"));
}

namespace {

// The statement's options applied to those there are (transformGenericOptions).
Expected<void> change_options(ServiceOptions& options, const NamedRef& s)
{
    const auto given = s.reloptions();
    const auto kinds = s.option_kinds();
    const auto at = s.option_pos();
    for (size_t i = 0; i < given.size(); i++) {
        const auto& [name, value] = given[i];
        if (name.starts_with('=')) continue;   // TYPE, VERSION
        auto it = std::ranges::find(options, name, &std::pair<std::string, std::string>::first);
        if (kinds[i] == 'a') {
            if (it != options.end()) return sql_error_at("42710", std::format("option \"{}\" provided more than once", name), at[i]);
            options.emplace_back(name, value);
            continue;
        }
        if (it == options.end()) return sql_error_at("42704", std::format("option \"{}\" not found", name), at[i]);
        if (kinds[i] == 's') it->second = value;
        else options.erase(it);
    }
    return {};
}

void change_labels(ForeignServer& server, const NamedRef& s)
{
    const auto given = s.reloptions();
    const auto kinds = s.option_kinds();
    for (size_t i = 0; i < given.size(); i++) {
        auto* to = given[i].first == "=type" ? &server.type : given[i].first == "=version" ? &server.version : nullptr;
        if (!to) continue;
        if (kinds[i] == 'd') to->reset();
        else *to = given[i].second;
    }
}

Expected<void> drop_servers(Prepared& p, const NamedRef& s)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    std::vector<std::shared_ptr<const ForeignServer>> xs;
    for (const std::string& name: s.names().strings()) {
        auto x = st.catalog().server(name);
        if (!x) {
            if (!s.if_exists()) return sql_error("42704", std::format("server \"{}\" does not exist", name));
            notice(p, "00000", std::format("server \"{}\" does not exist, skipping", name));
            continue;
        }
        LOGOS_TRY_VOID(must_own(e, x->oid, "foreign server", x->name));
        if (std::ranges::none_of(xs, [&](const auto& y) { return y->oid == x->oid; })) xs.push_back(std::move(x));
    }
    std::string detail;
    std::vector<std::string> with;
    for (const auto& x: xs) {
        for (const auto& m: st.catalog().user_mappings(x->oid)) {
            with.push_back(mapping_desc(e, *m));
            detail += std::format("{}{} depends on server {}", detail.empty() ? "" : "\n", with.back(), x->name);
        }
    }
    if (!with.empty() && !s.cascade()) {
        return sql_error_detail_hint("2BP01", xs.size() == 1 ? std::format("cannot drop server {} because other objects depend on it", xs.front()->name)
                                                             : std::string("cannot drop desired object(s) because other objects depend on them"),
                                     detail, "Use DROP ... CASCADE to drop the dependent objects too.");
    }
    cascade_notice(p, with);
    for (const auto& x: xs) { LOGOS_TRY_VOID(st.drop_server(x->oid)); }
    return {};
}

}

// pg_user_mappings': a superuser's; its role's, who may use the server; everyone's, the
// server's owner's.
bool session_mapping_visible(Engine& e, const UserMapping& m)
{
    auto& st = *e.st;
    const Who me = current_who(e);
    if (me.super || !st.catalog().has_roles()) return true;
    const uint64_t owner = st.catalog().owner_of(m.server);
    if (member_of(st, me.rid, owner, 'u')) return m.role == AclPublic || m.role == me.rid;
    return m.role == me.rid && bool(check_any(e, m.server, 'S', priv::usage, "foreign server", ""));
}

Expected<void> run_server(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const NamedRef s(*p.stmt);
    const std::string op = s.alter_op();
    if (op == "drop") return drop_servers(p, s);
    if (op == "create") {
        if (st.catalog().server(s.name())) {
            if (!s.if_not_exists()) return sql_error("42710", std::format("server \"{}\" already exists", s.name()));
            notice(p, "42710", std::format("server \"{}\" already exists, skipping", s.name()));
            return {};
        }
        LOGOS_TRY_VOID(wrapper_named(s.target()));
        LOGOS_TRY_VOID(check_any(e, st.catalog().wrapper(), 'F', priv::usage, "foreign-data wrapper", HrpcWrapper));
        auto x = std::make_shared<ForeignServer>();
        x->name = std::string(s.name());
        change_labels(*x, s);
        LOGOS_TRY_VOID(change_options(x->options, s));
        LOGOS_TRY_VOID(check_server_options(x->options));
        return st.create_server(std::move(x));
    }
    LOGOS_TRY(auto old, server_named(st, s.name()));
    LOGOS_TRY_VOID(must_own(e, old->oid, "foreign server", old->name));
    auto x = std::make_shared<ForeignServer>(*old);
    if (op == "rename") {
        if (st.catalog().server(s.target())) return sql_error("42710", std::format("server \"{}\" already exists", s.target()));
        x->name = std::string(s.target());
        return st.replace_server(std::move(x));
    }
    change_labels(*x, s);
    LOGOS_TRY_VOID(change_options(x->options, s));
    LOGOS_TRY_VOID(check_server_options(x->options));
    // SV2: another service, or another interface of it, is asked again what it is.
    for (const std::string_view o: {"interface", "address"}) {
        const auto *was = old->option(o), *is = x->option(o);
        if (!was || !is || *was != *is) x->described = nullptr;
    }
    return st.replace_server(std::move(x));
}

Expected<void> run_user_mapping(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const NamedRef s(*p.stmt);
    const std::string op = s.alter_op();
    const Who me = current_who(e);
    // The role, PUBLIC as everyone.
    std::pair<uint64_t, std::string> role{AclPublic, "public"};
    if (s.name() != "\x01public") {
        auto r = role_of_spec(e, std::string(s.name()));
        if (!r) {
            if (op != "drop" || !s.if_exists() || sqlstate(r.error()) != "42704") return Unexpected(std::move(r.error()));
            notice(p, "00000", std::format("role \"{}\" does not exist, skipping", s.name()));
            return {};
        }
        role = std::move(*r);
    }
    auto server = st.catalog().server(s.target());
    if (!server) {
        if (op != "drop" || !s.if_exists()) return sql_error("42704", std::format("server \"{}\" does not exist", s.target()));
        notice(p, "00000", std::format("server \"{}\" does not exist, skipping", s.target()));
        return {};
    }
    // The server's owner makes any; a role with USAGE its own (user_mapping_ddl_aclcheck).
    if (!me.super && !member_of(st, me.rid, st.catalog().owner_of(server->oid), 'u')) {
        if (role.first != me.rid) return sql_error("42501", std::format("must be owner of foreign server {}", server->name));
        LOGOS_TRY_VOID(check_any(e, server->oid, 'S', priv::usage, "foreign server", server->name));
    }
    auto old = st.catalog().user_mapping(server->oid, role.first);
    if (op == "create" && old) {
        if (!s.if_not_exists()) return sql_error("42710", std::format("user mapping for \"{}\" already exists for server \"{}\"", role.second, server->name));
        notice(p, "42710", std::format("user mapping for \"{}\" already exists for server \"{}\", skipping", role.second, server->name));
        return {};
    }
    if (op != "create" && !old) {
        if (op != "drop" || !s.if_exists()) return sql_error("42704", std::format("user mapping for \"{}\" does not exist for server \"{}\"", role.second, server->name));
        notice(p, "00000", std::format("user mapping for \"{}\" does not exist for server \"{}\", skipping", role.second, server->name));
        return {};
    }
    if (op == "drop") return st.drop_user_mapping(old->oid);
    // Whoever names a certificate acts with its key: who could read the file may do so.
    if (!me.super && !has_privs_of(st, me, PgReadServerFiles)) {
        const auto given = s.reloptions();
        const auto kinds = s.option_kinds();
        for (size_t i = 0; i < given.size(); i++) {
            if (given[i].first != "certificate" || kinds[i] == 'd') continue;
            return sql_error_detail_hint("42501", "permission denied to name a certificate",
                                         "Whoever names a certificate acts with its key, so this needs the privileges of the role \"pg_read_server_files\".",
                                         "A superuser can set the option: ALTER USER MAPPING FOR .. SERVER .. OPTIONS (certificate '..').");
        }
    }
    auto m = old ? std::make_shared<UserMapping>(*old) : std::make_shared<UserMapping>();
    m->server = server->oid;
    m->role = role.first;
    LOGOS_TRY_VOID(change_options(m->options, s));
    LOGOS_TRY_VOID(check_mapping_options(m->options));
    return st.put_user_mapping(std::move(m));
}

Expected<void> ask_services(Prepared& p)
{
    Engine& e = *p.engine;
    auto& st = *e.st;
    if (st.in_transaction() || e.implicit_block) {
        return sql_error_detail_hint("25001", "reeve_service(.., true) cannot run inside a transaction block", "", "It waits for the service, and a transaction is not to be held meanwhile.");
    }
    EngineSession session(e);
    Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
    LOGOS_TRY_VOID(arm_interrupt(e, ctx));
    e.asked.clear();
    for (const auto& name: p.asks_services) {
        LOGOS_TRY_VOID(st.begin_statement(false));      // the catalog as it is now
        auto s = session.service(name);
        LOGOS_TRY_VOID(st.end_statement(true, false));
        if (!s) return Unexpected(std::move(s.error()));
        LOGOS_TRY(e.asked[name], reeve::ask_description(session, ctx, **s));
    }
    return {};
}

// ---- SV2: a service for who calls it

Expected<std::shared_ptr<const ForeignServer>> EngineSession::service(std::string_view name)
{
    auto s = e_.st->catalog().server(name);
    if (!s) {
        return sql_error_detail_hint("42704", std::format("there is no service `{}`", name), "", "CREATE SERVER .. FOREIGN DATA WRAPPER hrpc OPTIONS (interface '..', address '..') makes one");
    }
    LOGOS_TRY_VOID(check_any(e_, s->oid, 'S', priv::usage, "foreign server", s->name));
    return s;
}

Expected<std::shared_ptr<ServicePeer>> EngineSession::service_peer(const ForeignServer& s)
{
    if (!e_.core->service_peers) {
        return sql_error_detail_hint("0A000", "this program calls no services", "", "in a module's tests a stub takes their place: `stub mail { fn send(m) { .. } }`");
    }
    ServiceTarget to{s.name, s.options, {}, {}, std::chrono::milliseconds(ServiceTimeoutMs), {}, {}};
    const auto& cat = e_.st->catalog();
    auto m = cat.user_mapping(s.oid, current_who(e_).rid);
    if (!m) m = cat.user_mapping(s.oid, AclPublic);
    if (m) to.mapping = m->options;
    for (const auto& [n, v]: to.options) {
        if (n == "address") { LOGOS_TRY(to.address, service_address(v)); }
        else if (n == "timeout") { LOGOS_TRY(const auto ms, service_timeout_ms(v)); to.timeout = std::chrono::milliseconds(ms); }
        else if (n == "ca") to.ca = v;
    }
    for (const auto& [n, v]: to.mapping) {
        if (n == "certificate") to.certificate = v;
        else if (n == "user") to.user = v;
    }
    return e_.core->service_peers(to);
}

void EngineSession::waits_for(std::string_view what)
{
    if (what.empty() && e_.waiting) e_.waiting(false);
    {
        auto& me = session_of(e_);
        const std::lock_guard lk(me.mutex);
        me.wait_event_type = what.empty() ? "" : "Extension";   // as postgres_fdw's
        me.wait_event = std::string(what);
    }
    if (!what.empty() && e_.waiting) e_.waiting(true);
}

Expected<void> EngineSession::keep_description(const ForeignServer& of, std::shared_ptr<const ServiceDescription> d)
{
    auto& st = *e_.st;
    const auto now = st.catalog().server_by_rid(of.oid);
    if (!now || now->options != of.options) return {};
    if (now->described && now->described->digest == d->digest) return {};
    if (transaction_read_only(e_)) return {};
    auto x = std::make_shared<ForeignServer>(*now);
    x->described = std::move(d);
    e_.nested_wrote = true;
    return st.replace_server(std::move(x));
}

}   // namespace session_impl

}   // namespace memoria::sql
