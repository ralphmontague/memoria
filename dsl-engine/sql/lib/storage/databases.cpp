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

// The table model (docs/sql-architecture-design.md, M1): databases' attributes (CL5), relations' changes.

#include "internal.hpp"

namespace memoria::sql {

// ---- CL5: databases' attributes

DbAttrsP Storage::db_attrs(uint32_t datoid) const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->db_attrs(datoid);
    const auto& d = impl_->cat().dbattrs;
    auto it = d.find(datoid);
    return it == d.end() ? nullptr : it->second;
}

std::vector<DbAttrsP> Storage::all_db_attrs() const
{
    if (impl_->cl) [[unlikely]] return impl_->cl->all_db_attrs();
    std::vector<DbAttrsP> v;
    for (const auto& [o, a]: impl_->cat().dbattrs) v.push_back(a);
    return v;
}

Expected<void> Storage::set_db_attrs(DbAttrs a)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            return c->set_db_attrs(std::move(a));
        }));
        impl_->bump(version_);
        return {};
    }
    auto& m = *impl_;
    auto old = db_attrs(a.datoid);
    if (!old && a.is_default()) return {};
    LOGOS_TRY_VOID(m.write_on(false));
    if (a.acl && a.acl->empty()) a.acl = nullptr;
    if (a.is_default()) {
        LOGOS_TRY_VOID(m.remove_object(old->rid));
        m.wcat().dbattrs.erase(a.datoid);
    }
    else if (old) {
        a.rid = old->rid;
        LOGOS_TRY(auto o, m.object(old->rid));
        ObjDoc d = Impl::dbattr_doc(a);
        d.pg_oid = o.pg_oid;
        LOGOS_TRY(auto bytes, Impl::encode(d));
        LOGOS_TRY_VOID(m.obj_update(old->rid, bytes));
        m.wcat().dbattrs[a.datoid] = std::make_shared<const DbAttrs>(std::move(a));
    }
    else {
        LOGOS_TRY(a.rid, m.add_object(Impl::dbattr_doc(a)));
        m.wcat().dbattrs[a.datoid] = std::make_shared<const DbAttrs>(std::move(a));
    }
    version_++;
    return {};
}

uint64_t Storage::owner_of(uint64_t rid) const
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto a = db_attrs(uint32_t(rid));
        return a ? a->owner : 0;
    }
    const auto& o = impl_->cat().owners;
    auto it = o.find(rid);
    return it == o.end() ? 0 : it->second;
}

Expected<void> Storage::set_owner(uint64_t rid, uint64_t role)
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto old = db_attrs(uint32_t(rid));
        DbAttrs a = old ? *old : DbAttrs{.datoid = uint32_t(rid)};
        a.owner = role;
        return set_db_attrs(std::move(a));
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    o.rolowner = role;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    if (role) m.wcat().owners[rid] = role;
    else m.wcat().owners.erase(rid);
    version_++;
    return {};
}

std::vector<uint64_t> Storage::owned_by(uint64_t role) const
{
    std::vector<uint64_t> v;
    for (const auto& [rid, r]: impl_->cat().owners) {
        if (r == role) v.push_back(rid);
    }
    std::sort(v.begin(), v.end());
    return v;
}

std::shared_ptr<const Acl> Storage::acl_of(uint64_t rid) const
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto a = db_attrs(uint32_t(rid));
        return a ? a->acl : nullptr;
    }
    const auto& a = impl_->cat().acls;
    auto it = a.find(rid);
    return it == a.end() ? nullptr : it->second;
}

Expected<void> Storage::set_comment(uint64_t rid, char kind, std::string key, std::optional<std::string> text)
{
    auto& m = *impl_;
    const bool role = is_predef_rid(rid) || role_by_rid(rid);
    if (m.cl && role) [[unlikely]] {
        // H-R15: a role's comment is the cluster's (PostgreSQL's
        // pg_shdescription); a joined database looked for the role's object
        // in its own catalog: "no catalog object of OID ...".
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            return c->set_comment(rid, kind, std::move(key), std::move(text));
        }));
        m.bump(version_);
        return {};
    }
    uint64_t at = rid;
    if (is_predef_rid(rid)) [[unlikely]] {
        // A predefined role's comment is its `predefrole` object's (made for
        // it, with the role's members, when it has none).
        auto r = role_by_rid(rid);
        if (!r) return make_error(ErrorCode::INVALID_ARGUMENT, "no role of RID {}", rid);
        if (!m.cat().predef_objs.contains(r->name)) {
            LOGOS_TRY_VOID(replace_role(*r));
        }
        at = m.cat().predef_objs.at(r->name);
    }
    LOGOS_TRY_VOID(m.write_on(temp_id(at)));
    LOGOS_TRY(auto o, m.object(at));
    auto c = comments_of_text(o.comments);
    if (text && !text->empty()) c[{kind, std::move(key)}] = std::move(*text);
    else c.erase({kind, key});
    o.comments = text_of_comments(c);
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(at, bytes));
    if (c.empty()) m.wcat().comments.erase(rid);
    else m.wcat().comments[rid] = std::make_shared<const ObjectComments>(std::move(c));
    version_++;
    return {};
}

std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> Storage::comments() const
{
    std::vector<std::pair<uint64_t, std::shared_ptr<const ObjectComments>>> v(impl_->cat().comments.begin(), impl_->cat().comments.end());
    if (impl_->cl) [[unlikely]] {
        // H-R15: the roles' comments are the cluster's.
        for (const auto& [rid, cm]: impl_->cl->impl_->cat().comments) {
            if (is_predef_rid(rid) || impl_->cl->role_by_rid(rid)) v.emplace_back(rid, cm);
        }
    }
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return v;
}

Expected<void> Storage::set_acl(uint64_t rid, Acl a)
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto old = db_attrs(uint32_t(rid));
        DbAttrs d = old ? *old : DbAttrs{.datoid = uint32_t(rid)};
        d.acl = a.empty() ? nullptr : std::make_shared<const Acl>(std::move(a));
        return set_db_attrs(std::move(d));
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    Impl::doc_of_acl(o, a);
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(rid, bytes));
    if (a.empty()) m.wcat().acls.erase(rid);
    else m.wcat().acls[rid] = std::make_shared<const Acl>(std::move(a));
    version_++;
    return {};
}

std::vector<uint64_t> Storage::acl_objects() const
{
    std::vector<uint64_t> v;
    for (const auto& [rid, a]: impl_->cat().acls) v.push_back(rid);
    for (const auto& d: all_db_attrs()) {   // CL5: the databases' (the cluster's)
        if (d->acl) v.push_back(db_rid(d->datoid));
    }
    std::sort(v.begin(), v.end());
    return v;
}

const std::vector<DefaultAcl>& Storage::default_acls() const { return impl_->cat().default_acls; }

Expected<void> Storage::set_default_acls(std::vector<DefaultAcl> d)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(false));
    for (auto& x: d) {
        if (!x.pg_oid) { LOGOS_TRY(x.pg_oid, m.alloc_pg_oid()); }
    }
    LOGOS_TRY(auto o, m.object(DatabaseOid));
    o.defacl.clear();
    for (const auto& x: d) {
        for (const auto& i: x.items) {
            o.defacl.insert(o.defacl.end(), {x.role, x.schema, uint64_t(uint8_t(x.kind)), x.pg_oid, i.grantee, i.grantor,
                                             uint64_t(i.privs) | uint64_t(i.grants) << 32});
        }
    }
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(DatabaseOid, bytes));
    std::erase_if(d, [](const DefaultAcl& x) { return x.items.empty(); });
    m.wcat().default_acls = std::move(d);
    version_++;
    return {};
}

void Storage::set_creator(uint64_t role) noexcept { impl_->creator = role; }
uint64_t Storage::creator() const noexcept { return impl_->creator; }

std::optional<std::pair<std::string, std::string>> Storage::object_named(uint64_t rid)
{
    auto o = impl_->object(rid);
    if (!o) return std::nullopt;
    return std::pair{o->kind, o->name};
}

Expected<void> Storage::relink_sequence(std::string_view key, uint64_t owner, int16_t owner_col,
                                        std::vector<std::pair<uint64_t, int16_t>> defaults, bool identity)
{
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto q = std::make_shared<Sequence>(*it->second);
    q->owner = owner;
    q->owner_col = owner ? owner_col : int16_t(0);
    q->defaults = std::move(defaults);
    q->identity = owner && identity;
    LOGOS_TRY(auto o, m.object(q->oid));
    o.owner = Impl::owner_of(*q);
    o.defaults.clear();
    for (const auto& [t, c]: q->defaults) o.defaults.insert(o.defaults.end(), {t, uint64_t(c)});
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(q->oid, bytes));
    it->second = std::move(q);
    version_++;
    return {};
}

std::shared_ptr<const Table> Storage::table_of_rid(uint64_t oid) const
{
    for (const auto& [k, t]: impl_->cat().tables) {
        if (t->oid == oid) return t;
    }
    return nullptr;
}

Expected<void> Storage::drop_sequence(std::string_view key)
{
    auto& m = *impl_;
    auto it = m.wcat().sequences.find(key);
    if (it == m.wcat().sequences.end()) return make_error(ErrorCode::INVALID_ARGUMENT, "no sequence {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    const uint64_t c = it->second->ctr;
    // Its state in the transaction's cache goes with it (S-R2: the commit
    // wrote it to the dropped heap: XX000).
    m.seq_cache.erase(it->second->oid);
    m.heaps.erase(c);
    LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(c)->drop_ctr(ctr_id(c)); }));
    LOGOS_TRY_VOID(m.remove_object(it->second->oid));
    m.wcat().sequences.erase(it);
    version_++;
    return {};
}   // namespace storage_impl

// nextval and setval write the snapshot (S2, W): the writer taken (waited
// for: lock_timeout), the transaction's state changed; a statement outside a
// transaction commits it.
Expected<void> Storage::seq_writing()
{
    auto& m = *impl_;
    if (!m.writing()) {
        m.timeouts_from_settings();
        LOGOS_TRY_VOID(writing());
    }
    m.seq_changed = true;
    m.txn_wrote = true;
    return {};
}

