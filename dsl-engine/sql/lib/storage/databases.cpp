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
#include "../analyze/l3.hpp"
#include "../analyze/stored_names.hpp"

namespace memoria::sql {

// ---- CL5: databases' attributes



Expected<void> Storage::set_db_attrs(DbAttrs a)
{
    if (impl_->cl) [[unlikely]] {
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            return c->set_db_attrs(std::move(a));
        }));
        impl_->bump(catalog_->version);
        return {};
    }
    auto& m = *impl_;
    auto old = catalog().db_attrs(a.datoid);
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
        LOGOS_TRY_VOID(m.save(old->rid, d));
        m.wcat().dbattrs[a.datoid] = std::make_shared<const DbAttrs>(std::move(a));
    }
    else {
        LOGOS_TRY(a.rid, m.add_object(Impl::dbattr_doc(a)));
        m.wcat().dbattrs[a.datoid] = std::make_shared<const DbAttrs>(std::move(a));
    }
    catalog_->version++;
    return {};
}


Expected<void> Storage::set_owner(uint64_t rid, uint64_t role)
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto old = catalog().db_attrs(uint32_t(rid));
        DbAttrs a = old ? *old : DbAttrs{.datoid = uint32_t(rid)};
        a.owner = role;
        return set_db_attrs(std::move(a));
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    o.rolowner = role;
    LOGOS_TRY_VOID(m.save(rid, o));
    if (role) m.wcat().owners[rid] = role;
    else m.wcat().owners.erase(rid);
    catalog_->version++;
    return {};
}



// A role's RID is one of the cluster's store and may be an object's here too: which
// of them a comment is of, its caller says.
Expected<void> Storage::set_role_comment(uint64_t rid, std::optional<std::string> text)
{
    auto& m = *impl_;
    if (m.cl) [[unlikely]] {
        // H-R15: a role's comment is the cluster's (PostgreSQL's
        // pg_shdescription); a joined database looked for the role's object
        // in its own catalog: "no catalog object of OID ...".
        LOGOS_TRY_VOID(on_cluster([&]() -> Expected<void> {
            LOGOS_TRY(Storage* c, cluster_writing());
            return c->set_role_comment(rid, std::move(text));
        }));
        m.bump(catalog_->version);
        return {};
    }
    return set_comment(rid, 'o', {}, std::move(text));
}


