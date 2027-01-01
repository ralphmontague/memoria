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

// The session (docs/sql-architecture-design.md, M1): roles' statements, owners and privileges (docs/sql-pg-gaps-design.md, G7).

#include "internal.hpp"

namespace memoria::sql {

namespace session_impl {

// ---- G7 (docs/sql-pg-gaps-design.md): roles' statements, owners

// A SCRAM-SHA-256 verifier of a password (PostgreSQL's scram_build_secret:
// 4096 iterations, a random salt of 16 bytes).
std::string scram_secret(std::string_view password)
{
    using Digest = Sha256::Digest;
    auto hmac = [](std::span<const uint8_t> key, std::span<const uint8_t> msg) {
        std::array<uint8_t, 64> k{};
        if (key.size() > 64) {
            const auto d = Sha256::hash(key);
            std::copy(d.begin(), d.end(), k.begin());
        }
        else {
            std::copy(key.begin(), key.end(), k.begin());
        }
        std::array<uint8_t, 64> ipad, opad;
        for (size_t i = 0; i < 64; i++) {
            ipad[i] = uint8_t(k[i] ^ 0x36);
            opad[i] = uint8_t(k[i] ^ 0x5c);
        }
        const Digest inner = Sha256{}.update(ipad).update(msg).finish();
        return Sha256{}.update(opad).update(inner).finish();
    };
    auto b64 = [](std::span<const uint8_t> b) {
        static constexpr char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string r;
        for (size_t i = 0; i < b.size(); i += 3) {
            const uint32_t n = uint32_t(b[i]) << 16 | (i + 1 < b.size() ? uint32_t(b[i + 1]) << 8 : 0) | (i + 2 < b.size() ? b[i + 2] : 0);
            r += A[n >> 18 & 63];
            r += A[n >> 12 & 63];
            r += i + 1 < b.size() ? A[n >> 6 & 63] : '=';
            r += i + 2 < b.size() ? A[n & 63] : '=';
        }
        return r;
    };
    std::array<uint8_t, 16> salt{};
    for (size_t got = 0; got < salt.size();) {
        const auto n = ::getrandom(salt.data() + got, salt.size() - got, 0);
        if (n > 0) got += size_t(n);
    }
    const auto pw = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(password.data()), password.size());
    constexpr int Iterations = 4096;
    std::vector<uint8_t> first(salt.begin(), salt.end());
    first.insert(first.end(), {0, 0, 0, 1});
    Digest u = hmac(pw, first), salted = u;
    for (int i = 1; i < Iterations; i++) {
        u = hmac(pw, u);
        for (size_t j = 0; j < u.size(); j++) salted[j] ^= u[j];
    }
    auto text = [](std::string_view t) { return std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(t.data()), t.size()); };
    const Digest client = hmac(salted, text("Client Key"));
    const Digest stored = Sha256::hash(client);
    const Digest server = hmac(salted, text("Server Key"));
    return std::format("SCRAM-SHA-256${}:{}${}:{}", Iterations, b64(salt), b64(stored), b64(server));
}

Expected<void> role_name_ok(std::string_view name, Pos at = 0)
{
    if (name == "public" || name == "none") {
        auto m = std::format("role name \"{}\" is reserved", name);
        return at ? sql_error_at("42939", std::move(m), uint32_t(at)) : sql_error("42939", std::move(m));
    }
    if (name.starts_with("pg_")) {
        return sql_error_detail_hint("42939", std::format("role name \"{}\" is reserved", name), "Role names starting with \"pg_\" are reserved.", "");
    }
    return {};
}

// CREATE ROLE's and ALTER ROLE's options applied to r (gram.y's and
// CreateRole's checks of them); IN ROLE's, ROLE's (USER's), ADMIN's roles.
struct RoleChange {
    std::vector<std::string> in_roles, members, admins;
    std::set<std::string> given;   // the attributes' words given ("superuser", "password", ...)
};

Expected<RoleChange> apply_role_opts(Role& r, const std::vector<RoleOpt>& opts, bool create)
{
    RoleChange c;
    auto once = [&](const std::string& w, Pos pos) -> Expected<void> {
        if (!c.given.insert(w).second) return sql_error_at("42601", "conflicting or redundant options", uint32_t(pos));
        return {};
    };
    for (const auto& o: opts) {
        std::string w = o.word;
        bool on = true;
        static constexpr std::string_view Flags[] = {"superuser", "createdb", "createrole", "inherit", "login", "replication", "bypassrls"};
        if (w.starts_with("no") && std::ranges::find(Flags, std::string_view(w).substr(2)) != std::end(Flags)) {
            w = w.substr(2);
            on = false;
        }
        if (std::ranges::find(Flags, std::string_view(w)) != std::end(Flags)) {
            LOGOS_TRY_VOID(once(w, o.pos));
            if (w == "superuser") r.super = on;
            else if (w == "createdb") r.createdb = on;
            else if (w == "createrole") r.createrole = on;
            else if (w == "inherit") r.inherit = on;
            else if (w == "login") r.login = on;
            else if (w == "replication") r.replication = on;
            else r.bypassrls = on;
            continue;
        }
        if (w == "password") {
            LOGOS_TRY_VOID(once(w, o.pos));
            if (o.null) r.password.reset();
            else if (o.value.starts_with("SCRAM-SHA-256$") || (o.value.size() == 35 && o.value.starts_with("md5"))) r.password = o.value;
            else if (o.value.empty()) r.password.reset();   // PostgreSQL: an empty password is none (a NOTICE)
            else r.password = scram_secret(o.value);
            continue;
        }
        if (w == "unencrypted") return sql_error_at("0A000", "UNENCRYPTED PASSWORD is no longer supported", uint32_t(o.pos));
        if (w == "connection") {
            LOGOS_TRY_VOID(once(w, o.pos));
            int64_t n = 0;
            if (auto [ptr, ec] = std::from_chars(o.value.data(), o.value.data() + o.value.size(), n); ec != std::errc() || n < -1 || n > INT32_MAX) {
                return sql_error("22023", std::format("invalid connection limit: {}", o.value));
            }
            r.connlimit = int32_t(n);
            continue;
        }
        if (w == "valid") {
            LOGOS_TRY_VOID(once(w, o.pos));
            LOGOS_TRY(int64_t t, parse_timestamp(o.value, true));
            r.valid_until = t;
            continue;
        }
        if (w == "sysid") continue;   // PostgreSQL: a NOTICE, nothing else
        if (create && (w == "in" || w == "role" || w == "user" || w == "admin")) {
            LOGOS_TRY_VOID(once(w == "user" ? std::string("role") : w, o.pos));
            auto& to = w == "in" ? c.in_roles : w == "admin" ? c.admins : c.members;
            to.insert(to.end(), o.roles.begin(), o.roles.end());
            continue;
        }
        return sql_error_at("42601", std::format("unrecognized role option \"{}\"", o.word), uint32_t(o.pos));
    }
    return c;
}

// A membership of `member` in role `r` granted (GrantRole, AddRoleMems): its
// options (-1: not given); the NOTICE when it is there already.
Expected<void> add_member(Prepared& p, Role& r, uint64_t member, const std::string& member_name, uint64_t grantor, int admin, int inherit, int set)
{
    auto& e = *p.engine;
    // CL7: pg_database_owner's members are implicit (AddRoleMems').
    if (r.oid == PgDatabaseOwner) return sql_error("0LP01", "role \"pg_database_owner\" cannot have explicit members");
    if (member == PgDatabaseOwner) return sql_error("0LP01", "role \"pg_database_owner\" cannot be a member of any role");
    for (auto& m: r.members) {
        if (m.member != member || m.grantor != grantor) continue;
        bool changed = false;
        if (admin >= 0 && m.admin != bool(admin)) m.admin = admin, changed = true;
        if (inherit >= 0 && m.inherit != bool(inherit)) m.inherit = inherit, changed = true;
        if (set >= 0 && m.set != bool(set)) m.set = set, changed = true;
        if (!changed) {
            notice(p, "00000", std::format("role \"{}\" has already been granted membership in role \"{}\" by role \"{}\"",
                                           member_name, r.name, role_name_of(e, grantor)));
        }
        return {};
    }
    Role::Member m;
    m.member = member;
    m.grantor = grantor;
    m.admin = admin > 0;
    auto mr = e.st->catalog().role_by_rid(member);
    m.inherit = inherit >= 0 ? bool(inherit) : (!mr || mr->inherit);
    m.set = set != 0;
    r.members.push_back(m);
    return {};
}

// Granting `r` to `member` closes no circle (0LP01).
Expected<void> no_member_circle(const Engine& e, const Role& r, uint64_t member, const std::string& member_name)
{
    if (member == r.oid || member_of(*e.st, r.oid, member, 'm')) {
        return sql_error("0LP01", std::format("role \"{}\" is a member of role \"{}\"", r.name, member_name));
    }
    return {};
}

// An object's description in DROP ROLE's DETAIL (getObjectDescription's).
std::string object_description(Engine& e, uint64_t rid)
{
    auto& st = *e.st;
    // getObjectDescription's: the schema's name when the search path does not have it.
    auto q = [&](uint64_t schema, const std::string& n) {
        const auto sn = st.catalog().schema_name(schema);
        const auto& path = st.catalog().search_path();
        if (sn == "pg_catalog" || std::ranges::find(path, sn) != path.end()) return n;
        return sql_ident(sn) + "." + n;
    };
    for (const auto& t: st.catalog().contents().tables) {
        if (t->oid == rid) return std::format("table {}", q(t->schema, t->name));
    }
    for (const auto* v: st.catalog().contents().views) {
        if (v->oid == rid) return std::format("view {}", q(v->schema, v->name));
    }
    for (const auto& sq: st.catalog().contents().sequences) {
        if (sq->oid == rid) return std::format("sequence {}", q(sq->schema, sq->name));
    }
    for (const auto& u: st.catalog().contents().types) {
        if (u->oid == rid) return std::format("type {}", u->shown);
    }
    for (const auto& f: st.catalog().contents().functions) {
        if (f->oid == rid) return fn_object_shown(st, *f);
    }
    for (const auto& [n, o]: st.catalog().contents().schemas) {
        if (o == rid) return std::format("schema {}", n);
    }
    if (auto o = st.catalog().ts_object_by_rid(rid)) return ts_desc(st, *o);   // FTS3
    if (auto uc = st.catalog().user_collation_by_rid(rid)) return std::format("collation {}", q(uc->schema, sql_ident(uc->name)));   // G15
    // SV1: a service's server, its user mappings, the wrapper.
    if (rid == st.catalog().wrapper()) return std::format("foreign-data wrapper {}", HrpcWrapper);
    for (const auto& s: st.catalog().servers()) {
        if (s->oid == rid) return std::format("server {}", s->name);
        for (const auto& m: st.catalog().user_mappings(s->oid)) {
            if (m->oid == rid) return mapping_desc(e, *m);
        }
    }
    return std::format("object {}", rid);
}

// The current user may act as the object's owner (PostgreSQL's
// object_ownercheck: has_privs_of_role).
Expected<void> must_own(Engine& e, uint64_t rid, std::string_view what, std::string_view name)
{
    const Who w = current_who(e);
    if (w.super || member_of(*e.st, w.rid, e.st->catalog().owner_of(rid), 'u')) return {};
    return sql_error("42501", std::format("must be owner of {} {}", what, name));
}

// H-R5: the current user has the privileges of the schema's owner (a DROP of
// an object in it is the schema owner's too: RangeVarCallbackForDropRelation,
// RemoveObjects).
bool owns_schema_of(Engine& e, uint64_t schema)
{
    const Who w = current_who(e);
    if (w.super) return true;
    if (!e.st->catalog().has_roles() || !schema || schema == PgCatalogOid) return false;
    return member_of(*e.st, w.rid, e.st->catalog().owner_of(schema), 'u');
}

// H-R5: a qualified name's schema looked up (LookupExplicitNamespace's USAGE).
Expected<void> schema_usage(Engine& e, const std::string& schema)
{
    auto& st = *e.st;
    if (schema.empty() || !st.catalog().has_roles() || current_who(e).super) return {};
    auto o = st.catalog().schema_oid(schema);
    if (!o || *o == PgCatalogOid || SessionCatalog::is_temp_schema(schema)) return {};
    return check_any(e, *o, 'n', priv::usage, "schema", schema);
}