bool Storage::views_write_sequences() const
{
    // The last catalog published (a session's own may be older: the
    // statement it decides for reads the newest).
    auto& m = *impl_;
    auto latest = m.sh->catalog.load();
    const Catalog* c = latest ? latest.get() : &m.cat();
    if (m.views_seq_cat == c) return m.views_seq;
    auto has = [](std::string_view text, std::string_view w) {
        for (size_t i = 0; i + w.size() <= text.size(); i++) {
            size_t j = 0;
            // ASCII letters case-blind ('_' | 0x20 is not '_').
            while (j < w.size() && (w[j] >= 'a' && w[j] <= 'z' ? (text[i + j] | 0x20) == w[j] : text[i + j] == w[j])) j++;
            if (j == w.size()) return true;
        }
        return false;
    };
    // A view of a store of branches' functions or views (memoria_...) is
    // read on the database's thread too (G-R1).
    m.views_seq = std::ranges::any_of(c->views, [&](const auto& kv) {
        return has(kv.second.sql, "nextval") || has(kv.second.sql, "setval") || has(kv.second.sql, "memoria_");
    });
    m.views_seq_cat = c;
    m.views_seq_keep = std::move(latest);
    return m.views_seq;
}

Expected<int64_t> Storage::nextval(const Sequence& q)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(seq_writing());
    LOGOS_TRY(auto* c, m.seq_cached(q));
    LOGOS_TRY(int64_t v, advance(q, *c));
    c->changed = true;
    m.currvals[q.oid] = v;
    m.last_seq = std::pair{q.oid, v};
    return v;
}

Expected<void> Storage::setval(const Sequence& q, int64_t v, bool called, bool remember)
{
    auto& m = *impl_;
    if (v < q.min || v > q.max) {
        return sql_error("22003", std::format("setval: value {} is out of bounds for sequence \"{}\" ({}..{})", v, q.name, q.min, q.max));
    }
    LOGOS_TRY_VOID(seq_writing());
    LOGOS_TRY(auto* c, m.seq_cached(q));
    c->last = v;
    c->called = called;
    c->changed = true;
    // PostgreSQL's setval with is_called: the session's currval and lastval.
    if (remember && called) {
        m.currvals[q.oid] = v;
        m.last_seq = std::pair{q.oid, v};
    }
    return {};
}

Expected<Storage::SeqValue> Storage::sequence_value(const Sequence& q)
{
    // The transaction's own state, else the row the statement's snapshot has.
    auto& m = *impl_;
    if (auto it = m.seq_cache.find(q.oid); it != m.seq_cache.end()) return SeqValue{it->second.last, it->second.called};
    LOGOS_TRY(auto row, m.seq_read(q));
    return SeqValue{row.first, row.second};
}

std::optional<int64_t> Storage::currval(uint64_t oid) const
{
    auto it = impl_->currvals.find(oid);
    if (it == impl_->currvals.end()) return std::nullopt;
    return it->second;
}

std::optional<std::pair<uint64_t, int64_t>> Storage::lastval() const
{
    return impl_->last_seq;
}

void Storage::forget_sequences() noexcept
{
    impl_->currvals.clear();
    impl_->last_seq.reset();
}

Expected<void> Storage::attach(std::shared_ptr<const External> e, uint64_t schema)
{
    auto key = rel_key(schema, e->name);
    if (impl_->relation_exists(key)) {
        return sql_error("42P07", std::format("relation \"{}\" already exists", e->name));
    }
    impl_->externals.emplace(std::move(key), std::move(e));
    version_++;
    return {};
}

const View* Storage::view(std::string_view name) const
{
    auto it = impl_->cat().views.find(name);
    return it == impl_->cat().views.end() ? nullptr : &it->second;
}

const Index* Storage::index(std::string_view name) const
{
    auto it = impl_->cat().indexes.find(name);
    return it == impl_->cat().indexes.end() ? nullptr : &it->second;
}   // namespace storage_impl

Expected<void> Storage::create_table(std::shared_ptr<Table> t)
{
    auto& m = *impl_;
    const bool tmp = temp_id(t->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));   // a write's statement began the database's writer; else here
    if (t->uniques.size() > MaxUniqueKeys) {
        return sql_error("54011", std::format("tables can have at most {} unique keys", MaxUniqueKeys));
    }
    t->size_hint = 1;
    t->cluster = cluster_column(*t);
    if (t->part_spec) {
        // P1e: a partitioned table: no containers (its rows its leaves').
        t->ctr = 0;
        for (auto& u: t->uniques) u.ctr = 0;
        ObjDoc o{.kind = "table", .name = t->name, .schema = t->schema, .tablespace = DefaultTablespaceOid,
                 .refs = {t->schema, DefaultTablespaceOid}, .sql = t->sql};
        if (t->part_parent) o.refs.push_back(t->part_parent);
        o.keytree = keytree_text(*t);   // P1c2b
        o.pkeys = t->partition();
        LOGOS_TRY(t->oid, m.add_object(o));
        m.wcat().tables[rel_key(t->schema, t->name)] = std::move(t);
        version_++;
        return {};
    }
    t->ctr = m.new_ctr(tmp);
    if (t->cluster >= 0) {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(t->ctr), Clustered(), ctr_id(t->ctr)); }));
    }
    else {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(t->ctr), Heap(), ctr_id(t->ctr)); }));
    }
    ObjDoc o{.kind = "table", .name = t->name, .schema = t->schema, .tablespace = DefaultTablespaceOid,
             .refs = {t->schema, DefaultTablespaceOid}, .containers = {t->ctr}, .sql = t->sql};
    if (t->part_parent) o.refs.push_back(t->part_parent);   // P1e: a leaf
    o.keytree = keytree_text(*t);   // P1c2b
    o.pkeys = t->partition();
    if (t->matview()) {
        // G11: its query's references qualified and kept, as a view's (create_view).
        LOGOS_TRY(auto sql, rewrite_view_refs(t->mv_sql, [&](const ast::TableRef& r) -> std::optional<std::string> {
            const auto key = resolve(r.schema, r.name);
            if (key.empty()) return std::nullopt;
            uint64_t ref = 0;
            if (auto x = m.wcat().tables.find(key); x != m.wcat().tables.end()) ref = x->second->oid;
            else if (auto w = m.wcat().views.find(key); w != m.wcat().views.end()) ref = w->second.oid;
            if (ref && std::find(o.refs.begin(), o.refs.end(), ref) == o.refs.end()) o.refs.push_back(ref);
            return quote_ident(schema_name(key_schema(key))) + "." + quote_ident(r.name);
        }));
        LOGOS_TRY(auto stmts, parse_sql(sql));
        t->mv_sql = o.mvquery = sql;
        t->mv_query = stmts[0]->query;
        o.mvnodata = !t->populated;
    }
    for (size_t k = 0; k < t->uniques.size(); k++) {
        t->uniques[k].ctr = 0;
        if (k == 0 && t->cluster >= 0) {
            t->uniques[k].ctr = t->ctr;   // the table is its primary key's index
        }
        else if (indexable(*t, t->uniques[k].cols)) {
            t->uniques[k].ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(t->uniques[k].ctr), IndexCtr(), ctr_id(t->uniques[k].ctr)); }));
        }
        o.containers.push_back(t->uniques[k].ctr);
    }
    LOGOS_TRY(t->oid, m.add_object(o));
    m.wcat().tables[rel_key(t->schema, t->name)] = std::move(t);
    version_++;
    return {};
}

Expected<void> Storage::set_populated(std::string_view key, bool populated)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(key);
    if (it == m.wcat().tables.end() || !it->second->matview()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no materialized view {}", key);
    }
    if (it->second->populated == populated) return {};
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    LOGOS_TRY(auto o, m.object(it->second->oid));
    o.mvnodata = !populated;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(it->second->oid, bytes));
    auto t = std::make_shared<Table>(*it->second);   // the version's is not changed
    t->populated = populated;
    it->second = std::move(t);
    version_++;
    return {};
}

Expected<void> Storage::drop_table(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    // Its indexes first: they refer to it.
    for (auto ix = m.wcat().indexes.begin(); ix != m.wcat().indexes.end();) {
        if (ix->second.table == name) {
            if (ix->second.ctr) {
                m.index_ctrs.erase(ix->second.ctr);
                const uint64_t ic = ix->second.ctr;
                LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(ic)->drop_ctr(ctr_id(ic)); }));
            }
            LOGOS_TRY_VOID(m.remove_object(ix->second.oid));
            ix = m.wcat().indexes.erase(ix);
        }
        else {
            ++ix;
        }
    }
    // FK1: its foreign keys' objects (the engine dropped those referencing it).
    for (const auto& fk: it->second->fkeys) {
        LOGOS_TRY_VOID(m.remove_object(fk.oid));
    }
    // F5: its triggers'.
    for (const auto& tr: it->second->triggers) {
        LOGOS_TRY_VOID(m.remove_object(tr.oid));
    }
    for (const auto& pol: it->second->policies) {   // G16
        LOGOS_TRY_VOID(m.remove_object(pol.oid));
    }
    LOGOS_TRY(auto o, m.object(it->second->oid));
    std::vector<uint64_t> dropped;
    for (uint64_t c: o.containers) {
        if (!c || std::ranges::find(dropped, c) != dropped.end()) continue;
        dropped.push_back(c);
        m.heaps.erase(c);
        m.clustereds.erase(c);
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(c)->drop_ctr(ctr_id(c)); }));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second->oid));
    m.wcat().tables.erase(it);
    version_++;
    return {};
}   // catalog_relations.cpp

std::string index_key_names(const Index& ix, const Table& t)
{
    std::string r;
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (i) r += ", ";
        const ast::Expr* e = i < ix.exprs.size() ? ix.exprs[i].get() : nullptr;
        if (!e) {
            r += sql_ident(t.cols[size_t(ix.cols[i])].name);
            continue;
        }
        // PostgreSQL's pg_get_indexdef_columns(..., pretty): a call bare,
        // another expression in parentheses, its own dropped (H-R7).
        const auto x = expr_sql_pretty(*e);
        r += e->kind == ast::EK::func ? x : "(" + x + ")";
    }
    return r;
}
namespace storage_impl {

// The columns an expression reads (unqualified, as an index's: its table's).
void columns_read(const ast::Expr& e, std::vector<std::string>& r)
{
    if (e.kind == ast::EK::column) r.push_back(e.text);
    for (const auto& a: e.args) {
        if (a) columns_read(*a, r);
    }
    if (e.else_) columns_read(*e.else_, r);
}

ast::ExprP renamed_copy(const ast::ExprP& e, const std::vector<std::pair<std::string, std::string>>& names)
{
    auto c = std::make_shared<ast::Expr>(*e);
    if (c->kind == ast::EK::column) {
        for (const auto& [from, to]: names) {
            if (c->text == from) {
                c->text = to;
                break;
            }
        }
    }
    for (auto& a: c->args) {
        if (a) a = renamed_copy(a, names);
    }
    if (c->else_) c->else_ = renamed_copy(c->else_, names);
    return c;
}
}   // namespace storage_impl

