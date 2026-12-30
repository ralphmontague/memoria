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

// The table model (docs/sql-architecture-design.md, M1): the catalog's objects: user types, collations, text search, extensions, functions, sequences, roles.

#include "internal.hpp"
#include "../analyze/l3.hpp"
#include "../analyze/stored_names.hpp"

namespace memoria::sql {

// ---- the catalog





// ---- user types (docs/sql-pg-gaps-design.md, G3)








// S4 (docs/sql-stored-expressions-design.md): a domain's definition as its object keeps
// it; in builds with assertions read back and compared (L4).
Expected<lw::WritCtr> domain_def_of(const UserType& u, const Catalog& c)
{
    LOGOS_TRY(auto d, l3::domain_def(u, c));
#ifndef NDEBUG
    UserType r;
    r.name = u.name;
    LOGOS_TRY_VOID(l3::domain_from_def(d.root_object(), c, r));
    LOGOS_TRY(auto rd, l3::domain_def(r, c));
    if (auto diff = l3::domain_def_diff(d.root_object(), rd.root_object()); !diff.empty()) {
        return sql_error("XX000", std::format("domain {}: its definition read back is another: {}", u.name, diff));
    }
#endif
    return d;
}

Expected<void> Storage::create_type(std::shared_ptr<UserType> u)
{
    auto& m = *impl_;
    const bool tmp = temp_id(u->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    with_schemas(*this, *u);   // S8
    ObjDoc o{.kind = "type", .name = u->name, .schema = u->schema, .tablespace = 0, .refs = {u->schema}, .containers = {},
             .sql = u->sql};
    if (u->kind == 'd') { LOGOS_TRY(o.def, domain_def_of(*u, m.cat())); }   // S4
    // Its array type's OID now: its description names it (assign_keys keeps it).
    LOGOS_TRY(uint32_t array_oid, m.alloc_pg_oid(tmp));
    o.keys = {uint64_t(uint8_t('a')), array_oid};
    o.key_names = "0:";
    // G14: a range's multirange type and its array type.
    uint32_t mr_oid = 0, mr_array_oid = 0;
    if (u->kind == 'r') {
        LOGOS_TRY(mr_oid, m.alloc_pg_oid(tmp));
        LOGOS_TRY(mr_array_oid, m.alloc_pg_oid(tmp));
        o.keys.insert(o.keys.end(), {uint64_t(uint8_t('m')), mr_oid, uint64_t(uint8_t('M')), mr_array_oid});
        o.key_names += "0:0:";
        if (u->mr_schema != u->schema) o.refs.push_back(u->mr_schema);
    }
    LOGOS_TRY(u->oid, m.add_object(o, tmp));
    auto& c = m.wcat();
    c.key_oids[{u->oid, 'a', std::string()}] = array_oid;
    c.key_oid_set.insert(array_oid);
    if (u->kind == 'r') {
        c.key_oids[{u->oid, 'm', std::string()}] = mr_oid;
        c.key_oids[{u->oid, 'M', std::string()}] = mr_array_oid;
        c.key_oid_set.insert(mr_oid);
        c.key_oid_set.insert(mr_array_oid);
        u->mod = describe_type(*u, catalog().pg_oid(u->oid), array_oid, catalog().schema_name(u->schema), mr_oid, mr_array_oid, catalog().schema_name(u->mr_schema));
    }
    else if (u->kind != 'd') u->mod = describe_type(*u, catalog().pg_oid(u->oid), array_oid, catalog().schema_name(u->schema));
    {
        const auto sname = catalog().schema_name(u->schema);
        u->shown = sname == "public" || sname.empty() ? u->name : std::format("{}.{}", sname, u->name);
    }
    c.types[rel_key(u->schema, u->name)] = std::move(u);
    catalog_->version++;
    return {};
}

Expected<void> Storage::redefine_type(std::shared_ptr<UserType> u)
{
    auto& m = *impl_;
    auto& c = m.wcat();
    auto it = c.types.find(rel_key(u->schema, u->name));
    if (it == c.types.end() || it->second->oid != u->oid) return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", u->name);
    LOGOS_TRY_VOID(m.write_on(temp_id(u->oid)));
    with_schemas(*this, *u);   // S8
    LOGOS_TRY(auto o, m.object(u->oid));
    o.sql = u->sql;
    if (u->kind == 'd') { LOGOS_TRY(o.def, domain_def_of(*u, m.cat())); }   // S4
    LOGOS_TRY_VOID(m.save(u->oid, o));
    if (u->kind == 'd') {
        // G3b: the columns of it with its default (theirs not their own) take the new one.
        for (auto& [k, t]: c.tables) {
            if (std::ranges::none_of(t->cols, [&](const Column& col) { return col.domain == u->oid; })) continue;
            auto nt = std::make_shared<Table>(*t);
            for (auto& col: nt->cols) {
                if (col.domain != u->oid || (col.default_ && !col.domain_default)) continue;
                col.default_ = u->default_;
                col.domain_default = bool(u->default_);
            }
            t = std::move(nt);
        }
        it->second = std::move(u);
        catalog_->version++;
        return {};
    }
    const int32_t from = it->second->mod;
    // H-R3: an enum's and a composite's (their ids apart: the kind compared too).
    const TypeId kind = u->kind == 'e' ? TypeId::enum_ : u->kind == 'c' ? TypeId::record : u->kind == 'r' ? TypeId::range : TypeId::unknown;
    u->mod = describe_type(*u, catalog().pg_oid(u->oid), catalog().key_pg_oid(u->oid, 'a'), catalog().schema_name(u->schema), catalog().key_pg_oid(u->oid, 'm'),
                           catalog().key_pg_oid(u->oid, 'M'), catalog().schema_name(u->mr_schema));
    // The tables' columns of it: the new description (their SQL names the type).
    std::vector<uint64_t> rows;
    for (auto& [k, t]: c.tables) {
        bool changed = false;
        for (const auto& col: t->cols) {
            SqlType x = col.type;
            changed |= retype(x, kind, from, u->mod);
        }
        if (!changed) continue;
        auto nt = std::make_shared<Table>(*t);
        for (auto& col: nt->cols) retype(col.type, kind, from, u->mod);
        t = std::move(nt);
        rows.push_back(t->oid);
    }
    // S10: the functions that take or give it, or a row with it.
    storage_impl::retype_functions(c, [&, now = u->mod](SqlType& x) { return retype(x, kind, from, now); });
    for (uint64_t rid: rows) storage_impl::retype_functions(c, [](SqlType&) { return false; }, rid);
    // H-R3: the composites with an attribute of it described again (their
    // columns retyped in turn), the domains over it given its description.
    const int32_t to = u->mod;
    const uint64_t self = u->oid;
    it->second = std::move(u);
    catalog_->version++;
    std::vector<std::shared_ptr<UserType>> over;
    for (auto& [k, d]: c.types) {
        if (d->oid == self || (d->kind != 'c' && d->kind != 'd')) continue;
        auto nd = std::make_shared<UserType>(*d);
        bool changed = false;
        if (d->kind == 'd') changed = retype(nd->base, kind, from, to);
        for (auto& a: nd->attrs) changed |= retype(a.type, kind, from, to);
        if (!changed) continue;
        if (d->kind == 'd') d = std::move(nd);
        else over.push_back(std::move(nd));
    }
    for (auto& d: over) {
        LOGOS_TRY_VOID(redefine_type(std::move(d)));
    }
    return {};
}

Expected<void> Storage::drop_type(uint64_t rid)
{
    auto& m = *impl_;
    auto& c = m.wcat();
    for (auto it = c.types.begin(); it != c.types.end(); ++it) {
        if (it->second->oid != rid) continue;
        LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
        LOGOS_TRY_VOID(m.remove_object(rid));
        c.types.erase(it);
        catalog_->version++;
        return {};
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", rid);
}

// ---- collations (G15)





Expected<void> Storage::create_collation(std::shared_ptr<UserCollation> uc, CollationDesc d)
{
    auto& m = *impl_;
    const bool tmp = temp_id(uc->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    ObjDoc o{.kind = "collation", .name = uc->name, .schema = uc->schema, .tablespace = 0, .refs = {uc->schema}, .containers = {},
             .sql = uc->sql};
    LOGOS_TRY(uc->oid, m.add_object(o, tmp));
    d.oid = catalog().pg_oid(uc->oid);
    d.name = uc->name;
    d.schema = uc->schema;
    d.nsp_oid = catalog().pg_oid(uc->schema);
    LOGOS_TRY(uc->id, register_collation(std::move(d)));
    m.wcat().collations[rel_key(uc->schema, uc->name)] = std::move(uc);
    catalog_->version++;
    return {};
}

Expected<void> Storage::move_collation(uint64_t rid, std::string_view name, uint64_t schema)
{
    auto& m = *impl_;
    auto& cs = m.wcat().collations;
    auto it = std::ranges::find_if(cs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == cs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no collation {}", rid);
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    LOGOS_TRY(auto c, m.wobjs(rid));
    LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY_VOID(catch_as_error([&]{ c.names->remove_key(old_key.view()); }));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
    }
    o.name = std::string(name);
    o.schema = schema;
    o.refs = {schema};
    LOGOS_TRY(auto nd, m.name_doc(rid, o.kind));
    LOGOS_TRY(auto img, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY(auto r, writ_upsert(*c.names, img.view(), nd));
    (void)r;
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
    }
    LOGOS_TRY_VOID(m.save(rid, o));
    auto uc = std::make_shared<UserCollation>(*it->second);
    CollationDesc d = collation_desc(uc->id);
    d.name = uc->name = std::string(name);
    d.schema = uc->schema = schema;
    d.nsp_oid = catalog().pg_oid(schema);
    LOGOS_TRY(uc->id, register_collation(std::move(d)));
    cs.erase(it);
    cs[rel_key(uc->schema, uc->name)] = std::move(uc);
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_collation(uint64_t rid)
{
    auto& m = *impl_;
    auto& cs = m.wcat().collations;
    auto it = std::ranges::find_if(cs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == cs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no collation {}", rid);
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    cs.erase(it);
    catalog_->version++;
    return {};
}

// ---- text search's objects (docs/sql-fts-extensions-design.md, FTS3)




Expected<void> Storage::put_ts_object(std::shared_ptr<tsearch::Object> x)
{
    auto& m = *impl_;
    // Its document (a reference: a built-in's OID, a user's RID tagged).
    ObjDoc d{.kind = std::string(ts_kind_name(x->kind)), .name = x->name, .schema = x->schema, .tablespace = 0, .refs = {x->schema},
             .containers = {}};
    auto ref = [&](uint32_t oid) -> Expected<uint64_t> {
        if (oid < FirstNormalOid) return uint64_t(oid);
        auto rid = catalog().rid_of_pg_oid(oid);
        if (!rid) return make_error(ErrorCode::INVALID_ARGUMENT, "no text search object of OID {}", oid);
        if (std::ranges::find(d.refs, *rid) == d.refs.end()) d.refs.push_back(*rid);
        return *rid | TsUserRef;
    };
    auto word = [](const std::string& w) { return w.empty() ? std::string("-") : w; };
    if (x->kind == 'p') {
        const auto& p = static_cast<const tsearch::Parser&>(*x);
        d.sql = word(p.start) + " " + word(p.token) + " " + word(p.end) + " " + word(p.headline) + " " + word(p.lextype);
    }
    else if (x->kind == 't') {
        const auto& t = static_cast<const tsearch::Template&>(*x);
        d.sql = word(t.init) + " " + word(t.lexize);
    }
    else if (x->kind == 'd') {
        const auto& dict = static_cast<const tsearch::Dict&>(*x);
        LOGOS_TRY(auto t, ref(dict.tmpl));
        d.trig = {t};
        d.sql = tsearch::options_text(dict.options);
    }
    else {
        const auto& c = static_cast<const tsearch::Config&>(*x);
        LOGOS_TRY(auto p, ref(c.parser));
        d.trig = {p, c.map.size()};
        for (const auto& e: c.map) {
            d.trig.push_back(uint64_t(e.token));
            d.trig.push_back(e.dicts.size());
            for (uint32_t di: e.dicts) {
                LOGOS_TRY(auto r, ref(di));
                d.trig.push_back(r);
            }
        }
    }
    if (!x->rid) {
        const bool tmp = temp_id(x->schema);
        LOGOS_TRY_VOID(m.write_on(tmp));
        LOGOS_TRY(x->rid, m.add_object(d, tmp));
        x->oid = catalog().pg_oid(x->rid);
    }
    else {
        // Written anew: its name's key and its references replaced.
        const uint64_t rid = x->rid;
        LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
        LOGOS_TRY(auto o, m.object(rid));
        LOGOS_TRY(auto c, m.wobjs(rid));
        LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.names->remove_key(old_key.view()); }));
        for (uint64_t r: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(r, rid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
        }
        o.name = d.name;
        o.schema = d.schema;
        o.refs = d.refs;
        o.trig = d.trig;
        o.sql = d.sql;
        LOGOS_TRY(auto nd, m.name_doc(rid, o.kind));
        LOGOS_TRY(auto img, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
        LOGOS_TRY(auto r, writ_upsert(*c.names, img.view(), nd));
        (void)r;
        for (uint64_t rf: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(rf, rid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
        }
        LOGOS_TRY_VOID(m.save(rid, o));
        x->oid = catalog().pg_oid(rid);
    }
    m.wcat().ts_objects[x->rid] = std::move(x);
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_ts_object(uint64_t rid)
{
    auto& m = *impl_;
    if (!m.cat().ts_objects.contains(rid)) return make_error(ErrorCode::INVALID_ARGUMENT, "no text search object {}", rid);
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().ts_objects.erase(rid);
    catalog_->version++;
    return {};
}

// ---- extensions (docs/sql-fts-extensions-design.md, E1)



Expected<void> Storage::create_extension(std::shared_ptr<Extension> x)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    ObjDoc o{.kind = "extension", .name = x->name, .schema = 0, .tablespace = 0, .refs = {x->schema}, .containers = {},
             .sql = x->version};
    LOGOS_TRY(x->oid, m.add_object(o, false));
    m.wcat().extensions[x->name] = std::move(x);
    catalog_->version++;
    return {};
}

Expected<void> Storage::update_extension(uint64_t rid, std::string version, uint64_t schema)
{
    auto& m = *impl_;
    auto& xs = m.wcat().extensions;
    auto it = std::ranges::find_if(xs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == xs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no extension {}", rid);
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY(auto o, m.object(rid));
    LOGOS_TRY(auto c, m.wobjs(rid));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
    }
    o.refs = {schema};
    o.sql = version;
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, rid));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
    }
    LOGOS_TRY_VOID(m.save(rid, o));
    auto x = std::make_shared<Extension>(*it->second);
    x->version = std::move(version);
    x->schema = schema;
    it->second = std::move(x);
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_extension(uint64_t rid)
{
    auto& m = *impl_;
    auto& xs = m.wcat().extensions;
    auto it = std::ranges::find_if(xs, [&](const auto& kv) { return kv.second->oid == rid; });
    if (it == xs.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no extension {}", rid);
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(m.remove_object(rid));
    xs.erase(it);
    catalog_->version++;
    return {};
}

// ---- foreign servers (docs/reeve-services-design.md, SV1)

Expected<void> Storage::create_server(std::shared_ptr<ForeignServer> s)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    ObjDoc o{.kind = "server", .name = s->name, .schema = 0, .tablespace = 0, .refs = {}, .containers = {},
             .sql = service_options_text(Impl::options_of_server(*s))};
    LOGOS_TRY(s->oid, m.add_object(o, false));
    m.wcat().servers[s->name] = std::move(s);
    catalog_->version++;
    return {};
}

Expected<void> Storage::replace_server(std::shared_ptr<ForeignServer> s)
{
    auto& m = *impl_;
    auto old = catalog().server_by_rid(s->oid);
    if (!old) return make_error(ErrorCode::INVALID_ARGUMENT, "no foreign server {}", s->oid);
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY(auto o, m.object(s->oid));
    if (old->name != s->name) { LOGOS_TRY_VOID(m.name_object(s->oid, o, s->name)); }
    o.sql = service_options_text(Impl::options_of_server(*s));
    LOGOS_TRY_VOID(m.save(s->oid, o));
    m.wcat().servers.erase(old->name);
    m.wcat().servers[s->name] = std::move(s);
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_server(uint64_t rid)
{
    auto& m = *impl_;
    auto s = catalog().server_by_rid(rid);
    if (!s) return make_error(ErrorCode::INVALID_ARGUMENT, "no foreign server {}", rid);
    for (const auto& um: catalog().user_mappings(rid)) { LOGOS_TRY_VOID(drop_user_mapping(um->oid)); }
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().servers.erase(s->name);
    catalog_->version++;
    return {};
}

Expected<void> Storage::put_user_mapping(std::shared_ptr<UserMapping> um)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    if (um->oid) {
        LOGOS_TRY(auto o, m.object(um->oid));
        o.sql = service_options_text(um->options);
        LOGOS_TRY_VOID(m.save(um->oid, o));
    }
    else {
        // Its role as its owner: DROP ROLE and DROP OWNED find it (PostgreSQL's
        // recordDependencyOnOwner of a user mapping).
        ObjDoc o{.kind = "usermapping", .name = std::format("{}:{}", um->server, um->role), .schema = 0, .tablespace = 0,
                 .refs = {um->server}, .containers = {}, .sql = service_options_text(um->options)};
        if (um->role != AclPublic) o.rolowner = um->role;
        LOGOS_TRY(um->oid, m.add_object(o, false));
    }
    m.wcat().user_mappings[{um->server, um->role}] = std::move(um);
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_user_mapping(uint64_t rid)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(m.remove_object(rid));
    std::erase_if(m.wcat().user_mappings, [&](const auto& kv) { return kv.second->oid == rid; });
    catalog_->version++;
    return {};
}

Expected<uint64_t> Storage::make_wrapper()
{
    auto& m = *impl_;
    if (const uint64_t w = catalog().wrapper()) return w;
    LOGOS_TRY_VOID(m.write_on(false));
    ObjDoc o{.kind = "wrapper", .name = std::string(HrpcWrapper), .schema = 0, .tablespace = 0, .refs = {}, .containers = {}, .sql = {}};
    o.pg_oid = HrpcWrapperOid;   // as it is shown before it has an object
    LOGOS_TRY(const uint64_t rid, m.add_object(o, false));
    m.wcat().wrapper = rid;
    catalog_->version++;
    return rid;
}

// ---- functions (docs/sql-functions-design.md, F1)




Expected<void> Storage::create_function(std::shared_ptr<Function> f)
{
    auto& m = *impl_;
    ObjDoc o{.kind = "function", .name = function_identity(*f), .schema = f->schema, .tablespace = 0,
             .refs = {f->schema}, .containers = {}, .sql = f->sql};
    // Its row types' tables, its body's objects: dropped with CASCADE only (pg_depend's).
    for (uint64_t t: f->rowtypes()) o.refs.push_back(t);
    for (uint64_t t: f->refs) {
        if (std::ranges::find(o.refs, t) == o.refs.end()) o.refs.push_back(t);
    }
    // One of a temporary object's: temporary itself, in the session's store
    // (PostgreSQL's "effectively temporary"), gone with the session.
    const bool tmp = std::ranges::any_of(o.refs, [](uint64_t r) { return temp_id(r); });
    if (f->def) { LOGOS_TRY(o.def, storage_impl::copy_def(*f->def)); }   // M3 Q5
    LOGOS_TRY(o.argdef, l3::arg_defaults_of(*f, m.cat()));   // S9
    LOGOS_TRY_VOID(m.write_on(tmp));
    LOGOS_TRY(f->oid, m.add_object(o, tmp));
    m.wcat().functions[f->oid] = std::move(f);
    catalog_->version++;
    return {};
}

Expected<void> Storage::replace_function(std::shared_ptr<Function> f)
{
    auto& m = *impl_;
    auto it = m.wcat().functions.find(f->oid);
    if (it == m.wcat().functions.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no function {}", f->oid);
    if (!temp_id(f->oid) && (std::ranges::any_of(f->refs, [](uint64_t r) { return temp_id(r); })
                             || std::ranges::any_of(f->rowtypes(), [](uint64_t r) { return temp_id(r); }))) {
        return sql_error("0A000", std::format("function \"{}\" cannot be replaced by one that depends on temporary objects", f->name));
    }
    LOGOS_TRY_VOID(m.write_on(temp_id(f->oid)));
    // S4b: a rename, a move to another schema: the expressions naming it by RID read again.
    const bool renamed = it->second->name != f->name || it->second->schema != f->schema;
    std::optional<storage_impl::DefsBefore> before;
    if (renamed) before = storage_impl::defs_before(m.cat());
    LOGOS_TRY(auto o, m.object(f->oid));
    const auto identity = function_identity(*f);
    std::vector<uint64_t> refs{f->schema};
    for (uint64_t t: f->rowtypes()) refs.push_back(t);
    for (uint64_t t: f->refs) {
        if (std::ranges::find(refs, t) == refs.end()) refs.push_back(t);
    }
    if (o.name != identity || o.schema != f->schema || o.refs != refs) {
        // A rename, a schema's change: its name's entry moved.
        LOGOS_TRY(auto c, m.wobjs(f->oid));
        LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, 'p', o.name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ c.names->remove_key(old_key.view()); }));
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(ref, f->oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->remove(k); }));
        }
        o.name = identity;
        o.schema = f->schema;
        o.refs = {f->schema};
        for (uint64_t t: f->rowtypes()) o.refs.push_back(t);
        for (uint64_t t: f->refs) {
            if (std::ranges::find(o.refs, t) == o.refs.end()) o.refs.push_back(t);
        }
        LOGOS_TRY(auto nd, m.name_doc(f->oid, o.kind));
        LOGOS_TRY(auto img, Impl::key(name_key(o.schema, 'p', o.name)));
        LOGOS_TRY(auto r, writ_upsert(*c.names, img.view(), nd));
        (void)r;
        for (uint64_t ref: o.refs) {
            LOGOS_TRY(auto k, m.dep_key(ref, f->oid));
            LOGOS_TRY_VOID(catch_as_error([&]{ c.depends->upsert(k); }));
        }
    }
    o.sql = f->sql;
    o.def = {};   // M3 Q5: a rename's copy keeps its tree; a new body has none (set_function_def's)
    if (f->def) { LOGOS_TRY(o.def, storage_impl::copy_def(*f->def)); }
    LOGOS_TRY(o.argdef, l3::arg_defaults_of(*f, m.cat()));   // S9
    LOGOS_TRY_VOID(m.save(f->oid, o));
    it->second = std::move(f);
    if (before) { LOGOS_TRY_VOID(storage_impl::reread_dependents(m, *before)); }
    catalog_->version++;
    return {};
}