// The DDL's object's owner the current user (R3): the relations, types and
// schemas a statement changes or drops.
Expected<void> ownership_checks(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const Stmt& s = *p.stmt;
    if (!st.catalog().has_roles() || current_who(e).super) return {};
    // H-R5: a qualified name's schema looked up first (LookupExplicitNamespace's USAGE).
    auto usage = [&](const std::string& schema) { return schema_usage(e, schema); };
    auto rel = [&](const std::string& schema, const std::string& name, bool drop = false) -> Expected<void> {
        LOGOS_TRY_VOID(usage(schema));
        const auto key = st.catalog().resolve(schema, name);
        if (key.empty()) return {};
        if (drop && owns_schema_of(e, key_schema(key))) return {};   // H-R5
        if (auto t = st.catalog().table(key)) return must_own(e, t->oid, "table", name);
        if (auto v = st.catalog().view(key)) return must_own(e, v->oid, "view", name);
        if (auto q = st.catalog().sequence(key)) return must_own(e, q->oid, "sequence", name);
        if (auto ix = st.catalog().index(key)) {
            if (auto t = st.catalog().table(ix->table)) return must_own(e, t->oid, "index", name);
        }
        return {};
    };
    auto type = [&](const std::string& schema, const std::string& name, bool drop = false) -> Expected<void> {
        LOGOS_TRY_VOID(usage(schema));
        if (auto u = st.catalog().user_type_named(schema, name); u && drop && owns_schema_of(e, u->schema)) return {};   // H-R5
        if (auto u = st.catalog().user_type_named(schema, name)) return must_own(e, u->oid, u->kind == 'd' ? "domain" : "type", u->shown);
        return {};
    };
    switch (s.kind) {
        case SK::drop_table: case SK::drop_view: case SK::drop_index: case SK::drop_sequence: {   // B5b
            const NamedRef d(s);
            for (size_t i = 0; i < d.names().size(); i++) {
                LOGOS_TRY_VOID(rel(i < d.schemas().size() ? std::string(d.schemas()[i]) : std::string(), std::string(d.names()[i]), true));
            }
            return {};
        }
        case SK::rename: case SK::alter_sequence:   // B5b
            return rel(std::string(NamedRef(s).schema()), std::string(NamedRef(s).name()));
        case SK::drop_trigger: case SK::alter_trigger:   // B5e1
            return rel(std::string(AttachedRef(s).schema()), std::string(AttachedRef(s).name()));
        case SK::alter_table:   // B5g3
            return rel(std::string(AlterRef(s).schema()), std::string(AlterRef(s).name()));
        case SK::create_index:   // B5f
            return rel(std::string(IndexRef(s).table_schema()), std::string(IndexRef(s).table()));
        case SK::drop_type: {   // B5d
            const TypeDefRef d(s);
            for (size_t i = 0; i < d.names().size(); i++) {
                LOGOS_TRY_VOID(type(i < d.schemas().size() ? std::string(d.schemas()[i]) : std::string(), std::string(d.names()[i]), true));
            }
            return {};
        }
        case SK::alter_type:   // B5d
            return type(std::string(TypeDefRef(s).schema()), std::string(TypeDefRef(s).name()));
        case SK::drop_schema:   // B5b
            for (const std::string& n: NamedRef(s).names().strings()) {
                if (auto o = st.catalog().schema_oid(n)) { LOGOS_TRY_VOID(must_own(e, *o, "schema", n)); }
            }
            return {};
        default: return {};
    }
}

