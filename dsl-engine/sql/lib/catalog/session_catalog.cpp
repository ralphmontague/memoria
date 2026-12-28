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

// A session's reads of the catalog (docs/sql-catalog-split-design.md, 2.2),
// moved from the store's (Storage's) as they were.

#include "catalog.hpp"

#include <algorithm>
#include <filesystem>
#include <format>

namespace memoria::sql {

// (storage/catalog.cpp)
bool SessionCatalog::key_named(uint64_t schema, std::string_view name) const
{
    for (const auto& [k, t]: cat().tables) {
        if (t->schema != schema) continue;
        for (const auto& u: t->uniques) {
            if (u.name == name) return true;
        }
    }
    return false;
}

// (storage/catalog.cpp)
std::shared_ptr<Table> SessionCatalog::table(std::string_view name) const
{
    auto it = cat().tables.find(name);
    return it == cat().tables.end() ? nullptr : it->second;
}

// (storage/catalog.cpp)
std::shared_ptr<const External> SessionCatalog::external(std::string_view name) const
{
    auto it = (*externals).find(name);
    return it == (*externals).end() ? nullptr : it->second;
}

// (storage/catalog.cpp)
SessionCatalog::Contents SessionCatalog::contents() const
{
    Contents c;
    for (const auto& [n, o]: cat().schemas) c.schemas.emplace_back(n, o);
    std::ranges::sort(c.schemas, {}, [](const auto& s) { return s.second; });
    for (const auto& [k, t]: cat().tables) c.tables.push_back(t);
    for (const auto& [k, v]: cat().views) c.views.push_back(&v);
    for (const auto& [k, ix]: cat().indexes) c.indexes.push_back(&ix);
    for (const auto& [k, e]: (*externals)) c.externals.emplace_back(key_schema(k), e);
    for (const auto& [k, q]: cat().sequences) c.sequences.push_back(q);
    for (const auto& [k, f]: cat().functions) c.functions.push_back(f);
    for (const auto& [k, u]: cat().types) c.types.push_back(u);
    return c;
}

// (storage/catalog.cpp)
std::optional<SqlType> SessionCatalog::user_type(std::string_view schema, std::string_view name) const
{
    auto u = user_type_named(schema, name);
    if (!u) return std::nullopt;
    return u->type_named(name);
}

// (storage/catalog.cpp)
std::shared_ptr<const UserType> SessionCatalog::user_type_in(uint64_t schema, std::string_view name) const
{
    const auto& types = cat().types;
    auto it = types.find(rel_key(schema, name));
    if (it != types.end()) return it->second;
    for (const auto& [k, u]: types) {   // G14: a range's multirange
        if (u->kind == 'r' && u->mr_name == name && u->mr_schema == schema) return u;
    }
    return nullptr;
}

// (storage/catalog.cpp)
std::shared_ptr<const UserType> SessionCatalog::user_type_named(std::string_view schema, std::string_view name) const
{
    if (!schema.empty()) {
        auto s = schema_oid(schema);
        return s ? user_type_in(*s, name) : nullptr;
    }
    for (uint64_t s: search_schema_oids()) {
        if (auto u = user_type_in(s, name)) return u;
    }
    return nullptr;
}

// (storage/catalog.cpp)
std::shared_ptr<const UserType> SessionCatalog::user_type_by_rid(uint64_t rid) const
{
    for (const auto& [k, u]: cat().types) {
        if (u->oid == rid) return u;
    }
    return nullptr;
}

// (storage/catalog.cpp)
std::shared_ptr<const UserType> SessionCatalog::user_type_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    if (!rid) return nullptr;
    for (const auto& [k, u]: cat().types) {
        if (u->oid == *rid) return u;
    }
    return nullptr;
}

