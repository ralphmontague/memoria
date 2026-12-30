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

// The session (docs/sql-architecture-design.md, M1): what depends on what, and what a DROP
// takes with it (docs/sql-stored-expressions-design.md, S9b).

#include "internal.hpp"
#include "../ir/l2_write.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {

namespace {

using K = DepObject::K;

// PostgreSQL's findDependentObjects: from the objects named, what depends on each by the
// catalog's Depends keys (Storage::depending), the latest made first, each object after
// all that depends on it.
class DependencyWalk {
public:
    explicit DependencyWalk(Storage& st): st_{st}, c_{st.catalog().contents()}
    {
        for (const auto& t: c_.tables) {
            tables_.emplace(t->oid, t);
            if (t->part_parent) partitions_[t->part_parent].push_back(t->oid);
            for (const auto& tr: t->triggers) triggers_.emplace(tr.oid, std::pair(t->oid, tr.name));
            for (const auto& pol: t->policies) policies_.emplace(pol.oid, std::pair(t->oid, pol.name));
        }
        for (const auto* v: c_.views) {
            views_.emplace(v->oid, v);
            for (const auto& tr: v->triggers) triggers_.emplace(tr.oid, std::pair(v->oid, tr.name));
        }
        for (const auto* ix: c_.indexes) indexes_.emplace(ix->oid, ix);
        for (const auto& f: c_.functions) functions_.emplace(f->oid, f);
        for (const auto& u: st.catalog().user_types()) types_.emplace(u->oid, u);
        for (const auto& q: c_.sequences) {
            sequences_.emplace(q->oid, q);
            if (q->owner) owned_[q->owner].push_back(q);
        }
    }

    Expected<std::vector<Dependent>> run(const std::vector<DepObject>& roots)
    {
        for (const auto& r: roots) {
            LOGOS_TRY_VOID(visit(r, false, {}));
            state_.at(r).root = true;
        }
        std::vector<Dependent> out;
        for (const auto& o: order_) {
            auto& s = state_.at(o);
            out.push_back(Dependent{o, s.root, s.automatic || part_of_gone(o), shown(o), s.on});
        }
        return out;
    }

    // S13: what names the object itself, by age (PostgreSQL's order of a scan of pg_depend).
    Expected<std::vector<Dependent>> users(const DepObject& o)
    {
        LOGOS_TRY(auto next, direct(o));
        std::ranges::stable_sort(next, {}, [](const Edge& e) { return std::pair(e.oid, e.sub); });
        std::vector<Dependent> out;
        const auto me = next.empty() ? std::string() : shown(o);
        for (const auto& e: next) {
            if (!e.automatic) out.push_back(Dependent{e.it, false, false, shown(e.it), me});
        }
        return out;
    }

    std::string shown(const DepObject& o) const
    {
        const auto& c = st_.catalog();
        switch (o.kind) {
            case K::schema: return "schema " + sql_ident(c.schema_name(o.rid));
            case K::relation: case K::sequence: return described(st_, relation_key(o.rid));
            case K::index: {
                auto it = indexes_.find(o.rid);
                return it == indexes_.end() ? "index" : "index " + shown_rel(st_, rel_key(it->second->schema, it->second->name), it->second->name);
            }
            case K::function: {
                // PostgreSQL's getObjectDescription: a procedure is a function too.
                auto r = fn_object_shown(st_, *functions_.at(o.rid));
                return r.starts_with("procedure ") ? "function " + r.substr(10) : r;
            }
            case K::type: return "type " + type_name(o.rid);
            case K::array_type: return "type " + type_name(o.rid) + "[]";
            case K::row_type: {
                const auto d = described(st_, relation_key(o.rid));
                return "type " + d.substr(d.rfind("view ", 0) == 0 ? 5 : d.starts_with("materialized view ") ? 18 : d.find(' ') + 1);
            }
            case K::trigger: return std::format("trigger {} on {}", o.name, described(st_, relation_key(o.rid)));
            case K::policy: return std::format("policy {} on {}", o.name, described(st_, relation_key(o.rid)));
            case K::default_: return std::format("default value for column {} of {}", o.name, described(st_, relation_key(o.rid)));
            case K::column: return std::format("column {} of {}", o.name, described(st_, relation_key(o.rid)));
            case K::check: case K::fkey: case K::key: return std::format("constraint {} on {}", o.name, described(st_, relation_key(o.rid)));
            case K::domain_check: return "constraint " + o.name;
            case K::attribute: return std::format("column {} of composite type {}", o.name, type_name(o.rid));
        }
        return {};
    }