// G10: a derived index's expressions over `after`'s names (columns matched by
// attnum with `before`'s; copies: the AST is shared with older catalogs);
// false: a column it reads is gone.
bool rename_index_columns(Index& ix, const Table& before, const Table& after, bool by_name = false)
{
    std::vector<std::string> read;
    for (const auto& e: ix.exprs) {
        if (e) columns_read(*e, read);
    }
    if (ix.where) columns_read(*ix.where, read);
    std::vector<std::pair<std::string, std::string>> names;
    for (const auto& n: read) {
        const int i = before.find(n);
        if (i < 0) continue;   // not a column (a name the binder resolves otherwise)
        // P1c2a: a table attached or detached: its columns by name (their
        // attnums are another relation's then).
        const int j = by_name ? after.find(n) : column_at(after, attnum_of(before, size_t(i)));
        if (j < 0) return false;
        if (after.cols[size_t(j)].name != n) names.emplace_back(n, after.cols[size_t(j)].name);
    }
    if (names.empty()) return true;
    for (auto& e: ix.exprs) {
        if (e) e = renamed_copy(e, names);
    }
    if (ix.where) ix.where = renamed_copy(ix.where, names);
    return true;
}

std::string Index::gin_key_suffix() const
{
    if (!gin) return {};
    const bool is_default = opclass.empty() || opclass == "jsonb_ops" || opclass == "array_ops" || opclass == "tsvector_ops"
                            || opclass == "tsquery_ops";
    if (is_default && opclass_params.empty()) return {};
    std::string r = " " + (opclass.empty() ? std::string("tsvector_ops") : opclass);
    if (!opclass_params.empty()) {
        r += " (";
        for (size_t i = 0; i < opclass_params.size(); i++) {
            r += std::format("{}{}='{}'", i ? ", " : "", opclass_params[i].first, opclass_params[i].second);
        }
        r += ")";
    }
    return r;
}

std::string index_sql(const Index& ix, const Table& t, std::string_view schema)
{
    std::string sql = std::format("CREATE {}INDEX {} ON {}.{} {}(", ix.unique ? "UNIQUE " : "", sql_ident(ix.name),
                                  sql_ident(schema), sql_ident(t.name),
                                  !ix.gin ? "" : ix.gist ? "USING gist " : "USING gin ");
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (i) sql += ", ";
        const ast::Expr* e = i < ix.exprs.size() ? ix.exprs[i].get() : nullptr;
        if (!e) sql += sql_ident(t.cols[size_t(ix.cols[i])].name);
        else sql += "(" + expr_sql_text(*e) + ")";
        if (i < ix.opclasses.size() && !ix.opclasses[i].empty()) sql += " " + ix.opclasses[i];   // H-R7
        const int16_t o = i < ix.options.size() ? ix.options[i] : 0;
        if (o & 1) sql += " DESC";
        if (o & 1 && !(o & 2)) sql += " NULLS LAST";
        if (!(o & 1) && (o & 2)) sql += " NULLS FIRST";
    }
    if (ix.gin && !ix.opclass.empty()) sql += " " + ix.opclass;
    if (ix.gin && !ix.opclass_params.empty()) {
        sql += " (";
        for (size_t i = 0; i < ix.opclass_params.size(); i++) sql += std::format("{}{} = {}", i ? ", " : "", ix.opclass_params[i].first, ix.opclass_params[i].second);
        sql += ")";
    }
    sql += ")";
    sql += include_sql(t, ix.include);   // PB4
    if (ix.nulls_not_distinct) sql += " NULLS NOT DISTINCT";   // H-R7
    if (!ix.reloptions.empty()) {
        sql += " WITH (";
        for (size_t i = 0; i < ix.reloptions.size(); i++) {
            // name = 'value' (parsed back as written).
            std::string v;
            for (char c: ix.reloptions[i].second) {
                v += c;
                if (c == '\'') v += c;
            }
            sql += std::format("{}{} = '{}'", i ? ", " : "", ix.reloptions[i].first, v);
        }
        sql += ")";
    }
    if (ix.where) sql += " WHERE " + expr_sql_text(*ix.where);
    return sql;
}
namespace storage_impl {

// P1e: a partition's references end with its parent's RID (E3: ATTACH and
// DETACH PARTITION change it).
void set_parent_ref(ObjDoc& o, uint64_t before, uint64_t parent)
{
    if (before == parent) return;
    if (before && !o.refs.empty() && o.refs.back() == before) o.refs.pop_back();
    if (parent) o.refs.push_back(parent);
}
}   // namespace storage_impl

Expected<void> Storage::reparent(std::string_view key, std::shared_ptr<Table> nt)
{
    const auto before = table(key);
    LOGOS_TRY_VOID(reparent_table(key, std::move(nt)));
    if (!before) return {};
    return remap_fkeys(key, *before);
}

Expected<void> Storage::remap_fkeys(std::string_view key, const Table& old)
{
    auto& m = *impl_;
    const auto now = table(key);
    if (!now) return {};
    auto map = [&](int16_t a) -> int16_t {
        const int i = column_at(old, a);
        if (i < 0) return a;
        const int j = now->find(old.cols[size_t(i)].name);
        return j < 0 ? a : attnum_of(*now, size_t(j));
    };
    std::vector<std::string> keys{std::string(key)};
    for (const auto& [k, t]: m.cat().tables) {
        if (k != key && std::ranges::any_of(t->fkeys, [&](const ForeignKey& f) { return f.parent == now->oid; })) keys.push_back(k);
    }
    for (const auto& k: keys) {
        auto t = m.wtable(k);
        for (auto& f: t->fkeys) {
            ForeignKey v = f;
            if (k == key) {
                for (auto& a: v.cols) a = map(a);
                for (auto& a: v.delete_set_cols) a = map(a);
            }
            if (v.parent == now->oid) {
                for (auto& a: v.parent_cols) a = map(a);
            }
            if (v.cols == f.cols && v.parent_cols == f.parent_cols && v.delete_set_cols == f.delete_set_cols) continue;
            LOGOS_TRY_VOID(m.write_on(temp_id(t->oid)));
            f = std::move(v);
            LOGOS_TRY(auto o, m.object(f.oid));
            o.fk = Impl::fk_ints(f);
            LOGOS_TRY(auto b, Impl::encode(o));
            LOGOS_TRY_VOID(m.obj_update(f.oid, b));
            version_++;
        }
    }
    return {};
}

Expected<void> Storage::reparent_table(std::string_view key, std::shared_ptr<Table> nt)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(key);
    if (it == m.wcat().tables.end()) return sql_error("42P01", std::format("relation \"{}\" does not exist", key));
    const auto old = it->second;
    LOGOS_TRY_VOID(m.write_on(temp_id(old->oid)));
    const std::string sql = nt->sql;
    if (nt->partition()) {
        Impl::keep_partition_state(*nt, *old);
    }
    else {
        nt->name = old->name;
        nt->schema = old->schema;
        nt->oid = old->oid;
        nt->ctr = old->ctr;
        nt->large = old->large;
        nt->size_hint = old->size_hint;
        for (auto& u: nt->uniques) {   // (by name: two keys may be of one's columns; P1c2b)
            const UniqueKey* m = nullptr;
            for (const auto& x: old->uniques) {
                if (!x.index && x.name == u.name) m = &x;
            }
            for (const auto& x: old->uniques) {
                if (!m && !x.index && x.cols == u.cols && x.primary == u.primary) m = &x;
            }
            if (m) u.ctr = m->ctr, u.made_inh = m->made_inh;
        }
        for (const auto& x: old->uniques) {
            if (x.index) nt->uniques.push_back(x);
        }
        nt->fkeys = old->fkeys;
        nt->triggers = old->triggers;
        nt->policies = old->policies;
        nt->rls = old->rls;
        nt->rls_force = old->rls_force;
    }
    nt->sql = sql;
    // P1c2a: its indexes' expressions by column name (its attnums change).
    m.cols_by_name = true;
    struct Reset { bool& f; ~Reset() { f = false; } } reset{m.cols_by_name};
    bool same = old->cols.size() == nt->cols.size();
    for (size_t i = 0; same && i < nt->cols.size(); i++) same = old->cols[i].name == nt->cols[i].name;
    const int cl = cluster_column(*nt);
    if (old->part_spec || (same && cl == old->cluster)) {
        nt->cluster = cl;
        return redefine(key, std::move(nt), true);
    }
    // Its rows in the new layout (a heap's at their RIDs).
    LOGOS_TRY(auto rows, read(*old));
    std::vector<int> from(nt->cols.size(), -1);
    for (size_t i = 0; i < nt->cols.size(); i++) from[i] = old->find(nt->cols[i].name);
    Row r(old->cols.size());
    const size_t n = rows.first.size();
    return rebuild(key, std::move(nt), n, [&](size_t i, Row& out) {
        rows.first.decode(i, r);
        out.assign(from.size(), Value{});
        for (size_t j = 0; j < from.size(); j++) out[j] = from[j] >= 0 ? r[size_t(from[j])] : Value{};
    }, rows.second);
}

Expected<void> Storage::redefine(std::string_view key, std::shared_ptr<Table> nt, bool partitions)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(nt->oid)));
    auto it = m.wcat().tables.find(key);
    LOGOS_TRY(auto o, m.object(nt->oid));
    o.sql = nt->sql;
    if (it != m.wcat().tables.end()) set_parent_ref(o, it->second->part_parent, nt->part_parent);
    o.colorder.assign(nt->col_order.begin(), nt->col_order.end());   // E4
    if (it != m.wcat().tables.end()) keep_keytree(*nt, *it->second);   // P1c2b
    o.keytree = keytree_text(*nt);
    o.pkeys = nt->partition();
    if (nt->partition() && !nt->part_spec && it != m.wcat().tables.end()) {
        // P1e: a leaf's constraint keys are its parents': a gone one's
        // container dropped, a new one's made and filled.
        const Table& old = *it->second;
        const bool tmp = temp_id(nt->oid);
        for (const auto& x: old.uniques) {
            if (x.index || !x.ctr || x.ctr == old.ctr) continue;
            if (std::ranges::any_of(nt->uniques, [&](const UniqueKey& u) { return u.ctr == x.ctr; })) continue;
            m.index_ctrs.erase(x.ctr);
            LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(x.ctr)->drop_ctr(ctr_id(x.ctr)); }));
        }
        std::optional<std::pair<Rows, std::vector<int64_t>>> rows;
        for (auto& u: nt->uniques) {
            if (u.index || u.ctr || !indexable(*nt, u.cols)) continue;
            u.ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(u.ctr), IndexCtr(), ctr_id(u.ctr)); }));
            if (!rows) { LOGOS_TRY(rows, read(old)); }
            Index ix;
            ix.cols = u.cols;
            ix.unique = true;
            ix.ctr = u.ctr;
            LOGOS_TRY_VOID(m.index_fill(ix, *nt, *rows));
        }
        o.containers = {nt->ctr};
        for (const auto& u: nt->uniques) {
            if (!u.index) o.containers.push_back(u.ctr);
        }
        if (nt->large) o.containers.push_back(nt->large);
    }
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(nt->oid, bytes));
    // Its indexes' SQL names its columns: written again (a column renamed).
    const std::string schema = schema_name(nt->schema);
    const auto& before = *it->second;
    for (auto& [ik, ix]: m.wcat().indexes) {
        if (ix.table != key) continue;
        if (ix.derived()) (void)rename_index_columns(ix, before, *nt, m.cols_by_name);   // G10: a renamed column's references
        ix.sql = index_sql(ix, *nt, schema);
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        LOGOS_TRY(auto ib, Impl::encode(io));
        LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
    }
    const uint64_t oid = nt->oid;
    const bool parted = bool(nt->part_spec);
    it->second = std::move(nt);
    version_++;
    // P1e: its partitions' tables are made of its (columns, CHECKs).
    if (parted && partitions) { LOGOS_TRY_VOID(refresh_partitions(oid)); }
    return {};
}