// (storage/catalog.cpp)
std::optional<SqlType> SessionCatalog::type_of_pg_oid(uint32_t oid) const
{
    if (auto t = type_of_oid(oid)) return t;
    for (const auto& [k, u]: cat().types) {
        if (pg_oid(u->oid) == oid) return u->type();
        if (key_pg_oid(u->oid, 'a') == oid) return SqlType::array_of(u->type());
        if (u->kind == 'r') {   // G14
            if (key_pg_oid(u->oid, 'm') == oid) return SqlType{TypeId::multirange, u->mod};
            if (key_pg_oid(u->oid, 'M') == oid) return SqlType{TypeId::array, u->mod, TypeId::multirange};
        }
    }
    return std::nullopt;
}

// (storage/catalog.cpp)
std::vector<std::shared_ptr<const UserType>> SessionCatalog::user_types() const
{
    std::vector<std::shared_ptr<const UserType>> r;
    for (const auto& [k, u]: cat().types) r.push_back(u);
    return r;
}

// (storage/catalog.cpp)
std::optional<uint16_t> SessionCatalog::user_collation(std::string_view schema, std::string_view name) const
{
    auto c = user_collation_named(schema, name);
    return c ? std::optional<uint16_t>(c->id) : std::nullopt;
}

// (storage/catalog.cpp)
std::shared_ptr<const UserCollation> SessionCatalog::user_collation_named(std::string_view schema, std::string_view name) const
{
    const auto& cs = cat().collations;
    if (!schema.empty()) {
        auto so = schema_oid(schema);
        if (!so) return nullptr;
        auto it = cs.find(rel_key(*so, name));
        return it == cs.end() ? nullptr : it->second;
    }
    for (uint64_t so: search_schema_oids()) {
        if (auto it = cs.find(rel_key(so, name)); it != cs.end()) return it->second;
    }
    return nullptr;
}

// (storage/catalog.cpp)
std::shared_ptr<const UserCollation> SessionCatalog::user_collation_by_rid(uint64_t rid) const
{
    for (const auto& [k, c]: cat().collations) {
        if (c->oid == rid) return c;
    }
    return nullptr;
}

// (storage/catalog.cpp)
std::vector<std::shared_ptr<const UserCollation>> SessionCatalog::user_collations() const
{
    std::vector<std::shared_ptr<const UserCollation>> r;
    for (const auto& [k, c]: cat().collations) r.push_back(c);
    return r;
}

// (storage/catalog.cpp)
std::shared_ptr<const tsearch::Object> SessionCatalog::ts_object(char kind, uint64_t schema, std::string_view name) const
{
    for (const auto& [rid, o]: cat().ts_objects) {
        if (o->kind == kind && o->schema == schema && o->name == name) return o;
    }
    return nullptr;
}

// (storage/catalog.cpp)
std::shared_ptr<const tsearch::Object> SessionCatalog::ts_object_by_rid(uint64_t rid) const
{
    const auto& m = cat().ts_objects;
    auto it = m.find(rid);
    return it == m.end() ? nullptr : it->second;
}

// (storage/catalog.cpp)
std::vector<std::shared_ptr<const tsearch::Object>> SessionCatalog::ts_objects(char kind) const
{
    std::vector<std::shared_ptr<const tsearch::Object>> r;
    for (const auto& [rid, o]: cat().ts_objects) {
        if (o->kind == kind) r.push_back(o);
    }
    return r;
}

// (storage/catalog.cpp)
std::shared_ptr<const Extension> SessionCatalog::extension(std::string_view name) const
{
    const auto& xs = cat().extensions;
    auto it = xs.find(name);
    return it == xs.end() ? nullptr : it->second;
}

// (storage/catalog.cpp)
std::vector<std::shared_ptr<const Extension>> SessionCatalog::extensions() const
{
    std::vector<std::shared_ptr<const Extension>> r;
    for (const auto& [n, x]: cat().extensions) r.push_back(x);
    std::ranges::sort(r, {}, &Extension::oid);
    return r;
}