    // Q-L5, under check_resolutions: the objects a definition's tree names have it among
    // their Depends keys, no others; and a definition calls the function `fn` as bound
    // exactly when its tree names it (or a view that does, which binding it binds).
    Expected<void> check(const std::vector<DepObject>& roots)
    {
        for (const auto& r: roots) {
            if (r.kind != K::function && r.kind != K::sequence && r.kind != K::relation) continue;
            LOGOS_TRY(auto by, st_.depending(r.rid));
            const std::set<uint64_t> keys(by.begin(), by.end());
            LOGOS_TRY_VOID(each_definition([&](uint64_t rid, const std::string& what, const std::vector<uint64_t>& names, const auto&) -> Expected<void> {
                if (rid == r.rid || !std::ranges::binary_search(names, r.rid) || keys.contains(rid)) return {};
                return sql_error("XX000", std::format("S9: {} names {}, its Depends keys do not", what, shown(r)));
            }));
            if (r.kind != K::function) continue;
            LOGOS_TRY_VOID(each_definition([&](uint64_t rid, const std::string& what, const std::vector<uint64_t>& names, const auto& bind) -> Expected<void> {
                if (rid == r.rid || !bind) return {};
                TextPool pool;
                std::vector<SqlType> pts;
                Binder b(st_, pool, pts);
                std::vector<uint64_t> used;
                b.used_fns = &used;
                bind(b);
                const bool by_binding = std::ranges::find(used, r.rid) != used.end();
                std::set<uint64_t> seen;
                const bool by_tree = names_through(names, r.rid, seen);
                if (by_tree == by_binding) return {};
                return sql_error("XX000", std::format("M3 Q6: {}'s tree {} {}, its binding {}", what, by_tree ? "names" : "does not name", shown(r),
                                                      by_binding ? "calls it" : "does not"));
            }));
        }
        return {};
    }

private:
    bool names_through(const std::vector<uint64_t>& names, uint64_t x, std::set<uint64_t>& seen) const
    {
        for (uint64_t n: names) {
            if (n == x) return true;
            auto v = views_.find(n);
            if (v == views_.end() || !seen.insert(n).second) continue;
            if (names_through(l3::named_objects(*v->second->def), x, seen)) return true;
        }
        return false;
    }

    // f(the object's RID, what it is, what its tree names, its binding (null: not bound)).
    template <typename F>
    Expected<void> each_definition(F&& f) const
    {
        using Bind = std::function<void (Binder&)>;
        const Bind none;
        auto over = [&](ExprRef e, const Table* t) -> Expected<std::vector<uint64_t>> {
            l3::Scope s;
            s.table = t;
            s.domain = !t;
            s.cat = &st_.catalog().cat();
            return l3::named_objects(e, s);
        };
        for (const auto& [rid, v]: views_) {
            LOGOS_TRY_VOID(f(rid, "view " + v->name, l3::named_objects(*v->def), Bind([&](Binder& b) { (void)b.bind_query(*v->query); })));
        }
        for (const auto& [rid, fn]: functions_) {
            if (fn->def) { LOGOS_TRY_VOID(f(rid, "function " + fn->name, l3::named_objects(*fn->def), none)); }
        }
        for (const auto& [rid, t]: tables_) {
            const Table* tp = t.get();
            if (t->matview()) { LOGOS_TRY_VOID(f(rid, "materialized view " + t->name, l3::named_objects(*t->mv_def), none)); }
            for (const auto& c: t->cols) {
                if (!c.default_) continue;
                LOGOS_TRY(auto names, over(*c.default_, tp));
                LOGOS_TRY_VOID(f(rid, std::format("{}'s default of {}", c.name, t->name), names, Bind([&](Binder& b) { (void)b.bind_scalar(*c.default_); })));
            }
            for (const auto& k: t->checks) {
                if (!k.expr) continue;
                LOGOS_TRY(auto names, over(*k.expr, tp));
                LOGOS_TRY_VOID(f(rid, std::format("constraint {} of {}", k.name, t->name), names,
                                 Bind([&](Binder& b) { (void)b.bind_over_table(*k.expr, *tp, tp->name); })));
            }
            for (const auto& pol: t->policies) {
                LOGOS_TRY_VOID(f(pol.oid, "policy " + pol.name, l3::named_objects(*pol.def), Bind([&](Binder& b) {
                    if (pol.using_expr) (void)b.bind_policy_expr(*pol.using_expr, *tp);
                    if (pol.check_expr) (void)b.bind_policy_expr(*pol.check_expr, *tp);
                })));
            }
        }
        for (const auto& [rid, u]: types_) {
            if (u->default_) {
                LOGOS_TRY(auto names, over(*u->default_, nullptr));
                LOGOS_TRY_VOID(f(rid, "domain " + u->name, names, Bind([&](Binder& b) { (void)b.bind_scalar(*u->default_); })));
            }
        }
        for (const auto& [rid, ix]: indexes_) {
            auto t = st_.catalog().table(ix->table);
            if (!t) continue;
            auto one = [&](const ExprH& e) -> Expected<void> {
                LOGOS_TRY(auto names, over(*e, t.get()));
                return f(rid, "index " + ix->name, names, Bind([&](Binder& b) { (void)b.bind_over_table(*e, *t, t->name); }));
            };
            for (const auto& e: ix->exprs) {
                if (e) { LOGOS_TRY_VOID(one(e)); }
            }
            if (ix->where) { LOGOS_TRY_VOID(one(ix->where)); }
        }
        return {};
    }

    struct Edge {
        DepObject it;
        uint32_t oid{};       // its PostgreSQL OID, a column's its table's
        uint32_t sub{};       // a column's attnum
        bool automatic{};     // goes with what it depends on, unnamed (PostgreSQL's DEPENDENCY_AUTO, _INTERNAL)
    };
    struct State {
        bool root{}, automatic{};
        std::string on;       // what it was found by
    };

    Expected<void> visit(const DepObject& o, bool automatic, const std::string& on)
    {
        if (auto it = state_.find(o); it != state_.end()) {
            it->second.automatic = it->second.automatic || automatic;
            return {};
        }
        state_.emplace(o, State{false, automatic, on});
        LOGOS_TRY(auto next, direct(o));
        std::ranges::stable_sort(next, [](const Edge& a, const Edge& b) { return a.oid != b.oid ? a.oid > b.oid : a.sub < b.sub; });
        const auto me = next.empty() ? std::string() : shown(o);
        for (const auto& e: next) { LOGOS_TRY_VOID(visit(e.it, e.automatic, me)); }
        order_.push_back(o);
        return {};
    }