Expected<void> Storage::set_index_options(std::string_view key, std::vector<std::pair<std::string, std::string>> opts)
{
    auto& m = *impl_;
    auto it = m.wcat().indexes.find(key);
    if (it == m.wcat().indexes.end()) return make_error(ErrorCode::NOT_FOUND, "no index {}", key);
    auto& ix = it->second;
    auto tt = m.wcat().tables.find(ix.table);
    if (tt == m.wcat().tables.end()) return make_error(ErrorCode::CORRUPT_DATA, "an index of no table: {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(tt->second->oid)));
    ix.reloptions = std::move(opts);
    ix.sql = index_sql(ix, *tt->second, schema_name(tt->second->schema));
    LOGOS_TRY(auto io, m.object(ix.oid));
    io.sql = ix.sql;
    LOGOS_TRY(auto ib, Impl::encode(io));
    LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
    version_++;
    return {};
}

Expected<void> Storage::rebuild(std::string_view key, std::shared_ptr<Table> nt, size_t n,
                                const std::function<void (size_t, Row&)>& row_at,
                                std::span<const int64_t> rids)
{
    auto& m = *impl_;
    const bool tmp = temp_id(nt->oid);
    LOGOS_TRY_VOID(m.write_on(tmp));
    const std::string k(key);
    auto old = m.wcat().tables.find(k)->second;
    if (old->part_spec) [[unlikely]] {
        // P1e: a partitioned table: its definition (no containers), its
        // indexes' columns by name, then its partitions made of it top down,
        // each leaf's rows (by their RIDs' tags) rebuilt in its containers.
        if (rids.size() != n) return sql_error("XX000", "a partitioned table rebuilt without its rows' numbers");
        LOGOS_TRY(auto tree, partition_tree(*this, old->oid));
        std::unordered_map<uint32_t, std::vector<size_t>> at;
        for (size_t i = 0; i < n; i++) at[part_tag(rids[i])].push_back(i);
        // A partitioned table's indexes (no containers; P1c2a: an
        // intermediate level's too): their columns by name in its new
        // definition, one on a column gone dropped.
        auto remap = [&](const std::string& tk, const Table& before, Table& after) -> Expected<void> {
            std::vector<std::string> gone;
            for (auto& [ik, ix]: m.wcat().indexes) {
                if (ix.table != tk) continue;
                Index nx = ix;
                bool all = true;
                for (auto& c: nx.cols) {
                    if (c < 0) continue;
                    c = after.find(before.cols[size_t(c)].name);
                    all &= c >= 0;
                }
                for (auto& c: nx.include) {   // PB4: an included column gone drops it too
                    c = after.find(before.cols[size_t(c)].name);
                    all &= c >= 0;
                }
                if (all && nx.derived()) all = rename_index_columns(nx, before, after);
                if (all) ix = std::move(nx);
                else gone.push_back(ik);
            }
            for (const auto& ik: gone) {
                LOGOS_TRY_VOID(drop_index(ik));
            }
            std::erase_if(after.uniques, [&](const UniqueKey& u) { return u.index && std::ranges::none_of(m.wcat().indexes, [&](const auto& kv) {
                return kv.second.table == tk && kv.second.name == u.name;
            }); });
            for (auto& u: after.uniques) {
                if (!u.index) continue;
                for (const auto& [ik, ix]: m.wcat().indexes) {
                    if (ix.table == tk && ix.name == u.name) {
                        u.cols = ix.cols;
                        u.include = ix.include;
                    }
                }
            }
            return {};
        };
        LOGOS_TRY_VOID(remap(k, *old, *nt));
        nt->ctr = 0;
        nt->large = 0;
        nt->cluster = -1;
        for (auto& u: nt->uniques) u.ctr = 0;
        const uint64_t root = nt->oid;
        const auto root_now = nt;   // E4: its columns, a leaf's rows' order by attnum
        LOGOS_TRY_VOID(redefine(k, std::move(nt), false));
        std::vector<uint64_t> level{root};
        for (int d = 0; d < 1000 && !level.empty(); d++) {
            std::vector<std::string> kids;
            for (const auto& [xk, x]: m.wcat().tables) {
                if (x->partition() && std::ranges::contains(level, x->part_parent)) kids.push_back(xk);
            }
            level.clear();
            for (const auto& xk: kids) {
                auto x = m.wcat().tables.at(xk);
                auto parent = table_of_rid(x->part_parent);
                LOGOS_TRY(auto stmts, parse_sql(x->sql));
                if (stmts.size() != 1 || !stmts[0]->part_bound) return sql_error("XX000", std::format("partition \"{}\": its SQL does not parse", x->name));
                LOGOS_TRY(auto nx, partition_table_of(*parent, stmts[0], nullptr, x.get()));
                Impl::keep_partition_state(*nx, *x);
                if (nx->part_spec) {
                    level.push_back(nx->oid);
                    LOGOS_TRY_VOID(remap(xk, *x, *nx));   // P1c2a
                    LOGOS_TRY_VOID(redefine(xk, std::move(nx), false));
                    continue;
                }
                const auto tg = tree ? tree->tags.find(x->oid) : decltype(tree->tags)::const_iterator{};
                std::vector<size_t> none;
                const auto& idx = tree && tg != tree->tags.end() && at.contains(tg->second) ? at.at(tg->second) : none;
                std::vector<int64_t> locals;
                for (size_t i: idx) locals.push_back(part_local(rids[i]));
                std::vector<int> at(nx->cols.size());
                bool same = nx->cols.size() == root_now->cols.size();
                for (size_t i = 0; i < nx->cols.size(); i++) {
                    at[i] = column_at(*root_now, attnum_of(*nx, i));
                    same &= at[i] == int(i);
                }
                if (same) {
                    LOGOS_TRY_VOID(rebuild(xk, std::move(nx), idx.size(), [&](size_t j, Row& row) { row_at(idx[j], row); }, locals));
                }
                else {
                    const ColMap m{std::move(at)};
                    Row rr;
                    LOGOS_TRY_VOID(rebuild(xk, std::move(nx), idx.size(), [&](size_t j, Row& row) {
                        rr.resize(root_now->cols.size());
                        row_at(idx[j], rr);
                        m.apply(rr, row);
                    }, locals));
                }
            }
        }
        return {};
    }
    // A heap's next RID, kept over the rebuild (T2: RIDs are not given again).
    int64_t old_next = 1;
    if (old->cluster < 0) {
        LOGOS_TRY(old_next, m.next_rid(old->ctr));
    }

    // Its indexes: on a column gone, dropped; the others kept, their columns
    // found by name in the new definition, their containers made again.
    std::vector<std::string> gone_ix;
    std::vector<Index> kept;
    std::vector<std::string> ix_names;
    for (auto& [ik, ix]: m.wcat().indexes) {
        if (ix.table != k) continue;
        ix_names.push_back(ix.name);
        Index nx = ix;
        bool all = true;
        for (auto& c: nx.cols) {
            if (c < 0) continue;   // an expression (G10)
            c = nt->find(old->cols[size_t(c)].name);
            all &= c >= 0;
        }
        for (auto& c: nx.include) {   // PB4: an included column gone drops it too
            c = nt->find(old->cols[size_t(c)].name);
            all &= c >= 0;
        }
        // G10: its expressions' and predicate's columns, renamed by attnum;
        // one gone: the index dropped (PostgreSQL's dependency on the column).
        if (all && nx.derived()) all = rename_index_columns(nx, *old, *nt, m.cols_by_name);
        if (all) kept.push_back(std::move(nx));
        else gone_ix.push_back(ik);
    }
    for (const auto& ik: gone_ix) {
        LOGOS_TRY_VOID(drop_index(ik));
    }
    for (const auto& ix: kept) {
        auto i = m.wcat().indexes.find(rel_key(ix.schema, ix.name));
        if (i->second.ctr) {
            const uint64_t ic = i->second.ctr;
            m.index_ctrs.erase(ic);
            LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(ic)->drop_ctr(ctr_id(ic)); }));
        }
        m.wcat().indexes.erase(i);
    }
    // The table's own containers.
    LOGOS_TRY(auto o, m.object(old->oid));
    set_parent_ref(o, old->part_parent, nt->part_parent);
    o.colorder.assign(nt->col_order.begin(), nt->col_order.end());   // E4
    keep_keytree(*nt, *old);   // P1c2b
    o.keytree = keytree_text(*nt);
    o.pkeys = nt->partition();
    std::vector<uint64_t> dropped;
    for (uint64_t c: o.containers) {
        if (!c || std::ranges::find(dropped, c) != dropped.end()) continue;
        dropped.push_back(c);
        m.heaps.erase(c);
        m.clustereds.erase(c);
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(c)->drop_ctr(ctr_id(c)); }));
    }

    // The new definition's containers, as CREATE TABLE's (its own keys only).
    std::erase_if(nt->uniques, [&](const UniqueKey& u) { return std::ranges::find(ix_names, u.name) != ix_names.end(); });
    nt->ctr = m.new_ctr(tmp);
    nt->size_hint = 1;
    nt->large = 0;
    nt->cluster = cluster_column(*nt);
    if (nt->cluster >= 0) {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(nt->ctr), Clustered(), ctr_id(nt->ctr)); }));
    }
    else {
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(nt->ctr), Heap(), ctr_id(nt->ctr)); }));
    }
    o.containers = {nt->ctr};
    for (size_t u = 0; u < nt->uniques.size(); u++) {
        nt->uniques[u].ctr = 0;
        if (u == 0 && nt->cluster >= 0) {
            nt->uniques[u].ctr = nt->ctr;
        }
        else if (indexable(*nt, nt->uniques[u].cols)) {
            nt->uniques[u].ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(nt->uniques[u].ctr), IndexCtr(), ctr_id(nt->uniques[u].ctr)); }));
        }
        o.containers.push_back(nt->uniques[u].ctr);
    }
    o.sql = nt->sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(nt->oid, bytes));
    m.wcat().tables[k] = nt;
    m.clustereds.clear();
    version_++;

    // The rows, then the kept indexes over them. A heap's rows at their RIDs
    // (Q-R3: they were given RIDs from 1 again): runs of consecutive RIDs
    // appended, the gaps between them skipped, and the old next RID kept.
    // A table that was clustered by its integer key: the "RIDs" were its keys
    // (Q-R37: kept as a heap's, a key <= 0 or INT64_MAX broke the RIDs); a
    // new heap's rows are numbered from 1.
    if (nt->cluster >= 0 || old->cluster >= 0 || rids.size() != n) {
        LOGOS_TRY_VOID(append_rows(*nt, n, row_at));
    }
    else {
        LOGOS_TRY(auto* h, m.heap(nt->ctr));
        size_t i = 0;
        while (i < n) {
            size_t j = i + 1;
            while (j < n && rids[j] == rids[j - 1] + 1) j++;
            LOGOS_TRY_VOID(catch_as_error([&]{ h->advance_next_rid(uint64_t(rids[i])); }));
            m.rids_given(nt->ctr, rids[i]);
            LOGOS_TRY_VOID(append_rows(*nt, j - i, [&](size_t k, Row& row) { row_at(i + k, row); }));
            i = j;
        }
        LOGOS_TRY(const int64_t new_next, m.next_rid(nt->ctr));
        if (old_next > new_next) {
            LOGOS_TRY_VOID(catch_as_error([&]{ h->advance_next_rid(uint64_t(old_next)); }));
            m.rids_given(nt->ctr, old_next);
        }
        nt->size_hint = std::max(new_next, old_next);
    }
    const std::string schema = schema_name(nt->schema);
    for (auto& ix: kept) {
        ix.sql = index_sql(ix, *nt, schema);
        ix.ctr = 0;
        if (indexable(*nt, ix.cols)) {
            ix.ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(ix.ctr), IndexCtr(), ctr_id(ix.ctr)); }));
            LOGOS_TRY(auto rows, read(*nt));
            LOGOS_TRY_VOID(m.index_fill(ix, *nt, rows));
        }
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        io.containers = {ix.ctr};
        LOGOS_TRY(auto ib, Impl::encode(io));
        LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
        if (ix.unique && !ix.derived()) nt->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
        m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    }
    version_++;
    return {};
}