// (storage/catalog.cpp)
std::vector<FunctionP> SessionCatalog::functions(uint64_t schema, std::string_view name) const
{
    std::vector<FunctionP> r;
    for (const auto& [k, f]: cat().functions) {
        if ((name.empty() || f->name == name) && (!schema || f->schema == schema)) r.push_back(f);
    }
    return r;
}

// (storage/catalog.cpp)
FunctionP SessionCatalog::function(uint64_t rid) const
{
    auto it = cat().functions.find(rid);
    return it == cat().functions.end() ? nullptr : it->second;
}

// (storage/catalog.cpp)
FunctionP SessionCatalog::function_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    return rid ? function(*rid) : nullptr;
}

// (storage/catalog.cpp)
bool SessionCatalog::is_temp_id(uint64_t rid) noexcept
{
    return temp_id(rid);
}

// (storage/catalog.cpp)
std::shared_ptr<const Sequence> SessionCatalog::sequence(std::string_view key) const
{
    auto it = cat().sequences.find(key);
    return it == cat().sequences.end() ? nullptr : it->second;
}

// (storage/catalog.cpp)
std::shared_ptr<const Sequence> SessionCatalog::sequence_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    if (!rid) return nullptr;
    for (const auto& [k, q]: cat().sequences) {
        if (q->oid == *rid) return q;
    }
    return nullptr;
}

// (storage/catalog.cpp)
RoleP SessionCatalog::role(std::string_view name) const
{
    if (cluster) [[unlikely]] return cluster->role(name);
    const auto& r = cat().roles;
    auto it = r.find(name);
    return it == r.end() ? nullptr : it->second;
}

// (storage/catalog.cpp)
RoleP SessionCatalog::role_by_rid(uint64_t rid) const
{
    if (cluster) [[unlikely]] return cluster->role_by_rid(rid);
    for (const auto& [n, r]: cat().roles) {
        if (r->oid == rid) return r;
    }
    return nullptr;
}

// (storage/catalog.cpp)
bool SessionCatalog::has_roles() const noexcept
{
    // CL7: a role besides the predefined ones (always there, their names reserved).
    return (cluster ? cluster->cat() : cat()).roles.size() > std::size(PredefinedRoles);
}

// (storage/catalog.cpp)
std::vector<RoleP> SessionCatalog::roles() const
{
    if (cluster) [[unlikely]] return cluster->roles();
    std::vector<RoleP> v;
    for (const auto& [n, r]: cat().roles) v.push_back(r);
    return v;
}

// (storage/catalog.cpp)
std::vector<RoleP> SessionCatalog::own_roles() const
{
    const auto& c = cat();
    std::vector<RoleP> v;
    for (const auto& [n, r]: c.roles) {
        if (!is_predef_rid(r->oid) || c.predef_objs.contains(n)) v.push_back(r);
    }
    return v;
}

// (storage/catalog.cpp)
std::vector<DbAttrsP> SessionCatalog::own_db_attrs() const
{
    std::vector<DbAttrsP> v;
    for (const auto& [o, a]: cat().dbattrs) v.push_back(a);
    return v;
}

// (storage/catalog.cpp)
std::vector<std::pair<uint64_t, uint64_t>> SessionCatalog::owners() const
{
    std::vector<std::pair<uint64_t, uint64_t>> v(cat().owners.begin(), cat().owners.end());
    std::sort(v.begin(), v.end());
    return v;
}

// (storage/cluster.cpp)
bool SessionCatalog::has_cluster() const noexcept { return bool(cluster); }

// (storage/cluster.cpp)
bool SessionCatalog::decided(const UUID& mark) const
{
    return mark.is_set() && cat().twophase == mark;
}

// (storage/cluster.cpp)
std::string SessionCatalog::cluster_superuser() const
{
    const auto& n = cat().superuser;
    return n.empty() ? std::string("postgres") : n;
}