    uint32_t pg(uint64_t rid) const { return st_.catalog().pg_oid(rid); }
    uint32_t key(uint64_t rid, char kind, std::string_view name = {}) const { return st_.catalog().key_pg_oid(rid, kind, name); }

    std::string relation_key(uint64_t rid) const
    {
        if (auto t = tables_.find(rid); t != tables_.end()) return rel_key(t->second->schema, t->second->name);
        if (auto v = views_.find(rid); v != views_.end()) return rel_key(v->second->schema, v->second->name);
        if (auto q = sequences_.find(rid); q != sequences_.end()) return rel_key(q->second->schema, q->second->name);
        return {};
    }

    std::string type_name(uint64_t rid) const
    {
        auto it = types_.find(rid);
        if (it == types_.end()) return {};
        const auto schema = st_.catalog().schema_name(it->second->schema);
        const auto& path = st_.catalog().search_path();
        const auto name = sql_ident(it->second->name);
        return std::ranges::find(path, schema) != path.end() || SessionCatalog::is_temp_schema(schema) ? name : sql_ident(schema) + "." + name;
    }

    // An object that is a part of one that goes whole goes with it, unnamed: a table's
    // defaults, constraints, indexes, triggers and policies, a domain's constraints; a
    // column's default.
    bool part_of_gone(const DepObject& o) const
    {
        auto whole = [&](uint64_t rid) { return state_.contains(DepObject{K::relation, rid, {}}); };
        switch (o.kind) {
            case K::trigger: case K::policy: case K::check: case K::fkey: case K::column: case K::key: return whole(o.rid);
            case K::default_: return whole(o.rid) || state_.contains(DepObject{K::column, o.rid, o.name});
            case K::domain_check: case K::attribute: return state_.contains(DepObject{K::type, o.rid, {}});
            case K::index: {
                auto it = indexes_.find(o.rid);
                auto t = it == indexes_.end() ? nullptr : st_.catalog().table(it->second->table);
                return t && whole(t->oid);
            }
            default: return false;
        }
    }

    // Whether the expression over t names the object x; `part` (S11): its column or its field.
    Expected<bool> names(ExprRef e, uint64_t x, const Table* t, const l3::Ref* part, bool trigger = false) const
    {
        l3::Scope s;
        s.table = t;
        s.domain = !t;
        s.trigger = trigger;
        s.cat = &st_.catalog().cat();
        if (part) {
            LOGOS_TRY(auto refs, l3::refs_of(e, s));
            return std::ranges::find(refs, *part) != refs.end();
        }
        LOGOS_TRY(auto r, l3::named_objects(e, s));
        return std::ranges::binary_search(r, x);
    }