Expected<void> Storage::set_comment(uint64_t rid, char kind, std::string key, std::optional<std::string> text)
{
    auto& m = *impl_;
    uint64_t at = rid;
    if (is_predef_rid(rid)) [[unlikely]] {
        // A predefined role's comment is its `predefrole` object's (made for
        // it, with the role's members, when it has none).
        auto r = catalog().role_by_rid(rid);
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
    LOGOS_TRY_VOID(m.save(at, o));
    if (c.empty()) m.wcat().comments.erase(rid);
    else m.wcat().comments[rid] = std::make_shared<const ObjectComments>(std::move(c));
    catalog_->version++;
    return {};
}


Expected<void> Storage::set_acl(uint64_t rid, Acl a)
{
    if (is_db_rid(rid)) [[unlikely]] {
        auto old = catalog().db_attrs(uint32_t(rid));
        DbAttrs d = old ? *old : DbAttrs{.datoid = uint32_t(rid)};
        d.acl = a.empty() ? nullptr : std::make_shared<const Acl>(std::move(a));
        return set_db_attrs(std::move(d));
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    LOGOS_TRY(auto o, m.object(rid));
    Impl::doc_of_acl(o, a);
    LOGOS_TRY_VOID(m.save(rid, o));
    if (a.empty()) m.wcat().acls.erase(rid);
    else m.wcat().acls[rid] = std::make_shared<const Acl>(std::move(a));
    catalog_->version++;
    return {};
}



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
    LOGOS_TRY_VOID(m.save(DatabaseOid, o));
    std::erase_if(d, [](const DefaultAcl& x) { return x.items.empty(); });
    m.wcat().default_acls = std::move(d);
    catalog_->version++;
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
    LOGOS_TRY_VOID(m.save(q->oid, o));
    // A new default reads as the load writes it: nextval of the sequence's name now.
    for (const auto& d: q->defaults) {
        if (std::ranges::find(it->second->defaults, d) == it->second->defaults.end()) m.seq_default_set(*q, d.first, d.second);
    }
    it->second = std::move(q);
    catalog_->version++;
    return {};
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
    LOGOS_TRY_VOID(m.drop_ctr(c));
    LOGOS_TRY_VOID(m.remove_object(it->second->oid));
    m.wcat().sequences.erase(it);
    catalog_->version++;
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

Expected<void> attach_catalog_relations(Storage& st)
{
    return attach_catalog_relations(st, [&](std::shared_ptr<const External> e, uint64_t schema) {
        return st.attach(std::move(e), schema);
    });
}

Expected<void> Storage::attach(std::shared_ptr<const External> e, uint64_t schema)
{
    auto key = rel_key(schema, e->name);
    if (impl_->relation_exists(key)) {
        return sql_error("42P07", std::format("relation \"{}\" already exists", e->name));
    }
    impl_->externals.emplace(std::move(key), std::move(e));
    // Plans are bound again, but nothing that is stored changed: a transaction right after the open
    // could not ROLLBACK TO a savepoint, as if it had changed the catalog.
    impl_->bump(catalog_->version);
    return {};
}


   // namespace storage_impl

Expected<lw::WritCtr> when_def_of(const Catalog& c, std::string_view key, const Trigger& tr);

// S4 (docs/sql-stored-expressions-design.md): a table's definition as its object keeps
// it. In builds with assertions the definition read back is the table (L4).
Expected<lw::WritCtr> table_def_of(const Table& t, const Catalog& c)
{
    LOGOS_TRY(auto d, l3::table_def(t, c));
#ifndef NDEBUG
    Table r;
    r.name = t.name;
    LOGOS_TRY_VOID(l3::table_from_def(d.root_object(), c, r));
    r.part_parent = t.part_parent;   // (S4d: a bound is read back as its SQL, by the load)
    r.part_bound = t.part_bound;
    LOGOS_TRY(auto rd, l3::table_def(r, c));
    if (auto diff = l3::table_def_diff(d.root_object(), rd.root_object()); !diff.empty()) {
        return sql_error("XX000", std::format("table {}: its definition read back is another: {}", t.name, diff));
    }
#endif
    return d;
}

namespace storage_impl {

DefsBefore defs_before(const Catalog& c, const std::set<uint64_t>* only)
{
    DefsBefore b;
    const auto asked = [&](uint64_t rid) { return !only || only->contains(rid); };
    for (const auto& [k, t]: c.tables) {
        if (asked(t->oid)) {
            if (auto d = l3::table_def(*t, c)) b.tables.push_back({t->oid, std::move(*d), l3::expression_texts(*t)});
        }
        for (const auto& tr: t->triggers) {
            if (tr.when.empty() || !asked(tr.oid)) continue;
            auto w = l3::when_tree(tr.when_expr, *t, &c);
            if (w) b.whens.push_back({tr.oid, t->oid, w->doc()});
        }
    }
    for (const auto& [k, ix]: c.indexes) {
        if ((ix.exprs.empty() && !ix.where) || !asked(ix.oid)) continue;
        auto t = c.tables.find(ix.table);
        if (t == c.tables.end()) continue;
        if (auto d = l3::index_def(ix, *t->second, &c)) b.indexes.push_back({ix.oid, std::move(*d), l3::expression_texts(ix)});
    }
    for (const auto& [k, u]: c.types) {
        if (u->kind != 'd' || !asked(u->oid)) continue;
        if (auto d = l3::domain_def(*u, c)) b.domains.push_back({u->oid, std::move(*d), l3::expression_texts(*u)});
    }
    for (const auto& [rid, f]: c.functions) {
        if (!asked(rid)) continue;
        if (auto d = l3::arg_defaults_of(*f, c); d && *d) b.functions.push_back({rid, std::move(*d)});
    }
    return b;
}

// The places whose expression reads otherwise from the definition now than before: taken
// from `fresh` into `now`. False: none.
template <typename T>
bool take_changed(T& now, const T& fresh, const std::vector<std::string>& before)
{
    const auto texts = l3::expression_texts(fresh);
    if (texts.size() != before.size() || l3::expression_texts(now).size() != before.size()) return false;
    bool any = false;
    for (size_t i = 0; i < texts.size(); i++) {
        if (texts[i] == before[i]) continue;
        l3::take_expression(now, fresh, i);
        any = true;
    }
    return any;
}

// Whether the tables' rows have the same fields (names, types).
bool same_row(const Table& a, const Table& b)
{
    return std::ranges::equal(a.cols, b.cols, [](const Column& x, const Column& y) { return x.name == y.name && x.type == y.type; });
}

void retype_functions(Catalog& c, const std::function<bool (SqlType&)>& retyped, uint64_t row)
{
    std::vector<std::pair<std::string, SqlType>> cols;
    SqlType shape{TypeId::record};
    for (const auto& [k, t]: c.tables) {
        if (!row || t->oid != row) continue;
        std::vector<RecordField> fields;
        for (const auto& x: t->cols) {
            fields.push_back(RecordField{x.name, x.type});
            cols.emplace_back(x.name, x.type);
        }
        shape.mod = record_shape(fields);
    }
    const auto of_it = [&](SqlType t) { return retyped(t); };
    for (auto& [oid, fp]: c.functions) {
        const bool any = (row && fp->ret_rowtype == row) || of_it(fp->ret) ||
                         std::ranges::any_of(fp->args, [&](const auto& a) { return (row && a.rowtype == row) || of_it(a.type); }) ||
                         std::ranges::any_of(fp->cols, [&](const auto& x) { return of_it(x.second); });
        if (!any) continue;
        auto nf = std::make_shared<Function>(*fp);
        Function& f = *nf;
        for (auto& a: f.args) {
            if (row && a.rowtype == row) a.type = shape;
            else (void)retyped(a.type);
        }
        if (row && f.ret_rowtype == row) {
            f.ret = shape;
            f.cols = cols;
        }
        else {
            const bool ret = retyped(f.ret);
            bool in = false;
            for (auto& [n, t]: f.cols) in |= retyped(t);
            if (ret && f.ret.id == TypeId::record) {   // the composite type itself: its fields
                f.cols.clear();
                for (const auto& x: record_shape_fields(f.ret.mod)) f.cols.emplace_back(x.name, x.type);
            }
            else if (in && f.ret.id == TypeId::record) {   // TABLE's or OUT arguments' row
                std::vector<RecordField> fields;
                for (const auto& [n, t]: f.cols) fields.push_back(RecordField{n, t});
                f.ret.mod = record_shape(fields);
            }
        }
        fp = std::move(nf);
    }
}

Expected<lw::WritCtr> copy_def(const lw::WritCtr& d)
{
    LOGOS_TRY(auto r, lw::WritCtr::make(256));
    lw::DeepCopyState cs(r.holder());
    const lw::AnyVal c = lw::deep_copy_anyval(d.root(), cs);
    if (c.is_null() || cs.failed) return make_error(ErrorCode::INTERNAL, "a definition not copied");
    r.set_root(c);
    return r;
}

// S9: a stored query as it is bound: its tree's, its calls by their functions' RIDs.
Expected<QueryH> stored_query(const lw::WritCtr& def, const Catalog& c)
{
    l3::Scope sc;
    sc.cat = &c;
    return l3::query_l2(def, sc);   // B6e2
}

Expected<std::string> printed_query(const lw::WritCtr& def, const Catalog& c)
{
    LOGOS_TRY(auto q, stored_query(def, c));
    return query_sql(*q);
}

// M3 Q8: a CREATE's SQL with its query the text its tree prints, the rest of it kept.
Expected<std::string> with_query_text(const std::string& sql, const std::string& text, std::string_view what)
{
    LOGOS_TRY(auto parsed, parse_sql(sql));
    if (parsed.size() != 1) return sql_error("XX000", std::format("{}: its SQL is not one statement", what));
    // B5g1: a view's offsets its item's; a materialized view keeps none (0, 0: the text
    // alone, as before).
    const bool view = parsed[0]->kind == SK::create_view;
    const uint32_t at = view ? ViewRef(*parsed[0]).query_at() : 0;
    const uint32_t end = view ? ViewRef(*parsed[0]).query_end() : 0;
    std::string r = sql.substr(0, at) + text + (end > at && end < sql.size() ? sql.substr(end) : std::string());
    LOGOS_TRY(auto again, parse_sql(r));
    if (again.size() != 1 || !statement_query(*again[0])) return sql_error("XX000", std::format("{}: its printed SQL does not parse: {}", what, r));
    return r;
}

// M3 Q8: the relations a query's tree reads, but `self`: its Depends.
Expected<std::vector<uint64_t>> tree_relations(const lw::WritCtr& def, const Catalog& c, uint64_t self)
{
    LOGOS_TRY(auto refs, l3::refs_of(def, l3::DefKind::query, c));
    std::vector<uint64_t> r;
    for (const auto& x: refs) {
        if (x.rid == self || std::ranges::find(r, x.rid) != r.end()) continue;
        const bool relation = std::ranges::any_of(c.tables, [&](const auto& t) { return t.second->oid == x.rid; }) ||
                              std::ranges::any_of(c.views, [&](const auto& v) { return v.second.oid == x.rid; });
        if (relation) r.push_back(x.rid);
    }
    return r;
}

// M3 Q8: a policy's expressions the texts its tree prints (its SQL then made from them).
Expected<void> reprint_policy(Policy& pol, const Table& t, const Catalog& c)
{
    l3::Scope ps;
    ps.cat = &c;
    ps.table = &t;
    LOGOS_TRY(auto back, l3::policy_ast(*pol.def, ps));
    if (back.using_) { LOGOS_TRY(pol.using_, query_expr_sql(*back.using_)); }
    if (back.check) { LOGOS_TRY(pol.check, query_expr_sql(*back.check)); }
    pol.using_expr = back.using_;
    pol.check_expr = back.check;
    pol.def_text = pol.using_ + "\n" + pol.check;
    return {};
}

Expected<std::string> printed_policy(const lw::WritCtr& def, const Table& t, const Catalog& c)
{
    l3::Scope sc;
    sc.cat = &c;
    sc.table = &t;
    LOGOS_TRY(auto back, l3::policy_ast(def, sc));
    std::string r;
    if (back.using_) { LOGOS_TRY(r, query_expr_sql(*back.using_)); }
    r += "\n";
    if (back.check) {
        LOGOS_TRY(auto x, query_expr_sql(*back.check));
        r += x;
    }
    return r;
}

Expected<std::string> printed_body(char body_kind, const lw::WritCtr& def, const Catalog& c)
{
    l3::Scope sc;
    sc.cat = &c;
    LOGOS_TRY(auto qs, l3::func_body_l2(def, sc));   // B6e2
    return body_sql(body_kind, qs);
}

Expected<void> reread_views(Storage::Impl& m, const std::set<uint64_t>* only)
{
    auto& c = m.wcat();
    const auto asked = [&](uint64_t rid) { return !only || only->contains(rid); };
    l3::Scope sc;
    sc.cat = &c;
    // Q5: a definition's text rewritten only where its tree prints another than when
    // last read (a name it uses renamed); the others keep their users' text.
    for (auto& [key, v]: c.views) {
        if (!asked(v.oid)) continue;
        auto read = l3::query_l2(*v.def, sc);   // B6e2
        if (!read && only) continue;
        LOGOS_TRY(auto q, std::move(read));
        LOGOS_TRY(auto text, query_sql(*q));
        if (text == v.def_text) continue;
        v.def_text = text;
        LOGOS_TRY(auto sql, with_query_text(v.sql, text, std::format("view {}", v.name)));
        if (sql == v.sql) continue;
        LOGOS_TRY_VOID(m.write_on(temp_id(v.oid)));
        LOGOS_TRY(auto o, m.object(v.oid));
        o.sql = sql;
        LOGOS_TRY_VOID(m.save(v.oid, o));
        v.sql = std::move(sql);
        v.query = std::move(q);
    }
    // Q3b: the materialized views'.
    for (auto& [key, tp]: c.tables) {
        if (!tp->matview() || !asked(tp->oid)) continue;
        auto read = l3::query_l2(*tp->mv_def, sc);   // B6e2
        if (!read && only) continue;
        LOGOS_TRY(auto q, std::move(read));
        LOGOS_TRY(auto text, query_sql(*q));
        if (text == tp->mv_def_text) continue;
        LOGOS_TRY(auto sql, with_query_text(tp->mv_sql, text, std::format("materialized view {}", tp->name)));
        if (sql == tp->mv_sql) {
            auto nt = std::make_shared<Table>(*tp);
            nt->mv_def_text = std::move(text);
            tp = std::move(nt);
            continue;
        }
        LOGOS_TRY_VOID(m.write_on(temp_id(tp->oid)));
        LOGOS_TRY(auto o, m.object(tp->oid));
        o.mvquery = sql;
        LOGOS_TRY_VOID(m.save(tp->oid, o));
        auto nt = std::make_shared<Table>(*tp);
        nt->mv_sql = std::move(sql);
        nt->mv_query = std::move(q);
        nt->mv_def_text = std::move(text);
        tp = std::move(nt);
    }
    // Q4: the policies': their texts printed from their trees, over their tables now.
    for (auto& [key, tp]: c.tables) {
        std::shared_ptr<Table> nt;
        for (size_t i = 0; i < tp->policies.size(); i++) {
            const Policy& pol = (nt ? *nt : *tp).policies[i];
            if (!asked(pol.oid)) continue;
            Policy n = pol;
            if (auto r = reprint_policy(n, *tp, c); !r) {
                if (only) continue;
                if (sqlstate(r.error()) == "0A000") {
                    return sql_error("0A000", std::format("cannot rename: policy {} of table {} would read another relation by its table's name ({})",
                                                          pol.name, tp->name, sql_message(r.error())));
                }
                return r;
            }
            if (n.def_text == pol.def_text) continue;
            LOGOS_TRY_VOID(m.write_on(temp_id(n.oid)));
            LOGOS_TRY(auto o, m.object(n.oid));
            o.sql = policy_sql(n);
            LOGOS_TRY_VOID(m.save(n.oid, o));
            if (!nt) nt = std::make_shared<Table>(*tp);
            nt->policies[i] = std::move(n);
        }
        if (nt) tp = std::move(nt);
    }
    // Q5: the SQL-standard bodies': each printed from its tree, the function's SQL made
    // again; a call parses the new body (fn_body's cache compares the SQL).
    for (auto& [oid, fp]: c.functions) {
        if (!fp->def || !asked(oid)) continue;
        auto printed = printed_body(fp->body_kind, *fp->def, c);
        if (!printed && only) continue;
        LOGOS_TRY(auto text, std::move(printed));
        if (text == fp->def_text) continue;
        auto nf = std::make_shared<Function>(*fp);
        nf->body = text;
        nf->def_text = std::move(text);
        std::string schema;
        for (const auto& [n, o]: c.schemas) {
            if (o == nf->schema) schema = n;
        }
        nf->sql = function_sql(*nf, schema);
        LOGOS_TRY_VOID(m.write_on(temp_id(nf->oid)));
        LOGOS_TRY(auto o, m.object(nf->oid));
        o.sql = nf->sql;
        LOGOS_TRY_VOID(m.save(nf->oid, o));
        fp = std::move(nf);
    }
    return {};
}

Expected<void> reread_dependents(Storage::Impl& m, const DefsBefore& b)
{
    auto& c = m.wcat();
    auto mark = [&](uint64_t oid, const std::function<void (ObjDoc&)>& more) -> Expected<void> {
        LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
        LOGOS_TRY(auto o, m.object(oid));
        more(o);
        return m.save(oid, o);
    };
    for (const auto& x: b.tables) {
        auto it = std::ranges::find_if(c.tables, [&](const auto& y) { return y.second->oid == x.rid; });
        if (it == c.tables.end()) continue;
        Table fresh = *it->second;
        LOGOS_TRY_VOID(l3::reread_expressions(x.def.root_object(), c, fresh));
        auto nt = std::make_shared<Table>(*it->second);
        if (!take_changed(*nt, fresh, x.texts)) continue;
        it->second = nt;
        LOGOS_TRY(auto d, table_def_of(*nt, c));
        LOGOS_TRY_VOID(mark(x.rid, [&](ObjDoc& o) { o.def = std::move(d); }));
    }
    for (const auto& x: b.indexes) {
        auto it = std::ranges::find_if(c.indexes, [&](const auto& y) { return y.second.oid == x.rid; });
        if (it == c.indexes.end()) continue;
        auto t = c.tables.find(it->second.table);
        if (t == c.tables.end()) continue;
        Index fresh = it->second;
        LOGOS_TRY_VOID(l3::reread_index_expressions(x.def.root_object(), *t->second, c, fresh));
        Index ix = it->second;
        if (!take_changed(ix, fresh, x.texts)) continue;
        std::string sname;
        for (const auto& [n, so]: c.schemas) {
            if (so == t->second->schema) sname = n;
        }
        ix.sql = index_sql(ix, *t->second, sname);
        it->second = ix;
        LOGOS_TRY(auto d, index_def_of(ix, *t->second, c));
        LOGOS_TRY_VOID(mark(x.rid, [&](ObjDoc& o) {
            o.sql = ix.sql;
            o.def = std::move(d);
        }));
    }
    for (const auto& x: b.domains) {
        auto it = std::ranges::find_if(c.types, [&](const auto& y) { return y.second->oid == x.rid; });
        if (it == c.types.end()) continue;
        UserType fresh = *it->second;
        LOGOS_TRY_VOID(l3::reread_domain_expressions(x.def.root_object(), c, fresh));
        auto nu = std::make_shared<UserType>(*it->second);
        if (!take_changed(*nu, fresh, x.texts)) continue;
        it->second = nu;
        LOGOS_TRY(auto d, domain_def_of(*nu, c));
        LOGOS_TRY_VOID(mark(x.rid, [&](ObjDoc& o) { o.def = std::move(d); }));
    }
    for (const auto& x: b.whens) {
        auto it = std::ranges::find_if(c.tables, [&](const auto& y) { return y.second->oid == x.table; });
        if (it == c.tables.end()) continue;
        const auto tr = std::ranges::find(it->second->triggers, x.rid, &Trigger::oid);
        auto e = l3::ir::Expr::view(x.def.root_object());
        if (tr == it->second->triggers.end() || !e) continue;
        LOGOS_TRY(auto when, l3::when_ast(*e, *it->second, &c));
        LOGOS_TRY(auto text, l3::stored_text(*when));
        if (text == tr->when) continue;
        auto nt = std::make_shared<Table>(*it->second);
        Trigger& n = nt->triggers[size_t(tr - it->second->triggers.begin())];
        n.when = std::move(text);
        n.when_expr = std::move(when);
        n.when_fn = std::make_shared<TriggerWhen>();   // compiled again
        it->second = nt;
        LOGOS_TRY(auto d, when_def_of(c, it->first, n));
        LOGOS_TRY_VOID(mark(x.rid, [&](ObjDoc& o) { o.def = std::move(d); }));
    }
    for (const auto& x: b.functions) {
        auto it = c.functions.find(x.rid);
        if (it == c.functions.end()) continue;
        auto nf = std::make_shared<Function>(*it->second);
        LOGOS_TRY(const bool changed, l3::read_arg_defaults(x.def, c, *nf));
        if (!changed) continue;
        std::string schema;
        for (const auto& [n, o]: c.schemas) {
            if (o == nf->schema) schema = n;
        }
        nf->sql = function_sql(*nf, schema);
        LOGOS_TRY(auto d, l3::arg_defaults_of(*nf, c));
        LOGOS_TRY_VOID(mark(x.rid, [&](ObjDoc& o) {
            o.sql = nf->sql;
            o.argdef = std::move(d);
        }));
        it->second = std::move(nf);
    }
    return reread_views(m);   // M3 Q3
}

}   // namespace storage_impl

Expected<void> Storage::create_table(std::shared_ptr<Table> t)
{
    auto& m = *impl_;
    const bool tmp = temp_id(t->schema);
    LOGOS_TRY_VOID(m.write_on(tmp));   // a write's statement began the database's writer; else here
    if (t->uniques.size() > MaxUniqueKeys) {
        return sql_error("54011", std::format("tables can have at most {} unique keys", MaxUniqueKeys));
    }
    with_schemas(*this, *t);   // S8
    t->size_hint = 1;
    t->cluster = cluster_column(*t);
    if (t->part_spec) {
        // P1e: a partitioned table: no containers (its rows its leaves').
        t->ctr = 0;
        for (auto& u: t->uniques) u.ctr = 0;
        ObjDoc o{.kind = "table", .name = t->name, .schema = t->schema, .tablespace = DefaultTablespaceOid,
                 .refs = {t->schema, DefaultTablespaceOid}};
        if (t->part_parent) o.refs.push_back(t->part_parent);
        o.keytree = keytree_text(*t);   // P1c2b
        LOGOS_TRY(o.def, table_def_of(*t, m.cat()));
        LOGOS_TRY(t->oid, m.add_object(o));
        m.wcat().tables[rel_key(t->schema, t->name)] = std::move(t);
        catalog_->version++;
        return {};
    }
    t->ctr = m.new_ctr(tmp);
    if (t->cluster >= 0) {
        LOGOS_TRY_VOID(m.make_ctr<Clustered>(t->ctr));
    }
    else {
        LOGOS_TRY_VOID(m.make_ctr<Heap>(t->ctr));
    }
    ObjDoc o{.kind = "table", .name = t->name, .schema = t->schema, .tablespace = DefaultTablespaceOid,
             .refs = {t->schema, DefaultTablespaceOid}, .containers = {t->ctr}};
    if (t->part_parent) o.refs.push_back(t->part_parent);   // P1e: a leaf
    o.keytree = keytree_text(*t);   // P1c2b
    if (t->matview()) {
        // G11, M3 Q8: its query's text its tree's, and its relations.
        LOGOS_TRY(auto text, printed_query(*t->mv_def, m.cat()));
        LOGOS_TRY(auto sql, with_query_text(t->mv_sql, text, std::format("materialized view {}", t->name)));
        LOGOS_TRY(auto rels, tree_relations(*t->mv_def, m.cat(), 0));
        for (uint64_t r: rels) {
            if (std::find(o.refs.begin(), o.refs.end(), r) == o.refs.end()) o.refs.push_back(r);
        }
        t->mv_sql = o.mvquery = sql;
        LOGOS_TRY(t->mv_query, stored_query(*t->mv_def, m.cat()));   // S9
        LOGOS_TRY(o.mvdef, storage_impl::copy_def(*t->mv_def));   // M3 Q3b
        t->mv_def_text = std::move(text);
        o.mvnodata = !t->populated;
    }
    for (size_t k = 0; k < t->uniques.size(); k++) {
        t->uniques[k].ctr = 0;
        if (k == 0 && t->cluster >= 0) {
            t->uniques[k].ctr = t->ctr;   // the table is its primary key's index
        }
        else if (indexable(*t, t->uniques[k].cols)) {
            t->uniques[k].ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(m.make_ctr<IndexCtr>(t->uniques[k].ctr));
        }
        o.containers.push_back(t->uniques[k].ctr);
    }
    LOGOS_TRY(o.def, table_def_of(*t, m.cat()));
    LOGOS_TRY(t->oid, m.add_object(o));
    m.wcat().tables[rel_key(t->schema, t->name)] = std::move(t);
    catalog_->version++;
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
    LOGOS_TRY_VOID(m.save(it->second->oid, o));
    auto t = std::make_shared<Table>(*it->second);   // the version's is not changed
    t->populated = populated;
    it->second = std::move(t);
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_table(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().tables.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    LOGOS_TRY_VOID(rows_go(*it->second));
    // Its indexes first: they refer to it.
    for (auto ix = m.wcat().indexes.begin(); ix != m.wcat().indexes.end();) {
        if (ix->second.table == name) {
            if (ix->second.ctr) {
                m.index_ctrs.erase(ix->second.ctr);
                const uint64_t ic = ix->second.ctr;
                LOGOS_TRY_VOID(m.drop_ctr(ic));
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
        LOGOS_TRY_VOID(m.drop_ctr(c));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second->oid));
    m.wcat().tables.erase(it);
    catalog_->version++;
    return {};
}   // catalog_relations.cpp

std::string index_key_names(const Index& ix, const Table& t)
{
    std::string r;
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (i) r += ", ";
        ExprRef e = i < ix.exprs.size() ? ExprRef(ix.exprs[i]) : ExprRef();
        if (!e) {
            r += sql_ident(t.cols[size_t(ix.cols[i])].name);
            continue;
        }
        // PostgreSQL's pg_get_indexdef_columns(..., pretty): a call bare,
        // another expression in parentheses, its own dropped (H-R7).
        const auto x = expr_sql_pretty(e);
        r += e.kind() == EK::func ? x : "(" + x + ")";
    }
    return r;
}
namespace storage_impl {

// The columns an expression reads (unqualified, as an index's: its table's).
void columns_read(ExprRef e, std::vector<std::string>& r)
{
    if (e.kind() == EK::column) r.push_back(e.text());
    for (const auto& a: e.args()) {
        if (a) columns_read(a, r);
    }
    if (e.else_()) columns_read(e.else_(), r);
}

// M4 B2c3b: a new tree (the old one is older catalogs').
ExprH renamed_copy(const ExprH& e, const std::vector<std::pair<std::string, std::string>>& names)
{
    return rewrite(e, [&](const ExprH& x) -> std::optional<ExprH> {
        if (x->kind() != EK::column) return std::nullopt;
        for (const auto& [from, to]: names) {
            if (x->text() == from) return renamed_column(x, from, to);
        }
        return std::nullopt;
    });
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

// S3 (docs/sql-stored-expressions-design.md): an index's definition as its object
// keeps it.
Expected<lw::WritCtr> index_def_of(const Index& ix, const Table& t, const Catalog& c)
{
    return l3::index_def(ix, t, &c);
}

std::string index_sql(const Index& ix, const Table& t, std::string_view schema)
{
    std::string sql = std::format("CREATE {}INDEX {} ON {}.{} {}(", ix.unique ? "UNIQUE " : "", sql_ident(ix.name),
                                  sql_ident(schema), sql_ident(t.name),
                                  !ix.gin ? "" : ix.gist ? "USING gist " : "USING gin ");
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (i) sql += ", ";
        ExprRef e = i < ix.exprs.size() ? ExprRef(ix.exprs[i]) : ExprRef();
        if (!e) sql += sql_ident(t.cols[size_t(ix.cols[i])].name);
        else sql += "(" + expr_text(e) + ")";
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
    if (ix.where) sql += " WHERE " + expr_text(*ix.where);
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
    // The table, and its partitions, which are made of it.
    std::vector<std::pair<std::string, std::shared_ptr<const Table>>> before;
    if (const auto t = catalog().table(key)) before.emplace_back(key, t);
    for (size_t i = 0; i < before.size(); i++) {
        const auto of = before[i].second;
        if (!of->part_spec) continue;
        for (const auto& [k, t]: impl_->cat().tables) {
            if (t->part_parent == of->oid) before.emplace_back(k, t);
        }
    }
    LOGOS_TRY_VOID(reparent_table(key, std::move(nt)));
    for (const auto& [k, t]: before) {
        LOGOS_TRY_VOID(remap_fkeys(k, *t));
    }
    return renumber_columns(before);
}


Expected<void> Storage::renumber_columns(std::span<const std::pair<std::string, std::shared_ptr<const Table>>> before)
{
    auto& m = *impl_;
    l3::Renumbering r{};
    for (const auto& [key, old]: before) {
        const auto now = catalog().table(key);
        for (size_t i = 0; now && i < old->cols.size(); i++) {
            const int c = now->find(old->cols[i].name);
            if (c >= 0 && attnum_of(*now, size_t(c)) != attnum_of(*old, i)) r.to[{now->oid, attnum_of(*old, i)}] = attnum_of(*now, size_t(c));
        }
    }
    if (r.to.empty()) return {};
    const auto change = [&](uint64_t oid, const std::function<Expected<void>(ObjDoc&)>& by) -> Expected<void> {
        LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
        LOGOS_TRY(auto o, m.object(oid));
        LOGOS_TRY_VOID(by(o));
        return m.save(oid, o);
    };
    // The tree with the numbers there are now; null: it has none of them.
    using Def = std::shared_ptr<const lw::WritCtr>;
    const auto renumbered = [&](const Def& def, l3::DefKind kind, const Table* t) -> Expected<Def> {
        LOGOS_TRY(auto d, storage_impl::copy_def(*def));
        LOGOS_TRY(const bool any, l3::renumber(d, kind, m.cat(), r, t));
        return any ? std::make_shared<const lw::WritCtr>(std::move(d)) : nullptr;
    };
    auto& c = m.wcat();
    for (auto& [k, v]: c.views) {
        LOGOS_TRY(auto def, renumbered(v.def, l3::DefKind::query, nullptr));
        if (!def) continue;
        LOGOS_TRY_VOID(change(v.oid, [&](ObjDoc& o) -> Expected<void> {
            LOGOS_TRY(o.def, storage_impl::copy_def(*def));
            return {};
        }));
        v.def = std::move(def);
    }
    for (auto& [k, tp]: c.tables) {
        std::shared_ptr<Table> nt;
        const auto writable = [&]() -> Table& {
            if (!nt) nt = std::make_shared<Table>(*tp);
            return *nt;
        };
        if (tp->matview()) {
            LOGOS_TRY(auto def, renumbered(tp->mv_def, l3::DefKind::query, nullptr));
            if (def) {
                LOGOS_TRY_VOID(change(tp->oid, [&](ObjDoc& o) -> Expected<void> {
                    LOGOS_TRY(o.mvdef, storage_impl::copy_def(*def));
                    return {};
                }));
                writable().mv_def = std::move(def);
            }
        }
        for (size_t i = 0; i < tp->policies.size(); i++) {
            LOGOS_TRY(auto def, renumbered(tp->policies[i].def, l3::DefKind::policy, tp.get()));
            if (!def) continue;
            LOGOS_TRY_VOID(change(tp->policies[i].oid, [&](ObjDoc& o) -> Expected<void> {
                LOGOS_TRY(o.def, storage_impl::copy_def(*def));
                return {};
            }));
            writable().policies[i].def = std::move(def);
        }
        if (r.of(tp->oid)) {
            for (size_t i = 0; i < tp->triggers.size(); i++) {
                Trigger tr = tp->triggers[i];
                for (auto& a: tr.update_cols) a = int16_t(r.now(tp->oid, a));
                if (tr.update_cols == tp->triggers[i].update_cols && tr.when.empty()) continue;
                LOGOS_TRY_VOID(change(tr.oid, [&](ObjDoc& o) -> Expected<void> {
                    o.trig = Impl::trigger_ints(tr);
                    LOGOS_TRY(o.def, when_def_of(m.cat(), k, tr));   // WHEN's text has names
                    return {};
                }));
                writable().triggers[i] = std::move(tr);
            }
        }
        if (nt) tp = std::move(nt);
    }
    for (auto& [oid, fp]: c.functions) {
        if (!fp->def) continue;
        LOGOS_TRY(auto def, renumbered(fp->def, l3::DefKind::body, nullptr));
        if (!def) continue;
        LOGOS_TRY_VOID(change(oid, [&](ObjDoc& o) -> Expected<void> {
            LOGOS_TRY(o.def, storage_impl::copy_def(*def));
            return {};
        }));
        auto nf = std::make_shared<Function>(*fp);
        nf->def = std::move(def);
        fp = std::move(nf);
    }
    std::vector<std::pair<std::string, std::shared_ptr<const Sequence>>> sequences;
    for (const auto& [k, q]: c.sequences) {
        if (r.of(q->owner) || std::ranges::any_of(q->defaults, [&](const auto& d) { return r.of(d.first); })) sequences.emplace_back(k, q);
    }
    for (const auto& [k, q]: sequences) {
        auto defaults = q->defaults;
        for (auto& d: defaults) d.second = int16_t(r.now(d.first, d.second));
        LOGOS_TRY_VOID(relink_sequence(k, q->owner, int16_t(r.now(q->owner, q->owner_col)), std::move(defaults), q->identity));
    }
    for (const auto& [key, old]: before) {
        const uint64_t oid = old->oid;
        if (!r.of(oid)) continue;
        // The comments ('c', the number as a text) and the privileges of columns are the table's object's.
        LOGOS_TRY_VOID(change(oid, [&](ObjDoc& o) -> Expected<void> {
            ObjectComments comments;
            for (const auto& [at, text]: comments_of_text(o.comments)) {
                const auto& [kind, name] = at;
                comments.emplace(std::pair(kind, kind == 'c' ? std::to_string(r.now(oid, std::atoi(name.c_str()))) : name), text);
            }
            o.comments = text_of_comments(comments);
            if (comments.empty()) c.comments.erase(oid);
            else c.comments[oid] = std::make_shared<const ObjectComments>(std::move(comments));
            for (size_t i = 0; i + 4 <= o.colacl.size(); i += 4) o.colacl[i] = uint64_t(r.now(oid, int32_t(o.colacl[i])));
            if (auto acl = Impl::acl_of_doc(o)) c.acls[oid] = std::move(acl);
            return {};
        }));
        if (m.sh->keeper) m.sh->keeper->rewritten(oid, ViewKeeper::Rewritten::numbers);
    }
    catalog_->version++;
    return {};
}

Expected<void> Storage::remap_fkeys(std::string_view key, const Table& old)
{
    auto& m = *impl_;
    const auto now = catalog().table(key);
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
            LOGOS_TRY_VOID(m.save(f.oid, o));
            catalog_->version++;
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
    }, rows.second, false, [&](size_t i, Row& out) { rows.first.decode(i, out); });
}

Expected<void> Storage::redefine(std::string_view key, std::shared_ptr<Table> nt, bool partitions, const ColumnRename* renamed)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(nt->oid)));
    with_schemas(*this, *nt);   // S8
    auto it = m.wcat().tables.find(key);
    LOGOS_TRY(auto o, m.object(nt->oid));
    if (it != m.wcat().tables.end()) set_parent_ref(o, it->second->part_parent, nt->part_parent);
    o.colorder.assign(nt->col_order.begin(), nt->col_order.end());   // E4
    if (it != m.wcat().tables.end()) keep_keytree(*nt, *it->second);   // P1c2b
    o.keytree = keytree_text(*nt);
    if (nt->partition() && !nt->part_spec && it != m.wcat().tables.end()) {
        // P1e: a leaf's constraint keys are its parents': a gone one's
        // container dropped, a new one's made and filled.
        const Table& old = *it->second;
        const bool tmp = temp_id(nt->oid);
        for (const auto& x: old.uniques) {
            if (x.index || !x.ctr || x.ctr == old.ctr) continue;
            if (std::ranges::any_of(nt->uniques, [&](const UniqueKey& u) { return u.ctr == x.ctr; })) continue;
            m.index_ctrs.erase(x.ctr);
            LOGOS_TRY_VOID(m.drop_ctr(x.ctr));
        }
        std::optional<std::pair<Rows, std::vector<int64_t>>> rows;
        for (auto& u: nt->uniques) {
            if (u.index || u.ctr || !indexable(*nt, u.cols)) continue;
            u.ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(m.make_ctr<IndexCtr>(u.ctr));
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
    LOGOS_TRY(o.def, table_def_of(*nt, m.cat()));
    LOGOS_TRY_VOID(m.save(nt->oid, o));
    // Its indexes' SQL names its columns: written again (a column renamed).
    const std::string schema = catalog().schema_name(nt->schema);
    const auto& before = *it->second;
    for (auto& [ik, ix]: m.wcat().indexes) {
        if (ix.table != key) continue;
        if (ix.derived()) (void)rename_index_columns(ix, before, *nt, m.cols_by_name);   // G10: a renamed column's references
        ix.sql = index_sql(ix, *nt, schema);
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        LOGOS_TRY(io.def, index_def_of(ix, *nt, m.cat()));
        LOGOS_TRY_VOID(m.save(ix.oid, io));
    }
    const uint64_t oid = nt->oid;
    const bool parted = bool(nt->part_spec);
    const bool same = same_row(before, *nt);
    it->second = std::move(nt);
    if (!same) retype_functions(m.wcat(), [](SqlType&) { return false; }, oid);   // S10
    catalog_->version++;
    // P1e: its partitions' tables are made of its (columns, CHECKs).
    if (parted && partitions) { LOGOS_TRY_VOID(refresh_partitions(oid, renamed)); }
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
    ix.sql = index_sql(ix, *tt->second, catalog().schema_name(tt->second->schema));
    LOGOS_TRY(auto io, m.object(ix.oid));
    io.sql = ix.sql;
    LOGOS_TRY(io.def, index_def_of(ix, *tt->second, m.cat()));
    LOGOS_TRY_VOID(m.save(ix.oid, io));
    catalog_->version++;
    return {};
}

Expected<void> Storage::rebuild(std::string_view key, std::shared_ptr<Table> nt, size_t n,
                                const std::function<void (size_t, Row&)>& row_at,
                                std::span<const int64_t> rids, bool values, const std::function<void (size_t, Row&)>& was)
{
    auto& m = *impl_;
    const bool tmp = temp_id(nt->oid);
    LOGOS_TRY_VOID(m.write_on(tmp));
    const std::string k(key);
    with_schemas(*this, *nt);   // S8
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
                auto parent = catalog().table_of_rid(x->part_parent);
                LOGOS_TRY(auto stmts, parse_sql(x->sql));
                if (stmts.size() != 1 || !(stmts[0]->kind == SK::create_table && CreateTableRef(*stmts[0]).has_part_bound())) return sql_error("XX000", std::format("partition \"{}\": its SQL does not parse", x->name));
                LOGOS_TRY(auto nx, partition_table_of(*parent, stmts[0], nullptr));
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
                Row whole;
                const auto before = [&, x, map = std::vector<int>()](size_t j, Row& row) mutable {
                    if (map.empty()) {
                        for (size_t i = 0; i < x->cols.size(); i++) map.push_back(column_at(*old, attnum_of(*x, i)));
                    }
                    whole.resize(old->cols.size());
                    was(idx[j], whole);
                    for (size_t i = 0; i < map.size(); i++) row[i] = map[i] >= 0 ? whole[size_t(map[i])] : Value{};
                };
                const auto was_here = was ? std::function<void (size_t, Row&)>(before) : std::function<void (size_t, Row&)>();
                if (same) {
                    LOGOS_TRY_VOID(rebuild(xk, std::move(nx), idx.size(), [&](size_t j, Row& row) { row_at(idx[j], row); }, locals, values, was_here));
                }
                else {
                    const ColMap m{std::move(at)};
                    Row rr;
                    LOGOS_TRY_VOID(rebuild(xk, std::move(nx), idx.size(), [&](size_t j, Row& row) {
                        rr.resize(root_now->cols.size());
                        row_at(idx[j], rr);
                        m.apply(rr, row);
                    }, locals, values, was_here));
                }
            }
        }
        return {};
    }
    // Other servers read the rows before their container goes, as they are by the table's document.
    const bool anew = was && n && rids.size() == n && m.telling(*nt) && !keys_given(*old);
    if (anew) {
        if (m.rec->waiting(old->oid)) { LOGOS_TRY_VOID(m.tell_waiting()); }
        LOGOS_TRY_VOID(m.rec->keep_rows(old->oid));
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
            LOGOS_TRY_VOID(m.drop_ctr(ic));
        }
        m.wcat().indexes.erase(i);
    }
    // The table's own containers.
    LOGOS_TRY(auto o, m.object(old->oid));
    set_parent_ref(o, old->part_parent, nt->part_parent);
    o.colorder.assign(nt->col_order.begin(), nt->col_order.end());   // E4
    keep_keytree(*nt, *old);   // P1c2b
    o.keytree = keytree_text(*nt);
    std::vector<uint64_t> dropped;
    for (uint64_t c: o.containers) {
        if (!c || std::ranges::find(dropped, c) != dropped.end()) continue;
        dropped.push_back(c);
        m.heaps.erase(c);
        m.clustereds.erase(c);
        m.index_ctrs.erase(c);
        LOGOS_TRY_VOID(m.drop_ctr(c));
    }

    // The new definition's containers, as CREATE TABLE's (its own keys only).
    std::erase_if(nt->uniques, [&](const UniqueKey& u) { return std::ranges::find(ix_names, u.name) != ix_names.end(); });
    nt->ctr = m.new_ctr(tmp);
    nt->size_hint = 1;
    nt->large = 0;
    nt->cluster = cluster_column(*nt);
    if (nt->cluster >= 0) {
        LOGOS_TRY_VOID(m.make_ctr<Clustered>(nt->ctr));
    }
    else {
        LOGOS_TRY_VOID(m.make_ctr<Heap>(nt->ctr));
    }
    o.containers = {nt->ctr};
    for (size_t u = 0; u < nt->uniques.size(); u++) {
        nt->uniques[u].ctr = 0;
        if (u == 0 && nt->cluster >= 0) {
            nt->uniques[u].ctr = nt->ctr;
        }
        else if (indexable(*nt, nt->uniques[u].cols)) {
            nt->uniques[u].ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(m.make_ctr<IndexCtr>(nt->uniques[u].ctr));
        }
        o.containers.push_back(nt->uniques[u].ctr);
    }
    LOGOS_TRY(o.def, table_def_of(*nt, m.cat()));
    LOGOS_TRY_VOID(m.save(nt->oid, o));
    m.wcat().tables[k] = nt;
    if (!same_row(*old, *nt)) retype_functions(m.wcat(), [](SqlType&) { return false; }, nt->oid);   // S10
    m.clustereds.clear();
    catalog_->version++;

    // The rows, then the kept indexes over them. A heap's rows at their RIDs
    // (Q-R3: they were given RIDs from 1 again): runs of consecutive RIDs
    // appended, the gaps between them skipped, and the old next RID kept.
    // A table that was clustered by its integer key: the "RIDs" were its keys
    // (Q-R37: kept as a heap's, a key <= 0 or INT64_MAX broke the RIDs); a
    // new heap's rows are numbered from 1.
    struct Rebuilding {
        bool& on;
        const bool was = std::exchange(on, true);
        ~Rebuilding() { on = was; }
    } rebuilding{m.rebuilding};
    std::optional<Rebuilding> silent;
    if (anew) silent.emplace(m.rows_told);
    const auto tell_rows = [&]() -> Expected<void> {
        silent.reset();
        return anew ? m.tell_anew(*old, *nt, n, row_at, was, rids) : Expected<void>{};
    };
    if (nt->cluster >= 0 || old->cluster >= 0 || rids.size() != n) {
        LOGOS_TRY_VOID(append_rows(*nt, n, row_at));
        LOGOS_TRY_VOID(tell_rows());
        if (m.sh->keeper && !tmp) m.sh->keeper->rewritten(nt->oid, ViewKeeper::Rewritten::rids);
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
        LOGOS_TRY_VOID(tell_rows());
        LOGOS_TRY(const int64_t new_next, m.next_rid(nt->ctr));
        if (old_next > new_next) {
            LOGOS_TRY_VOID(catch_as_error([&]{ h->advance_next_rid(uint64_t(old_next)); }));
            m.rids_given(nt->ctr, old_next);
            if (m.telling(*nt)) { LOGOS_TRY_VOID(m.rec->skip_rids(nt->ctr, old_next)); }
        }
        nt->size_hint = std::max(new_next, old_next);
    }
    if (values && !tmp) m.values_rewritten(nt->oid);
    if (values && m.sh->keeper && !tmp) m.sh->keeper->rewritten(nt->oid, ViewKeeper::Rewritten::values);
    const std::string schema = catalog().schema_name(nt->schema);
    for (auto& ix: kept) {
        ix.sql = index_sql(ix, *nt, schema);
        ix.ctr = 0;
        if (indexable(*nt, ix.cols)) {
            ix.ctr = m.new_ctr(tmp);
            LOGOS_TRY_VOID(m.make_ctr<IndexCtr>(ix.ctr));
            LOGOS_TRY(auto rows, read(*nt));
            LOGOS_TRY_VOID(m.index_fill(ix, *nt, rows));
        }
        LOGOS_TRY(auto io, m.object(ix.oid));
        io.sql = ix.sql;
        LOGOS_TRY(io.def, index_def_of(ix, *nt, m.cat()));
        io.containers = {ix.ctr};
        LOGOS_TRY_VOID(m.save(ix.oid, io));
        if (ix.unique && !ix.derived()) nt->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
        m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    }
    catalog_->version++;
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
            if (auto leaf = catalog().table(r->second.key)) { LOGOS_TRY_VOID(truncate(*leaf)); }
        }
        return {};
    }
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(t.oid)));
    LOGOS_TRY_VOID(rows_go(t));
    m.unlogged(temp_id(t.oid));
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
    if (m.telling(t)) {
        LOGOS_TRY_VOID(m.tell_needed());
        LOGOS_TRY_VOID(m.rec->empty_table(t.oid));
    }
    catalog_->version++;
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
    with_schemas(*this, *t, ix);   // S8
    if (!t->part_spec && indexable(*t, ix.cols)) {   // (P1e: a partitioned table's: its leaves')
        // The container, filled from the rows there.
        ix.ctr = m.new_ctr(tmp);
        LOGOS_TRY_VOID(m.make_ctr<IndexCtr>(ix.ctr));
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
    LOGOS_TRY(o.def, index_def_of(ix, *t, m.cat()));
    LOGOS_TRY(ix.oid, m.add_object(o));
    if (ix.unique && !ix.derived()) {
        t->uniques.push_back(UniqueKey{ix.name, ix.cols, ix.ctr, false, true, {}, false, false, ix.include});
    }
    m.wcat().indexes.emplace(rel_key(ix.schema, ix.name), std::move(ix));
    catalog_->version++;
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
    LOGOS_TRY(o.def, table_def_of(*t, m.cat()));
    LOGOS_TRY_VOID(m.save(t->oid, o));
    catalog_->version++;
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
    LOGOS_TRY_VOID(m.save(ix.oid, io));
    ix.parent = parent;
    ix.valid = valid;
    catalog_->version++;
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
        LOGOS_TRY_VOID(m.drop_ctr(ic));
    }
    LOGOS_TRY_VOID(m.remove_object(it->second.oid));
    m.wcat().indexes.erase(it);
    catalog_->version++;
    return {};
}