// (storage/cluster.cpp)
uint32_t SessionCatalog::role_oid(uint64_t rid) const
{
    if (!rid) return 10;
    if (is_predef_rid(rid)) return uint32_t(rid);   // CL7: PostgreSQL's
    return cluster ? cluster->pg_oid(rid) : pg_oid(rid);
}

// (storage/cluster.cpp)
RoleP SessionCatalog::role_of_oid(uint32_t oid) const
{
    if (oid == 10) return nullptr;
    if (const auto* pd = predefined_role_of_oid(oid)) return role(pd->name);   // CL7
    auto rid = cluster ? cluster->rid_of_pg_oid(oid) : rid_of_pg_oid(oid);
    return rid ? role_by_rid(*rid) : nullptr;
}

// (storage/cluster.cpp)
std::string SessionCatalog::bootstrap_name(std::string_view login) const
{
    if (cluster) [[unlikely]] return cluster->cluster_superuser();
    return role(login) ? std::string("postgres") : std::string(login);
}

// (storage/databases.cpp)
DbAttrsP SessionCatalog::db_attrs(uint32_t datoid) const
{
    if (cluster) [[unlikely]] return cluster->db_attrs(datoid);
    const auto& d = cat().dbattrs;
    auto it = d.find(datoid);
    return it == d.end() ? nullptr : it->second;
}

// (storage/databases.cpp)
std::vector<DbAttrsP> SessionCatalog::all_db_attrs() const
{
    if (cluster) [[unlikely]] return cluster->all_db_attrs();
    std::vector<DbAttrsP> v;
    for (const auto& [o, a]: cat().dbattrs) v.push_back(a);
    return v;
}

// (storage/databases.cpp)
uint64_t SessionCatalog::owner_of(uint64_t rid) const
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto a = db_attrs(uint32_t(rid));
        return a ? a->owner : 0;
    }
    const auto& o = cat().owners;
    auto it = o.find(rid);
    return it == o.end() ? 0 : it->second;
}

// (storage/databases.cpp)
std::vector<uint64_t> SessionCatalog::owned_by(uint64_t role) const
{
    std::vector<uint64_t> v;
    for (const auto& [rid, r]: cat().owners) {
        if (r == role) v.push_back(rid);
    }
    std::sort(v.begin(), v.end());
    return v;
}

// (storage/databases.cpp)
std::shared_ptr<const Acl> SessionCatalog::acl_of(uint64_t rid) const
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto a = db_attrs(uint32_t(rid));
        return a ? a->acl : nullptr;
    }
    const auto& a = cat().acls;
    auto it = a.find(rid);
    return it == a.end() ? nullptr : it->second;
}