    // What of the object r names x, or `part` of it (S11: a table's column, a composite type's field): r is one whose
    // trees or references have x.
    Expected<void> named_by(uint64_t r, uint64_t x, std::vector<Edge>& out, const l3::Ref* part = nullptr)
    {
        if (r == x) return {};
        if (auto it = tables_.find(r); it != tables_.end()) {
            const auto& t = *it->second;
            if (t.matview()) {
                if (part) {
                    LOGOS_TRY(const bool uses, reads(*t.mv_def, l3::DefKind::query, nullptr, *part));
                    if (!uses) return {};
                }
                out.push_back({{K::relation, r, {}}, pg(r)});
                return {};
            }
            for (size_t i = 0; i < t.cols.size(); i++) {
                const auto& c = t.cols[i];
                if (c.generated) {
                    LOGOS_TRY(bool uses, names(*c.generated, x, &t, part));
                    // (PostgreSQL's dependency is the expression's, a part of the column: its OID.)
                    if (uses) out.push_back({{K::column, r, c.name}, key(r, 'd', c.name)});
                }
                else if (c.default_) {
                    LOGOS_TRY(bool uses, names(*c.default_, x, &t, part));
                    if (uses) out.push_back({{K::default_, r, c.name}, key(r, 'd', c.name)});
                }
            }
            for (const auto& k: t.checks) {
                if (!k.expr) continue;
                LOGOS_TRY(bool uses, names(*k.expr, x, &t, part));
                if (uses) out.push_back({{K::check, r, k.name}, key(r, 'c', k.name)});
            }
            if (t.part_spec) {
                for (const auto& k: t.part_spec->keys) {
                    if (!k.expr) continue;
                    LOGOS_TRY(bool uses, names(*k.expr, x, &t, part));
                    if (!uses) continue;
                    out.push_back({{K::relation, r, {}}, pg(r)});
                    break;
                }
            }
            return {};
        }
        if (auto it = views_.find(r); it != views_.end()) {
            if (part) {
                LOGOS_TRY(const bool uses, reads(*it->second->def, l3::DefKind::query, nullptr, *part));
                if (!uses) return {};
            }
            out.push_back({{K::relation, r, {}}, pg(r)});
        }
        else if (auto it = indexes_.find(r); it != indexes_.end()) {
            const Index* ix = it->second;
            auto t = st_.catalog().table(ix->table);
            if (t && t->oid == x) return {};   // its table's own
            if (part && t) {
                bool uses = false;
                if (ix->where) { LOGOS_TRY(uses, names(*ix->where, x, t.get(), part)); }
                for (const auto& e: ix->exprs) {
                    if (uses || !e) continue;
                    LOGOS_TRY(uses, names(*e, x, t.get(), part));
                }
                if (!uses) return {};
            }
            while (ix->parent && indexes_.contains(ix->parent)) ix = indexes_.at(ix->parent);   // the partitioned one's
            out.push_back({{K::index, ix->oid, {}}, pg(ix->oid)});
        }
        else if (auto it = functions_.find(r); it != functions_.end()) {
            // By its arguments' or its result's row type alone: the type's (K::row_type).
            const auto& f = *it->second;
            const auto rts = f.rowtypes();
            if (part || (std::ranges::find(rts, x) != rts.end() && std::ranges::find(f.refs, x) == f.refs.end())) {
                bool uses = false;
                if (part && f.def) { LOGOS_TRY(uses, reads(*f.def, l3::DefKind::body, nullptr, *part)); }
                for (const auto& a: f.args) {
                    if (uses || !a.def_expr) continue;
                    LOGOS_TRY(uses, names(*a.def_expr, x, nullptr, part));
                }
                if (!uses) return {};
            }
            out.push_back({{K::function, r, {}}, pg(r)});
        }
        else if (auto it = types_.find(r); it != types_.end()) {
            const auto& u = *it->second;
            if (u.default_) {
                LOGOS_TRY(bool uses, names(*u.default_, x, nullptr, part));
                if (uses) out.push_back({{K::type, r, {}}, pg(r)});
            }
            for (const auto& k: u.checks) {
                LOGOS_TRY(bool uses, names(*k.expr, x, nullptr, part));
                if (uses) out.push_back({{K::domain_check, r, k.name}, key(r, 'c', k.name)});
            }
        }
        else if (auto it = triggers_.find(r); it != triggers_.end()) {
            auto [rel, name] = it->second;
            if (rel == x) return {};
            if (part) {
                auto t = tables_.find(rel);
                if (t == tables_.end()) return {};
                const auto tr = std::ranges::find(t->second->triggers, name, &Trigger::name);
                if (tr == t->second->triggers.end() || !tr->when_expr) return {};
                LOGOS_TRY(const bool uses, names(*tr->when_expr, x, t->second.get(), part, true));
                if (!uses) return {};
            }
            // A partition's clone: the trigger it is of.
            for (auto t = tables_.find(rel); t != tables_.end() && t->second->part_parent; t = tables_.find(rel)) {
                auto tr = std::ranges::find(t->second->triggers, name, &Trigger::name);
                if (tr == t->second->triggers.end() || tr->parent.empty()) break;
                rel = t->second->part_parent;
                name = tr->parent;
            }
            if (rel == x) return {};
            out.push_back({{K::trigger, rel, name}, pg(trigger_oid(rel, name))});
        }
        else if (auto it = policies_.find(r); it != policies_.end()) {
            const auto& [rel, name] = it->second;
            if (part) {   // its own table's too
                const auto& over = tables_.at(rel);
                const auto pol = std::ranges::find(over->policies, name, &Policy::name);
                LOGOS_TRY(const bool uses, reads(*pol->def, l3::DefKind::policy, over.get(), *part));
                if (!uses) return {};
            }
            else if (rel == x) return {};
            out.push_back({{K::policy, rel, name}, pg(r)});
        }
        return {};
    }

    uint64_t trigger_oid(uint64_t rel, std::string_view name) const
    {
        const std::vector<Trigger>* list = nullptr;
        if (auto t = tables_.find(rel); t != tables_.end()) list = &t->second->triggers;
        else if (auto v = views_.find(rel); v != views_.end()) list = &v->second->triggers;
        if (!list) return 0;
        auto it = std::ranges::find(*list, name, &Trigger::name);
        return it == list->end() ? 0 : it->oid;
    }

    // Whether the definition reads the column, the field.
    Expected<bool> reads(const logos::writ::WritCtr& def, l3::DefKind kind, const Table* over, const l3::Ref& col) const
    {
        LOGOS_TRY(auto refs, l3::refs_of(def, kind, st_.catalog().cat(), over, true));
        return std::ranges::find(refs, col) != refs.end();
    }