Expected<void> run_role_stmt(Prepared& p, Ctx& ctx)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const GrantRef s(*p.stmt);   // B5c (ALTER ... OWNER: a Named item, read by its case)
    const auto s_role_opts = is_grant(p.stmt->kind) ? s.role_opts() : std::vector<RoleOpt>{};
    const Who me = current_who(e);
    auto createrole = [&] { return me.super || (me.role && me.role->createrole); };
    auto spec_name = [&](const std::string& x) { return x == "\x01current_user" ? current_user_of(e) : x == "\x01session_user" ? session_user_of(e) : x == "\x01public" ? std::string("public") : x; };
    switch (p.stmt->kind) {
    case SK::create_role: {
        if (!createrole()) {
            return sql_error_detail_hint("42501", "permission denied to create role", "Only roles with the CREATEROLE attribute may create roles.", "");
        }
        LOGOS_TRY_VOID(role_name_ok(s.name(), s.name_pos()));
        if (st.catalog().role(s.name()) || s.name() == bootstrap_name(e)) return sql_error("42710", std::format("role \"{}\" already exists", s.name()));
        Role r;
        r.name = s.name();
        r.login = s.object_kind() == "user";
        LOGOS_TRY(auto c, apply_role_opts(r, s_role_opts, true));
        if (!me.super) {
            auto denied = [](std::string_view a) {
                return sql_error_detail_hint("42501", "permission denied to create role",
                                             std::format("Only roles with the {0} attribute may create roles with the {0} attribute.", a), "");
            };
            if (r.super) return denied("SUPERUSER");
            if (r.createdb && !me.role->createdb) return denied("CREATEDB");
            if (r.replication && !me.role->replication) return denied("REPLICATION");
            if (r.bypassrls && !me.role->bypassrls) return denied("BYPASSRLS");
        }
        for (const auto& m: c.members) { LOGOS_TRY(auto x, role_of_spec(e, m)); (void)x; }
        for (const auto& m: c.admins) { LOGOS_TRY(auto x, role_of_spec(e, m)); (void)x; }
        for (const auto& m: c.in_roles) { LOGOS_TRY(auto x, role_of_spec(e, m)); (void)x; }
        // ROLE's and ADMIN's members.
        for (int admin = 0; admin < 2; admin++) {
            for (const auto& m: admin ? c.admins : c.members) {
                LOGOS_TRY(auto x, role_of_spec(e, m));
                LOGOS_TRY_VOID(add_member(p, r, x.first, x.second, me.rid, admin, -1, -1));
            }
        }
        // PostgreSQL 16: a creator not a superuser is granted the role WITH
        // ADMIN by the bootstrap superuser.
        if (!me.super) { LOGOS_TRY_VOID(add_member(p, r, me.rid, me.name, 0, 1, 0, 0)); }
        LOGOS_TRY(uint64_t rid, st.create_role(r));
        for (const auto& name: c.in_roles) {
            LOGOS_TRY(auto x, role_of_spec(e, name));
            auto of = st.catalog().role_by_rid(x.first);
            if (!of) return sql_error("0A000", "the bootstrap superuser has no members here");
            if (!admin_of(st, me, of->oid)) {
                return sql_error_detail_hint("42501", std::format("permission denied to grant role \"{}\"", of->name),
                                             std::format("Only roles with the ADMIN option on role \"{}\" may grant this role.", of->name), "");
            }
            Role g = *of;
            LOGOS_TRY_VOID(add_member(p, g, rid, s.name(), me.rid, -1, -1, -1));
            LOGOS_TRY_VOID(st.replace_role(std::move(g)));
        }
        return {};
    }
    case SK::alter_role: {
        // CL5: ALTER ROLE ALL [IN DATABASE d] SET: every role's settings (of
        // d: ALTER DATABASE d SET's), a superuser's.
        if (s.name().empty()) {
            if (!me.super) {
                return sql_error_detail_hint("42501", "permission denied to alter setting",
                                             "Only roles with the SUPERUSER attribute may alter settings globally.", "");
            }
            uint32_t oid = 0;
            // CL5: IN DATABASE's, the SET's (an L2 item since B5a).
            if (const std::string db(UtilRef(*inner_of(*p.stmt)).target()); !db.empty()) {
                auto o = database_oid_named(e, db);
                if (!o) return sql_error("3D000", std::format("database \"{}\" does not exist", db));
                oid = *o;
            }
            auto old = st.catalog().db_attrs(oid);
            DbAttrs a = old ? *old : DbAttrs{.datoid = oid};
            LOGOS_TRY_VOID(change_config(e, a.config, *inner_of(*p.stmt)));
            return st.set_db_attrs(std::move(a));
        }
        LOGOS_TRY(auto x, role_of_spec(e, s.name()));
        if (is_predef_rid(x.first)) {   // CL7: check_rolespec_name's; RenameRole's its own DETAIL (H-R15)
            return sql_error_detail_hint("42939", std::format("role name \"{}\" is reserved", x.second),
                                         s.alter_op() == "rename" ? "Role names starting with \"pg_\" are reserved." : "Cannot alter reserved roles.", "");
        }
        auto old = st.catalog().role_by_rid(x.first);
        if (!old) return sql_error("0A000", std::format("the bootstrap superuser \"{}\" cannot be altered here", x.second));
        Role r = *old;
        const auto admin_detail = std::format("Only roles with the CREATEROLE attribute and the ADMIN option on role \"{}\" may alter this role.", r.name);
        auto may_admin = [&] { return me.super || (createrole() && admin_of(st, me, r.oid)); };
        if (s.alter_op() == "rename") {
            if (r.name == session_user_of(e)) return sql_error("0A000", "session user cannot be renamed");
            if (r.name == current_user_of(e)) return sql_error("0A000", "current user cannot be renamed");
            if (r.super && !me.super) {
                return sql_error_detail_hint("42501", "permission denied to rename role",
                                             "Only roles with the SUPERUSER attribute may rename roles with the SUPERUSER attribute.", "");
            }
            if (!may_admin()) {
                return sql_error_detail_hint("42501", "permission denied to rename role",
                                             std::format("Only roles with the CREATEROLE attribute and the ADMIN option on role \"{}\" may rename this role.", r.name), "");
            }
            LOGOS_TRY_VOID(role_name_ok(s.target()));
            if (st.catalog().role(s.target()) || s.target() == bootstrap_name(e)) return sql_error("42710", std::format("role \"{}\" already exists", s.target()));
            r.name = s.target();
            return st.replace_role(std::move(r));
        }
        if (r.super && !me.super) {
            return sql_error_detail_hint("42501", "permission denied to alter role",
                                         "Only roles with the SUPERUSER attribute may alter roles with the SUPERUSER attribute.", "");
        }
        if (s.alter_op() == "set") {
            if (!may_admin() && r.oid != me.rid) return sql_error_detail_hint("42501", "permission denied to alter role", admin_detail, "");
            const UtilRef set(*inner_of(*p.stmt));   // B5a
            if (!set.target().empty()) {   // CL5: IN DATABASE: pg_db_role_setting's (database, role) row
                auto o = database_oid_named(e, std::string(set.target()));
                if (!o) return sql_error("3D000", std::format("database \"{}\" does not exist", set.target()));
                auto old = st.catalog().db_attrs(*o);
                DbAttrs a = old ? *old : DbAttrs{.datoid = *o};
                auto& cfg = a.role_config[r.oid];
                LOGOS_TRY_VOID(change_config(e, cfg, set));
                if (cfg.empty()) a.role_config.erase(r.oid);
                return st.set_db_attrs(std::move(a));
            }
            LOGOS_TRY_VOID(change_config(e, r.config, set));
            return st.replace_role(std::move(r));
        }
        Role before = r;
        LOGOS_TRY(auto c, apply_role_opts(r, s_role_opts, false));
        (void)c;
        if (!me.super) {
            auto denied = [](std::string_view a) {
                return sql_error_detail_hint("42501", "permission denied to alter role",
                                             std::format("Only roles with the {0} attribute may change the {0} attribute.", a), "");
            };
            // H-R5: AlterRole's order, by the options given (not by a change).
            auto given = [&](std::string_view w) { return c.given.contains(std::string(w)); };
            if (given("superuser")) return denied("SUPERUSER");
            if (!may_admin()) {
                for (std::string_view w: {"inherit", "createrole", "createdb", "login", "connection", "valid", "replication", "bypassrls"}) {
                    if (given(w)) return sql_error_detail_hint("42501", "permission denied to alter role", admin_detail, "");
                }
                if (given("password") && r.oid != me.rid) {
                    return sql_error_detail_hint("42501", "permission denied to alter role",
                                                 "To change another role's password, the current user must have the CREATEROLE attribute and the ADMIN option on the role.", "");
                }
            }
            else {
                if (given("createdb") && !me.role->createdb) return denied("CREATEDB");
                if (given("replication") && !me.role->replication) return denied("REPLICATION");
                if (given("bypassrls") && !me.role->bypassrls) return denied("BYPASSRLS");
            }
            (void)before;
        }
        return st.replace_role(std::move(r));
    }
    case SK::drop_role: {
        if (!createrole()) {
            return sql_error_detail_hint("42501", "permission denied to drop role",
                                         "Only roles with the CREATEROLE attribute and the ADMIN option on the target roles may drop roles.", "");
        }
        for (const auto& spec: s.names()) {
            const auto name = spec_name(spec);
            auto r = st.catalog().role(name);
            if (!r) {
                if (name == bootstrap_name(e)) {
                    return sql_error("55006", name == current_user_of(e) ? "current user cannot be dropped" : "session user cannot be dropped");
                }
                if (s.if_exists()) {
                    notice(p, "00000", std::format("role \"{}\" does not exist, skipping", name));
                    continue;
                }
                return sql_error("42704", std::format("role \"{}\" does not exist", name));
            }
            if (r->name == current_user_of(e)) return sql_error("55006", "current user cannot be dropped");
            if (r->name == session_user_of(e)) return sql_error("55006", "session user cannot be dropped");
            if (r->super && !me.super) {
                return sql_error_detail_hint("42501", "permission denied to drop role",
                                             "Only roles with the SUPERUSER attribute may drop roles with the SUPERUSER attribute.", "");
            }
            if (!me.super && !admin_of(st, me, r->oid)) {
                return sql_error_detail_hint("42501", "permission denied to drop role",
                                             std::format("Only roles with the CREATEROLE attribute and the ADMIN option on role \"{}\" may drop this role.", r->name), "");
            }
            if (is_predef_rid(r->oid)) {   // CL7: a pinned object's (checkSharedDependencies')
                return sql_error("2BP01", std::format("cannot drop role {} because it is required by the database system", r->name));
            }
            // CL4: the cluster's writer held from here to the transaction's
            // end: no other database's commit refers to the role meanwhile.
            LOGOS_TRY_VOID(st.lock_roles());
            if (e.core->domains && e.core->domains->closed_databases) {
                if (const auto closed = e.core->domains->closed_databases(); !closed.empty()) {
                    return sql_error_detail("55000", std::format("role \"{}\" cannot be dropped while database \"{}\" is not open", r->name, closed.front()),
                                            "What the role owns there, and what it was granted, is not known.");
                }
            }
            const auto owned = st.catalog().owned_by(r->oid);
            auto deps = acl_dependents(e, r->oid);   // G7b
            for (uint64_t o: owned) deps.emplace_back(st.catalog().pg_oid(o), std::format("owner of {}", object_description(e, o)));
            // Attributes that a crash, or an error at the end of a DROP DATABASE, left of no database: they go.
            if (e.core->domains && e.core->domains->databases) {
                std::set<uint32_t> there{0};
                for (const auto& [n, o]: server_databases(e)) there.insert(o);
                for (const auto& d: st.catalog().all_db_attrs()) {
                    if (d->owner == r->oid && !there.contains(d->datoid)) { LOGOS_TRY_VOID(st.set_db_attrs(DbAttrs{.datoid = d->datoid})); }
                }
            }
            for (const auto& d: st.catalog().all_db_attrs()) {   // CL5: the databases it owns (pg_shdepend's shared objects)
                if (d->datoid && d->owner == r->oid) deps.emplace_back(d->datoid, std::format("owner of database {}", database_name_of_oid(e, d->datoid)));
            }
            for (const auto& t: st.catalog().contents().tables) {   // G16: the policies naming it
                for (const auto& pol: t->policies) {
                    if (std::ranges::find(pol.roles, r->oid) != pol.roles.end()) {
                        deps.emplace_back(st.catalog().pg_oid(pol.oid), std::format("target of policy {} on table {}", pol.name, t->name));
                    }
                }
            }
            // In the objects' order (their OIDs: pg_shdepend's).
            std::ranges::stable_sort(deps, {}, &std::pair<uint32_t, std::string>::first);
            // The other databases' (CL4): PostgreSQL's line for each.
            std::vector<std::pair<std::string, size_t>> elsewhere;
            if (e.core->domains && e.core->domains->role_references) elsewhere = e.core->domains->role_references(r->oid);
            else elsewhere = st.joined_role_references(r->oid);   // H-R12: the embedded cluster's databases
            if (!deps.empty() || !elsewhere.empty()) {
                std::string detail;
                for (const auto& x: deps) detail += (detail.empty() ? "" : "\n") + x.second;
                for (const auto& [db, n]: elsewhere) {
                    detail += (detail.empty() ? "" : "\n") + std::format("{} object{} in database {}", n, n == 1 ? "" : "s", db);
                }
                return sql_error_detail_hint("2BP01", std::format("role \"{}\" cannot be dropped because some objects depend on it", r->name), detail, "");
            }
            // CL5: its settings in the databases go with it (DropSetting).
            for (const auto& d: st.catalog().all_db_attrs()) {
                if (!d->role_config.contains(r->oid)) continue;
                DbAttrs a = *d;
                a.role_config.erase(r->oid);
                LOGOS_TRY_VOID(st.set_db_attrs(std::move(a)));
            }
            // Its memberships in other roles go with it; the grants it made are
            // the bootstrap superuser's.
            for (const auto& other: st.catalog().roles()) {
                if (other->oid == r->oid) continue;
                bool touched = false;
                Role o = *other;
                std::erase_if(o.members, [&](const Role::Member& m) { return m.member == r->oid ? (touched = true) : false; });
                for (auto& m: o.members) {
                    if (m.grantor == r->oid) m.grantor = 0, touched = true;
                }
                if (touched) { LOGOS_TRY_VOID(st.replace_role(std::move(o))); }
            }
            LOGOS_TRY_VOID(st.drop_role(r->oid));
        }
        return {};
    }
    case SK::grant_role: case SK::revoke_role: {
        uint64_t grantor = me.rid;
        if (!s.target().empty()) {
            LOGOS_TRY(auto g, role_of_spec(e, s.target()));
            grantor = g.first;
        }
        int admin = -1, inherit = -1, set = -1;
        for (const auto& o: s_role_opts) {
            const int v = o.value == "option" || o.value == "true" || o.value == "on" || o.value == "yes" ? 1
                        : o.value == "false" || o.value == "off" || o.value == "no" ? 0 : -2;
            if (v == -2) return sql_error_at("42601", std::format("unrecognized role option \"{}\"", o.value), uint32_t(o.pos));
            (o.word == "admin" ? admin : o.word == "inherit" ? inherit : set) = v;
        }
        for (const auto& rn: s.names()) {
            auto r0 = st.catalog().role(rn);
            if (!r0) {
                if (rn == bootstrap_name(e)) return sql_error("0A000", "the bootstrap superuser has no members here");
                return sql_error("42704", std::format("role \"{}\" does not exist", rn));
            }
            Role r = *r0;
            if (!admin_of(st, me, r.oid)) {
                return sql_error_detail_hint("42501", std::format("permission denied to {} role \"{}\"", p.stmt->kind == SK::grant_role ? "grant" : "revoke", r.name),
                                             std::format("Only roles with the ADMIN option on role \"{}\" may {} this role.", r.name, p.stmt->kind == SK::grant_role ? "grant" : "revoke"), "");
            }
            for (const auto& gs: s.values()) {
                LOGOS_TRY(auto g, role_of_spec(e, gs));
                if (p.stmt->kind == SK::grant_role) {
                    LOGOS_TRY_VOID(no_member_circle(e, r, g.first, g.second));
                    LOGOS_TRY_VOID(add_member(p, r, g.first, g.second, grantor, admin, inherit, set));
                    continue;
                }
                auto it = std::ranges::find_if(r.members, [&](const Role::Member& m) { return m.member == g.first && m.grantor == grantor; });
                if (it == r.members.end()) {
                    notice(p, "01000", std::format("role \"{}\" has not been granted membership in role \"{}\" by role \"{}\"",
                                                   g.second, r.name, role_name_of(e, grantor)), {}, "WARNING");
                    continue;
                }
                if (s.alter_op() == "inherit") it->inherit = false;
                else if (s.alter_op() == "set") it->set = false;
                else {
                    // H-R5: PostgreSQL's plan_recursive_revoke: a grant losing its
                    // ADMIN option takes the grants its member made while the
                    // member has no other ADMIN grant (CASCADE), else 2BP01.
                    enum : uint8_t { noop, del, drop_admin };
                    std::vector<uint8_t> act(r.members.size(), noop);
                    auto plan = [&](this auto& self, size_t i, bool admin_only) -> Expected<void> {
                        if (act[i] == del || (act[i] == drop_admin && admin_only)) return {};
                        if (!r.members[i].admin) {
                            if (!admin_only) act[i] = del;
                            return {};
                        }
                        act[i] = admin_only ? drop_admin : del;
                        const uint64_t m = r.members[i].member;
                        for (size_t k = 0; k < r.members.size(); k++) {
                            if (r.members[k].member == m && r.members[k].admin && act[k] == noop) return {};
                        }
                        for (size_t k = 0; k < r.members.size(); k++) {
                            if (r.members[k].grantor == m && act[k] != del) {
                                if (!s.cascade()) return sql_error_detail_hint("2BP01", "dependent privileges exist", "", "Use CASCADE to revoke them too.");
                                LOGOS_TRY_VOID(self(k, false));
                            }
                        }
                        return {};
                    };
                    LOGOS_TRY_VOID(plan(size_t(it - r.members.begin()), s.alter_op() == "admin"));
                    std::vector<Role::Member> kept;
                    for (size_t k = 0; k < r.members.size(); k++) {
                        if (act[k] == del) continue;
                        if (act[k] == drop_admin) r.members[k].admin = false;
                        kept.push_back(r.members[k]);
                    }
                    r.members = std::move(kept);
                }
            }
            LOGOS_TRY_VOID(st.replace_role(std::move(r)));
        }
        return {};
    }
    case SK::alter_owner: {
        const NamedRef n(*p.stmt);   // B5b
        LOGOS_TRY(auto to, role_of_spec(e, n.target()));
        uint64_t rid = 0;
        std::string what = n.object_kind(), shown = n.name();
        std::vector<uint64_t> also;   // a table's sequences
        if (n.object_kind() == "schema") {
            auto o = st.catalog().schema_oid(n.name());
            if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", n.name()));
            rid = *o;
        }
        else if (n.object_kind() == "text search dictionary" || n.object_kind() == "text search configuration") {
            // FTS3: the database's (a built-in's owner is the bootstrap superuser).
            LOGOS_TRY(auto o, ts_named(st, n.object_kind().ends_with("dictionary") ? 'd' : 'c', n.schema(), n.name()));
            if (o->builtin()) return sql_error("0A000", std::format("the built-in {} {} cannot be changed", n.object_kind(), o->name));
            rid = o->rid;
            shown = o->name;
        }
        else if (n.object_kind() == "type" || n.object_kind() == "domain") {
            auto u = st.catalog().user_type_named(n.schema(), n.name());
            if (!u) return sql_error("42704", std::format("type \"{}\" does not exist", SessionCatalog::shown(n.schema(), n.name())));
            if (u->kind == 'r' && n.name() != u->name) {   // G14: a range's multirange
                return sql_error_detail_hint("42809", std::format("cannot alter multirange type {}", n.name()), "",
                                             std::format("You can alter type {}, which will alter the multirange type as well.", u->name));
            }
            rid = u->oid;
            what = u->kind == 'd' ? "domain" : "type";
            shown = u->shown;
        }
        else if (n.object_kind() == "database") {
            // CL5 (AlterDatabaseOwner): the owner's (or a superuser's), who may
            // SET ROLE the new owner and has CREATEDB; the cluster's attributes.
            auto o = database_oid_named(e, n.name());
            if (!o) return sql_error("3D000", std::format("database \"{}\" does not exist", n.name()));
            const uint64_t drid = db_rid(*o);
            const uint64_t from = st.catalog().owner_of(drid);
            if (from == to.first) return {};
            if (!me.super) {
                if (!member_of(st, me.rid, from, 'u')) return sql_error("42501", std::format("must be owner of database {}", n.name()));
                if (!can_set_role(st, me, to.first)) return sql_error("42501", std::format("must be able to SET ROLE \"{}\"", to.second));
                if (!me.role || !me.role->createdb) return sql_error("42501", "permission denied to change owner of database");
            }
            LOGOS_TRY_VOID(st.set_owner(drid, to.first));
            return acl_new_owner(st, drid, from, to.first);
        }
        else if (n.object_kind() == "collation") {
            // G15: a user collation (the built-ins' owner is the bootstrap superuser's).
            auto c = st.catalog().user_collation_named(n.schema(), n.name());
            if (!c) {
                return sql_error("42704", std::format("collation \"{}\" for encoding \"UTF8\" does not exist", SessionCatalog::shown(n.schema(), n.name())));
            }
            rid = c->oid;
        }
        else if (n.object_kind() == "server") {   // SV1
            LOGOS_TRY(auto x, server_named(st, n.name()));
            rid = x->oid;
            what = "foreign server";
        }
        else {
            const auto key = st.catalog().resolve(n.schema(), n.name());
            if (auto t = key.empty() ? nullptr : st.catalog().table(key)) {
                rid = t->oid;
                what = t->matview() ? "materialized view" : "table";
                if (n.object_kind() == "materialized view" && !t->matview()) {
                    return sql_error("42809", std::format("\"{}\" is not a materialized view", n.name()));
                }
                for (const auto& q: st.catalog().contents().sequences) {
                    if (q->owner == t->oid) also.push_back(q->oid);
                }
            }
            else if (auto v = key.empty() ? nullptr : st.catalog().view(key)) rid = v->oid, what = "view";
            else if (auto q = key.empty() ? nullptr : st.catalog().sequence(key)) rid = q->oid, what = "sequence";
            else if (n.if_exists()) {
                notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", SessionCatalog::shown(n.schema(), n.name())));
                return {};
            }
            else {
                return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(n.schema(), n.name())));
            }
        }
        if (st.catalog().owner_of(rid) == to.first) return {};
        LOGOS_TRY_VOID(must_own(e, rid, what, shown));
        if (!can_set_role(st, me, to.first)) return sql_error("42501", std::format("must be able to SET ROLE \"{}\"", to.second));
        if (n.object_kind() == "server" && !me.super) {   // SV1: its owner may make servers of the wrapper (AlterForeignServerOwner)
            const auto [have, go] = acl_mask(st, obj_acl(st, st.catalog().wrapper(), 'F'), who_named(st, to.second), 0, acl_all_rights('F'), 'F');
            (void)go;
            if (!(have & priv::usage)) return sql_error("42501", std::format("permission denied for foreign-data wrapper {}", HrpcWrapper));
        }
        const uint64_t from = st.catalog().owner_of(rid);
        LOGOS_TRY_VOID(st.set_owner(rid, to.first));
        LOGOS_TRY_VOID(acl_new_owner(st, rid, from, to.first));   // G7b
        for (uint64_t q: also) {
            const uint64_t qf = st.catalog().owner_of(q);
            LOGOS_TRY_VOID(st.set_owner(q, to.first));
            LOGOS_TRY_VOID(acl_new_owner(st, q, qf, to.first));
        }
        return {};
    }
    case SK::reassign_owned: case SK::drop_owned: {
        std::vector<std::pair<uint64_t, std::string>> olds;
        for (const auto& spec: s.names()) {
            LOGOS_TRY(auto x, role_of_spec(e, spec));
            if (!has_privs_of(st, me, x.first)) {
                return sql_error_detail_hint("42501", std::format("permission denied to {} objects", p.stmt->kind == SK::drop_owned ? "drop" : "reassign"),
                                             std::format("Only roles with privileges of role \"{}\" may {} objects owned by it.", x.second,
                                                         p.stmt->kind == SK::drop_owned ? "drop" : "reassign"), "");
            }
            // The bootstrap superuser's and (H-R15) the predefined roles' are
            // pinned (shdepReassignOwned, shdepDropOwned): DROP OWNED BY
            // pg_database_owner dropped the objects it owns, the public schema's
            // kind among them.
            if (!x.first || is_predef_rid(x.first)) {
                return sql_error("2BP01", std::format("cannot {} objects owned by role {} because they are required by the database system",
                                                      p.stmt->kind == SK::drop_owned ? "drop" : "reassign ownership of", x.second));
            }
            olds.push_back(x);
        }
        if (p.stmt->kind == SK::reassign_owned) {
            LOGOS_TRY(auto to, role_of_spec(e, s.target()));
            if (!has_privs_of(st, me, to.first)) {
                return sql_error_detail_hint("42501", "permission denied to reassign objects",
                                             std::format("Only roles with privileges of role \"{}\" may reassign objects to it.", to.second), "");
            }
            for (const auto& [o, n]: olds) {
                // SV1: its user mappings stay its own (DROP OWNED's).
                std::set<uint64_t> mappings;
                for (const auto& x: st.catalog().servers()) {
                    for (const auto& m: st.catalog().user_mappings(x->oid)) mappings.insert(m->oid);
                }
                for (uint64_t rid: st.catalog().owned_by(o)) {
                    if (mappings.contains(rid)) continue;
                    LOGOS_TRY_VOID(st.set_owner(rid, to.first));
                    LOGOS_TRY_VOID(acl_new_owner(st, rid, o, to.first));   // G7b
                }
                for (const auto& d: st.catalog().all_db_attrs()) {   // CL5: its databases (shared objects)
                    if (!d->datoid || d->owner != o) continue;
                    LOGOS_TRY_VOID(st.set_owner(db_rid(d->datoid), to.first));
                    LOGOS_TRY_VOID(acl_new_owner(st, db_rid(d->datoid), o, to.first));
                }
            }
            return {};
        }
        // DROP OWNED: the objects dropped as DROP would (functions and views
        // first, schemas last).
        std::vector<std::string> sql;
        auto c = st.catalog().contents();
        const std::string how = s.cascade() ? " CASCADE" : "";
        auto owned = [&](uint64_t rid) {
            return std::ranges::any_of(olds, [&](const auto& o) { return st.catalog().owner_of(rid) == o.first; });
        };
        auto q = [&](uint64_t schema, const std::string& n) { return std::format("{}.{}", sql_ident(st.catalog().schema_name(schema)), sql_ident(n)); };
        for (const auto& f: c.functions) {
            if (!owned(f->oid)) continue;
            const auto d = fn_object(*f);
            sql.push_back(std::format("DROP {} IF EXISTS {}.{}{}{}", f->kind == 'p' ? "PROCEDURE" : "FUNCTION", sql_ident(st.catalog().schema_name(f->schema)),
                                      sql_ident(f->name), d.substr(d.find('(')), how));
        }
        for (const auto* v: c.views) {
            if (owned(v->oid)) sql.push_back(std::format("DROP VIEW IF EXISTS {}{}", q(v->schema, v->name), how));
        }
        for (const auto& t: c.tables) {
            if (owned(t->oid)) sql.push_back(std::format("DROP TABLE IF EXISTS {}{}", q(t->schema, t->name), how));
        }
        for (const auto& sq: c.sequences) {
            if (owned(sq->oid)) sql.push_back(std::format("DROP SEQUENCE IF EXISTS {}{}", q(sq->schema, sq->name), how));
        }
        for (const auto& u: c.types) {
            if (owned(u->oid)) sql.push_back(std::format("DROP {} IF EXISTS {}{}", u->kind == 'd' ? "DOMAIN" : "TYPE", q(u->schema, u->name), how));
        }
        // FTS3: text search configurations, then dictionaries; G15's collations.
        for (char k: {'c', 'd'}) {
            for (const auto& o: st.catalog().ts_objects(k)) {
                if (owned(o->rid)) {
                    sql.push_back(std::format("DROP TEXT SEARCH {} IF EXISTS {}{}", k == 'c' ? "CONFIGURATION" : "DICTIONARY", q(o->schema, o->name), how));
                }
            }
        }
        for (const auto& uc: st.catalog().user_collations()) {
            if (owned(uc->oid)) sql.push_back(std::format("DROP COLLATION IF EXISTS {}{}", q(uc->schema, uc->name), how));
        }
        for (const auto& [n, o]: c.schemas) {
            if (owned(o)) sql.push_back(std::format("DROP SCHEMA IF EXISTS {}{}", sql_ident(n), how));
        }
        if (!ctx.session) return sql_error("0A000", "DROP OWNED needs a session");
        // SV1: its user mappings, then its servers.
        for (const auto& x: st.catalog().servers()) {
            for (const auto& m: st.catalog().user_mappings(x->oid)) {
                if (m->role != AclPublic && owned(m->oid)) { LOGOS_TRY_VOID(st.drop_user_mapping(m->oid)); }
            }
            if (owned(x->oid)) sql.push_back(std::format("DROP SERVER IF EXISTS {}{}", sql_ident(x->name), how));
        }
        for (const auto& [o, n]: olds) { LOGOS_TRY_VOID(drop_owned_privileges(st, o)); }   // G7b
        // G16: the policies naming the roles lose them (RemoveRoleFromObjectPolicy);
        // one naming no role left is dropped.
        for (const auto& t: st.catalog().contents().tables) {
            const auto key = rel_key(t->schema, t->name);
            for (const auto& pol: t->policies) {
                Policy np = pol;
                std::erase_if(np.roles, [&](uint64_t x) { return std::ranges::any_of(olds, [&](const auto& o) { return o.first == x; }); });
                if (np.roles.size() == pol.roles.size()) continue;
                if (!me.super && !member_of(st, me.rid, st.catalog().owner_of(t->oid), 'u')) {
                    for (const auto& [o, n]: olds) {
                        if (std::ranges::find(pol.roles, o) == pol.roles.end()) continue;
                        notice(p, "01000", std::format("role \"{}\" could not be removed from policy \"{}\" for table \"{}\"", n, pol.name, t->name),
                               {}, "WARNING");
                    }
                    continue;
                }
                if (np.roles.empty()) {
                    LOGOS_TRY_VOID(st.drop_policy(key, pol.name));
                    continue;
                }
                LOGOS_TRY_VOID(st.replace_policy(key, pol.name, std::move(np)));
            }
        }
        for (const auto& x: sql) {
            LOGOS_TRY(auto ns, ctx.session->nested_prepare(x));
            LOGOS_TRY(auto r, ctx.session->nested_run(*ns, nullptr, {}, {}, ctx, 0));
            (void)r;
        }
        return {};
    }
    default: return sql_error("XX000", "not a role's statement");
    }
}

