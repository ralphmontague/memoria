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

namespace memoria::sql {

// ---- the catalog

bool Storage::key_named(uint64_t schema, std::string_view name) const
{
    for (const auto& [k, t]: impl_->cat().tables) {
        if (t->schema != schema) continue;
        for (const auto& u: t->uniques) {
            if (u.name == name) return true;
        }
    }
    return false;
}

std::shared_ptr<Table> Storage::table(std::string_view name) const
{
    auto it = impl_->cat().tables.find(name);
    return it == impl_->cat().tables.end() ? nullptr : it->second;
}

std::shared_ptr<const External> Storage::external(std::string_view name) const
{
    auto it = impl_->externals.find(name);
    return it == impl_->externals.end() ? nullptr : it->second;
}

Storage::Contents Storage::contents() const
{
    Contents c;
    for (const auto& [n, o]: impl_->cat().schemas) c.schemas.emplace_back(n, o);
    std::ranges::sort(c.schemas, {}, [](const auto& s) { return s.second; });
    for (const auto& [k, t]: impl_->cat().tables) c.tables.push_back(t);
    for (const auto& [k, v]: impl_->cat().views) c.views.push_back(&v);
    for (const auto& [k, ix]: impl_->cat().indexes) c.indexes.push_back(&ix);
    for (const auto& [k, e]: impl_->externals) c.externals.emplace_back(key_schema(k), e);
    for (const auto& [k, q]: impl_->cat().sequences) c.sequences.push_back(q);
    for (const auto& [k, f]: impl_->cat().functions) c.functions.push_back(f);
    for (const auto& [k, u]: impl_->cat().types) c.types.push_back(u);
    return c;
}

// ---- user types (docs/sql-pg-gaps-design.md, G3)

std::optional<SqlType> Storage::user_type(std::string_view schema, std::string_view name) const
{
    auto u = user_type_named(schema, name);
    if (!u) return std::nullopt;
    return u->type_named(name);
}

std::shared_ptr<const UserType> Storage::user_type_in(uint64_t schema, std::string_view name) const
{
    const auto& types = impl_->cat().types;
    auto it = types.find(rel_key(schema, name));
    if (it != types.end()) return it->second;
    for (const auto& [k, u]: types) {   // G14: a range's multirange
        if (u->kind == 'r' && u->mr_name == name && u->mr_schema == schema) return u;
    }
    return nullptr;
}

std::shared_ptr<const UserType> Storage::user_type_named(std::string_view schema, std::string_view name) const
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

std::shared_ptr<const UserType> Storage::user_type_by_rid(uint64_t rid) const
{
    for (const auto& [k, u]: impl_->cat().types) {
        if (u->oid == rid) return u;
    }
    return nullptr;
}

std::shared_ptr<const UserType> Storage::user_type_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    if (!rid) return nullptr;
    for (const auto& [k, u]: impl_->cat().types) {
        if (u->oid == *rid) return u;
    }
    return nullptr;
}

std::optional<SqlType> Storage::type_of_pg_oid(uint32_t oid) const
{
    if (auto t = type_of_oid(oid)) return t;
    for (const auto& [k, u]: impl_->cat().types) {
        if (pg_oid(u->oid) == oid) return u->type();
        if (key_pg_oid(u->oid, 'a') == oid) return SqlType::array_of(u->type());
        if (u->kind == 'r') {   // G14
            if (key_pg_oid(u->oid, 'm') == oid) return SqlType{TypeId::multirange, u->mod};
            if (key_pg_oid(u->oid, 'M') == oid) return SqlType{TypeId::array, u->mod, TypeId::multirange};
        }
    }
    return std::nullopt;
}

std::vector<std::shared_ptr<const UserType>> Storage::user_types() const
{
    std::vector<std::shared_ptr<const UserType>> r;
    for (const auto& [k, u]: impl_->cat().types) r.push_back(u);
    return r;
}