Expected<void> Storage::index_to_key(std::string_view index, std::shared_ptr<Table> nt, const std::string& name)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(nt->oid)));
    const auto it = m.cat().indexes.find(index);
    if (it == m.cat().indexes.end()) return make_error(ErrorCode::NOT_FOUND, "no index {}", index);
    const Index ix = it->second;
    const std::string key = ix.table;
    const uint32_t pg = catalog().pg_oid(ix.oid);
    std::optional<std::string> comment;
    if (const auto c = m.cat().comments.find(ix.oid); c != m.cat().comments.end()) {
        if (const auto one = c->second->find({'o', std::string()}); one != c->second->end()) comment = one->second;
    }
    if (cluster_column(*nt) >= 0) {
        LOGOS_TRY(auto all, read(*m.cat().tables.find(key)->second));
        LOGOS_TRY_VOID(drop_index(std::string(index)));
        const auto& rows = all.first;
        LOGOS_TRY_VOID(rebuild(key, nt, rows.size(), [&](size_t i, Row& row) { rows.decode(i, row); }, all.second, false, [&](size_t i, Row& row) { rows.decode(i, row); }));
    }
    else {
        LOGOS_TRY_VOID(m.remove_object(ix.oid));
        m.wcat().indexes.erase(m.wcat().indexes.find(index));
        std::ranges::find_if(nt->uniques, [&](const UniqueKey& u) { return !u.index && u.name == name; })->ctr = ix.ctr;
        LOGOS_TRY(auto o, m.object(nt->oid));
        o.containers = {nt->ctr};
        for (const auto& u: nt->uniques) {
            if (!u.index) o.containers.push_back(u.ctr);
        }
        if (nt->large) o.containers.push_back(nt->large);
        o.keytree = keytree_text(*nt);
        LOGOS_TRY(o.def, table_def_of(*nt, m.cat()));
        LOGOS_TRY_VOID(m.save(nt->oid, o));
        m.wcat().tables[key] = nt;
        catalog_->version++;
    }
    auto& c = m.wcat();
    c.key_oids[{nt->oid, 'i', name}] = pg;
    c.key_oid_set.insert(pg);
    LOGOS_TRY_VOID(m.write_keys(nt->oid));
    return comment ? set_comment(nt->oid, 'x', name, std::move(comment)) : Expected<void>{};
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
    catalog_->version++;
    return {};
}