// ---- G7b: privileges (docs/sql-pg-gaps-design.md, R4)

// An object GRANT and REVOKE name: its RID, acldefault's kind, the words its
// messages use, a table's columns.
struct PrivObject {
    uint64_t rid{};
    char kind{};             // 'r', 's', 'f', 'T', 'n', 'd', 'S', 'F'
    std::string what;        // "table", "view", "sequence", "function", "procedure", "type", "domain", "schema", "database",
                             // "foreign server", "foreign-data wrapper"
    std::string name;
    std::shared_ptr<const Table> table;
};

// A role's name in an ACL (0 the bootstrap superuser's).
std::string acl_role_name(const Engine& e, uint64_t rid)
{
    if (rid == AclPublic) return "PUBLIC";
    return role_name_of(e, rid);
}

// An object's ACL as stored or its defaults.
std::vector<AclItem> obj_acl(const Storage& st, uint64_t rid, char kind)
{
    auto a = st.catalog().acl_of(rid);
    if (a && a->obj) return *a->obj;
    // The public schema's (PostgreSQL 15's): CREATE the database owner's, USAGE PUBLIC's.
    if (kind == 'n' && !st.catalog().owner_of(rid) && st.catalog().schema_oid("public") == std::optional<uint64_t>(rid)) {
        return {{0, 0, priv::usage | priv::create, 0}, {AclPublic, 0, priv::usage, 0}};
    }
    return acl_default(kind, st.catalog().owner_of(rid));
}