    // What depends on the object itself.
    Expected<std::vector<Edge>> direct(const DepObject& o)
    {
        std::vector<Edge> out;
        auto by_names = [&]() -> Expected<void> {
            LOGOS_TRY(auto by, st_.depending(o.rid));
            for (uint64_t r: by) { LOGOS_TRY_VOID(named_by(r, o.rid, out)); }
            return {};
        };
        switch (o.kind) {
            case K::schema:
                for (const auto& [rid, t]: tables_) {
                    if (t->schema == o.rid) out.push_back({{K::relation, rid, {}}, pg(rid)});
                }
                for (const auto& [rid, v]: views_) {
                    if (v->schema == o.rid) out.push_back({{K::relation, rid, {}}, pg(rid)});
                }
                for (const auto& [rid, q]: sequences_) {
                    if (q->schema == o.rid) out.push_back({{K::sequence, rid, {}}, pg(rid)});
                }
                for (const auto& [rid, f]: functions_) {
                    if (f->schema == o.rid) out.push_back({{K::function, rid, {}}, pg(rid)});
                }
                for (const auto& [rid, u]: types_) {
                    if (u->schema == o.rid) out.push_back({{K::type, rid, {}}, pg(rid)});
                }
                break;
            case K::function: case K::sequence: {
                LOGOS_TRY_VOID(by_names());
                break;
            }
            case K::relation: {
                LOGOS_TRY_VOID(by_names());
                if (auto it = partitions_.find(o.rid); it != partitions_.end()) {
                    for (uint64_t p: it->second) out.push_back({{K::relation, p, {}}, pg(p), 0, true});
                }
                if (auto it = owned_.find(o.rid); it != owned_.end()) {
                    for (const auto& q: it->second) out.push_back({{K::sequence, q->oid, {}}, pg(q->oid), 0, true});
                }
                out.push_back({{K::row_type, o.rid, {}}, key(o.rid, 't'), 0, true});
                auto fks = [&](uint64_t parent) {
                    for (const auto& [child, fk]: st_.catalog().referencing(parent)) out.push_back({{K::fkey, child->oid, fk->name}, pg(fk->oid)});
                };
                fks(o.rid);
                // P1c4b: a partition dropped (not with its parent) is referenced by the
                // foreign keys of its ancestors (their constraints for it).
                for (auto t = tables_.find(o.rid); t != tables_.end() && t->second->part_parent; t = tables_.find(t->second->part_parent)) {
                    const uint64_t up = t->second->part_parent;
                    if (state_.contains(DepObject{K::relation, up, {}})) break;
                    fks(up);
                }
                break;
            }
            case K::index: {
                const Index* ix = indexes_.at(o.rid);
                auto parent = ix->unique ? st_.catalog().table(ix->table) : nullptr;
                if (!parent) break;
                for (const auto& [child, fk]: st_.catalog().referencing(parent->oid)) {
                    auto tg = fk_target(st_, *child, *fk);
                    if (tg && tg->key->name == ix->name) out.push_back({{K::fkey, child->oid, fk->name}, pg(fk->oid)});
                }
                break;
            }
            case K::row_type:
                for (const auto& [rid, f]: functions_) {
                    const auto rts = f->rowtypes();
                    if (std::ranges::find(rts, o.rid) != rts.end()) out.push_back({{K::function, rid, {}}, pg(rid)});
                }
                break;
            case K::type: case K::array_type: {
                const auto u = types_.at(o.rid);
                const bool array = o.kind == K::array_type;
                std::vector<TypeDependent> deps;
                type_dependents(st_, *u, deps, false);
                for (const auto& d: deps) {
                    if (d.array != array) continue;
                    switch (d.kind) {
                        case 't': out.push_back({{K::column, d.rid, d.table->cols[d.col].name}, pg(d.rid), uint32_t(attnum_of(*d.table, d.col))}); break;
                        case 'T': out.push_back({{K::relation, d.rid, {}}, pg(d.rid)}); break;
                        case 'f': out.push_back({{K::function, d.rid, {}}, pg(d.rid)}); break;
                        case 'd': out.push_back({{K::type, d.rid, {}}, pg(d.rid)}); break;
                        case 'c': out.push_back({{K::attribute, d.rid, types_.at(d.rid)->attrs[d.col].name}, key(d.rid, 't'), uint32_t(d.col + 1)}); break;
                        default: break;
                    }
                }
                if (!array) {
                    out.push_back({{K::array_type, o.rid, {}}, key(o.rid, 'a'), 0, true});
                    LOGOS_TRY_VOID(by_names());
                }
                break;
            }
            case K::column: {
                auto it = tables_.find(o.rid);
                if (it == tables_.end()) break;
                const auto& t = *it->second;
                const int at = t.find(o.name);
                if (at < 0) break;
                const l3::Ref col{o.rid, attnum_of(t, size_t(at))};
                LOGOS_TRY(auto by, st_.depending(o.rid));
                for (uint64_t r: by) { LOGOS_TRY_VOID(named_by(r, o.rid, out, &col)); }
                // S12: its table's own.
                for (size_t i = 0; i < t.cols.size(); i++) {
                    const auto& c = t.cols[i];
                    const auto& e = c.generated ? c.generated : c.default_;
                    if (int(i) == at || !e) continue;
                    LOGOS_TRY(const bool uses, names(*e, o.rid, &t, &col));
                    if (uses) out.push_back({{c.generated ? K::column : K::default_, o.rid, c.name}, key(o.rid, 'd', c.name)});
                }
                for (const auto& k: t.checks) {
                    if (!k.expr || reads_column(*k.expr, o.name)) continue;   // it goes with the column
                    LOGOS_TRY(const bool uses, names(*k.expr, o.rid, &t, &col));
                    if (uses) out.push_back({{K::check, o.rid, k.name}, key(o.rid, 'c', k.name)});
                }
                for (const auto& pol: t.policies) {
                    LOGOS_TRY(const bool uses, reads(*pol.def, l3::DefKind::policy, &t, col));
                    if (uses) out.push_back({{K::policy, o.rid, pol.name}, pg(pol.oid)});
                }
                for (const auto& tr: t.triggers) {
                    if (!tr.parent.empty()) continue;   // a clone: its parent's
                    bool uses = std::ranges::find(tr.update_cols, int16_t(col.attnum)) != tr.update_cols.end();
                    if (!uses && tr.when_expr) { LOGOS_TRY(uses, names(*tr.when_expr, o.rid, &t, &col, true)); }
                    if (uses) out.push_back({{K::trigger, o.rid, tr.name}, pg(tr.oid)});
                }
                for (const auto& u: t.uniques) {
                    if (u.index || (std::ranges::find(u.cols, at) == u.cols.end() && std::ranges::find(u.include, at) == u.include.end())) continue;
                    out.push_back({{K::key, o.rid, u.name}, 0, 0, true});
                }
                for (const auto& [child, fk]: st_.catalog().referencing(o.rid)) {
                    if (std::ranges::find(fk->parent_cols, int16_t(col.attnum)) == fk->parent_cols.end()) continue;
                    const bool own = child->oid == o.rid && std::ranges::find(fk->cols, int16_t(col.attnum)) != fk->cols.end();
                    out.push_back({{K::fkey, child->oid, fk->name}, pg(fk->oid), 0, own});
                }
                if (auto own = owned_.find(o.rid); own != owned_.end()) {
                    for (const auto& q: own->second) {
                        if (q->owner_col == col.attnum) out.push_back({{K::sequence, q->oid, {}}, pg(q->oid), 0, true});
                    }
                }
                break;
            }
            case K::key: {   // S9c: the bodies whose ON CONFLICT names it
                LOGOS_TRY(auto by, st_.depending(o.rid));
                for (uint64_t r: by) {
                    auto f = functions_.find(r);
                    if (f == functions_.end() || !f->second->def) continue;
                    LOGOS_TRY(const bool uses, l3::names_constraint(*f->second->def, st_.catalog().cat(), o.rid, o.name));
                    if (uses) out.push_back({{K::function, r, {}}, pg(r)});
                }
                break;
            }
            case K::attribute: {   // S11
                const auto u = types_.at(o.rid);
                const auto at = std::ranges::find(u->attrs, o.name, &RecordField::name);
                if (at == u->attrs.end()) break;
                const l3::Ref field{o.rid, int32_t(at - u->attrs.begin()) + 1};
                LOGOS_TRY(auto by, st_.depending(o.rid));
                for (uint64_t r: by) { LOGOS_TRY_VOID(named_by(r, o.rid, out, &field)); }
                break;
            }
            case K::trigger: case K::policy: case K::default_: case K::check: case K::domain_check: case K::fkey: break;
        }
        return out;
    }