Expected<void> Storage::replace_fkey(std::string_view key, std::string_view name, ForeignKey fk)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->fkeys, name, &ForeignKey::name);
    if (f == t->fkeys.end()) return make_error(ErrorCode::NOT_FOUND, "no foreign key {} of {}", name, key);
    fk.oid = f->oid;
    LOGOS_TRY(auto o, m.object(fk.oid));
    o.name = std::format("{}:{}", t->oid, fk.name);
    o.sql = fk.sql;
    o.fk = Impl::fk_ints(fk);
    o.fkparent = fk.parent_fk;
    o.fkparts = fkparts_text(fk);
    LOGOS_TRY_VOID(m.save(fk.oid, o));
    *f = std::move(fk);
    catalog_->version++;
    return {};
}

Expected<void> Storage::constraint_renamed(uint64_t rid, const std::string& name, const std::string& now)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
    auto& c = m.wcat();
    // Its OIDs: a constraint's, a NOT NULL's, a key's index's. (assign_keys sees no change: written here.)
    bool moved = false;
    for (const char kind: {'c', 'n', 'i'}) {
        auto node = c.key_oids.extract({rid, kind, name});
        if (node.empty()) continue;
        node.key() = {rid, kind, now};
        c.key_oids.insert(std::move(node));
        moved = true;
    }
    if (moved) { LOGOS_TRY_VOID(m.write_keys(rid)); }
    const auto it = c.comments.find(rid);
    if (it == c.comments.end()) return {};
    const auto all = it->second;
    for (const char kind: {'k', 'x'}) {
        const auto one = all->find({kind, name});
        if (one == all->end()) continue;
        LOGOS_TRY_VOID(set_comment(rid, kind, name, std::nullopt));
        LOGOS_TRY_VOID(set_comment(rid, kind, now, one->second));
    }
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
    LOGOS_TRY_VOID(m.save(f->oid, o));
    catalog_->version++;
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