// aclmask: the privileges (and grant options) `who` has by the ACL, the
// owner's grant options implicit; a superuser all.
std::pair<uint32_t, uint32_t> acl_mask(const Storage& st, const std::vector<AclItem>& acl, const Who& w, uint64_t owner, uint32_t all,
                                       char kind)
{
    if (w.super) return {all, all};
    uint32_t privs = 0, grants = 0;
    if (member_of(st, w.rid, owner, 'u')) grants = all;
    for (const auto& a: acl) {
        if (a.grantee == AclPublic || member_of(st, w.rid, a.grantee, 'u')) {
            privs |= a.privs;
            grants |= a.grants;
        }
    }
    // CL7: the predefined roles' privileges (pg_class_aclmask's,
    // pg_namespace_aclmask's): pg_read_all_data SELECT of every relation and
    // USAGE of every schema, pg_write_all_data INSERT, UPDATE, DELETE and
    // USAGE, pg_maintain MAINTAIN. Asked only for what the ACL does not give.
    using namespace priv;
    const uint32_t rel = kind == 'r' || kind == 's' ? (select | insert | update | delete_ | maintain) & all : 0;
    if ((kind == 'r' || kind == 's') && (rel & ~privs)) {
        if ((~privs & select) && member_of(st, w.rid, PgReadAllData, 'u')) privs |= select;
        if ((~privs & rel & (insert | update | delete_)) && member_of(st, w.rid, PgWriteAllData, 'u')) privs |= rel & (insert | update | delete_);
        if ((~privs & rel & maintain) && member_of(st, w.rid, PgMaintain, 'u')) privs |= maintain;
    }
    else if (kind == 'n' && !(privs & usage)) {
        if (member_of(st, w.rid, PgReadAllData, 'u') || member_of(st, w.rid, PgWriteAllData, 'u')) privs |= usage;
    }
    return {privs, grants};
}

// The objects of a GRANT or REVOKE.
Expected<std::vector<PrivObject>> priv_objects(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const GrantRef s(*p.stmt);   // B5c
    const auto s_fn_refs = s.fn_refs();
    std::vector<PrivObject> r;
    const std::string& k = s.object_kind();
    auto schema_of = [&](size_t i) { return i < s.schemas().size() ? s.schemas()[i] : std::string(); };
    if (k.starts_with("all ")) {
        for (const auto& n: s.names()) {
            auto o = st.catalog().schema_oid(n);
            if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", n));
            auto c = st.catalog().contents();
            if (k == "all tables") {
                std::vector<PrivObject> rel;
                for (const auto& t: c.tables) {
                    if (t->schema == *o) rel.push_back({t->oid, 'r', "table", t->name, t});
                }
                for (const auto* v: c.views) {
                    if (v->schema == *o) {   // P1a: its columns' privileges too
                        auto vt = view_table(st, rel_key(v->schema, v->name));
                        rel.push_back({v->oid, 'r', "view", v->name, vt ? std::shared_ptr<const Table>(*vt) : nullptr});
                    }
                }
                std::ranges::sort(rel, {}, &PrivObject::name);
                r.insert(r.end(), rel.begin(), rel.end());
            }
            else if (k == "all sequences") {
                for (const auto& q: c.sequences) {
                    if (q->schema == *o) r.push_back({q->oid, 's', "sequence", q->name, nullptr});
                }
            }
            else {
                for (const auto& f: c.functions) {
                    if (f->schema != *o) continue;
                    if ((k == "all functions" && f->kind == 'p') || (k == "all procedures" && f->kind != 'p')) continue;
                    r.push_back({f->oid, 'f', f->kind == 'p' ? "procedure" : "function", f->name, nullptr});
                }
            }
        }
        return r;
    }
    if (k == "function" || k == "procedure" || k == "routine") {
        for (const auto& ref: s_fn_refs) {
            std::string missing;
            LOGOS_TRY_VOID(schema_usage(e, ref.schema));   // H-R5
            LOGOS_TRY(auto f, find_function(st, ref, k, missing));
            if (!f) return sql_error("42883", missing);
            if (k == "function" && f->kind == 'p') return sql_error("42809", std::format("{} is not a function", f->name));
            if (k == "procedure" && f->kind != 'p') return sql_error("42809", std::format("{} is not a procedure", f->name));
            r.push_back({f->oid, 'f', f->kind == 'p' ? "procedure" : "function", f->name, nullptr});
        }
        return r;
    }
    for (size_t i = 0; i < s.names().size(); i++) {
        const auto& n = s.names()[i];
        if (k == "schema") {
            auto o = st.catalog().schema_oid(n);
            if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", n));
            r.push_back({*o, 'n', "schema", n, nullptr});
        }
        else if (k == "database") {
            // CL5: any of the server's (its ACL the cluster's).
            auto o = database_oid_named(e, n);
            if (!o) return sql_error("3D000", std::format("database \"{}\" does not exist", n));
            r.push_back({db_rid(*o), 'd', "database", n, nullptr});
        }
        else if (k == "type" || k == "domain") {
            auto u = st.catalog().user_type_named(schema_of(i), n);
            if (!u) {
                if (schema_of(i).empty() && type_of_name(n)) {
                    return sql_error("0A000", std::format("privileges of the system's type {} are not kept", n));
                }
                return sql_error("42704", std::format("type \"{}\" does not exist", SessionCatalog::shown(schema_of(i), n)));
            }
            if (k == "domain" && u->kind != 'd') return sql_error("42809", std::format("\"{}\" is not a domain", u->shown));
            if (u->kind == 'r' && n != u->name) {   // G14
                return sql_error_detail_hint("0LP01", "cannot set privileges of multirange types", "",
                                             "Set the privileges of the range type instead.");
            }
            r.push_back({u->oid, 'T', u->kind == 'd' ? "domain" : "type", u->shown, nullptr});
        }
        else if (k == "server") {   // SV1
            LOGOS_TRY(auto x, server_named(st, n));
            r.push_back({x->oid, 'S', "foreign server", n, nullptr});
        }
        else if (k == "wrapper") {   // SV1: an object from here on, which keeps its rights
            LOGOS_TRY_VOID(wrapper_named(n));
            LOGOS_TRY(const uint64_t rid, st.make_wrapper());
            r.push_back({rid, 'F', "foreign-data wrapper", n, nullptr});
        }
        else if (k == "language") {
            return sql_error("0A000", "languages' privileges are not kept: every language is PUBLIC's");
        }
        else {
            const auto key = st.catalog().resolve(schema_of(i), n);
            if (auto t = key.empty() ? nullptr : st.catalog().table(key)) r.push_back({t->oid, 'r', "table", n, t});
            else if (auto v = key.empty() ? nullptr : st.catalog().view(key)) {   // P1a: its columns' privileges too
                auto vt = view_table(st, key);
                r.push_back({v->oid, 'r', "view", n, vt ? std::shared_ptr<const Table>(*vt) : nullptr});
            }
            else if (auto q = key.empty() ? nullptr : st.catalog().sequence(key)) {
                if (k == "sequence" || k == "table") r.push_back({q->oid, 's', "sequence", n, nullptr});
            }
            else if (k == "sequence") {
                return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(schema_of(i), n)));
            }
            else return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(schema_of(i), n)));
            if (k == "sequence" && r.back().kind != 's') {
                return sql_error("42809", std::format("\"{}\" is not a sequence", n));
            }
        }
    }
    return r;
}

// recursive_revoke: the grant options the grantee lost, the privileges it
// granted with them revoked from their grantees (CASCADE; else 2BP01).
Expected<void> revoke_dependents(std::vector<AclItem>& acl, uint64_t grantee, uint32_t lost, uint64_t owner, bool cascade,
                                 const Storage& st)
{
    if (!lost || grantee == owner) return {};
    uint32_t left = 0;
    for (const auto& a: acl) {
        if (a.grantee == grantee) left |= a.grants;
    }
    lost &= ~left;
    if (!lost) return {};
    (void)st;
    for (size_t i = 0; i < acl.size(); i++) {
        const AclItem a = acl[i];
        if (a.grantor != grantee || !(a.privs & lost)) continue;
        if (!cascade) return sql_error_detail_hint("2BP01", "dependent privileges exist", "", "Use CASCADE to revoke them too.");
        acl_del(acl, a.grantee, grantee, a.privs & lost, false);
        LOGOS_TRY_VOID(revoke_dependents(acl, a.grantee, a.grants & lost, owner, cascade, st));
        i = size_t(-1);   // the list changed: from its start
    }
    return {};
}

// A privilege's word as PostgreSQL's messages have it ("SELECT", "ALTER SYSTEM").
std::string upper_word(std::string_view w)
{
    std::string r(w);
    for (auto& c: r) c = char(std::toupper(uint8_t(c)));
    return r;
}

const char* kind_noun(char kind)
{
    switch (kind) {
        case 'r': return "table";
        case 's': return "sequence";
        case 'f': return "function";
        case 'T': return "type";
        case 'n': return "schema";
        case 'd': return "database";
        case 'S': return "foreign server";
        case 'F': return "foreign-data wrapper";
        default: return "object";
    }
}