Expected<void> Storage::create_type(std::shared_ptr<UserType> u)
{
    auto& m = *impl_;
    const bool tmp = temp_id(u->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    ObjDoc o{.kind = "type", .name = u->name, .schema = u->schema, .tablespace = 0, .refs = {u->schema}, .containers = {},
             .sql = u->sql};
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
        u->mod = describe_type(*u, pg_oid(u->oid), array_oid, schema_name(u->schema), mr_oid, mr_array_oid, schema_name(u->mr_schema));
    }
    else if (u->kind != 'd') u->mod = describe_type(*u, pg_oid(u->oid), array_oid, schema_name(u->schema));
    {
        const auto sname = schema_name(u->schema);
        u->shown = sname == "public" || sname.empty() ? u->name : std::format("{}.{}", sname, u->name);
    }
    c.types[rel_key(u->schema, u->name)] = std::move(u);
    version_++;
    return {};
}

Expected<void> Storage::redefine_type(std::shared_ptr<UserType> u)
{
    auto& m = *impl_;
    auto& c = m.wcat();
    auto it = c.types.find(rel_key(u->schema, u->name));
    if (it == c.types.end() || it->second->oid != u->oid) return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", u->name);
    LOGOS_TRY_VOID(m.write_on(temp_id(u->oid)));
    LOGOS_TRY(auto o, m.object(u->oid));
    o.sql = u->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(u->oid, bytes));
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
        version_++;
        return {};
    }
    const int32_t from = it->second->mod;
    // H-R3: an enum's and a composite's (their ids apart: the kind compared too).
    const TypeId kind = u->kind == 'e' ? TypeId::enum_ : u->kind == 'c' ? TypeId::record : u->kind == 'r' ? TypeId::range : TypeId::unknown;
    u->mod = describe_type(*u, pg_oid(u->oid), key_pg_oid(u->oid, 'a'), schema_name(u->schema), key_pg_oid(u->oid, 'm'),
                           key_pg_oid(u->oid, 'M'), schema_name(u->mr_schema));
    // The tables' columns of it: the new description (their SQL names the type).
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
    }
    // H-R3: the composites with an attribute of it described again (their
    // columns retyped in turn), the domains over it given its description.
    const int32_t to = u->mod;
    const uint64_t self = u->oid;
    it->second = std::move(u);
    version_++;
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
        version_++;
        return {};
    }
    return make_error(ErrorCode::INVALID_ARGUMENT, "no type {}", rid);
}

// ---- collations (G15)

std::optional<uint16_t> Storage::user_collation(std::string_view schema, std::string_view name) const
{
    auto c = user_collation_named(schema, name);
    return c ? std::optional<uint16_t>(c->id) : std::nullopt;
}

std::shared_ptr<const UserCollation> Storage::user_collation_named(std::string_view schema, std::string_view name) const
{
    const auto& cs = impl_->cat().collations;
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

std::shared_ptr<const UserCollation> Storage::user_collation_by_rid(uint64_t rid) const
{
    for (const auto& [k, c]: impl_->cat().collations) {
        if (c->oid == rid) return c;
    }
    return nullptr;
}

std::vector<std::shared_ptr<const UserCollation>> Storage::user_collations() const
{
    std::vector<std::shared_ptr<const UserCollation>> r;
    for (const auto& [k, c]: impl_->cat().collations) r.push_back(c);
    return r;
}

Expected<void> Storage::create_collation(std::shared_ptr<UserCollation> uc, CollationDesc d)
{
    auto& m = *impl_;
    const bool tmp = temp_id(uc->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));
    ObjDoc o{.kind = "collation", .name = uc->name, .schema = uc->schema, .tablespace = 0, .refs = {uc->schema}, .containers = {},
             .sql = uc->sql};
    LOGOS_TRY(uc->oid, m.add_object(o, tmp));
    d.oid = pg_oid(uc->oid);
    d.name = uc->name;
    d.schema = uc->schema;
    d.nsp_oid = pg_oid(uc->schema);
    LOGOS_TRY(uc->id, register_collation(std::move(d)));
    m.wcat().collations[rel_key(uc->schema, uc->name)] = std::move(uc);
    version_++;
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
    LOGOS_TRY(auto c, m.objs(rid));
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
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    auto uc = std::make_shared<UserCollation>(*it->second);
    CollationDesc d = collation_desc(uc->id);
    d.name = uc->name = std::string(name);
    d.schema = uc->schema = schema;
    d.nsp_oid = pg_oid(schema);
    LOGOS_TRY(uc->id, register_collation(std::move(d)));
    cs.erase(it);
    cs[rel_key(uc->schema, uc->name)] = std::move(uc);
    version_++;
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
    version_++;
    return {};
}