// S5 (docs/sql-stored-expressions-design.md): a table's trigger's WHEN as its object
// keeps it, over the table's attnums; null without one.
Expected<lw::WritCtr> when_def_of(const Catalog& c, std::string_view key, const Trigger& tr)
{
    if (tr.when.empty()) return lw::WritCtr{};
    auto it = c.tables.find(key);
    if (it == c.tables.end()) return lw::WritCtr{};
    LOGOS_TRY(auto d, l3::when_tree(tr.when_expr, *it->second, &c));
    return d.doc();
}

Expected<void> Storage::create_trigger(std::string_view key, Trigger tr, std::string sql)
{
    auto& m = *impl_;
    const auto rid = relation_rid(m.cat(), key);
    if (!rid) return make_error(ErrorCode::NOT_FOUND, "no relation {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(*rid)));
    uint64_t schema = 0, rel = 0;
    auto* trs = m.wtriggers(key, schema, rel);
    ObjDoc o = m.trigger_doc(schema, rel, tr, std::move(sql));
    LOGOS_TRY(o.def, when_def_of(m.cat(), key, tr));
    LOGOS_TRY(tr.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(*trs, tr.name, {}, &Trigger::name);
    trs->insert(at, std::move(tr));
    catalog_->version++;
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
    catalog_->version++;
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
    LOGOS_TRY(o.def, when_def_of(m.cat(), key, tr));
    o.pg_oid = catalog().pg_oid(f->oid);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    trs->erase(f);
    LOGOS_TRY(tr.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(*trs, tr.name, {}, &Trigger::name);
    trs->insert(at, std::move(tr));
    catalog_->version++;
    return {};
}

// G16: a table's policies.
Expected<void> Storage::create_policy(std::string_view key, Policy pol)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    // M3 Q8: its texts its tree's.
    if (!pol.def) return sql_error("XX000", std::format("policy {}: no tree of its expressions", pol.name));
    LOGOS_TRY_VOID(reprint_policy(pol, *t, m.cat()));
    LOGOS_TRY(auto o, m.policy_doc(t->schema, t->oid, pol, policy_sql(pol)));
    LOGOS_TRY(pol.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
    t->policies.insert(at, std::move(pol));
    catalog_->version++;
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
    catalog_->version++;
    return {};
}

Expected<void> Storage::replace_policy(std::string_view key, std::string_view name, Policy pol)
{
    auto& m = *impl_;
    auto it = m.cat().tables.find(key);
    if (it == m.cat().tables.end()) return make_error(ErrorCode::NOT_FOUND, "no table {}", key);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second->oid)));
    auto t = m.wtable(key);
    auto f = std::ranges::find(t->policies, name, &Policy::name);
    if (f == t->policies.end()) return make_error(ErrorCode::NOT_FOUND, "no policy {} of {}", name, key);
    // M3 Q8: its texts its tree's.
    if (!pol.def) return sql_error("XX000", std::format("policy {}: no tree of its expressions", pol.name));
    LOGOS_TRY_VOID(reprint_policy(pol, *t, m.cat()));
    LOGOS_TRY(auto o, m.policy_doc(t->schema, t->oid, pol, policy_sql(pol)));
    o.pg_oid = catalog().pg_oid(f->oid);
    LOGOS_TRY_VOID(m.remove_object(f->oid));
    t->policies.erase(f);
    LOGOS_TRY(pol.oid, m.add_object(o));
    auto at = std::ranges::lower_bound(t->policies, pol.name, {}, &Policy::name);
    t->policies.insert(at, std::move(pol));
    catalog_->version++;
    return {};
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
    catalog_->version++;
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
    LOGOS_TRY(auto refs, depending(oid));
    for (uint64_t ref: refs) {
        for (const auto& [n, v]: m.cat().views) {
            if (v.oid == ref) r.emplace_back(n, v.oid);
        }
        for (const auto& [n, t]: m.cat().tables) {   // G11: materialized views
            if (t->oid == ref && t->matview()) r.emplace_back(n, t->oid);
        }
    }
    return r;
}