Expected<void> Storage::truncate(Table& t)
{
    if (t.part_spec) {
        // P1e: its leaves'.
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        if (!tree) return {};
        auto sp = tree->spans.find(t.oid);
        if (sp == tree->spans.end()) return {};
        for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
            auto r = tree->rels.find(tree->leaves[i]);
            if (r == tree->rels.end()) continue;
            if (auto leaf = table(r->second.key)) { LOGOS_TRY_VOID(truncate(*leaf)); }
        }
        return {};
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    std::vector<uint64_t> ixs;
    for (const auto& u: t.uniques) {
        if (u.ctr && u.ctr != t.ctr) ixs.push_back(u.ctr);
    }
    for (const auto& [name, ix]: m.cat().indexes) {
        if (ix.table == rel_key(t.schema, t.name) && ix.ctr && std::find(ixs.begin(), ixs.end(), ix.ctr) == ixs.end()) {
            ixs.push_back(ix.ctr);
        }
    }
    if (const uint64_t large = m.large_of(t)) {
        LOGOS_TRY(auto* l, m.heap(large));
        LOGOS_TRY_VOID(catch_as_error([&]{ l->remove(1, l->next_rid()); }));
    }
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        LOGOS_TRY_VOID(catch_as_error([&]{ c->remove_keys(0, c->size()); }));
        t.size_hint = 1;
    }
    else {
        // The rows removed, the heap kept: its RIDs are not given again (T2).
        LOGOS_TRY(auto* h, m.heap(t.ctr));
        LOGOS_TRY_VOID(catch_as_error([&]{ h->remove(1, h->next_rid()); }));
    }
    for (uint64_t c: ixs) {
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(catch_as_error([&]{
            m.wsnp_of(c)->drop_ctr(ctr_id(c));
            memoria::create(m.wsnp_of(c), IndexCtr(), ctr_id(c));
        }));
    }
    version_++;
    return {};
}

Expected<void> Storage::create_index(Index ix)
{
    auto& m = *impl_;
    const bool tmp = [&] {
        auto it = m.cat().tables.find(ix.table);
        return it != m.cat().tables.end() && temp_id(it->second->oid);
    }();
    LOGOS_TRY_VOID(m.write_on(tmp));
    auto t = m.wtable(ix.table);   // its unique keys change: the draft's own
    if (!t->part_spec && indexable(*t, ix.cols)) {   // (P1e: a partitioned table's: its leaves')
        // The container, filled from the rows there.
        ix.ctr = m.new_ctr(tmp);
        LOGOS_TRY_VOID(catch_as_error([&]{ memoria::create(m.wsnp_of(ix.ctr), IndexCtr(), ctr_id(ix.ctr)); }));
        // The rows read first: the scan does not run under writes. Their keys
        // sorted, one batch (C7).
        LOGOS_TRY(auto rows, read(*t));
        LOGOS_TRY_VOID(m.index_fill(ix, *t, rows));
    }
    ix.schema = t->schema;
    ObjDoc o{.kind = "index", .name = ix.name, .schema = ix.schema, .tablespace = DefaultTablespaceOid,
             .refs = {ix.schema, DefaultTablespaceOid, t->oid}, .containers = {ix.ctr}, .sql = ix.sql};
    o.ixparent = ix.parent;   // P1c2a
    o.ixinvalid = !ix.valid;
    LOGOS_TRY(ix.oid, m.add_object(o));
    if (ix.unique && !ix.derived()) {
        t->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
    }
    m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    version_++;
    return {};
}

Expected<void> Storage::set_key_tree(std::string_view table, std::string_view name, std::string parent, bool made_inh, bool invalid)
{
    auto& m = *impl_;
    auto t = m.wtable(table);
    if (!t) return make_error(ErrorCode::NOT_FOUND, "no table {}", table);
    auto it = std::ranges::find_if(t->uniques, [&](const UniqueKey& u) { return !u.index && u.name == name; });
    if (it == t->uniques.end()) return make_error(ErrorCode::NOT_FOUND, "no key {} of {}", name, table);
    if (it->parent == parent && it->made_inh == made_inh && it->invalid == invalid) return {};
    LOGOS_TRY_VOID(m.write_on(temp_id(t->oid)));
    it->parent = std::move(parent);
    it->made_inh = made_inh;
    it->invalid = invalid;
    LOGOS_TRY(auto o, m.object(t->oid));
    o.keytree = keytree_text(*t);
    o.pkeys = t->partition();
    LOGOS_TRY(auto b, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(t->oid, b));
    version_++;
    return {};
}

Expected<void> Storage::set_index_tree(std::string_view key, uint64_t parent, bool valid)
{
    auto& m = *impl_;
    auto it = m.wcat().indexes.find(key);
    if (it == m.wcat().indexes.end()) return make_error(ErrorCode::NOT_FOUND, "no index {}", key);
    auto& ix = it->second;
    if (ix.parent == parent && ix.valid == valid) return {};
    LOGOS_TRY_VOID(m.write_on(temp_id(ix.oid)));
    LOGOS_TRY(auto io, m.object(ix.oid));
    io.ixparent = parent;
    io.ixinvalid = !valid;
    LOGOS_TRY(auto ib, Impl::encode(io));
    LOGOS_TRY_VOID(m.obj_update(ix.oid, ib));
    ix.parent = parent;
    ix.valid = valid;
    version_++;
    return {};
}

Expected<void> Storage::drop_index(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().indexes.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second.oid)));
    if (it->second.unique) {
        auto& u = m.wtable(it->second.table)->uniques;
        std::erase_if(u, [&](const UniqueKey& k) { return k.name == it->second.name; });
    }
    if (it->second.ctr) {
        const uint64_t ic = it->second.ctr;
        m.index_ctrs.erase(ic);
        LOGOS_TRY_VOID(catch_as_error([&]{ m.wsnp_of(ic)->drop_ctr(ctr_id(ic)); }));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second.oid));
    m.wcat().indexes.erase(it);
    version_++;
    return {};
}

Expected<void> Storage::create_fkey(std::string_view key, ForeignKey fk)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    const bool tmp = temp_id(it->second->oid);
    LOGOS_TRY_VOID(m.write_on(tmp));
    auto t = m.wtable(key);
    ObjDoc o{.kind = "fkey", .name = std::format("{}:{}", t->oid, fk.name), .schema = t->schema,
             .tablespace = DefaultTablespaceOid, .refs = {t->schema, t->oid, fk.parent}, .sql = fk.sql};
    o.fk = Impl::fk_ints(fk);
    o.fkparent = fk.parent_fk;   // P1c4
    o.fkparts = fkparts_text(fk);
    LOGOS_TRY(fk.oid, m.add_object(o));
    t->fkeys.push_back(std::move(fk));
    version_++;
    return {};
}

Expected<void> Storage::set_fkey_links(std::string_view key, std::string_view name, std::string parent_fk,
                                       std::vector<std::pair<uint64_t, std::string>> ref_parts)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->fkeys, name, &ForeignKey::name);
    if (f == t->fkeys.end()) return make_error(ErrorCode::NOT_FOUND, "no foreign key {} of {}", name, key);
    if (f->parent_fk == parent_fk && f->ref_parts == ref_parts) return {};
    f->parent_fk = std::move(parent_fk);
    f->ref_parts = std::move(ref_parts);
    LOGOS_TRY(auto o, m.object(f->oid));
    o.fkparent = f->parent_fk;
    o.fkparts = fkparts_text(*f);
    LOGOS_TRY(auto b, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(f->oid, b));
    version_++;
    return {};
}
namespace storage_impl {

std::optional<uint64_t> relation_rid(const auto& cat, std::string_view key)
{
    if (auto it = cat.tables.find(key); it != cat.tables.end()) return it->second->oid;
    if (auto it = cat.views.find(key); it != cat.views.end()) return it->second.oid;
    return std::nullopt;
}
}   // namespace storage_impl