// ---- text search's objects (docs/sql-fts-extensions-design.md, FTS3)

std::shared_ptr<const tsearch::Object> Storage::ts_object(char kind, uint64_t schema, std::string_view name) const
{
    for (const auto& [rid, o]: impl_->cat().ts_objects) {
        if (o->kind == kind && o->schema == schema && o->name == name) return o;
    }
    return nullptr;
}

std::shared_ptr<const tsearch::Object> Storage::ts_object_by_rid(uint64_t rid) const
{
    const auto& m = impl_->cat().ts_objects;
    auto it = m.find(rid);
    return it == m.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<const tsearch::Object>> Storage::ts_objects(char kind) const
{
    std::vector<std::shared_ptr<const tsearch::Object>> r;
    for (const auto& [rid, o]: impl_->cat().ts_objects) {
        if (o->kind == kind) r.push_back(o);
    }
    return r;
}

Expected<void> Storage::put_ts_object(std::shared_ptr<tsearch::Object> x)
{
    auto& m = *impl_;
    // Its document (a reference: a built-in's OID, a user's RID tagged).
    ObjDoc d{.kind = std::string(ts_kind_name(x->kind)), .name = x->name, .schema = x->schema, .tablespace = 0, .refs = {x->schema},
             .containers = {}};
    auto ref = [&](uint32_t oid) -> Expected<uint64_t> {
        if (oid < FirstNormalOid) return uint64_t(oid);
        auto rid = rid_of_pg_oid(oid);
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
        x->oid = pg_oid(x->rid);
    }
    else {
        // Written anew: its name's key and its references replaced.
        const uint64_t rid = x->rid;
        LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
        LOGOS_TRY(auto o, m.object(rid));
        LOGOS_TRY(auto c, m.objs(rid));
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
        LOGOS_TRY(auto bytes, Impl::encode(o));
        LOGOS_TRY_VOID(m.obj_update(rid, bytes));
        x->oid = pg_oid(rid);
    }
    m.wcat().ts_objects[x->rid] = std::move(x);
    version_++;
    return {};
}

Expected<void> Storage::drop_ts_object(uint64_t rid)
{
    auto& m = *impl_;
    if (!m.cat().ts_objects.contains(rid)) return make_error(ErrorCode::INVALID_ARGUMENT, "no text search object {}", rid);
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().ts_objects.erase(rid);
    version_++;
    return {};
}

// ---- extensions (docs/sql-fts-extensions-design.md, E1)

std::shared_ptr<const Extension> Storage::extension(std::string_view name) const
{
    const auto& xs = impl_->cat().extensions;
    auto it = xs.find(name);
    return it == xs.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<const Extension>> Storage::extensions() const
{
    std::vector<std::shared_ptr<const Extension>> r;
    for (const auto& [n, x]: impl_->cat().extensions) r.push_back(x);
    std::ranges::sort(r, {}, &Extension::oid);
    return r;
}

Expected<void> Storage::create_extension(std::shared_ptr<Extension> x)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    ObjDoc o{.kind = "extension", .name = x->name, .schema = 0, .tablespace = 0, .refs = {x->schema}, .containers = {},
             .sql = x->version};
    LOGOS_TRY(x->oid, m.add_object(o, false));
    m.wcat().extensions[x->name] = std::move(x);
    version_++;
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
    LOGOS_TRY(auto c, m.objs(rid));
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
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    auto x = std::make_shared<Extension>(*it->second);
    x->version = std::move(version);
    x->schema = schema;
    it->second = std::move(x);
    version_++;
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
    version_++;
    return {};
}

// ---- functions (docs/sql-functions-design.md, F1)

std::vector<FunctionP> Storage::functions(uint64_t schema, std::string_view name) const
{
    std::vector<FunctionP> r;
    for (const auto& [k, f]: impl_->cat().functions) {
        if ((name.empty() || f->name == name) && (!schema || f->schema == schema)) r.push_back(f);
    }
    return r;
}

FunctionP Storage::function(uint64_t rid) const
{
    auto it = impl_->cat().functions.find(rid);
    return it == impl_->cat().functions.end() ? nullptr : it->second;
}

FunctionP Storage::function_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    return rid ? function(*rid) : nullptr;
}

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
    LOGOS_TRY_VOID(m.write_on(tmp));
    LOGOS_TRY(f->oid, m.add_object(o, tmp));
    m.wcat().functions[f->oid] = std::move(f);
    version_++;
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
    LOGOS_TRY(auto o, m.object(f->oid));
    const auto identity = function_identity(*f);
    std::vector<uint64_t> refs{f->schema};
    for (uint64_t t: f->rowtypes()) refs.push_back(t);
    for (uint64_t t: f->refs) {
        if (std::ranges::find(refs, t) == refs.end()) refs.push_back(t);
    }
    if (o.name != identity || o.schema != f->schema || o.refs != refs) {
        // A rename, a schema's change: its name's entry moved.
        LOGOS_TRY(auto c, m.objs(f->oid));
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
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(f->oid, bytes));
    it->second = std::move(f);
    version_++;
    return {};
}