Expected<std::vector<uint64_t>> Storage::depending(uint64_t oid) const
{
    auto& m = *impl_;
    const Value key = Value::of_int(TypeId::int8, int64_t(oid));
    LOGOS_TRY(auto refs, m.ids(*m.depends, std::span<const Value>(&key, 1)));   // (a temporary function's: a table's trigger)
    // The session's temporary objects may name it (SS-2: their entries are the session store's).
    if (m.ts()) {
        LOGOS_TRY(auto oc, m.objs(TempBase));
        LOGOS_TRY(auto more, m.ids(*oc.depends, std::span<const Value>(&key, 1)));
        refs.insert(refs.end(), more.begin(), more.end());
    }
    return std::vector<uint64_t>(refs.begin(), refs.end());
}

Expected<void> Storage::make_member()
{
    auto& m = *impl_;
    if (!m.sh->oltp || m.copied()) return make_error(ErrorCode::INVALID_ARGUMENT, "{}: only an OLTP store has copies on other servers", m.sh->path);
    LOGOS_TRY_VOID(begin());
    auto r = [&]() -> Expected<void> {
        LOGOS_TRY_VOID(writing());
        LOGOS_TRY_VOID(catch_as_error([&]{
            m.names.reset();
            m.depends.reset();
            m.owriter->drop_ctr(ctr_id(NamesCtr));
            m.owriter->drop_ctr(ctr_id(DependsCtr));
            memoria::create(m.wsnp_of(NamesCtr), Names(WritKey::of<Varchar>(), WritDoc()), ctr_id(NamesCtr));
            memoria::create(m.wsnp_of(DependsCtr), Depends(), ctr_id(DependsCtr));
            m.find_catalog();
        }));
        std::vector<std::pair<uint64_t, ObjDoc>> all;
        Expected<void> bad = {};
        LOGOS_TRY_VOID(catch_as_error([&]{
            m.objects->scan(1, [&](uint64_t rid, std::span<const uint8_t> row) {
                auto o = Impl::decode(row);
                if (!o) bad = std::unexpected(std::move(o.error()));
                else all.emplace_back(rid, std::move(*o));
                return bool(bad);
            });
        }));
        LOGOS_TRY_VOID(std::move(bad));
        for (const auto& [rid, o]: all) { LOGOS_TRY_VOID(m.put_derived(rid, nullptr, &o)); }
        return m.owriter->set_place({});
    }();
    if (!r) {
        (void)rollback();
        return r;
    }
    mark_written();
    return commit();
}