// (storage/databases.cpp)
std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> SessionCatalog::comments() const
{
    std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> v;
    std::unordered_set<uint64_t> roles;
    if (!cluster) for (const auto& [n, r]: cat().roles) roles.insert(r->oid);
    for (const auto& [rid, cm]: cat().comments) {
        if (cluster || !(is_predef_rid(rid) || roles.contains(rid))) v.emplace_back(rid, cm);
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return v;
}

// H-R15: the roles' comments are the cluster's, by the RIDs of its store.
std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> SessionCatalog::role_comments() const
{
    if (cluster) [[unlikely]] return cluster->role_comments();
    std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> v;
    for (const auto& [rid, cm]: cat().comments) {
        if (is_predef_rid(rid) || role_by_rid(rid)) v.emplace_back(rid, cm);
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return v;
}

// (storage/databases.cpp)
std::vector<uint64_t> SessionCatalog::acl_objects() const
{
    std::vector<uint64_t> v;
    for (const auto& [rid, a]: cat().acls) v.push_back(rid);
    for (const auto& d: all_db_attrs()) {   // CL5: the databases' (the cluster's)
        if (d->acl) v.push_back(db_rid(d->datoid));
    }
    std::sort(v.begin(), v.end());
    return v;
}

// (storage/databases.cpp)
const std::vector<DefaultAcl>& SessionCatalog::default_acls() const { return cat().default_acls; }

// (storage/databases.cpp)
std::shared_ptr<const Table> SessionCatalog::table_of_rid(uint64_t oid) const
{
    for (const auto& [k, t]: cat().tables) {
        if (t->oid == oid) return t;
    }
    return nullptr;
}

// (storage/databases.cpp)
const View* SessionCatalog::view(std::string_view name) const
{
    auto it = cat().views.find(name);
    return it == cat().views.end() ? nullptr : &it->second;
}

// (storage/databases.cpp)
const Index* SessionCatalog::index(std::string_view name) const
{
    auto it = cat().indexes.find(name);
    return it == cat().indexes.end() ? nullptr : &it->second;
}
// (storage/databases.cpp)
std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> SessionCatalog::referencing(uint64_t parent) const
{
    std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> r;
    for (const auto& [k, t]: cat().tables) {
        for (const auto& fk: t->fkeys) {
            // P1c4a: a partition's clone acts as its parent's (PostgreSQL's
            // action triggers are the top constraint's only).
            if (fk.parent == parent && fk.parent_fk.empty()) r.emplace_back(t, &fk);
        }
    }
    return r;
}

// (storage/databases.cpp)
uint32_t SessionCatalog::pg_oid(uint64_t rid) const
{
    auto it = cat().pg_of.find(rid);
    return it == cat().pg_of.end() ? 0 : it->second;
}

// (storage/databases.cpp)
std::optional<uint64_t> SessionCatalog::rid_of_pg_oid(uint32_t oid) const
{
    auto it = cat().rid_of.find(oid);
    if (it == cat().rid_of.end()) return std::nullopt;
    return it->second;
}

// (storage/databases.cpp)
uint32_t SessionCatalog::key_pg_oid(uint64_t rel, char kind, std::string_view name) const
{
    const auto key = std::make_tuple(rel, kind, std::string(name));
    if (auto it = cat().key_oids.find(key); it != cat().key_oids.end()) return it->second;
    return key_oid_fallback ? key_oid_fallback(rel, kind, name) : 0;
}

// (storage/databases.cpp)
std::optional<uint64_t> SessionCatalog::schema_oid(std::string_view name) const
{
    if (name == "pg_temp") {
        if (!temp_ || temp_->name.empty()) return std::nullopt;
        name = temp_->name;
    }
    auto it = cat().schemas.find(name);
    if (it == cat().schemas.end()) return std::nullopt;
    return it->second;
}

// (storage/databases.cpp)
std::string SessionCatalog::schema_name(uint64_t oid) const
{
    for (const auto& [n, o]: cat().schemas) {
        if (o == oid) return n;
    }
    return {};
}

// (storage/databases.cpp)
std::string SessionCatalog::resolve(std::string_view schema, std::string_view name) const
{
    if (!schema.empty()) {
        auto oid = schema_oid(schema);
        if (!oid || other_temp(schema)) return {};
        auto key = rel_key(*oid, name);
        return relation_exists(key) ? key : std::string{};
    }
    for (uint64_t oid: path_oids()) {
        auto key = rel_key(oid, name);
        if (relation_exists(key)) return key;
    }
    return {};
}

// (storage/databases.cpp)
std::vector<uint64_t> SessionCatalog::search_schema_oids() const
{
    return path_oids();
}

// (storage/databases.cpp)
std::vector<uint64_t> SessionCatalog::function_schema_oids() const
{
    auto r = path_oids();
    if (temp_ && !temp_->name.empty()) {
        if (auto it = cat().schemas.find(temp_->name); it != cat().schemas.end()) std::erase(r, it->second);
    }
    return r;
}

// (storage/databases.cpp)
std::string SessionCatalog::shown(std::string_view schema, std::string_view name)
{
    return schema.empty() ? std::string(name) : std::format("{}.{}", schema, name);
}

// (storage/databases.cpp)
Expected<uint64_t> SessionCatalog::creation_schema(std::string_view schema) const
{
    if (!schema.empty()) {
        auto oid = schema_oid(schema);
        if (!oid) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
        return *oid;
    }
    for (const auto& p: path) {
        if (auto oid = schema_oid(p == "$user" ? user() : p)) return *oid;
    }
    return sql_error("3F000", "no schema has been selected to create in");
}

// (storage/databases.cpp)
std::vector<std::string> SessionCatalog::relations_in(uint64_t schema) const
{
    std::vector<std::string> r;
    for (const auto& [k, t]: cat().tables) {
        if (t->schema == schema) r.push_back(k);
    }
    for (const auto& [k, v]: cat().views) {
        if (v.schema == schema) r.push_back(k);
    }
    for (const auto& [k, q]: cat().sequences) {
        if (q->schema == schema) r.push_back(k);
    }
    return r;
}

// (storage/databases.cpp)
const std::vector<std::string>& SessionCatalog::search_path() const noexcept
{
    return path;
}

// (storage/databases.cpp)
const std::shared_ptr<TempSchema>& SessionCatalog::temp() const noexcept
{
    return temp_;
}

// (storage/databases.cpp)
bool SessionCatalog::temporary(std::string_view key) const
{
    const auto& c = cat();
    if (auto t = c.tables.find(key); t != c.tables.end()) return temp_id(t->second->oid);
    if (auto v = c.views.find(key); v != c.views.end()) return temp_id(v->second.oid);
    if (auto i = c.indexes.find(key); i != c.indexes.end()) return temp_id(i->second.oid);
    if (auto q = c.sequences.find(key); q != c.sequences.end()) return temp_id(q->second->oid);
    return false;
}

// (storage/databases.cpp)
bool SessionCatalog::other_temp(std::string_view schema) const noexcept
{
    if (!is_temp_schema(schema)) return false;
    return !temp_ || temp_->name != schema;
}



// (storage/rows.cpp)
std::vector<std::pair<uint64_t, std::vector<int>>> SessionCatalog::indexes_of(const Table& t)
{
    // A derived index's keys are not columns (G10): not the planner's.
    std::vector<std::pair<uint64_t, std::vector<int>>> r;
    if (t.cluster >= 0) r.emplace_back(t.ctr, t.uniques[0].cols);   // the table, by its key
    for (auto& e: index_cols(t)) {
        if (!e.ix) r.emplace_back(e.first, std::move(e.second));
    }
    return r;
}

// (storage/transactions.cpp)
uint32_t SessionCatalog::database_oid() const noexcept
{
    const uint32_t o = cat().database_oid;
    return o ? o : 5;
}

// (storage/transactions.cpp)
bool SessionCatalog::ctype_utf8() const noexcept
{
    return cat().ctype_utf8;
}


// (storage/internal.hpp, Storage::Impl)
std::string SessionCatalog::user() const
{
    if (settings) {
        // G7: the current user's, SET ROLE's when set.
        if (auto it = settings->find("role"); it != settings->end() && it->second != "none") return it->second;
        if (auto it = settings->find("session_authorization"); it != settings->end()) return it->second;
    }
    return "memoria";
}

std::vector<uint64_t> SessionCatalog::path_oids() const
{
    std::vector<uint64_t> r;
    std::optional<uint64_t> tmp;
    if (temp_ && !temp_->name.empty()) {
        if (auto it = cat().schemas.find(temp_->name); it != cat().schemas.end()) tmp = it->second;
    }
    if (tmp && std::find(path.begin(), path.end(), "pg_temp") == path.end()) r.push_back(*tmp);
    if (std::find(path.begin(), path.end(), "pg_catalog") == path.end()) r.push_back(PgCatalogOid);
    for (const auto& p: path) {
        if (p == "pg_temp") {
            if (tmp) r.push_back(*tmp);
            continue;
        }
        if (auto it = cat().schemas.find(p == "$user" ? user() : p); it != cat().schemas.end()) r.push_back(it->second);
    }
    return r;
}

bool SessionCatalog::relation_exists(std::string_view key) const
{
    return cat().tables.contains(key) || cat().views.contains(key) || cat().indexes.contains(key) ||
           cat().sequences.contains(key) || (externals && externals->contains(key));
}

std::vector<SessionCatalog::IxCols> SessionCatalog::index_cols(const Table& t) const
{
    std::vector<IxCols> r;
    for (const auto& u: t.uniques) {
        if (u.ctr && u.ctr != t.ctr) r.push_back(IxCols{u.ctr, u.cols, nullptr});
    }
    for (const auto& [n, ix]: cat().indexes) {
        if (ix.table != rel_key(t.schema, t.name) || !ix.ctr || ix.gin) continue;
        const bool derived = ix.derived();
        if (ix.unique && !derived) continue;   // among the table's keys
        r.push_back(IxCols{ix.ctr, ix.cols, derived ? &ix : nullptr});
    }
    // H-R7: the derived UNIQUE ones checked in their creation's order, as
    // PostgreSQL inserts into the indexes by OID (was the names' order).
    // An insertion sort (stable, no buffer): a plain table's path is the
    // loop's tests alone.
    auto key = [](const IxCols& e) { return e.ix ? e.ix->oid : uint64_t(0); };
    for (size_t i = 1; i < r.size(); i++) {
        for (size_t j = i; j > 0 && key(r[j - 1]) > key(r[j]); j--) std::swap(r[j - 1], r[j]);
    }
    return r;
}

std::shared_ptr<const UserType> SessionCatalog::user_type_def(std::string_view schema, std::string_view name) const
{
    return user_type_named(schema, name);
}

const PredefinedRole* predefined_role(std::string_view name) noexcept
{
    if (!name.starts_with("pg_")) return nullptr;
    for (const auto& p: PredefinedRoles) {
        if (p.name == name) return &p;
    }
    return nullptr;
}

const PredefinedRole* predefined_role_of_oid(uint32_t oid) noexcept
{
    for (const auto& p: PredefinedRoles) {
        if (p.oid == oid) return &p;
    }
    return nullptr;
}

std::string database_name(const StoreAccess& st)
{
    // The server's name for it; else the file's name without its extension;
    // "memory" in memory.
    if (!st.name().empty()) return st.name();
    if (st.path().empty()) return "memory";
    return std::filesystem::path(st.path()).stem().string();
}

// The part of a storage its sessions share (P1 step 2c,
// docs/msqld-parallelism-design.md): the store and its file, the committed
// catalog, the relations attached, the numbers given across sessions. A
// session (Impl) has its transaction's snapshot, its working catalog, its
// search path, temporary schema and savepoints.
// A version of the catalog (docs/msqld-parallelism-design.md, P2): what a
// statement binds against. Published, it is not changed (its tables' row
// estimates aside: Table::size_hint).
// CL7: the predefined roles as a catalog has them before its own (pg_monitor
// a member of pg_read_all_settings, pg_read_all_stats, pg_stat_scan_tables;
// pg_auth_members' OIDs PostgreSQL's).
const std::map<std::string, RoleP, std::less<>>& predefined_roles_map()
{
    static const auto m = [] {
        std::map<std::string, RoleP, std::less<>> r;
        for (const auto& p: PredefinedRoles) {
            auto x = std::make_shared<Role>();
            x->name = p.name;
            x->oid = predef_rid(p.oid);
            const uint32_t member_oid = p.oid == 3374 ? 6311 : p.oid == 3375 ? 6312 : p.oid == 3377 ? 6313 : 0;
            if (member_oid) x->members.push_back(Role::Member{.member = PgMonitor, .grantor = 0, .pg_oid = member_oid});
            r.emplace(std::string(p.name), RoleP(std::move(x)));
        }
        return r;
    }();
    return m;
}

}   // namespace memoria::sql