bool Storage::is_temp_id(uint64_t rid) noexcept
{
    return temp_id(rid);
}

Expected<void> Storage::drop_function(uint64_t rid)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().functions.erase(rid);
    version_++;
    return {};
}

// ---- sequences (docs/sql-sequences-design.md, SQ1)

std::shared_ptr<const Sequence> Storage::sequence(std::string_view key) const
{
    auto it = impl_->cat().sequences.find(key);
    return it == impl_->cat().sequences.end() ? nullptr : it->second;
}

std::shared_ptr<const Sequence> Storage::sequence_of_pg_oid(uint32_t oid) const
{
    auto rid = rid_of_pg_oid(oid);
    if (!rid) return nullptr;
    for (const auto& [k, q]: impl_->cat().sequences) {
        if (q->oid == *rid) return q;
    }
    return nullptr;
}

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
    version_++;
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
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(q->oid, bytes));
    it->second = std::move(q);
    version_++;
    return {};
}

// ---- G7: roles, owners

RoleP Storage::role(std::string_view name) const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->role(name);
    const auto& r = impl_->cat().roles;
    auto it = r.find(name);
    return it == r.end() ? nullptr : it->second;
}

RoleP Storage::role_by_rid(uint64_t rid) const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->role_by_rid(rid);
    for (const auto& [n, r]: impl_->cat().roles) {
        if (r->oid == rid) return r;
    }
    return nullptr;
}

bool Storage::has_roles() const noexcept
{
    // CL7: a role besides the predefined ones (always there, their names reserved).
    return (impl_->cl ? impl_->cl->impl_->cat() : impl_->cat()).roles.size() > std::size(PredefinedRoles);
}

std::vector<RoleP> Storage::roles() const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->roles();
    std::vector<RoleP> v;
    for (const auto& [n, r]: impl_->cat().roles) v.push_back(r);
    return v;
}