Expected<void> Storage::create_trigger(std::string_view key, Trigger tr, std::string sql)
{
    auto& m = *impl_;
    const auto rid = relation_rid(m.cat(), key);
    if (!rid) return make_error(ErrorCode::NOT_FOUND, "no relation {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(*rid)));
    uint64_t schema = 0, rel = 0;
    auto* trs = m.wtriggers(key, schema, rel);
    LOGOS_TRY(tr.oid, m.add_object(m.trigger_doc(schema, rel, tr, std::move(sql))));
    auto at = std::ranges::lower_bound(*trs, tr.name, {}, &Trigger::name);
    trs->insert(at, std::move(tr));
    version_++;
    return {};
}

Expected<void> Storage::drop_trigger(std::string_view key, std::string_view name)
{
    auto& m = *impl_;
    const auto rid = relation_rid(m.cat(), key);
    if (!rid) return make_error(ErrorCode::NOT_FOUND, "no relation {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(*rid)));
    uint64_t schema = 0, rel = 0;
    auto* trs = m.wtriggers(key, schema, rel);
    auto f = std::ranges::find(*trs, name, &Trigger::name);
    if (f == trs->end()) return make_error(ErrorCode::NOT_FOUND, "no trigger {} of {}", name, key);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    trs->erase(f);
    version_++;
    return {};
}

Expected<void> Storage::replace_trigger(std::string_view key, std::string_view name, Trigger tr, std::string sql)
{
    auto& m = *impl_;
    const auto rid = relation_rid(m.cat(), key);
    if (!rid) return make_error(ErrorCode::NOT_FOUND, "no relation {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(*rid)));
    uint64_t schema = 0, rel = 0;
    auto* trs = m.wtriggers(key, schema, rel);
    auto f = std::ranges::find(*trs, name, &Trigger::name);
    if (f == trs->end()) return make_error(ErrorCode::NOT_FOUND, "no trigger {} of {}", name, key);
    ObjDoc o = m.trigger_doc(schema, rel, tr, std::move(sql));
    o.pg_oid = pg_oid(f->oid);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    trs->erase(f);
    LOGOS_TRY(tr.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(*trs, tr.name, {}, &Trigger::name);
    trs->insert(at, std::move(tr));
    version_++;
    return {};
}

// G16: a table's policies.
Expected<void> Storage::create_policy(std::string_view key, Policy pol, std::string sql)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    LOGOS_TRY(pol.oid, m.add_object(m.policy_doc(t->schema, t->oid, pol, std::move(sql))));
    auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
    t->policies.insert(at, std::move(pol));
    version_++;
    return {};
}

Expected<void> Storage::drop_policy(std::string_view key, std::string_view name)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->policies, name, &Policy::name);
    if (f == t->policies.end()) return make_error(ErrorCode::NOT_FOUND, "no policy {} of {}", name, key);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    t->policies.erase(f);
    version_++;
    return {};
}

Expected<void> Storage::replace_policy(std::string_view key, std::string_view name, Policy pol, std::string sql)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->policies, name, &Policy::name);
    if (f == t->policies.end()) return make_error(ErrorCode::NOT_FOUND, "no policy {} of {}", name, key);
    ObjDoc o = m.policy_doc(t->schema, t->oid, pol, std::move(sql));
    o.pg_oid = pg_oid(f->oid);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    t->policies.erase(f);
    LOGOS_TRY(pol.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
    t->policies.insert(at, std::move(pol));
    version_++;
    return {};
}

std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> Storage::referencing(uint64_t parent) const
{
    std::vector<std::pair<std::shared_ptr<const Table>, const ForeignKey*>> r;
    for (const auto& [k, t]: impl_->cat().tables) {
        for (const auto& fk: t->fkeys) {
            // P1c4a: a partition's clone acts as its parent's (PostgreSQL's
            // action triggers are the top constraint's only).
            if (fk.parent == parent && fk.parent_fk.empty()) r.emplace_back(t, &fk);
        }
    }
    return r;
}

Expected<void> Storage::drop_fkey(std::string_view key, std::string_view name)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->fkeys, name, &ForeignKey::name);
    if (f == t->fkeys.end()) return make_error(ErrorCode::NOT_FOUND, "no foreign key {} of {}", name, key);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    t->fkeys.erase(f);
    version_++;
    return {};
}

Expected<std::vector<std::pair<std::string, uint64_t>>> Storage::dependents(std::string_view name) const
{
    auto& m = *impl_;
    std::vector<std::pair<std::string, uint64_t>> r;
    uint64_t oid = 0;
    if (auto t = m.cat().tables.find(name); t != m.cat().tables.end()) oid = t->second->oid;
    else if (auto v = m.cat().views.find(name); v != m.cat().views.end()) oid = v->second.oid;
    if (!oid) {
        return r;
    }
    const Value key = Value::of_int(TypeId::int8, int64_t(oid));
    std::vector<int64_t> refs;
    if (!temp_id(oid)) {
        LOGOS_TRY(refs, m.ids(*m.depends, std::span<const Value>(&key, 1)));
    }
    // The session's temporary views may read it (SS-2: their entries are the session store's).
    if (m.ts()) {
        LOGOS_TRY(auto oc, m.objs(TempBase));
        LOGOS_TRY(auto more, m.ids(*oc.depends, std::span<const Value>(&key, 1)));
        refs.insert(refs.end(), more.begin(), more.end());
    }
    for (int64_t ref: refs) {
        for (const auto& [n, v]: m.cat().views) {
            if (v.oid == uint64_t(ref)) r.emplace_back(n, v.oid);
        }
        for (const auto& [n, t]: m.cat().tables) {   // G11: materialized views
            if (t->oid == uint64_t(ref) && t->matview()) r.emplace_back(n, t->oid);
        }
    }
    return r;
}
namespace storage_impl {

void table_refs_of_expr(const ast::Expr& e, std::vector<const ast::TableRef*>& out, std::vector<std::string>& ctes)
{
    if (e.query) table_refs_of(*e.query, out, ctes);
    for (const auto& a: e.args) {
        if (a) table_refs_of_expr(*a, out, ctes);
    }
    if (e.else_) table_refs_of_expr(*e.else_, out, ctes);
    // A window's, an aggregate's FILTER and ORDER BY (Q-R37: their subqueries
    // were no dependencies, a renamed table's view read another of its name).
    if (e.over) {
        for (const auto& x: e.over->partition) {
            if (x) table_refs_of_expr(*x, out, ctes);
        }
        for (const auto& o: e.over->order) {
            if (o.expr) table_refs_of_expr(*o.expr, out, ctes);
        }
        for (const auto* b: {&e.over->start, &e.over->end}) {
            if (b->n) table_refs_of_expr(*b->n, out, ctes);
        }
    }
    if (e.filter) table_refs_of_expr(*e.filter, out, ctes);
    for (const auto& o: e.agg_order) {
        if (o.expr) table_refs_of_expr(*o.expr, out, ctes);
    }
}

void table_refs_of_ref(const ast::TableRef& t, std::vector<const ast::TableRef*>& out, std::vector<std::string>& ctes)
{
    if (t.kind == ast::TableRef::K::table) out.push_back(&t);
    if (t.query) table_refs_of(*t.query, out, ctes);
    if (t.left) table_refs_of_ref(*t.left, out, ctes);
    if (t.right) table_refs_of_ref(*t.right, out, ctes);
    if (t.on) table_refs_of_expr(*t.on, out, ctes);
    for (const auto& a: t.args) {   // a function's arguments (Q-R37)
        if (a) table_refs_of_expr(*a, out, ctes);
    }
    if (t.jtable) {
        for (const auto* x: {t.jtable->context.get(), t.jtable->path.get()}) {
            if (x) table_refs_of_expr(*x, out, ctes);
        }
        for (const auto& x: t.jtable->passing) {
            if (x) table_refs_of_expr(*x, out, ctes);
        }
    }
}

void table_refs_of(const ast::Query& q, std::vector<const ast::TableRef*>& out, std::vector<std::string>& ctes)
{
    if (q.left) table_refs_of(*q.left, out, ctes);
    if (q.right) table_refs_of(*q.right, out, ctes);
    for (const auto& c: q.with) {
        ctes.push_back(c.name);
        table_refs_of(*c.query, out, ctes);
    }
    for (const auto& row: q.values) {
        for (const auto& e: row) table_refs_of_expr(*e, out, ctes);
    }
    for (const auto& it: q.items) {
        if (it.expr) table_refs_of_expr(*it.expr, out, ctes);
    }
    for (const auto& t: q.from) table_refs_of_ref(*t, out, ctes);
    for (const auto* e: {q.where.get(), q.having.get()}) {
        if (e) table_refs_of_expr(*e, out, ctes);
    }
    for (const auto& g: q.group) table_refs_of_expr(*g, out, ctes);
    // DISTINCT ON, ORDER BY, LIMIT, OFFSET (Q-R37: not dependencies).
    for (const auto& d: q.distinct_on) {
        if (d) table_refs_of_expr(*d, out, ctes);
    }
    for (const auto& o: q.order) {
        if (o.expr) table_refs_of_expr(*o.expr, out, ctes);
    }
    for (const auto* e: {q.limit.get(), q.offset.get()}) {
        if (e) table_refs_of_expr(*e, out, ctes);
    }
}

std::string quote_ident(std::string_view name)
{
    std::string r = "\"";
    for (char c: name) {
        if (c == '"') r += '"';
        r += c;
    }
    return r + "\"";
}
}   // namespace storage_impl

std::vector<std::pair<std::string, std::string>> query_relations(const ast::Query& q)
{
    std::vector<const ast::TableRef*> refs;
    std::vector<std::string> ctes;
    table_refs_of(q, refs, ctes);
    std::vector<std::pair<std::string, std::string>> r;
    for (const auto* t: refs) {
        if (t->schema.empty() && std::find(ctes.begin(), ctes.end(), t->name) != ctes.end()) continue;
        r.emplace_back(t->schema, t->name);
    }
    return r;
}

std::string rel_key(uint64_t schema, std::string_view name)
{
    return std::format("{}/{}", schema, name);
}

uint64_t key_schema(std::string_view key) noexcept
{
    uint64_t r = 0;
    for (char c: key) {
        if (c < '0' || c > '9') break;
        r = r * 10 + uint64_t(c - '0');
    }
    return r;
}

uint32_t Storage::pg_oid(uint64_t rid) const
{
    auto it = impl_->cat().pg_of.find(rid);
    return it == impl_->cat().pg_of.end() ? 0 : it->second;
}

std::optional<uint64_t> Storage::rid_of_pg_oid(uint32_t oid) const
{
    auto it = impl_->cat().rid_of.find(oid);
    if (it == impl_->cat().rid_of.end()) return std::nullopt;
    return it->second;
}