    Storage& st_;
    SessionCatalog::Contents c_;
    std::map<uint64_t, std::shared_ptr<const Table>> tables_;
    std::map<uint64_t, const View*> views_;
    std::map<uint64_t, const Index*> indexes_;
    std::map<uint64_t, FunctionP> functions_;
    std::map<uint64_t, std::shared_ptr<const UserType>> types_;
    std::map<uint64_t, std::shared_ptr<const Sequence>> sequences_;
    std::map<uint64_t, std::pair<uint64_t, std::string>> triggers_, policies_;   // (their relation, their name)
    std::map<uint64_t, std::vector<uint64_t>> partitions_;                       // by the parent
    std::map<uint64_t, std::vector<std::shared_ptr<const Sequence>>> owned_;     // by the table
    std::map<DepObject, State> state_;
    std::vector<DepObject> order_;
};

}   // namespace

// A statement of a DROP's own, run in its place, its notices not the statement's.
Expected<void> run_own(Prepared* p, Ctx* ctx, const std::string& text)
{
    if (!p || !ctx) return sql_error("0A000", std::format("not outside a statement: {}", text));
    LOGOS_TRY(auto stmts, parse_sql(text));
    const StmtP whole = std::exchange(p->stmt, stmts.at(0));
    const auto notices = p->notices.size();
    auto r = run_ddl(*p, *ctx);
    p->notices.resize(notices);
    p->stmt = whole;
    return r;
}