Expected<uint64_t> Storage::create_role(Role r)
{
    if (impl_->cl) [[unlikely]] {
        uint64_t rid{};
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            LOGOS_TRY(rid, c->create_role(std::move(r)));
            return {};
        }));
        impl_->bump(version_);
        return rid;
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    for (auto& x: r.members) {
        if (!x.pg_oid) { LOGOS_TRY(x.pg_oid, m.alloc_pg_oid()); }
    }
    LOGOS_TRY(uint64_t rid, m.add_object(Impl::role_doc(r)));
    r.oid = rid;
    std::string name = r.name;   // the key before r is moved
    m.wcat().roles.emplace(std::move(name), std::make_shared<const Role>(std::move(r)));
    version_++;
    return rid;
}

std::vector<RoleP> Storage::own_roles() const
{
    const auto& c = impl_->cat();
    std::vector<RoleP> v;
    for (const auto& [n, r]: c.roles) {
        if (!is_predef_rid(r->oid) || c.predef_objs.contains(n)) v.push_back(r);
    }
    return v;
}

std::vector<DbAttrsP> Storage::own_db_attrs() const
{
    std::vector<DbAttrsP> v;
    for (const auto& [o, a]: impl_->cat().dbattrs) v.push_back(a);
    return v;
}

std::vector<std::pair<uint64_t, uint64_t>> Storage::owners() const
{
    std::vector<std::pair<uint64_t, uint64_t>> v(impl_->cat().owners.begin(), impl_->cat().owners.end());
    std::sort(v.begin(), v.end());
    return v;
}

Expected<void> Storage::forget_own_roles()
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    std::vector<uint64_t> gone;
    for (const auto& r: own_roles()) {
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
    version_++;
    return {};
}

Expected<void> Storage::replace_role(Role r)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            // Read in this database's snapshot, dropped since on the cluster's
            // head by another session (GRANT a TO b against DROP ROLE a).
            if (!c->role_by_rid(r.oid)) [[unlikely]] return role_dropped(r.oid);
            return c->replace_role(std::move(r));
        }));
        impl_->bump(version_);
        return {};
    }
    auto& m = *impl_;
    auto old = role_by_rid(r.oid);
    if (!old) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", r.oid);
    LOGOS_TRY_VOID(m.write_on(false));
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
            LOGOS_TRY(auto bytes, Impl::encode(d));
            LOGOS_TRY_VOID(m.obj_update(at, bytes));
        }
        else {
            LOGOS_TRY(uint64_t at, m.add_object(d));
            m.wcat().predef_objs[r.name] = at;
        }
        std::string name = r.name;
        m.wcat().roles[name] = std::make_shared<const Role>(std::move(r));
        version_++;
        return {};
    }
    LOGOS_TRY(auto o, m.object(r.oid));
    LOGOS_TRY(auto oc, m.objs(r.oid));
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
    LOGOS_TRY(auto bytes, Impl::encode(d));
    LOGOS_TRY_VOID(m.obj_update(r.oid, bytes));
    m.wcat().roles.erase(old->name);
    std::string name = r.name;
    m.wcat().roles.emplace(std::move(name), std::make_shared<const Role>(std::move(r)));
    version_++;
    return {};
}

Expected<void> Storage::drop_role(uint64_t rid)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            if (!c->role_by_rid(rid)) [[unlikely]] return role_dropped(rid);
            return c->drop_role(rid);
        }));
        impl_->bump(version_);
        return {};
    }
    auto& m = *impl_;
    auto old = role_by_rid(rid);
    if (!old) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", rid);
    if (is_predef_rid(rid)) return make_error(ErrorCode::INVALID_ARGUMENT, "a predefined role is not dropped");
    LOGOS_TRY_VOID(m.write_on(false));
    LOGOS_TRY_VOID(m.remove_object(rid));
    m.wcat().roles.erase(old->name);
    version_++;
    return {};
}
}   // namespace memoria::sql