Expected<std::string> Storage::Impl::derived_diff(bool tmp)
{
    LOGOS_TRY(auto c, objs(tmp ? TempBase : 0));
    LOGOS_TRY(const uint64_t n, catch_as_error([&]{ return uint64_t(c.objects->size()); }));
    derived_due[tmp] += DerivedChecked;
    if (derived_due[tmp] < n) return std::string();
    derived_due[tmp] = 0;

    std::string diff;
    std::set<std::string> want;
    std::set<uint64_t> there;
    std::map<uint64_t, uint64_t> referred;   // an object: one that refers to it
    Expected<void> bad = {};
    auto one = [&](uint64_t rid, std::span<const uint8_t> row) -> Expected<void> {
        const uint64_t oid = tmp ? rid + TempBase : rid;
        LOGOS_TRY(const auto o, decode(row));
        there.insert(oid);
        for (const auto* refs: {&o.refs, &o.names}) {
            for (uint64_t r: *refs) {
                referred.emplace(r, oid);
                LOGOS_TRY(const auto k, dep_key(r, oid));
                want.emplace(bytes_of(k));
            }
        }
        const auto name = name_key(o.schema, name_class(o.kind), o.name);
        LOGOS_TRY(const auto k, key(name));
        LOGOS_TRY(const auto d, writ_find(*c.names, k.view()));
        const uint64_t at = d ? uint64_t(lw::Object(d->root_object().as_map().get("oid"), nullptr).as_i64().value_or(0)) : 0;
        if (at != oid) diff = std::format("RD2: the name of {} {} \"{}\" leads to {}", o.kind, oid, o.name, at);
        return {};
    };
    LOGOS_TRY_VOID(catch_as_error([&]{
        c.objects->scan(1, [&](uint64_t rid, std::span<const uint8_t> row) {
            bad = one(rid, row);
            return bad && diff.empty();
        });
    }));
    LOGOS_TRY_VOID(std::move(bad));
    if (!diff.empty()) return diff;
    LOGOS_TRY(const uint64_t names_n, catch_as_error([&]{ return uint64_t(c.names->size()); }));
    if (names_n != n) return std::format("RD2: {} names of {} objects", names_n, n);
    for (const auto& [r, by]: referred) {
        if (temp_id(r) == tmp && !there.contains(r)) return std::format("RD2: {} refers to {}, which is not there", by, r);
    }

    std::set<std::string> have;
    LOGOS_TRY_VOID(catch_as_error([&]{
        for (auto cur = ctr::cursor(*c.depends, 0); cur; cur.advance()) have.emplace(bytes_of(cur.key()));
    }));
    auto shown = [](const std::string& k) {
        const auto on = dense::key_int(k, 0);
        const auto by = dense::key_rid(k, dense::key_column_size(k, 0));
        return std::format("of {} on {}", by.value_or(0), on.value_or(0));
    };
    for (const auto& k: want) {
        if (!have.contains(k)) return std::format("RD2: Depends lacks the key {}", shown(k));
    }
    for (const auto& k: have) {
        if (!want.contains(k)) return std::format("RD2: Depends keeps the key {}", shown(k));
    }
    return std::string();
}
namespace storage_impl {

void table_refs_of_expr(ExprRef e, std::vector<RangeRef>& out, std::vector<std::string>& ctes);

void table_refs_of_window(WindowRef w, std::vector<RangeRef>& out, std::vector<std::string>& ctes)
{
    for (ExprRef x: w.partition()) {
        if (x) table_refs_of_expr(x, out, ctes);
    }
    for (const SortRef o: w.order()) {
        if (o.expr()) table_refs_of_expr(o.expr(), out, ctes);
    }
    for (const WindowRef::Bound& b: {w.start(), w.end()}) {
        if (b.n) table_refs_of_expr(b.n, out, ctes);
    }
}

void table_refs_of_expr(ExprRef e, std::vector<RangeRef>& out, std::vector<std::string>& ctes)
{
    if (e.query()) table_refs_of(e.query(), out, ctes);
    for (const auto& a: e.args()) {
        if (a) table_refs_of_expr(a, out, ctes);
    }
    if (e.else_()) table_refs_of_expr(e.else_(), out, ctes);
    // A window's, an aggregate's FILTER and ORDER BY (Q-R37: their subqueries
    // were no dependencies, a renamed table's view read another of its name).
    if (const WindowRef w = e.over()) table_refs_of_window(w, out, ctes);
    if (e.filter()) table_refs_of_expr(e.filter(), out, ctes);
    for (const SortRef o: e.agg_order()) {
        if (o.expr()) table_refs_of_expr(o.expr(), out, ctes);
    }
}

void table_refs_of_ref(RangeRef t, std::vector<RangeRef>& out, std::vector<std::string>& ctes)
{
    if (t.kind() == ast::TableRef::K::table) out.push_back(t);
    if (t.query()) table_refs_of(t.query(), out, ctes);
    for (const auto& in: t.program_inputs()) table_refs_of(in.query, out, ctes);   // a Datalog program's .tables (V-a)
    if (t.left()) table_refs_of_ref(t.left(), out, ctes);
    if (t.right()) table_refs_of_ref(t.right(), out, ctes);
    if (t.on()) table_refs_of_expr(t.on(), out, ctes);
    for (ExprRef a: t.args()) {   // a function's arguments (Q-R37)
        if (a) table_refs_of_expr(a, out, ctes);
    }
    if (const auto jt = t.jtable()) {
        for (const ExprRef x: {*jt->context, *jt->path}) {
            if (x) table_refs_of_expr(x, out, ctes);
        }
        for (const auto& x: jt->passing) {
            if (x) table_refs_of_expr(*x, out, ctes);
        }
    }
}

void table_refs_of(QueryRef q, std::vector<RangeRef>& out, std::vector<std::string>& ctes)
{
    if (q.left()) table_refs_of(q.left(), out, ctes);
    if (q.right()) table_refs_of(q.right(), out, ctes);
    for (const CteRef c: q.with()) {
        ctes.emplace_back(c.name());
        table_refs_of(c.query(), out, ctes);
    }
    for (const auto row: q.values()) {
        for (ExprRef e: row) table_refs_of_expr(e, out, ctes);
    }
    for (const ItemRef it: q.items()) {
        if (it.expr()) table_refs_of_expr(it.expr(), out, ctes);
    }
    for (const RangeRef t: q.from()) table_refs_of_ref(t, out, ctes);
    for (const ExprRef e: {q.where(), q.having()}) {
        if (e) table_refs_of_expr(e, out, ctes);
    }
    for (ExprRef g: q.group()) table_refs_of_expr(g, out, ctes);
    for (const WindowRef w: q.windows()) table_refs_of_window(w, out, ctes);
    // DISTINCT ON, ORDER BY, LIMIT, OFFSET (Q-R37: not dependencies).
    for (ExprRef d: q.distinct_on()) {
        if (d) table_refs_of_expr(d, out, ctes);
    }
    for (const SortRef o: q.order()) {
        if (o.expr()) table_refs_of_expr(o.expr(), out, ctes);
    }
    for (const ExprRef e: {q.limit(), q.offset()}) {
        if (e) table_refs_of_expr(e, out, ctes);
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

std::vector<std::pair<std::string, std::string>> query_relations(QueryRef q)
{
    std::vector<RangeRef> refs;
    std::vector<std::string> ctes;
    table_refs_of(q, refs, ctes);
    std::vector<std::pair<std::string, std::string>> r;
    for (const RangeRef t: refs) {
        if (t.schema().empty() && std::ranges::find(ctes, t.name()) != ctes.end()) continue;
        r.emplace_back(t.schema(), t.name());
    }
    return r;
}











Expected<void> Storage::create_schema(std::string_view name)
{
    auto& m = *impl_;
    // The session's temporary schema is the session store's (SS-2).
    const bool tmp = m.temp && name == m.temp->name;
    LOGOS_TRY_VOID(m.write_on(tmp));
    LOGOS_TRY(auto oid, m.add_object(ObjDoc{.kind = "schema", .name = std::string(name), .refs = {DatabaseOid}}, tmp));
    m.wcat().schemas.emplace(std::string(name), oid);
    catalog_->version++;
    return {};
}

Expected<void> Storage::drop_schema(std::string_view name)
{
    auto& m = *impl_;
    auto it = m.wcat().schemas.find(name);
    LOGOS_TRY_VOID(m.write_on(temp_id(it->second)));
    LOGOS_TRY_VOID(m.remove_object(it->second));
    m.wcat().schemas.erase(it);
    catalog_->version++;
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
    const bool clean = catalog_->version == m.committed_version;
    catalog_->version++;
    if (clean) m.committed_version = catalog_->version;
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
    const bool clean = catalog_->version == m.committed_version;
    if (!explicit_ && !m.draft_) m.restore_committed();
    catalog_->version++;
    if (clean) m.committed_version = catalog_->version;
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
    const auto before = storage_impl::defs_before(m.cat());   // S4b: its ::regclass constants'
    const std::string from_key(key);
    const std::string dest(to);
    const std::string dest_key = rel_key(schema, dest);

    // Its document and its name.
    LOGOS_TRY(auto o, m.object(oid));
    const std::string from = o.name;
    o.name = dest;
    LOGOS_TRY_VOID(m.save(oid, o));

    // The engine's catalog.
    if (auto t = m.wcat().tables.find(from_key); t != m.wcat().tables.end()) {
        auto tp = std::make_shared<Table>(*t->second);   // the version's is not changed
        m.wcat().tables.erase(t);
        tp->name = dest;
        m.wcat().tables.emplace(dest_key, tp);
        for (auto& [n, ix]: m.wcat().indexes) {
            if (ix.table == from_key) ix.table = dest_key;
        }
        LOGOS_TRY_VOID(m.rename_rowtype(*tp));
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

    // Its readers' trees name it by its RID (M3).
    LOGOS_TRY_VOID(storage_impl::reread_dependents(m, before));   // S4b
    catalog_->version++;
    return {};
}

Expected<void> Storage::Impl::rename_rowtype(const Table& t)
{
    std::string schema_of_t;
    for (const auto& [n, o]: cat().schemas) {
        if (o == t.schema) schema_of_t = n;
    }
    const std::string now = rowtype_name(schema_of_t, t.name);
    for (auto& [rid, fp]: wcat().functions) {
        if (!std::ranges::contains(fp->rowtypes(), t.oid)) continue;
        auto nf = std::make_shared<Function>(*fp);
        for (auto& a: nf->args) {
            if (a.rowtype == t.oid) a.type_name = now;
        }
        if (nf->ret_rowtype == t.oid) nf->ret_name = now;
        std::string schema;
        for (const auto& [n, o]: cat().schemas) {
            if (o == nf->schema) schema = n;
        }
        nf->sql = function_sql(*nf, schema);
        LOGOS_TRY_VOID(write_on(temp_id(rid)));
        LOGOS_TRY(auto o, object(rid));
        o.name = function_identity(*nf);
        o.sql = nf->sql;
        LOGOS_TRY_VOID(save(rid, o));
        fp = std::move(nf);
    }
    return {};
}

Expected<void> Storage::create_view(View v)
{
    auto& m = *impl_;
    LOGOS_TRY_VOID(m.write_on(temp_id(v.schema)));
    ObjDoc o{.kind = "view", .name = v.name, .schema = v.schema, .refs = {v.schema}};
    // M3 Q8: it keeps the text its tree prints, and depends on its tree's relations.
    if (!v.def) return sql_error("XX000", std::format("view {}: no tree of its query", v.name));
    LOGOS_TRY(v.def_text, printed_query(*v.def, m.cat()));
    LOGOS_TRY(auto sql, with_query_text(v.sql, v.def_text, std::format("view {}", v.name)));
    LOGOS_TRY(auto rels, tree_relations(*v.def, m.cat(), 0));
    for (uint64_t r: rels) o.refs.push_back(r);
    v.sql = o.sql = sql;
    LOGOS_TRY(v.query, stored_query(*v.def, m.cat()));   // S9: its calls by RID, as a load has it
    LOGOS_TRY(o.def, storage_impl::copy_def(*v.def));
    LOGOS_TRY(v.oid, m.add_object(o));
    m.wcat().views.emplace(rel_key(v.schema, v.name), std::move(v));
    catalog_->version++;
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
    if (stmts.size() != 1 || !(stmts[0]->kind == SK::create_table && CreateTableRef(*stmts[0]).has_part_bound())) return sql_error("XX000", "a partition's SQL does not parse");
    std::shared_ptr<Table> parent;
    for (const auto& [k, x]: m.wcat().tables) {
        if (x->oid == it->second->part_parent) parent = x;
    }
    if (!parent) return sql_error("XX000", std::format("partition \"{}\": no parent", it->second->name));
    LOGOS_TRY(auto nt, partition_table_of(*parent, stmts[0], nullptr));
    Impl::keep_partition_state(*nt, *it->second);
    nt->sql = std::move(sql);
    return redefine(key, std::move(nt));
}

Expected<void> Storage::refresh_partitions(uint64_t oid, const ColumnRename* renamed)
{
    auto& m = *impl_;
    std::shared_ptr<Table> parent;
    std::vector<std::string> kids;
    for (const auto& [k, x]: m.wcat().tables) {
        if (x->oid == oid) parent = x;
        if (x->part_parent == oid) kids.push_back(k);
    }
    if (!parent) return {};
    auto schema_named = [&](uint64_t oid) {
        for (const auto& [n, sc]: m.wcat().schemas) {
            if (sc == oid) return n;
        }
        return std::string("public");
    };
    for (const auto& k: kids) {
        auto old = m.wcat().tables.at(k);
        if (renamed) {
            auto n = std::make_shared<Table>(*old);
            rename_table_column(*n, *renamed);
            old = std::move(n);
        }
        // S4d: its SQL from its table (its own options with the names now), not the text it had.
        std::string sql = ddl_impl::partition_sql(*old, schema_named(old->schema), *parent, schema_named(parent->schema));
        LOGOS_TRY(auto stmts, parse_sql(sql));
        if (stmts.size() != 1 || !(stmts[0]->kind == SK::create_table && CreateTableRef(*stmts[0]).has_part_bound())) return sql_error("XX000", std::format("partition \"{}\": its SQL does not parse", old->name));
        LOGOS_TRY(auto nt, partition_table_of(*parent, stmts[0], nullptr));
        Impl::keep_partition_state(*nt, *old);
        nt->sql = std::move(sql);
        LOGOS_TRY_VOID(redefine(k, std::move(nt), true, renamed));
    }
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
    o.refs = {v.schema};
    // M3 Q8: as create_view's.
    if (!v.def) return sql_error("XX000", std::format("view {}: no tree of its query", v.name));
    LOGOS_TRY(auto text, printed_query(*v.def, m.cat()));
    LOGOS_TRY(auto sql, with_query_text(v.sql, text, std::format("view {}", v.name)));
    LOGOS_TRY(auto rels, tree_relations(*v.def, m.cat(), oid));
    for (uint64_t r: rels) o.refs.push_back(r);
    LOGOS_TRY(auto query, stored_query(*v.def, m.cat()));   // S9
    o.sql = sql;
    LOGOS_TRY(o.def, storage_impl::copy_def(*v.def));   // M3 Q3
    LOGOS_TRY_VOID(m.save(oid, o));
    View& w = it->second;
    w.cols = std::move(v.cols);
    w.sql = sql;
    w.query = std::move(query);
    w.options = std::move(v.options);   // H-R5
    w.def = std::move(v.def);
    w.def_text = std::move(text);
    catalog_->version++;
    return {};
}

Expected<void> Storage::rename_constraint_uses(uint64_t rel, std::string_view name, std::string_view now)
{
    auto& m = *impl_;
    LOGOS_TRY(const auto by, depending(rel));
    bool any = false;
    for (const uint64_t rid: by) {
        const auto it = m.cat().functions.find(rid);
        if (it == m.cat().functions.end() || !it->second->def) continue;
        LOGOS_TRY(auto d, storage_impl::copy_def(*it->second->def));
        LOGOS_TRY(const bool uses, l3::rename_constraint(d, m.cat(), rel, name, now));
        if (!uses) continue;
        LOGOS_TRY_VOID(m.write_on(temp_id(rid)));
        LOGOS_TRY(auto o, m.object(rid));
        LOGOS_TRY(o.def, storage_impl::copy_def(d));
        LOGOS_TRY_VOID(m.save(rid, o));
        auto nf = std::make_shared<Function>(*it->second);
        nf->def = std::make_shared<const lw::WritCtr>(std::move(d));
        m.wcat().functions[rid] = std::move(nf);
        any = true;
    }
    return any ? reread_views() : Expected<void>{};
}

Expected<void> Storage::rename_field_uses(uint64_t rid, std::string_view name, std::string_view now)
{
    auto& m = *impl_;
    LOGOS_TRY(const auto by, depending(rid));
    const std::set<uint64_t> uses(by.begin(), by.end());
    // The trees of expressions made from them, renamed, and read back.
    auto before = storage_impl::defs_before(m.cat(), &uses);
    const auto rename_all = [&](auto& xs) -> Expected<void> {
        for (auto& x: xs) { LOGOS_TRY_VOID(l3::rename_field(x.def, rid, name, now)); }
        return {};
    };
    LOGOS_TRY_VOID(rename_all(before.tables));
    LOGOS_TRY_VOID(rename_all(before.indexes));
    LOGOS_TRY_VOID(rename_all(before.domains));
    LOGOS_TRY_VOID(rename_all(before.whens));
    LOGOS_TRY_VOID(rename_all(before.functions));
    // The queries' trees, which are kept: null, it does not name the field.
    using Def = std::shared_ptr<const lw::WritCtr>;
    const auto renamed = [&](uint64_t oid, const Def& def, lw::WritCtr ObjDoc::* at) -> Expected<Def> {
        if (!def || !uses.contains(oid)) return Def{};
        LOGOS_TRY(auto d, storage_impl::copy_def(*def));
        LOGOS_TRY(const bool any, l3::rename_field(d, rid, name, now));
        if (!any) return Def{};
        LOGOS_TRY_VOID(m.write_on(temp_id(oid)));
        LOGOS_TRY(auto o, m.object(oid));
        LOGOS_TRY(o.*at, storage_impl::copy_def(d));
        LOGOS_TRY_VOID(m.save(oid, o));
        return std::make_shared<const lw::WritCtr>(std::move(d));
    };
    auto& c = m.wcat();
    for (auto& [k, v]: c.views) {
        LOGOS_TRY(auto def, renamed(v.oid, v.def, &ObjDoc::def));
        if (def) v.def = std::move(def);
    }
    for (auto& [k, tp]: c.tables) {
        LOGOS_TRY(auto mv, renamed(tp->oid, tp->mv_def, &ObjDoc::mvdef));
        std::vector<std::pair<size_t, Def>> policies;
        for (size_t i = 0; i < tp->policies.size(); i++) {
            LOGOS_TRY(auto def, renamed(tp->policies[i].oid, tp->policies[i].def, &ObjDoc::def));
            if (def) policies.emplace_back(i, std::move(def));
        }
        if (!mv && policies.empty()) continue;
        auto nt = std::make_shared<Table>(*tp);
        if (mv) nt->mv_def = std::move(mv);
        for (auto& [i, def]: policies) nt->policies[i].def = std::move(def);
        tp = std::move(nt);
    }
    for (auto& [oid, fp]: c.functions) {
        LOGOS_TRY(auto def, renamed(oid, fp->def, &ObjDoc::def));
        if (!def) continue;
        auto nf = std::make_shared<Function>(*fp);
        nf->def = std::move(def);
        fp = std::move(nf);
    }
    LOGOS_TRY_VOID(storage_impl::reread_dependents(m, before));
    catalog_->version++;
    return {};
}

Expected<void> Storage::reread_row(uint64_t rid)
{
    LOGOS_TRY(const auto by, depending(rid));
    if (by.empty()) return {};
    const std::set<uint64_t> uses(by.begin(), by.end());
    LOGOS_TRY_VOID(storage_impl::reread_views(*impl_, &uses));
    catalog_->version++;
    return {};
}

Expected<void> Storage::reread_views()
{
    LOGOS_TRY_VOID(storage_impl::reread_views(*impl_));
    catalog_->version++;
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
    catalog_->version++;
    return {};
}

Expected<std::optional<std::pair<std::string, std::string>>> Storage::temp_relation_read(const std::string& sql) const
{
    auto& m = *impl_;
    std::optional<std::pair<std::string, std::string>> r;
    if (!m.temp || m.temp->name.empty()) return r;
    const auto tmp = catalog().schema_oid(m.temp->name);
    if (!tmp) return r;
    LOGOS_TRY(auto stmts, parse_sql(sql));
    if (stmts.size() != 1 || !statement_query(*stmts[0])) return r;
    std::vector<RangeRef> refs;
    std::vector<std::string> ctes;
    table_refs_of(statement_query(*stmts[0]), refs, ctes);
    for (const RangeRef t: refs) {
        if (t.schema().empty() && std::ranges::find(ctes, t.name()) != ctes.end()) continue;   // a CTE's name there
        const auto key = catalog().resolve(t.schema(), t.name());
        if (!key.empty() && key_schema(key) == *tmp) return std::pair{std::string(m.cat().views.contains(key) ? "view" : "table"), std::string(t.name())};
    }
    return r;
}

}   // namespace memoria::sql