namespace {

std::string qualified(Storage& st, uint64_t schema, const std::string& name)
{
    return sql_ident(st.catalog().schema_name(schema)) + "." + sql_ident(name);
}

Expected<void> drop_whole_table(Storage& st, uint64_t rid)
{
    auto t = st.catalog().table_of_rid(rid);
    if (!t) return {};
    std::vector<uint64_t> parts;
    if (t->part_spec) {
        for (const auto& x: st.catalog().contents().tables) {
            if (x->part_parent == rid) parts.push_back(x->oid);
        }
    }
    LOGOS_TRY_VOID(st.drop_table(rel_key(t->schema, t->name)));
    // Its sequences go with it; its defaults' links too.
    LOGOS_TRY_VOID(drop_owned(st, rid, std::nullopt));
    LOGOS_TRY_VOID(unlink_defaults(st, rid, std::nullopt));
    for (uint64_t p: parts) { LOGOS_TRY_VOID(drop_whole_table(st, p)); }
    return {};
}

// One object dropped, all that depended on it gone. `with`: whether the object goes too.
Expected<void> drop_one(Storage& st, Prepared* p, Ctx* ctx, const Dependent& d, const std::function<bool (const DepObject&)>& with)
{
    const auto& o = d.it;
    const auto& c = st.catalog();
    switch (o.kind) {
        case K::schema: return st.drop_schema(c.schema_name(o.rid));
        case K::relation: {
            for (const auto* v: c.contents().views) {
                if (v->oid == o.rid) return st.drop_view(rel_key(v->schema, v->name));
            }
            auto t = c.table_of_rid(o.rid);
            if (t && t->part_parent && with({K::relation, t->part_parent, {}})) return {};
            return drop_whole_table(st, o.rid);
        }
        case K::sequence:
            for (const auto& q: c.contents().sequences) {
                if (q->oid != o.rid) continue;
                if (d.automatic && with({K::relation, q->owner, {}})) return {};   // its table's DROP takes it
                if (auto t = d.automatic ? c.table_of_rid(q->owner) : nullptr; t && with({K::column, q->owner, column_named(*t, q->owner_col)})) return {};
                return st.drop_sequence(seq_key(*q));
            }
            return {};
        case K::index: {
            const Index* ix = index_of_rid(st, o.rid);
            auto it = ix ? c.table(ix->table) : nullptr;
            if (!it || with({K::relation, it->oid, {}})) return {};
            std::vector<std::string> tree;   // P1c2a: a partitioned table's: the indexes attached to it too
            index_subtree(st, rel_key(ix->schema, ix->name), tree);
            for (const auto& k: tree) {
                if (st.catalog().index(k)) { LOGOS_TRY_VOID(st.drop_index(k)); }
            }
            return {};
        }
        case K::function: {
            if (!c.function(o.rid)) return {};
            LOGOS_TRY_VOID(st.drop_function(o.rid));
            if (p) p->engine->fn_bodies.erase(o.rid);
            return {};
        }
        case K::type: return c.user_type_by_rid(o.rid) ? st.drop_type(o.rid) : Expected<void>{};
        case K::array_type: case K::row_type: return {};
        case K::domain_check: case K::attribute: {
            auto u = c.user_type_by_rid(o.rid);
            if (!u || (d.root && o.kind == K::attribute)) return {};   // ALTER TYPE's own: it drops it
            const auto name = qualified(st, u->schema, u->name);
            return run_own(p, ctx, o.kind == K::attribute ? std::format("ALTER TYPE {} DROP ATTRIBUTE IF EXISTS {}", name, sql_ident(o.name))
                                                          : std::format("ALTER DOMAIN {} DROP CONSTRAINT IF EXISTS {}", name, sql_ident(o.name)));
        }
        case K::trigger: {
            if (with({K::relation, o.rid, {}})) return {};
            for (const auto* v: c.contents().views) {
                if (v->oid == o.rid) return st.drop_trigger(rel_key(v->schema, v->name), o.name);
            }
            auto t = c.table_of_rid(o.rid);
            if (!t || std::ranges::find(t->triggers, o.name, &Trigger::name) == t->triggers.end()) return {};
            if (t->part_spec) { LOGOS_TRY_VOID(drop_trigger_clones(st, *t, o.name)); }
            return st.drop_trigger(rel_key(t->schema, t->name), o.name);
        }
        default: break;
    }
    // A table's parts: with it when it goes whole.
    auto t = c.table_of_rid(o.rid);
    if (!t || with({K::relation, o.rid, {}})) return {};
    const auto rel = rel_key(t->schema, t->name);
    const auto table = qualified(st, t->schema, t->name);
    // A partition's that is its parent's: the parent's takes it.
    if (t->part_parent && (o.kind == K::column || o.kind == K::check) && with({o.kind, t->part_parent, o.name})) return {};
    switch (o.kind) {
        case K::policy:
            return std::ranges::find(t->policies, o.name, &Policy::name) == t->policies.end() ? Expected<void>{} : st.drop_policy(rel, o.name);
        case K::default_: {
            const int i = t->find(o.name);
            if (i < 0 || !t->cols[size_t(i)].default_ || with({K::column, o.rid, o.name})) return {};
            const auto attnum = int16_t(attnum_of(*t, size_t(i)));
            LOGOS_TRY_VOID(alter_by_text(st, *t, std::format("ALTER TABLE {} ALTER COLUMN {} DROP DEFAULT", table, sql_ident(o.name))));
            return unlink_defaults(st, o.rid, attnum);
        }
        case K::check:
            if (std::ranges::find(t->checks, o.name, &std::remove_cvref_t<decltype(t->checks[0])>::name) == t->checks.end()) return {};
            return alter_by_text(st, *t, std::format("ALTER TABLE {} DROP CONSTRAINT {}", table, sql_ident(o.name)));
        case K::fkey: {
            if (std::ranges::find(t->fkeys, o.name, &ForeignKey::name) == t->fkeys.end()) return {};
            LOGOS_TRY_VOID(fkey_clones_dropped(st, *t, o.name));   // P1c4a
            return st.drop_fkey(rel, o.name);
        }
        case K::column:
            if (t->find(o.name) < 0 || d.root) return {};   // ALTER TABLE's own: it drops it
            return run_own(p, ctx, std::format("ALTER TABLE {} DROP COLUMN {} CASCADE", table, sql_ident(o.name)));
        default: return {};
    }
}

}   // namespace

Expected<std::vector<Dependent>> dependents_of(Storage& st, const std::vector<DepObject>& roots)
{
    DependencyWalk w(st);
    if (Binder::check_resolutions.load(std::memory_order_relaxed)) { LOGOS_TRY_VOID(w.check(roots)); }
    return w.run(roots);
}

std::vector<DepObject> column_and_partitions(const Storage& st, const Table& t, std::string_view col)
{
    std::vector<DepObject> r;
    std::map<uint64_t, std::set<uint64_t>> parts;
    if (t.part_spec) {
        for (const auto& x: st.catalog().contents().tables) {
            if (x->part_parent) parts[x->part_parent].insert(x->oid);
        }
    }
    auto add = [&](this const auto& self, uint64_t oid) -> void {
        if (auto it = parts.find(oid); it != parts.end()) {
            for (uint64_t c: it->second) self(c);
        }
        r.push_back({DepObject::K::column, oid, std::string(col)});
    };
    add(t.oid);
    return r;
}