uint32_t Storage::key_pg_oid(uint64_t rel, char kind, std::string_view name) const
{
    auto& m = *impl_;
    const auto key = std::make_tuple(rel, kind, std::string(name));
    if (auto it = m.cat().key_oids.find(key); it != m.cat().key_oids.end()) return it->second;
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
    const auto& c = m.cat();
    while (m.sh->fallback_next >= FirstNormalOid) {
        const uint32_t o = m.sh->fallback_next--;
        if (c.rid_of.contains(o) || c.key_oid_set.contains(o) || m.key_of.contains(o)) continue;
        m.key_oids.emplace(key, o);
        m.key_of.emplace(o, 0);
        return o;
    }
    return 0;   // every OID in use
}

std::optional<uint64_t> Storage::schema_oid(std::string_view name) const
{
    if (name == "pg_temp") {
        if (!impl_->temp || impl_->temp->name.empty()) return std::nullopt;
        name = impl_->temp->name;
    }
    auto it = impl_->cat().schemas.find(name);
    if (it == impl_->cat().schemas.end()) return std::nullopt;
    return it->second;
}

std::string Storage::schema_name(uint64_t oid) const
{
    for (const auto& [n, o]: impl_->cat().schemas) {
        if (o == oid) return n;
    }
    return {};
}

std::string Storage::resolve(std::string_view schema, std::string_view name) const
{
    auto& m = *impl_;
    if (!schema.empty()) {
        auto oid = schema_oid(schema);
        if (!oid || other_temp(schema)) return {};
        auto key = rel_key(*oid, name);
        return m.relation_exists(key) ? key : std::string{};
    }
    for (uint64_t oid: m.path_oids()) {
        auto key = rel_key(oid, name);
        if (m.relation_exists(key)) return key;
    }
    return {};
}

std::vector<uint64_t> Storage::search_schema_oids() const
{
    return impl_->path_oids();
}

std::vector<uint64_t> Storage::function_schema_oids() const
{
    auto r = impl_->path_oids();
    if (impl_->temp && !impl_->temp->name.empty()) {
        if (auto it = impl_->cat().schemas.find(impl_->temp->name); it != impl_->cat().schemas.end()) std::erase(r, it->second);
    }
    return r;
}

std::string Storage::shown(std::string_view schema, std::string_view name)
{
    return schema.empty() ? std::string(name) : std::format("{}.{}", schema, name);
}

Expected<uint64_t> Storage::creation_schema(std::string_view schema) const
{
    if (!schema.empty()) {
        auto oid = schema_oid(schema);
        if (!oid) return sql_error("3F000", std::format("schema \"{}\" does not exist", schema));
        return *oid;
    }
    for (const auto& p: impl_->path) {
        if (auto oid = schema_oid(p == "$user" ? impl_->user() : p)) return *oid;
    }
    return sql_error("3F000", "no schema has been selected to create in");
}

Expected<void> Storage::create_schema(std::string_view name)
{
    auto& m = *impl_;
    // The session's temporary schema is the session store's (SS-2).
    const bool tmp = m.temp && name == m.temp->name;
    LOGOS_TRY_VOID(m.write_on(tmp));
    LOGOS_TRY(auto oid, m.add_object(ObjDoc{.kind = "schema", .name = std::string(name), .refs = {DatabaseOid}}, tmp));
    m.wcat().schemas.emplace(std::string(name), oid);
    version_++;
    return {};
}

Expected<void> Storage::drop_schema(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().schemas.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second)));
    LOGOS_TRY_VOID(m.remove_object(it->second));
    m.wcat().schemas.erase(it);
    version_++;
    return {};
}

Expected<int64_t> Storage::row_count(const Table& t)
{
    auto& m = *impl_;
    if (t.part_spec) {
        LOGOS_TRY(auto tree, partition_tree(*this, t.oid));
        if (!tree) return int64_t{0};
        auto sp = tree->spans.find(t.oid);
        if (sp == tree->spans.end()) return int64_t{0};
        int64_t n = 0;
        for (uint32_t i = sp->second.first; i < sp->second.second; i++) {
            auto r = tree->rels.find(tree->leaves[i]);
            if (r == tree->rels.end() || !r->second.table) continue;
            LOGOS_TRY(int64_t k, row_count(*r->second.table));
            n += k;
        }
        return n;
    }
    if (t.cluster >= 0) {
        LOGOS_TRY(auto* c, m.clustered(t.ctr));
        return catch_as_error([&]{ return int64_t(c->size()); });
    }
    LOGOS_TRY(auto* h, m.heap(t.ctr));
    return catch_as_error([&]{ return int64_t(h->size()); });
}

Expected<int64_t> Storage::relation_size(std::string_view key, RelPart part)
{
    auto& m = *impl_;
    std::vector<uint64_t> heap, ixs;
    if (auto t = m.cat().tables.find(key); t != m.cat().tables.end()) {
        if (part == RelPart::large_count) {
            // The large values the table has (T6): none without its large-value table.
            if (!t->second->large) return int64_t{0};
            LOGOS_TRY(auto* h, m.heap(t->second->large));
            return catch_as_error([&]{ return int64_t(h->size()); });
        }
        heap.push_back(t->second->ctr);
        if (t->second->large && part != RelPart::heap) heap.push_back(t->second->large);
        for (const auto& e: m.index_cols(*t->second)) ixs.push_back(e.first);
    }
    else if (auto i = m.cat().indexes.find(key); i != m.cat().indexes.end()) {
        if (i->second.ctr) heap.push_back(i->second.ctr);
    }
    std::vector<uint64_t> ctrs;
    if (part != RelPart::indexes) ctrs.insert(ctrs.end(), heap.begin(), heap.end());
    if (part == RelPart::indexes || part == RelPart::total) ctrs.insert(ctrs.end(), ixs.begin(), ixs.end());
    int64_t bytes = 0;
    for (uint64_t c: ctrs) {
        LOGOS_TRY_VOID(catch_as_error([&]{
            auto cur = m.inspect_blocks(ctr_id(c), temp_id(c));
            InspectBlockInfo<P> blk;
            while (cur->next(blk)) bytes += int64_t(blk.size);
        }));
    }
    return bytes;
}

std::vector<std::string> Storage::relations_in(uint64_t schema) const
{
    std::vector<std::string> r;
    for (const auto& [k, t]: impl_->cat().tables) {
        if (t->schema == schema) r.push_back(k);
    }
    for (const auto& [k, v]: impl_->cat().views) {
        if (v.schema == schema) r.push_back(k);
    }
    for (const auto& [k, q]: impl_->cat().sequences) {
        if (q->schema == schema) r.push_back(k);
    }
    return r;
}

const std::vector<std::string>& Storage::search_path() const noexcept
{
    return impl_->path;
}

void Storage::set_settings_source(const std::map<std::string, std::string>* settings) noexcept
{
    impl_->settings = settings;
}

void Storage::set_search_path(std::vector<std::string> path)
{
    impl_->path = std::move(path);
    set_public_on_search_path(std::ranges::contains(impl_->path, std::string("public")));
    rebind();
}

void Storage::rebind() noexcept
{
    // A commit after it publishes no catalog version: the others' writes
    // failed with 40001 at each new session (its user set at the startup)
    // under P3.2's load.
    auto& m = *impl_;
    const bool clean = version_ == m.committed_version;
    version_++;
    if (clean) m.committed_version = version_;
}

const std::shared_ptr<TempSchema>& Storage::temp() const noexcept
{
    return impl_->temp;
}

void Storage::set_temp(std::shared_ptr<TempSchema> t)
{
    auto& m = *impl_;
    if (t == m.temp) return;
    // The session store's snapshots let go, its catalog part taken off
    // (SS-2); outside a transaction (a server's sessions swap between them).
    if (!explicit_) {
        if (m.open()) m.drop_branch();
        m.tdrop(true);
    }
    m.temp = std::move(t);
    const bool clean = version_ == m.committed_version;
    if (!explicit_ && !m.draft_) m.restore_committed();
    version_++;
    if (clean) m.committed_version = version_;
}

bool Storage::temporary(std::string_view key) const
{
    const auto& c = impl_->cat();
    if (auto t = c.tables.find(key); t != c.tables.end()) return temp_id(t->second->oid);
    if (auto v = c.views.find(key); v != c.views.end()) return temp_id(v->second.oid);
    if (auto i = c.indexes.find(key); i != c.indexes.end()) return temp_id(i->second.oid);
    if (auto q = c.sequences.find(key); q != c.sequences.end()) return temp_id(q->second->oid);
    return false;
}

bool Storage::other_temp(std::string_view schema) const noexcept
{
    if (!is_temp_schema(schema)) return false;
    return !impl_->temp || impl_->temp->name != schema;
}

Expected<std::optional<std::pair<std::string, std::string>>> Storage::temp_relation_read(const std::string& sql) const
{
    auto& m = *impl_;
    std::optional<std::pair<std::string, std::string>> r;
    if (!m.temp || m.temp->name.empty()) return r;
    const auto tmp = schema_oid(m.temp->name);
    if (!tmp) return r;
    LOGOS_TRY(auto out, rewrite_view_refs(sql, [&](const ast::TableRef& t) -> std::optional<std::string> {
        const auto key = resolve(t.schema, t.name);
        if (!r && !key.empty() && key_schema(key) == *tmp) r.emplace(m.cat().views.contains(key) ? "view" : "table", t.name);
        return std::nullopt;
    }));
    (void)out;
    return r;
}

Expected<uint64_t> Storage::temp_creation_schema()
{
    auto& m = *impl_;
    if (!m.temp) m.temp = std::make_shared<TempSchema>();
    if (!m.temp->name.empty()) {
        if (auto it = m.cat().schemas.find(m.temp->name); it != m.cat().schemas.end()) return it->second;
    }
    else {
        // A number no schema has (one a dead process left is dropped at the open).
        do {
            m.temp->name = std::format("pg_temp_{}", m.next_temp++);
        } while (m.cat().schemas.contains(m.temp->name));
    }
    LOGOS_TRY_VOID(create_schema(m.temp->name));
    return m.cat().schemas.find(m.temp->name)->second;
}