Expected<void> Storage::set_function_def(uint64_t rid, std::shared_ptr<const lw::WritCtr> def, std::vector<uint64_t> refs)
{
    auto& m = *impl_;
    auto it = m.wcat().functions.find(rid);
    if (it == m.wcat().functions.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no function {}", rid);
    auto nf = std::make_shared<Function>(*it->second);
    nf->def_text.clear();
    if (def) {
        // M3 Q8: its body the text its tree prints, its SQL made again with it.
        LOGOS_TRY(nf->def_text, storage_impl::printed_body(nf->body_kind, *def, m.cat()));
        nf->body = nf->def_text;
        nf->sql = function_sql(*nf, catalog().schema_name(nf->schema));
    }
    nf->def = std::move(def);
    nf->refs = std::move(refs);   // Q6: its Depends keys (replace_function's)
    return replace_function(std::move(nf));
}


Expected<void> Storage::drop_function(uint64_t rid)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().functions.erase(rid);
    catalog_->version++;
    return {};
}

// ---- sequences (docs/sql-sequences-design.md, SQ1)



Expected<void> Storage::create_sequence(std::shared_ptr<Sequence> q)
{
    auto& m = *impl_;
    const bool tmp = temp_id(q->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    q->ctr = m.new_ctr(tmp);
    LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(q->ctr), Heap(), ctr_id(q->ctr)); }));
    LOGOS_TRY(auto* h, m.heap(q->ctr));
    const auto row = Impl::seq_row(q->start, false);
    LOGOS_TRY(uint64_t rid, catch_as_error([&]{ return h->append(Span<const uint8_t>(row.data(), row.size())); }));
    if (rid != Impl::SeqRid) return make_error(ErrorCode::CORRUPT_DATA, "sequence {}: its state's RID is {}", q->name, rid);
    m.rids_given(q->ctr, int64_t(rid) + 1);
    ObjDoc o{.kind = "sequence", .name = q->name, .schema = q->schema, .tablespace = DefaultTablespaceOid,
             .refs = {q->schema, DefaultTablespaceOid}, .containers = {q->ctr}, .sql = q->sql};
    o.owner = Impl::owner_of(*q);
    for (const auto& [t, c]: q->defaults) o.defaults.insert(o.defaults.end(), {t, uint64_t(c)});
    LOGOS_TRY(q->oid, m.add_object(o));
    m.wcat().sequences[rel_key(q->schema, q->name)] = std::move(q);
    catalog_->version++;
    return {};
}