Expected<void> run_grant(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const GrantRef s(*p.stmt);   // B5c
    const auto s_privs = s.privs();
    const bool grant = p.stmt->kind == SK::grant_priv;
    const Who me = current_who(e);
    // H-R5: GRANTED BY (PostgreSQL 19's select_best_grantor): a role whose
    // privileges the user has, the grantor whether it has grant options or not.
    std::optional<std::pair<uint64_t, std::string>> granted_by;
    if (!s.target().empty()) {
        LOGOS_TRY(auto g, role_of_spec(e, s.target()));
        if (!has_privs_of(st, me, g.first)) return sql_error("42501", std::format("must inherit privileges of role \"{}\"", g.second));
        granted_by = g;
    }
    std::vector<uint64_t> grantees;
    for (const auto& g: s.values()) {
        if (g == "\x01public") {
            grantees.push_back(AclPublic);
            continue;
        }
        LOGOS_TRY(auto r, role_of_spec(e, g));
        grantees.push_back(r.first);
    }
    LOGOS_TRY(auto objs, priv_objects(p));
    // The privileges: the object's (ALL its every one), the columns'.
    const bool all = s_privs.size() == 1 && s_privs[0].word == "all" && s_privs[0].cols.empty();
    for (const auto& o: objs) {
        const uint32_t all_rights = acl_all_rights(o.kind);
        uint32_t privs = 0;
        std::map<int16_t, uint32_t> cols;
        bool dropped = false;   // a sequence's privileges ON TABLE has that it has not
        for (const auto& x: s_privs) {
            uint32_t b = x.word == "all" ? (x.cols.empty() ? all_rights : acl_all_rights('c')) : priv_of_word(x.word);
            if (!b) return sql_error("42601", std::format("unrecognized privilege type \"{}\"", x.word));
            if (!x.cols.empty()) {
                if (o.kind != 'r') {
                    return sql_error("0LP01", o.kind == 's' ? std::string("invalid privilege type ") + upper_word(x.word) + " for sequence"
                                                            : "column privileges are only valid for relations");
                }
                if (b & ~acl_all_rights('c')) return sql_error("0LP01", std::format("invalid privilege type {} for column", upper_word(x.word)));
                for (const auto& c: x.cols) {
                    int16_t at = 0;
                    if (o.table) {
                        for (size_t i = 0; i < o.table->cols.size(); i++) {
                            if (o.table->cols[i].name == c) at = attnum_of(*o.table, i);
                        }
                    }
                    if (!at) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", c, o.name));
                    cols[at] |= b;
                }
                continue;
            }
            if (b & ~all_rights) {
                if (o.kind == 's' && s.object_kind() == "table") {
                    b &= all_rights;
                    dropped = true;
                }
                else {
                    return sql_error("0LP01", std::format("invalid privilege type {} for {}", upper_word(x.word), kind_noun(o.kind)));
                }
            }
            privs |= b;
        }
        if (dropped) {
            notice(p, "01007", std::format("sequence \"{}\" only supports USAGE, SELECT, and UPDATE privileges", o.name), {}, "WARNING");
        }
        // select_best_grantor: the owner (a superuser, a member of the owner),
        // else the role whose grant options cover the most.
        const uint64_t owner = st.catalog().owner_of(o.rid);
        std::vector<AclItem> acl = obj_acl(st, o.rid, o.kind);
        auto a = st.catalog().acl_of(o.rid);
        Acl na = a ? *a : Acl{};
        uint64_t grantor = owner;
        uint32_t avail = all_rights;
        if (granted_by) {
            // aclmask_direct: the owner's all, else the role's own items' options.
            grantor = granted_by->first;
            if (grantor != owner) {
                avail = 0;
                for (const auto& x: acl) {
                    if (x.grantee == grantor) avail |= x.grants;
                }
                if (!avail) {
                    const Who gw = who_named(st, granted_by->second);
                    auto [pv, go] = acl_mask(st, acl, gw, owner, all_rights);
                    uint32_t colpv = 0;
                    for (const auto& [n, items]: na.cols) colpv |= acl_mask(st, items, gw, owner, acl_all_rights('c')).first;
                    if (!pv && !colpv) return sql_error("42501", std::format("permission denied for {} {}", o.what, o.name));
                }
            }
        }
        else if (!me.super && !member_of(st, me.rid, owner, 'u')) {
            auto [pv, go] = acl_mask(st, acl, me, owner, all_rights);
            uint32_t colgo = 0, colpv = 0;
            for (const auto& [n, items]: na.cols) {
                auto [cp, cg] = acl_mask(st, items, me, owner, acl_all_rights('c'));
                colgo |= cg;
                colpv |= cp;
            }
            grantor = me.rid;
            avail = go;
            // A role the user has the privileges of that has more of them.
            for (const auto& x: acl) {
                if (x.grantee == AclPublic || x.grantee == me.rid || !member_of(st, me.rid, x.grantee, 'u')) continue;
                if (std::popcount(x.grants) > std::popcount(avail)) {
                    grantor = x.grantee;
                    avail = x.grants;
                }
            }
            if (!avail && !colgo) {
                if (!pv && !colpv) {
                    // Columns' privileges alone: restrict_and_check_grant's of
                    // the first column (ExecGrant_Attribute's, by attnum).
                    if (!privs && !cols.empty() && o.table) {
                        for (size_t i = 0; i < o.table->cols.size(); i++) {
                            if (attnum_of(*o.table, i) == cols.begin()->first) {
                                return sql_error("42501", std::format("permission denied for column \"{}\" of relation \"{}\"",
                                                                      o.table->cols[i].name, o.name));
                            }
                        }
                    }
                    return sql_error("42501", std::format("permission denied for {} {}", o.what, o.name));
                }
            }
            avail |= colgo;
        }
        auto granted = [&](uint32_t want) { return want & avail; };
        auto warn_partial = [&](uint32_t want) {
            const uint32_t got = granted(want);
            if (!got) {
                notice(p, "01007", (grant ? "no privileges were granted for \"" : "no privileges could be revoked for \"") + o.name + "\"",
                       {}, "WARNING");
            }
            else if (got != want && !all) {
                notice(p, "01007",
                       (grant ? "not all privileges were granted for \"" : "not all privileges could be revoked for \"") + o.name + "\"",
                       {}, "WARNING");
            }
            return got;
        };
        const bool option_only = s.alter_op() == "grant option";
        bool changed = false;
        if (privs || cols.empty()) {
            const uint32_t want = warn_partial(privs);
            for (uint64_t g: grantees) {
                if (grant) {
                    if (s.grant_option() && g == AclPublic) return sql_error("0LP01", "grant options can only be granted to roles");
                    acl_add(acl, g, grantor, want, s.grant_option());
                }
                else {
                    uint32_t had = 0;
                    for (const auto& x: acl) {
                        if (x.grantee == g && x.grantor == grantor) had = x.grants;
                    }
                    acl_del(acl, g, grantor, want, option_only);
                    LOGOS_TRY_VOID(revoke_dependents(acl, g, had & want, owner, s.cascade(), st));
                }
            }
            na.obj = acl;
            changed = true;
            // REVOKE of a table's privileges: its columns' too.
            if (!grant && o.kind == 'r') {
                for (auto& [n, items]: na.cols) {
                    for (uint64_t g: grantees) acl_del(items, g, grantor, want & acl_all_rights('c'), option_only);
                }
            }
        }
        for (const auto& [at, b]: cols) {
            const uint32_t want = warn_partial(b);
            auto& items = na.cols[at];
            for (uint64_t g: grantees) {
                if (grant) acl_add(items, g, grantor, want, s.grant_option());
                else acl_del(items, g, grantor, want, option_only);
            }
            changed = true;
        }
        std::erase_if(na.cols, [](const auto& c) { return c.second.empty(); });
        if (changed) { LOGOS_TRY_VOID(st.set_acl(o.rid, std::move(na))); }
    }
    return {};
}

Expected<void> run_default_privs(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const GrantRef s(*p.stmt);   // B5c
    const StmtP inner = inner_of(*p.stmt);   // B6d: the item's
    const GrantRef g(*inner);   // B5c
    const SK g_kind = inner->kind;
    const bool grant = g_kind == SK::grant_priv;
    const Who me = current_who(e);
    std::vector<uint64_t> roles;
    if (s.names().empty()) roles.push_back(me.rid);
    for (const auto& n: s.names()) {
        LOGOS_TRY(auto r, role_of_spec(e, n));
        // H-R5: ExecAlterDefaultPrivilegesStmt's (has_privs_of_role).
        if (!has_privs_of(st, me, r.first)) return sql_error("42501", "permission denied to change default privileges");
        roles.push_back(r.first);
    }
    const std::string& k = g.object_kind();
    const char dk = k == "tables" ? 'r' : k == "sequences" ? 'S' : k == "types" ? 'T' : k == "schemas" ? 'n' : 'f';
    const char ak = dk == 'S' ? 's' : dk;
    if (dk == 'n' && !s.schemas().empty()) {
        return sql_error("0LP01", "cannot use IN SCHEMA clause when using GRANT/REVOKE ON SCHEMAS");
    }
    std::vector<uint64_t> schemas;
    for (const auto& n: s.schemas()) {
        auto o = st.catalog().schema_oid(n);
        if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", n));
        schemas.push_back(*o);
    }
    if (schemas.empty()) schemas.push_back(0);
    const uint32_t all_rights = acl_all_rights(ak);
    uint32_t privs = 0;
    for (const auto& x: g.privs()) {
        const uint32_t b = x.word == "all" ? all_rights : priv_of_word(x.word);
        if (!b) return sql_error("42601", std::format("unrecognized privilege type \"{}\"", x.word));
        if (b & ~all_rights) {
            return sql_error("0LP01", std::format("invalid privilege type {} for {}", upper_word(x.word), kind_noun(ak)));
        }
        privs |= b;
    }
    std::vector<uint64_t> grantees;
    for (const auto& n: g.values()) {
        if (n == "\x01public") {
            grantees.push_back(AclPublic);
            continue;
        }
        LOGOS_TRY(auto r, role_of_spec(e, n));
        grantees.push_back(r.first);
    }
    auto d = st.catalog().default_acls();
    auto sorted = [](std::vector<AclItem> v) {
        std::ranges::sort(v, {}, [](const AclItem& a) { return std::tuple(a.grantee, a.grantor, a.privs, a.grants); });
        return v;
    };
    for (uint64_t role: roles) {
        for (uint64_t sch: schemas) {
            auto it = std::ranges::find_if(d, [&](const DefaultAcl& x) { return x.role == role && x.schema == sch && x.kind == dk; });
            std::vector<AclItem> acl = it != d.end() ? it->items : sch ? std::vector<AclItem>{} : acl_default(ak, role);
            for (uint64_t gr: grantees) {
                if (grant) acl_add(acl, gr, role, privs, g.grant_option());
                else acl_del(acl, gr, role, privs, g.alter_op() == "grant option");
            }
            const bool none = sch ? acl.empty() : sorted(acl) == sorted(acl_default(ak, role));
            // H-R5: SetDefaultACL keeps it sorted (aclitemsort: grantee, grantor, rights by OID; PUBLIC's 0).
            auto pg_of = [&](uint64_t r) -> uint64_t { return r == AclPublic ? 0 : r == 0 ? 10 : st.catalog().pg_oid(r); };
            std::ranges::stable_sort(acl, {}, [&](const AclItem& a) { return std::tuple(pg_of(a.grantee), pg_of(a.grantor), a.privs | uint64_t(a.grants) << 32); });
            if (it != d.end()) {
                if (none) d.erase(it);
                else it->items = std::move(acl);
            }
            else if (!none) {
                d.push_back(DefaultAcl{role, sch, dk, 0, std::move(acl)});
            }
        }
    }
    return st.set_default_acls(std::move(d));
}

// The ACLs naming a role (DROP ROLE's dependents): "privileges for table t".
std::vector<std::pair<uint32_t, std::string>> acl_dependents(Engine& e, uint64_t role)
{
    auto& st = *e.st;
    std::vector<std::pair<uint32_t, std::string>> r;
    auto names = [&](const std::vector<AclItem>& v) {
        return std::ranges::any_of(v, [&](const AclItem& a) { return a.grantee == role || a.grantor == role; });
    };
    for (uint64_t rid: st.catalog().acl_objects()) {
        if (st.catalog().owner_of(rid) == role) continue;   // its owner's: "owner of"
        auto a = st.catalog().acl_of(rid);
        const std::string obj = is_db_rid(rid) ? std::format("database {}", database_name_of_oid(e, uint32_t(rid))) : object_description(e, rid);
        const uint32_t oid = is_db_rid(rid) ? uint32_t(rid) : st.catalog().pg_oid(rid);
        if (a->obj && names(*a->obj)) r.emplace_back(oid, "privileges for " + obj);
        for (const auto& [n, items]: a->cols) {
            if (!names(items)) continue;
            std::string col = std::to_string(n);
            for (const auto& t: st.catalog().contents().tables) {
                if (t->oid != rid) continue;
                for (size_t i = 0; i < t->cols.size(); i++) {
                    if (attnum_of(*t, i) == n) col = t->cols[i].name;
                }
            }
            for (const auto* v: st.catalog().contents().views) {
                if (v->oid != rid) continue;
                if (const auto names = view_column_names(st, *v); names && n >= 1 && size_t(n) <= names->size()) col = (*names)[size_t(n) - 1];
            }
            r.emplace_back(oid, std::format("privileges for column {} of {}", col, obj));
        }
    }
    for (const auto& d: st.catalog().default_acls()) {
        if (d.role != role && !names(d.items)) continue;
        const char* what = d.kind == 'r' ? "relations" : d.kind == 'S' ? "sequences" : d.kind == 'f' ? "functions"
                         : d.kind == 'T' ? "types" : "schemas";
        // H-R5: the role's own entry is its owner's (recordDependencyOnOwner), another's an ACL's.
        std::string line = std::format("{} default privileges on new {} belonging to role {}", d.role == role ? "owner of" : "privileges for", what,
                                       role_name_of(e, d.role));
        if (d.schema) line += std::format(" in schema {}", st.catalog().schema_name(d.schema));
        r.emplace_back(d.pg_oid, std::move(line));
    }
    return r;
}

// aclnewowner: an ACL's old owner's items made the new owner's.
Expected<void> acl_new_owner(Storage& st, uint64_t rid, uint64_t from, uint64_t to)
{
    auto a = st.catalog().acl_of(rid);
    if (!a || from == to) return {};
    Acl na = *a;
    auto fix = [&](std::vector<AclItem>& v) {
        std::vector<AclItem> out;
        for (auto x: v) {
            if (x.grantee == from) x.grantee = to;
            if (x.grantor == from) x.grantor = to;
            bool merged = false;
            for (auto& y: out) {
                if (y.grantee == x.grantee && y.grantor == x.grantor) {
                    y.privs |= x.privs;
                    y.grants |= x.grants;
                    merged = true;
                }
            }
            if (!merged) out.push_back(x);
        }
        v = std::move(out);
    };
    if (na.obj) fix(*na.obj);
    for (auto& [n, items]: na.cols) fix(items);
    return st.set_acl(rid, std::move(na));
}