Expected<void> retyped(Storage& st, const std::vector<DepObject>& roots, bool views)
{
    DependencyWalk w(st);
    for (const auto& r: roots) {
        LOGOS_TRY(const auto users, w.users(r));
        for (const auto& u: users) {
            auto no = [&](std::string_view used, std::string_view what = {}) {
                return sql_error_detail("0A000", std::format("cannot alter type of a column used {}", used),
                                        std::format("{}{} depends on column \"{}\".", what, u.shown, r.name));
            };
            switch (u.it.kind) {
                case K::policy: return no("in a policy definition");
                case K::trigger: return no("in a trigger definition");
                case K::function: return no("by a function or procedure");
                case K::default_: return no("by a default value");
                case K::index: return no("by an index");
                case K::type: case K::domain_check: return no("by a domain");
                case K::column:
                    return sql_error_detail("0A000", "cannot alter type of a column used by a generated column",
                                            std::format("Column \"{}\" is used by generated column \"{}\".", r.name, u.it.name));
                case K::relation: {
                    const auto t = st.catalog().table_of_rid(u.it.rid);
                    if (t && !t->matview()) return no("in a partition key");
                    if (views) return no("by a view or rule", "rule _RETURN on ");
                    break;
                }
                default: break;   // CHECKs: checks_reading; keys, sequences: made again with the table
            }
        }
    }
    return {};
}

Expected<std::vector<DepObject>> checks_reading(Storage& st, const std::vector<DepObject>& roots)
{
    std::vector<DepObject> r;
    auto add = [&](DepObject c) {
        if (std::ranges::find(r, c) == r.end()) r.push_back(std::move(c));
    };
    for (const auto& c: roots) {
        const auto t = c.kind == K::column ? st.catalog().table_of_rid(c.rid) : nullptr;
        if (!t) continue;
        for (const auto& k: t->checks) {
            if (k.expr && reads_column(*k.expr, c.name)) add({K::check, t->oid, k.name});
        }
    }
    DependencyWalk w(st);
    for (const auto& c: roots) {
        LOGOS_TRY(const auto users, w.users(c));
        for (const auto& u: users) {
            if (u.it.kind == K::check) add(u.it);
        }
    }
    return r;
}

Expected<const DepObject*> named_root(Storage& st, const std::vector<DepObject>& roots, const DepObject& by)
{
    DependencyWalk w(st);
    for (const auto& c: roots) {
        LOGOS_TRY(const auto users, w.users(c));
        if (std::ranges::find(users, by, &Dependent::it) != users.end()) return &c;
    }
    return nullptr;
}

std::optional<DepObject> relation_object(const Storage& st, const std::string& key)
{
    const auto& c = st.catalog();
    if (const Index* ix = c.index(key)) return DepObject{K::index, ix->oid, {}};
    if (const auto* v = c.view(key)) return DepObject{K::relation, v->oid, {}};
    if (auto t = c.table(key)) return DepObject{K::relation, t->oid, {}};
    if (auto q = c.sequence(key)) return DepObject{K::sequence, q->oid, {}};
    return std::nullopt;
}

Expected<void> drop_objects(Storage& st, Prepared* p, Ctx* ctx, const std::vector<DepObject>& roots, bool cascade,
                            std::vector<std::string>* dropped, bool all)
{
    // An identity column's sequence goes with its column only (SQ3: PostgreSQL's internal
    // dependency, CASCADE too).
    for (const auto& r: roots) {
        if (r.kind != K::sequence) continue;
        for (const auto& q: st.catalog().contents().sequences) {
            if (q->oid != r.rid || !q->identity) continue;
            auto t = st.catalog().table_of_rid(q->owner);
            if (!t || std::ranges::find(roots, DepObject{K::relation, q->owner, {}}) != roots.end()) continue;
            const auto col = column_named(*t, q->owner_col);
            return sql_error_detail_hint("2BP01", std::format("cannot drop sequence {} because column {} of table {} requires it", q->name, col, t->name),
                                         "", std::format("You can drop column {} of table {} instead.", col, t->name));
        }
    }
    LOGOS_TRY(auto deps, dependents_of(st, roots));
    if (!cascade) {
        std::string detail;
        for (size_t i = deps.size(); i-- > 0;) {
            const auto& d = deps[i];
            if (!d.root && !d.automatic) detail += std::format("{}{} depends on {}", detail.empty() ? "" : "\n", d.shown, d.on);
        }
        if (!detail.empty()) {
            const auto one = roots.size() == 1 ? std::ranges::find(deps, roots[0], &Dependent::it) : deps.end();
            return sql_error_detail_hint("2BP01", one != deps.end() ? std::format("cannot drop {} because other objects depend on it", one->shown)
                                                                    : std::string("cannot drop desired object(s) because other objects depend on them"),
                                         detail, "Use DROP ... CASCADE to drop the dependent objects too.");
        }
    }
    if (dropped) {
        for (size_t i = deps.size(); i-- > 0;) {
            if (!deps[i].automatic && (all || !deps[i].root)) dropped->push_back(deps[i].shown);
        }
    }
    std::set<DepObject> going;
    for (const auto& d: deps) going.insert(d.it);
    for (const auto& d: deps) {
        LOGOS_TRY_VOID(drop_one(st, p, ctx, d, [&](const DepObject& o) { return going.contains(o); }));
    }
    return {};
}

}   // namespace session_impl

}   // namespace memoria::sql