Expected<void> Storage::redefine_sequence(std::string_view key, std::shared_ptr<Sequence> q)
{
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    LOGOS_TRY(auto o, m.object(it->second->oid));
    o.sql = q->sql;
    LOGOS_TRY_VOID(m.save(q->oid, o));
    it->second = std::move(q);
    catalog_->version++;
    return {};
}

// ---- G7: roles, owners





Expected<uint64_t> Storage::create_role(Role r)
{
    if (impl_->cl) [[unlikely]] {
        uint64_t rid{};
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            LOGOS_TRY(rid, c->create_role(std::move(r)));
            return {};
        }));
        impl_->bump(catalog_->version);
        return rid;
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(storage_impl::role_name_free(m.cat(), r.name, 0));
    for (auto& x: r.members) {
        if (!x.pg_oid) { LOGOS_TRY(x.pg_oid, m.alloc_pg_oid()); }
    }
    LOGOS_TRY(uint64_t rid, m.add_object(Impl::role_doc(r)));
    r.oid = rid;
    std::string name = r.name;   // the key before r is moved
    m.wcat().roles.emplace(std::move(name), std::make_shared<const Role>(std::move(r)));
    catalog_->version++;
    return rid;
}




Expected<void> Storage::forget_own_roles()
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    std::vector<uint64_t> gone;
    for (const auto& r: catalog().own_roles()) {
        if (!is_predef_rid(r->oid)) gone.push_back(r->oid);
    }
    for (const auto& [n, at]: m.cat().predef_objs) gone.push_back(at);
    for (const auto& [o, a]: m.cat().dbattrs) gone.push_back(a->rid);
    for (uint64_t rid: gone) {
        LOGOS_TRY_VOID(m.remove_object(rid));
    }
    auto& w = m.wcat();
    w.roles = predefined_roles_map();
    w.predef_objs.clear();
    w.dbattrs.clear();
    catalog_->version++;
    return {};
}