// DROP OWNED's privileges: the role's own (as grantee) revoked, its default privileges dropped.
Expected<void> drop_owned_privileges(Storage& st, uint64_t role)
{
    for (uint64_t rid: st.catalog().acl_objects()) {
        auto a = st.catalog().acl_of(rid);
        Acl na = *a;
        bool touched = false;
        auto drop = [&](std::vector<AclItem>& v) {
            touched |= std::erase_if(v, [&](const AclItem& x) { return x.grantee == role || x.grantor == role; }) > 0;
        };
        if (na.obj) drop(*na.obj);
        for (auto& [n, items]: na.cols) drop(items);
        std::erase_if(na.cols, [](const auto& c) { return c.second.empty(); });
        if (touched) { LOGOS_TRY_VOID(st.set_acl(rid, std::move(na))); }
    }
    // Its default privileges, and its grants in others' (an entry left as the defaults: none).
    auto d = st.catalog().default_acls();
    bool changed = std::erase_if(d, [&](const DefaultAcl& x) { return x.role == role; }) > 0;
    auto sorted = [](std::vector<AclItem> v) {
        std::ranges::sort(v, {}, [](const AclItem& a) { return std::tuple(a.grantee, a.grantor, a.privs, a.grants); });
        return v;
    };
    for (auto it = d.begin(); it != d.end();) {
        if (!std::erase_if(it->items, [&](const AclItem& x) { return x.grantee == role; })) { ++it; continue; }
        changed = true;
        const char ak = it->kind == 'S' ? 's' : it->kind;
        const bool none = it->schema ? it->items.empty() : sorted(it->items) == sorted(acl_default(ak, it->role));
        it = none ? d.erase(it) : it + 1;
    }
    if (changed) { LOGOS_TRY_VOID(st.set_default_acls(std::move(d))); }
    return {};
}

// G7b2: a statement's privileges checked at its run (a plan outlives SET
// ROLE): each need as the current user, a view's relations' as its owner. A
// superuser passes; a store without roles has only the bootstrap superuser.
Expected<void> check_need(const Storage& st, const Who& w, const PermNeed& n)
{
    if (w.super) return {};
    const char ak = n.kind;
    const uint64_t owner = ak == 'd' ? 0 : st.catalog().owner_of(n.rid);
    const auto acl = obj_acl(st, n.rid, ak);
    const auto [have, go] = acl_mask(st, acl, w, owner, acl_all_rights(ak), ak);
    (void)go;
    const uint32_t missing = n.privs & ~have;
    if (!missing) return {};
    auto denied = [&] {
        auto m = std::format("permission denied for {} {}", n.what, n.name);
        return n.pos ? sql_error_at("42501", std::move(m), n.pos) : sql_error("42501", std::move(m));
    };
    if (ak != 'r' || (missing & ~acl_all_rights('c'))) return denied();
    // The columns' own privileges (pg_attribute_aclcheck): each column read
    // or written, none: any column.
    auto a = st.catalog().acl_of(n.rid);
    if (!a || a->cols.empty()) return denied();
    const uint32_t col_all = acl_all_rights('c');
    auto col_has = [&](int16_t at, uint32_t bit) {
        auto it = a->cols.find(at);
        return it != a->cols.end() && (acl_mask(st, it->second, w, owner, col_all).first & bit);
    };
    auto any_col = [&](uint32_t bit) {
        for (const auto& [at, items]: a->cols) {
            if (acl_mask(st, items, w, owner, col_all).first & bit) return true;
        }
        return false;
    };
    auto cols = [&](uint32_t bit, const std::vector<int16_t>& ats) {
        if (ats.empty()) return any_col(bit);
        return std::ranges::all_of(ats, [&](int16_t at) { return col_has(at, bit); });
    };
    std::vector<int16_t> read;
    if (n.read) {
        for (size_t i = 0; i < n.read->size() && (!n.table || i < n.table->cols.size()); i++) {
            if ((*n.read)[i]) read.push_back(n.table ? attnum_of(*n.table, i) : int16_t(i + 1));   // a view's: from 1
        }
    }
    if ((missing & priv::select) && !cols(priv::select, read)) return denied();
    if ((missing & priv::references) && !cols(priv::references, read)) return denied();
    if ((missing & priv::insert) && !cols(priv::insert, n.inserted)) return denied();
    if ((missing & priv::update) && !cols(priv::update, n.updated)) return denied();
    return {};
}

Expected<void> check_perms(Engine& e, const std::vector<PermNeed>& needs, bool rls_first)
{
    auto& st = *e.st;
    if (needs.empty() || !st.catalog().has_roles()) return {};
    const Who me = current_who(e);
    // G16: row security first (PostgreSQL's rewriter, before the executor's
    // checks); COPY of a table's after (DoCopy's).
    auto rls = [&]() -> Expected<void> {
        for (const auto& n: needs) {
            if (n.kind == 'R') { LOGOS_TRY_VOID(rls_applies_for(e, n.rid, n.as)); }
        }
        return {};
    };
    // CL8: the schemas' USAGE first (PostgreSQL's: at the names' lookup).
    for (const auto& n: needs) {
        if (n.kind == 'n' && n.pos) { LOGOS_TRY_VOID(check_need(st, me, n)); }
    }
    if (rls_first) { LOGOS_TRY_VOID(rls()); }
    struct After {
        bool on;
        decltype(rls)& f;
    } after{!rls_first, rls};
    for (const auto& n: needs) {
        if (n.kind == 'R' || (n.kind == 'n' && n.pos)) continue;
        if (n.kind == '!') {   // CL6: the system's own that no grant opens, a superuser's; SV1: a relation too, pg_read_all_data's
            const Who w = rls_who(e, n.as);
            if (w.super || (n.privs && member_of(st, w.rid, PgReadAllData, 'u'))) continue;
            return sql_error("42501", std::format("permission denied for {} {}", n.what, n.name));
        }
        if (n.as) {
            if (!*n.as) continue;   // the bootstrap superuser's view
            auto r = st.catalog().role_by_rid(*n.as);
            if (!r) continue;
            LOGOS_TRY_VOID(check_need(st, who_named(st, r->name), n));
            continue;
        }
        LOGOS_TRY_VOID(check_need(st, me, n));
    }
    if (after.on) { LOGOS_TRY_VOID(rls()); }
    return {};
}

// A runtime's check (a sequence's functions): any of `privs`.
// G16: the user row security asks about: `as` (a view's owner; 0 the
// bootstrap superuser), else the current one.
Who rls_who(Engine& e, std::optional<uint64_t> as)
{
    if (!as) return current_who(e);
    if (!*as) return Who{.name = bootstrap_name(e), .super = true};
    auto r = e.st->catalog().role_by_rid(*as);
    return r ? who_named(*e.st, r->name) : Who{.name = bootstrap_name(e), .super = true};
}

// PostgreSQL's check_enable_rls: superusers and BYPASSRLS roles bypass the
// policies, so does the table's owner unless FORCE ROW LEVEL SECURITY; with
// row_security off, a query they would affect is an error.
Expected<bool> rls_applies_for(Engine& e, uint64_t rid, std::optional<uint64_t> as, bool no_error)
{
    auto& st = *e.st;
    if (!st.catalog().has_roles()) return false;
    auto t = st.catalog().table_of_rid(rid);
    if (!t || !t->rls) return false;
    const Who w = rls_who(e, as);
    if (w.super || (w.role && w.role->bypassrls)) return false;
    const bool owner = member_of(st, w.rid, st.catalog().owner_of(rid), 'u');
    if (owner && !t->rls_force) return false;
    LOGOS_TRY(auto on, show_setting(e, "row_security"));
    if (on == "off" && !no_error) {
        return sql_error_detail_hint("42501", std::format("query would be affected by row-level security policy for table \"{}\"", t->name), "",
                                     owner ? "To disable the policy for the table's owner, use ALTER TABLE NO FORCE ROW LEVEL SECURITY." : "");
    }
    return true;
}

// PostgreSQL's check_role_for_policy: the user has the privileges of one of
// the roles (UINT64_MAX: the bootstrap superuser).
bool rls_member_for(Engine& e, std::span<const uint64_t> roles, std::optional<uint64_t> as)
{
    const Who w = rls_who(e, as);
    for (uint64_t r: roles) {
        if (r == 0) return true;
        if (r == UINT64_MAX ? !w.role : (w.role && member_of(*e.st, w.rid, r, 'u'))) return true;
    }
    return false;
}

Expected<void> check_any(Engine& e, uint64_t rid, char kind, uint32_t privs, std::string_view what, std::string_view name)
{
    auto& st = *e.st;
    if (!st.catalog().has_roles()) return {};
    const Who w = current_who(e);
    if (w.super) return {};
    const auto [have, go] = acl_mask(st, obj_acl(st, rid, kind), w, st.catalog().owner_of(rid), acl_all_rights(kind), kind);
    (void)go;
    if (have & privs) return {};
    return sql_error("42501", std::format("permission denied for {} {}", what, name));
}

// G7b2: what a statement making objects needs: CREATE of the schema it makes
// them in (TEMP of the database for a temporary one; CREATE of the database
// for a schema), TRIGGER of a trigger's table, REFERENCES of a foreign key's
// referenced columns.
Expected<void> creation_checks(Prepared& p)
{
    auto& e = *p.engine;
    auto& st = *e.st;
    const Stmt& s = *p.stmt;
    if (!st.catalog().has_roles()) return {};
    const Who me = current_who(e);
    if (me.super) return {};
    auto has = [&](uint64_t rid, char kind, uint32_t privs) {
        return bool(acl_mask(st, obj_acl(st, rid, kind), me, st.catalog().owner_of(rid), acl_all_rights(kind), kind).first & privs);
    };
    // B5b, B5g1, B5g2: TEMP the item's.
    const bool temp = s.kind == SK::create_sequence ? NamedRef(s).temp()
                      : s.kind == SK::create_view   ? ViewRef(s).temp()
                      : s.kind == SK::create_table  && CreateTableRef(s).temp();
    auto in_schema = [&](const std::string& schema, Pos at) -> Expected<void> {
        if (temp || SessionCatalog::is_temp_schema(schema)) {
            if (has(db_rid(st.catalog().database_oid()), 'd', priv::temp)) return {};
            return sql_error("42501", std::format("permission denied to create temporary tables in database \"{}\"", database_name(st)));
        }
        auto rid = st.catalog().creation_schema(schema);
        if (!rid) return {};   // its own error later
        if (has(*rid, 'n', priv::create)) return {};
        auto m = std::format("permission denied for schema {}", st.catalog().schema_name(*rid));
        return at ? sql_error_at("42501", std::move(m), uint32_t(at)) : sql_error("42501", std::move(m));
    };
    auto references = [&](const FkDef& fk) -> Expected<void> {
        auto t = st.catalog().table(st.catalog().resolve(fk.schema, fk.table));
        if (!t) return {};
        PermNeed n;
        n.rid = t->oid;
        n.what = "table";
        n.name = t->name;
        n.table = t;
        n.privs = priv::references;
        n.read = std::make_shared<std::vector<uint8_t>>(t->cols.size(), uint8_t(0));
        if (fk.parent_cols.empty() && !t->uniques.empty() && t->uniques[0].primary) {
            for (int c: t->uniques[0].cols) (*n.read)[size_t(c)] = 1;
        }
        for (const auto& c: fk.parent_cols) {
            if (const int i = t->find(c); i >= 0) (*n.read)[size_t(i)] = 1;
        }
        return check_need(st, me, n);
    };
    switch (s.kind) {
        case SK::create_sequence:   // B5b
            return in_schema(std::string(NamedRef(s).schema()), 0);
        case SK::create_view: {   // B5g1
            const ViewRef v(s);
            if (v.or_replace() && !st.catalog().resolve(v.schema(), v.name()).empty()) return {};
            return in_schema(std::string(v.schema()), 0);
        }
        case SK::create_table: {   // B5g2
            // H-R5: a position for CREATE TABLE's only (transformCreateStmt's
            // callback); CREATE VIEW, SEQUENCE and TABLE AS check it without one.
            const CreateTableRef t(s);
            const bool at = !statement_query(s) && t.exec_name().empty();
            LOGOS_TRY_VOID(in_schema(std::string(t.schema()), at ? t.name_pos() : 0));
            for (const auto& fk: t.fkeys()) { LOGOS_TRY_VOID(references(fk)); }
            return {};
        }
        case SK::create_type: {   // B5d
            const TypeDefRef d(s);
            LOGOS_TRY_VOID(in_schema(std::string(d.schema()), 0));
            if (d.object_kind() == "range") {
                // G14: its multirange's schema too.
                for (const auto& c: d.columns()) {
                    const auto dot = c.type.name.rfind('.');
                    if (c.name == "multirange_type_name" && dot != std::string::npos) {
                        LOGOS_TRY_VOID(in_schema(c.type.name.substr(0, dot), 0));
                    }
                }
            }
            return {};
        }
        case SK::create_function:   // B5e2
            return in_schema(std::string(RoutineRef(s).schema()), 0);
        case SK::create_schema:
            if (has(db_rid(st.catalog().database_oid()), 'd', priv::create)) return {};
            return sql_error("42501", std::format("permission denied for database {}", database_name(st)));
        case SK::create_trigger: {   // B5e1
            const AttachedRef a(s);
            const auto key = st.catalog().resolve(a.schema(), a.name());
            uint64_t rid = 0;
            std::string what = "table";
            if (auto t = st.catalog().table(key)) rid = t->oid;
            else if (auto v = st.catalog().view(key)) rid = v->oid, what = "view";
            if (!rid || has(rid, 'r', priv::trigger)) return {};
            return sql_error("42501", std::format("permission denied for {} {}", what, a.name()));
        }
        case SK::alter_table:   // B5g3
            for (const auto& fk: AlterRef(s).fkeys()) { LOGOS_TRY_VOID(references(fk)); }
            return {};
        default: return {};
    }
}