Expected<void> Storage::rename(std::string_view key, std::string_view to)
{
    auto& m = *impl_;
    uint64_t oid = 0, schema = 0;
    if (auto t = m.wcat().tables.find(key); t != m.wcat().tables.end()) oid = t->second->oid, schema = t->second->schema;
    else if (auto v = m.wcat().views.find(key); v != m.wcat().views.end()) oid = v->second.oid, schema = v->second.schema;
    else if (auto i = m.wcat().indexes.find(key); i != m.wcat().indexes.end()) oid = i->second.oid, schema = i->second.schema;
    else if (auto q = m.wcat().sequences.find(key); q != m.wcat().sequences.end()) oid = q->second->oid, schema = q->second->schema;
    if (!oid) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "no relation {}", key);
    }
    LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
    const std::string from_key(key);
    const std::string dest(to);
    const std::string dest_key = rel_key(schema, dest);
    const std::string schema_text = schema_name(schema);
    LOGOS_TRY(auto readers, dependents(from_key));

    // Its document and its name.
    LOGOS_TRY(auto o, m.object(oid));
    const std::string from = o.name;
    LOGOS_TRY(auto oc, m.objs(oid));
    LOGOS_TRY(auto old_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY_VOID(catch_as_error([&]{ oc.names->remove_key(old_key.view()); }));
    o.name = dest;
    LOGOS_TRY(auto nd, m.name_doc(oid, o.kind));
    LOGOS_TRY(auto new_key, Impl::key(name_key(o.schema, Impl::name_class(o.kind), o.name)));
    LOGOS_TRY(auto r, writ_upsert(*oc.names, new_key.view(), nd));
    (void)r;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(oid, bytes));

    // The engine's catalog.
    if (auto t = m.wcat().tables.find(from_key); t != m.wcat().tables.end()) {
        auto tp = std::make_shared<Table>(*t->second);   // the version's is not changed
        m.wcat().tables.erase(t);
        tp->name = dest;
        m.wcat().tables.emplace(dest_key, tp);
        for (auto& [n, ix]: m.wcat().indexes) {
            if (ix.table == from_key) ix.table = dest_key;
        }
    }
    else if (auto v = m.wcat().views.find(from_key); v != m.wcat().views.end()) {
        auto node = m.wcat().views.extract(v);
        node.key() = dest_key;
        node.mapped().name = dest;
        m.wcat().views.insert(std::move(node));
    }
    else if (auto q = m.wcat().sequences.find(from_key); q != m.wcat().sequences.end()) {
        auto qp = std::make_shared<Sequence>(*q->second);
        m.wcat().sequences.erase(q);
        qp->name = dest;
        // Its defaults read the new name (PostgreSQL's by OID).
        for (const auto& [toid, attnum]: qp->defaults) m.seq_default_set(*qp, toid, attnum);
        m.wcat().sequences.emplace(dest_key, std::move(qp));
    }
    else if (auto i = m.wcat().indexes.find(from_key); i != m.wcat().indexes.end()) {
        auto node = m.wcat().indexes.extract(i);
        node.key() = dest_key;
        node.mapped().name = dest;
        if (node.mapped().unique) {
            for (auto& u: m.wtable(node.mapped().table)->uniques) {
                if (u.name == from) u.name = dest;
            }
        }
        m.wcat().indexes.insert(std::move(node));
    }

    // The views that read it: their SQL, its references qualified (create_view),
    // reads the new name, the old one the alias of a reference without one.
    for (const auto& [vkey, voi]: readers) {
        auto renamed = [&](const ast::TableRef& r) -> std::optional<std::string> {
            if (r.schema != schema_text || r.name != from) return std::nullopt;
            return quote_ident(schema_text) + "." + quote_ident(dest) + (r.alias.empty() ? " " + quote_ident(from) : std::string());
        };
        if (auto mt = m.wcat().tables.find(vkey); mt != m.wcat().tables.end()) {   // G11: a materialized view
            LOGOS_TRY(auto sql, rewrite_view_refs(mt->second->mv_sql, renamed));
            LOGOS_TRY_VOID(m.write_on(temp_id(voi)));
            LOGOS_TRY(auto mo, m.object(voi));
            mo.mvquery = sql;
            LOGOS_TRY(auto mb, Impl::encode(mo));
            LOGOS_TRY_VOID(m.obj_update(voi, mb));
            LOGOS_TRY(auto stmts, parse_sql(sql));
            auto nt = std::make_shared<Table>(*mt->second);
            nt->mv_sql = sql;
            nt->mv_query = stmts[0]->query;
            mt->second = std::move(nt);
            continue;
        }
        auto& v = m.wcat().views.at(vkey);
        LOGOS_TRY(auto sql, rewrite_view_refs(v.sql, renamed));
        LOGOS_TRY_VOID(m.write_on(temp_id(v.oid)));
        LOGOS_TRY(auto vo, m.object(v.oid));
        vo.sql = sql;
        LOGOS_TRY(auto vb, Impl::encode(vo));
        LOGOS_TRY_VOID(m.obj_update(v.oid, vb));
        LOGOS_TRY(auto stmts, parse_sql(sql));
        v.sql = sql;
        v.query = stmts[0]->query;
    }
    version_++;
    return {};
}

Expected<void> Storage::create_view(View v)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(v.schema)));
    ObjDoc o{.kind = "view", .name = v.name, .schema = v.schema, .refs = {v.schema}};
    // Its references qualified: it reads what they name now, whatever the
    // search path later (PostgreSQL's views refer by OID).
    LOGOS_TRY(auto sql, rewrite_view_refs(v.sql, [&](const ast::TableRef& r) -> std::optional<std::string> {
        const auto key = resolve(r.schema, r.name);
        if (key.empty()) return std::nullopt;
        uint64_t ref = 0;
        if (auto t = m.wcat().tables.find(key); t != m.wcat().tables.end()) ref = t->second->oid;
        else if (auto w = m.wcat().views.find(key); w != m.wcat().views.end()) ref = w->second.oid;
        if (ref && std::find(o.refs.begin(), o.refs.end(), ref) == o.refs.end()) o.refs.push_back(ref);
        return quote_ident(schema_name(key_schema(key))) + "." + quote_ident(r.name);
    }));
    LOGOS_TRY(auto stmts, parse_sql(sql));
    v.sql = o.sql = sql;
    v.query = stmts[0]->query;
    LOGOS_TRY(v.oid, m.add_object(o));
    m.wcat().views.emplace(rel_key(v.schema, v.name), std::move(v));
    version_++;
    return {};
}

Expected<void> Storage::set_partition_sql(std::string_view key, std::string sql)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(key);
    if (it == m.wcat().tables.end() || !it->second->partition()) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", key));
    }
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1 || !stmts[0]->part_bound) return sql_error("XX000", "a partition's SQL does not parse");
    std::shared_ptr<Table> parent;
    for (const auto& [k, x]: m.wcat().tables) {
        if (x->oid == it->second->part_parent) parent = x;
    }
    if (!parent) return sql_error("XX000", std::format("partition \"{}\": no parent", it->second->name));
    LOGOS_TRY(auto nt, partition_table_of(*parent, stmts[0], nullptr, it->second.get()));
    Impl::keep_partition_state(*nt, *it->second);
    nt->sql = std::move(sql);
    return redefine(key, std::move(nt));
}

Expected<void> Storage::refresh_partitions(uint64_t oid)
{
    auto& m = *impl_;
    std::shared_ptr<Table> parent;
    std::vector<std::string> kids;
    for (const auto& [k, x]: m.wcat().tables) {
        if (x->oid == oid) parent = x;
        if (x->part_parent == oid) kids.push_back(k);
    }
    if (!parent) return {};
    for (const auto& k: kids) {
        auto old = m.wcat().tables.at(k);
        LOGOS_TRY(auto stmts, parse_sql(old->sql));
        if (stmts.size() != 1 || !stmts[0]->part_bound) return sql_error("XX000", std::format("partition \"{}\": its SQL does not parse", old->name));
        LOGOS_TRY(auto nt, partition_table_of(*parent, stmts[0], nullptr, old.get()));
        Impl::keep_partition_state(*nt, *old);
        LOGOS_TRY_VOID(redefine(k, std::move(nt)));
    }
    return {};
}

Expected<void> Storage::set_matview_sql(std::string_view key, std::string sql)
{
    auto& m = *impl_;
    auto mt = m.wcat().tables.find(key);
    if (mt == m.wcat().tables.end() || !mt->second->matview()) {
        return sql_error("42P01", std::format("relation \"{}\" does not exist", key));
    }
    const uint64_t oid = mt->second->oid;
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1 || !stmts[0]->query) return sql_error("XX000", "a materialized view's query does not parse");
    LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
    LOGOS_TRY(auto mo, m.object(oid));
    mo.mvquery = sql;
    LOGOS_TRY(auto mb, Impl::encode(mo));
    LOGOS_TRY_VOID(m.obj_update(oid, mb));
    auto nt = std::make_shared<Table>(*mt->second);
    nt->mv_sql = std::move(sql);
    nt->mv_query = stmts[0]->query;
    mt->second = std::move(nt);
    return {};
}

Expected<void> Storage::replace_view(std::string_view key, View v)
{
    auto& m = *impl_;
    auto it = m.wcat().views.find(key);
    if (it == m.wcat().views.end()) return sql_error("42P01", std::format("relation \"{}\" does not exist", v.name));
    const uint64_t oid = it->second.oid;
    LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
    LOGOS_TRY(auto o, m.object(oid));
    LOGOS_TRY(auto oc, m.objs(oid));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, oid));
        LOGOS_TRY_VOID(catch_as_error([&]{ oc.depends->remove(k); }));
    }
    o.refs = {v.schema};
    LOGOS_TRY(auto sql, rewrite_view_refs(v.sql, [&](const ast::TableRef& r) -> std::optional<std::string> {
        const auto k = resolve(r.schema, r.name);
        if (k.empty()) return std::nullopt;
        uint64_t ref = 0;
        if (auto t = m.wcat().tables.find(k); t != m.wcat().tables.end()) ref = t->second->oid;
        else if (auto w = m.wcat().views.find(k); w != m.wcat().views.end()) ref = w->second.oid;
        if (ref && ref != oid && std::find(o.refs.begin(), o.refs.end(), ref) == o.refs.end()) o.refs.push_back(ref);
        return quote_ident(schema_name(key_schema(k))) + "." + quote_ident(r.name);
    }));
    LOGOS_TRY(auto stmts, parse_sql(sql));
    o.sql = sql;
    LOGOS_TRY(auto bytes, Impl::encode(o));
    LOGOS_TRY_VOID(m.obj_update(oid, bytes));
    for (uint64_t ref: o.refs) {
        LOGOS_TRY(auto k, m.dep_key(ref, oid));
        LOGOS_TRY_VOID(catch_as_error([&]{ oc.depends->upsert(k); }));
    }
    View& w = it->second;
    w.cols = std::move(v.cols);
    w.sql = sql;
    w.query = stmts[0]->query;
    w.options = std::move(v.options);   // H-R5
    version_++;
    return {};
}

Expected<void> Storage::drop_view(std::string_view key)
{
    auto& m = *impl_;
    auto it = m.wcat().views.find(key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second.oid)));
    for (const auto& tr: it->second.triggers) {
        LOGOS_TRY_VOID(m.remove_object(tr.oid));   // F5
    }
    LOGOS_TRY_VOID(m.remove_object(it->second.oid));
    m.wcat().views.erase(it);
    version_++;
    return {};
}
}   // namespace memoria::sql