Expected<void> Storage::replace_role(Role r)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            // Read in this database's snapshot, dropped since on the cluster's
            // head by another session (GRANT a TO b against DROP ROLE a).
            if (!c->catalog().role_by_rid(r.oid)) [[unlikely]] return role_dropped(r.oid);
            return c->replace_role(std::move(r));
        }));
        impl_->bump(catalog_->version);
        return {};
    }
    auto& m = *impl_;
    auto old = catalog().role_by_rid(r.oid);
    if (!old) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", r.oid);
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(storage_impl::role_name_free(m.cat(), r.name, r.oid));
    for (auto& x: r.members) {
        if (!x.pg_oid) { LOGOS_TRY(x.pg_oid, m.alloc_pg_oid()); }
    }
    if (is_predef_rid(r.oid)) [[unlikely]] {
        // CL7: only a predefined role's members change; they are its object's.
        if (r.name != old->name) return make_error(ErrorCode::INVALID_ARGUMENT, "a predefined role is not renamed");
        ObjDoc d = Impl::role_doc(r);
        d.kind = "predefrole";
        const auto& po = m.cat().predef_objs;
        if (auto it = po.find(r.name); it != po.end()) {
            const uint64_t at = it->second;
            LOGOS_TRY(auto o, m.object(at));
            d.pg_oid = o.pg_oid;
            LOGOS_TRY_VOID(m.save(at, d));
        }
        else {
            LOGOS_TRY(uint64_t at, m.add_object(d));
            m.wcat().predef_objs[r.name] = at;
        }
        std::string name = r.name;
        m.wcat().roles[name] = std::make_shared<const Role>(std::move(r));
        catalog_->version++;
        return {};
    }
    LOGOS_TRY(auto o, m.object(r.oid));
    LOGOS_TRY(auto oc, m.wobjs(r.oid));
    if (old->name != r.name) {
        LOGOS_TRY(auto old_key, Impl::key(name_key(0, 'a', old->name)));
        LOGOS_TRY_VOID(catch_as_error([&]{ oc.names->remove_key(old_key.view()); }));
        LOGOS_TRY(auto nd, m.name_doc(r.oid, "role"));
        LOGOS_TRY(auto new_key, Impl::key(name_key(0, 'a', r.name)));
        LOGOS_TRY(auto ur, writ_upsert(*oc.names, new_key.view(), nd));
        (void)ur;
    }
    ObjDoc d = Impl::role_doc(r);
    d.pg_oid = o.pg_oid;
    LOGOS_TRY_VOID(m.save(r.oid, d));
    m.wcat().roles.erase(old->name);
    std::string name = r.name;
    m.wcat().roles.emplace(std::move(name), std::make_shared<const Role>(std::move(r)));
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_role(uint64_t rid)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            if (!c->catalog().role_by_rid(rid)) [[unlikely]] return role_dropped(rid);
            return c->drop_role(rid);
        }));
        impl_->bump(catalog_->version);
        return {};
    }
    auto& m = *impl_;
    auto old = catalog().role_by_rid(rid);
    if (!old) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", rid);
    if (is_predef_rid(rid)) return make_error(ErrorCode::INVALID_ARGUMENT, "a predefined role is not dropped");
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().roles.erase(old->name);
    catalog_->version++;
    return {};
}
}   // namespace memoria::sql