// has_*_privilege's privileges as written: the bits asked, their grant
// options asked ("select with grant option"); `allowed` the function's.
Expected<std::pair<uint32_t, uint32_t>> privs_asked(std::string_view text, uint32_t allowed)
{
    uint32_t privs = 0, grants = 0;
    for (size_t at = 0;;) {
        const auto comma = text.find(',', at);
        std::string_view raw = text.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at);
        while (!raw.empty() && std::isspace(uint8_t(raw.front()))) raw.remove_prefix(1);
        while (!raw.empty() && std::isspace(uint8_t(raw.back()))) raw.remove_suffix(1);
        std::string w = lower_ascii(raw);
        bool go = false;
        if (w.ends_with(" with grant option")) {
            go = true;
            w.resize(w.size() - 18);
            while (!w.empty() && w.back() == ' ') w.pop_back();
        }
        const uint32_t b = w == "rule" ? 0 : priv_of_word(w);
        if ((w != "rule" && !b) || (b & ~allowed) || (w == "rule" && !(allowed & priv::trigger))) {
            return sql_error("22023", std::format("unrecognized privilege type: \"{}\"", raw));
        }
        (go ? grants : privs) |= b;
        if (comma == std::string_view::npos) break;
        at = comma + 1;
    }
    return std::pair{privs, grants};
}

Expected<std::optional<bool>> session_has_privilege(Engine& e, const Session::PrivAsk& q)
{
    auto& st = *e.st;
    using R = std::optional<bool>;
    // The user.
    Who w;
    if (q.user_oid) {
        if (*q.user_oid == 10) w = who_named(st, bootstrap_name(e));
        else {
            auto r = st.catalog().role_of_oid(*q.user_oid);
            if (!r) return R{};
            w = who_named(st, r->name);
        }
    }
    else if (q.user) {
        if (*q.user == "public") {
            w.name = "public";
            w.rid = AclPublic;
        }
        else {
            LOGOS_TRY(auto r, role_of_spec(e, *q.user));
            w = who_named(st, r.second);
        }
    }
    else {
        w = current_who(e);
    }
    auto answer = [&](const std::vector<AclItem>& acl, uint64_t owner, uint32_t all, uint32_t privs, uint32_t grants, char k = 0) {
        auto [p, g] = acl_mask(st, acl, w, owner, all, k);
        return bool((p & privs) || (g & grants));
    };
    using namespace priv;
    const uint32_t rel_privs = insert | select | update | delete_ | truncate | references | trigger | maintain;
    const uint32_t col_privs = insert | select | update | references;
    switch (q.what) {
        case 't': case 'c': case 'a': case 's': {
            const uint32_t allowed = q.what == 's' ? usage | select | update : q.what == 't' ? rel_privs : col_privs;
            LOGOS_TRY(auto ask, privs_asked(q.privs, allowed));
            const auto rid = q.oid ? st.catalog().rid_of_pg_oid(*q.oid) : std::nullopt;
            std::shared_ptr<const Table> table;
            const View* view = nullptr;
            char kind = 'r';
            std::string shown;
            if (rid) {
                for (const auto& t: st.catalog().contents().tables) {
                    if (t->oid == *rid) table = t, shown = t->name;
                }
                for (const auto* v: st.catalog().contents().views) {
                    if (v->oid != *rid) continue;
                    view = v;
                    shown = v->name;
                }
                for (const auto& s: st.catalog().contents().sequences) {
                    if (s->oid == *rid) kind = 's', shown = s->name;
                }
            }
            if (shown.empty()) {
                // The system's relations: SELECT is PUBLIC's.
                if (q.oid && *q.oid && *q.oid < 16384 && !rid) {
                    if (q.what == 's') return R{};
                    // Those with what is nobody's to read: pg_authid, pg_user_mapping (SV1).
                    if (*q.oid == 1260 || *q.oid == 1418) return R{w.super || (bool(ask.first & select) && member_of(st, w.rid, PgReadAllData, 'u'))};
                    return R{w.super || bool(ask.first & select)};
                }
                return R{};
            }
            if (q.what == 's' && kind != 's') return sql_error("42809", std::format("\"{}\" is not a sequence", shown));
            const uint64_t owner = st.catalog().owner_of(*rid);
            const auto acl = obj_acl(st, *rid, kind);
            const uint32_t all = acl_all_rights(kind);
            if (answer(acl, owner, all, ask.first, ask.second, kind)) return R{true};
            if (q.what == 't' || q.what == 's') return R{false};
            auto a = st.catalog().acl_of(*rid);
            if (q.what == 'c') {
                int16_t at = 0;
                if (view) {
                    const auto names = view_column_names(st, *view);
                    const size_t n = names ? names->size() : 0;
                    for (size_t i = 0; i < n; i++) {
                        if (q.attnum ? *q.attnum == int64_t(i + 1) : (*names)[i] == *q.column) at = int16_t(i + 1);
                    }
                    if (!at && q.attnum) return R{};
                    if (!at) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", *q.column, shown));
                }
                else if (q.attnum) {
                    if (table) {
                        for (size_t i = 0; i < table->cols.size(); i++) {
                            if (attnum_of(*table, i) == *q.attnum) at = int16_t(*q.attnum);
                        }
                    }
                    if (!at) return R{};
                }
                else if (table) {
                    for (size_t i = 0; i < table->cols.size(); i++) {
                        if (table->cols[i].name == *q.column) at = attnum_of(*table, i);
                    }
                    if (!at) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", *q.column, shown));
                }
                if (!a) return R{false};
                auto it = a->cols.find(at);
                return R{it != a->cols.end() && answer(it->second, owner, acl_all_rights('c'), ask.first, ask.second)};
            }
            if (a) {
                for (const auto& [n, items]: a->cols) {
                    if (answer(items, owner, acl_all_rights('c'), ask.first, ask.second)) return R{true};
                }
            }
            return R{false};
        }
        case 'n': {
            LOGOS_TRY(auto ask, privs_asked(q.privs, usage | create));
            std::optional<uint64_t> rid;
            std::string name = q.name;
            if (q.oid) {
                rid = st.catalog().rid_of_pg_oid(*q.oid);
                if (rid) {
                    name.clear();
                    for (const auto& [n, o]: st.catalog().contents().schemas) {
                        if (o == *rid) name = n;
                    }
                    if (name.empty()) rid.reset();
                }
            }
            else {
                rid = st.catalog().schema_oid(name);
            }
            if (!rid) {
                // The system's schemas: USAGE is PUBLIC's.
                if (!q.oid && name != "pg_catalog" && name != "information_schema" && name != "pg_toast") {
                    return sql_error("3F000", std::format("schema \"{}\" does not exist", name));
                }
                if (q.oid && !(*q.oid == 11 || *q.oid == 99 || (*q.oid > 11 && *q.oid < 16384))) return R{};
                return R{w.super || bool(ask.first & usage)};
            }
            return R{answer(obj_acl(st, *rid, 'n'), st.catalog().owner_of(*rid), acl_all_rights('n'), ask.first, ask.second, 'n')};
        }
        case 'd': {
            LOGOS_TRY(auto ask, privs_asked(q.privs, create | connect | temp));
            // CL5: any of the server's databases, by its ACL (the cluster's).
            std::optional<uint32_t> oid;
            for (const auto& [n, o]: server_databases(e)) {
                if (q.oid ? o == *q.oid : n == q.name) oid = o;
            }
            if (!oid) {
                if (q.oid) return R{};
                return sql_error("3D000", std::format("database \"{}\" does not exist", q.name));
            }
            const uint64_t rid = db_rid(*oid);
            return R{answer(obj_acl(st, rid, 'd'), st.catalog().owner_of(rid), acl_all_rights('d'), ask.first, ask.second)};
        }
        case 'f': {
            LOGOS_TRY(auto ask, privs_asked(q.privs, execute));
            std::optional<uint64_t> rid;
            if (q.oid) rid = st.catalog().rid_of_pg_oid(*q.oid);
            else {
                auto stmts = parse_sql("DROP ROUTINE " + q.name);
                if (stmts && stmts->size() == 1 && (*stmts)[0]->kind == SK::drop_function && !RoutineRef(*(*stmts)[0]).fn_refs().empty()) {
                    std::string missing;
                    auto f = find_function(st, RoutineRef(*(*stmts)[0]).fn_refs()[0], "routine", missing);   // B5e2
                    if (f && *f) rid = (*f)->oid;
                }
            }
            std::shared_ptr<const Function> fn;
            if (rid) {
                for (const auto& f: st.catalog().contents().functions) {
                    if (f->oid == *rid) fn = f;
                }
            }
            if (!fn) return q.oid && *q.oid >= 16384 ? R{} : R{w.super || bool(ask.first & execute)};   // the system's: PUBLIC's
            return R{answer(obj_acl(st, fn->oid, 'f'), st.catalog().owner_of(fn->oid), execute, ask.first, ask.second)};
        }
        case 'T': {
            LOGOS_TRY(auto ask, privs_asked(q.privs, usage));
            const auto rid = q.oid ? st.catalog().rid_of_pg_oid(*q.oid) : std::nullopt;
            for (const auto& u: st.catalog().contents().types) {
                if (rid && u->oid == *rid) return R{answer(obj_acl(st, u->oid, 'T'), st.catalog().owner_of(u->oid), usage, ask.first, ask.second)};
            }
            return R{w.super || bool(ask.first & usage)};
        }
        case 'S': {   // SV1
            LOGOS_TRY(auto ask, privs_asked(q.privs, usage));
            std::shared_ptr<const ForeignServer> x;
            if (!q.oid) { LOGOS_TRY(x, server_named(st, q.name)); }
            else if (const auto rid = st.catalog().rid_of_pg_oid(*q.oid)) x = st.catalog().server_by_rid(*rid);
            if (!x) return R{};
            return R{answer(obj_acl(st, x->oid, 'S'), st.catalog().owner_of(x->oid), usage, ask.first, ask.second)};
        }
        case 'F': {
            LOGOS_TRY(auto ask, privs_asked(q.privs, usage));
            if (!q.oid) { LOGOS_TRY_VOID(wrapper_named(q.name)); }
            else if (*q.oid != HrpcWrapperOid) return R{};
            return R{answer(obj_acl(st, st.catalog().wrapper(), 'F'), 0, usage, ask.first, ask.second)};
        }
        case 'l': {
            LOGOS_TRY(auto ask, privs_asked(q.privs, usage));
            const std::string n = q.oid ? (*q.oid == 13 ? "internal" : *q.oid == 14 ? "sql" : *q.oid == 12 ? "c" : *q.oid == 13618 ? "reeve" : "plpgsql") : q.name;
            if (n == "sql" || n == "plpgsql" || n == "reeve") return R{w.super || bool(ask.first & usage)};
            if (n == "c" || n == "internal") return R{w.super};
            return sql_error("42704", std::format("language \"{}\" does not exist", n));
        }
        default: {
            LOGOS_TRY(auto ask, privs_asked(q.privs, create));
            (void)ask;
            const std::string n = q.oid ? (*q.oid == 1663 ? "pg_default" : *q.oid == 1664 ? "pg_global" : "") : q.name;
            if (n != "pg_default" && n != "pg_global") {
                if (q.oid) return R{};
                return sql_error("42704", std::format("tablespace \"{}\" does not exist", n));
            }
            return R{w.super};
        }
    }
}
}   // namespace session_impl

}   // namespace memoria::sql

