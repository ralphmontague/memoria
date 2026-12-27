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

// S9c (docs/sql-stored-queries-design.md, Q13): a statement that writes, as a query with a
// command. modify_query makes the query of a parsed INSERT, UPDATE, DELETE or MERGE (its
// target the first range, its columns by their numbers); Binder::modify binds one, for its
// record and its laws: the statement runs from its text, by the session's run_dml.

#include "internal.hpp"
#include "../ir/ast.hpp"
#include "../ir/l2_write.hpp"

#include <memoria/sql/dml_ref.hpp>

#include <algorithm>
#include <format>

namespace memoria::sql {

using namespace ast;

namespace {

class ModifyMaker {
public:
    explicit ModifyMaker(StoreAccess& st): st_(st), c_(st.catalog()) {}

    Expected<QueryP> statement(DmlRef s)
    {
        LOGOS_TRY_VOID(target(s));
        auto q = std::make_shared<Query>();
        auto m = std::make_shared<Modify>();
        q->pos = s.pos();
        LOGOS_TRY(q->with, ctes(s.with()));
        q->recursive = s.with_recursive();
        q->from.push_back(target_);
        for (const RangeRef t: s.from()) q->from.push_back(range_ast(t, nullptr));
        q->where = s.where();
        for (const ItemRef it: s.returning()) q->items.push_back(item_value(it));
        switch (s.kind()) {
            case SK::insert: {
                m->command = 'i';
                m->overriding = s.overriding();
                // DEFAULT VALUES: the parser's VALUES of one empty row.
                if (const QueryRef src = s.query(); src && !(src.is_values() && src.values()[0].size() == 0)) m->source = query_ast(src, nullptr);
                for (size_t i = 0; i < s.cols().size(); i++) {
                    LOGOS_TRY(auto a, column(s.cols()[i]));
                    if (i < s.col_fields().size()) a.fields = s.col_fields()[i].strings();
                    if (i < s.col_subs().size()) a.subs = exprs_ast(s.col_subs()[i], nullptr);
                    m->sets.push_back(std::move(a));
                }
                if (const ConflictRef c = s.on_conflict()) { LOGOS_TRY_VOID(conflict(c, *m, *q)); }
                break;
            }
            case SK::update: {
                m->command = 'u';
                LOGOS_TRY(m->sets, sets(s.sets()));
                break;
            }
            case SK::delete_: m->command = 'd'; break;
            default: {
                m->command = 'm';
                for (const WhenRef w: s.merge_whens()) {
                    LOGOS_TRY(auto x, when(w));
                    m->whens.push_back(std::move(x));
                }
                break;
            }
        }
        q->modify = std::move(m);
        return q;
    }

    // A WITH list, its data-modifying queries' statements made queries.
    Expected<std::vector<Cte>> ctes(RefList<CteRef> with)
    {
        std::vector<Cte> r;
        for (const CteRef c: with) {
            const DmlRef d = c.stmt();
            Cte x;
            if (d) {
                x.name = c.name();
                x.cols = c.cols().strings();
                x.pos = c.pos();
                LOGOS_TRY(x.query, ModifyMaker(st_).statement(d));
            }
            else {
                x = cte_value(c, nullptr);
            }
            r.push_back(std::move(x));
        }
        return r;
    }

private:
    StoreAccess& st_;
    const SessionCatalog& c_;
    TableRefP target_;
    std::shared_ptr<const Table> table_;
    std::vector<std::string> cols_;

    // The target: a relation, whatever the statement's WITH names, so by its schema.
    Expected<void> target(DmlRef s)
    {
        const auto key = c_.resolve(s.schema(), s.name());
        auto t = std::make_shared<TableRef>();
        t->kind = TableRef::K::table;
        t->pos = s.name_pos();
        t->name = s.name();
        t->alias = s.alias();
        t->only = s.only();
        uint64_t schema = 0;
        if (key.empty()) return sql_error("42P01", std::format("relation \"{}\" does not exist", s.name()));
        if ((table_ = c_.table(key))) {
            schema = table_->schema;
            for (const auto& c: table_->cols) cols_.push_back(c.name);
        }
        else if (const View* v = c_.view(key)) {
            schema = v->schema;
            if (auto names = view_column_names(st_, *v)) cols_ = std::move(*names);
        }
        else {
            return sql_error("0A000", std::format("\"{}\" is no table and no view", s.name()));
        }
        t->schema = temp_id(schema) ? std::string("pg_temp") : std::string(c_.schema_name(schema));
        target_ = std::move(t);
        return {};
    }

    Assign numbered(size_t i) const
    {
        Assign a;
        a.attnum = table_ ? int32_t(attnum_of(*table_, i)) : int32_t(i + 1);
        a.name = cols_[i];
        return a;
    }
    Expected<Assign> column(std::string_view name) const
    {
        for (size_t i = 0; i < cols_.size(); i++) {
            if (cols_[i] == name) return numbered(i);
        }
        return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, target_->name));
    }

    Expected<std::vector<Assign>> sets(SetRefs xs) const
    {
        std::vector<Assign> r;
        for (const SetRef x: xs) {
            LOGOS_TRY(auto a, column(x.name()));
            a.value = x.expr();
            if (a.value && a.value->kind() == EK::func && a.value->op() == "\x01multiassign" && !a.value->text().starts_with("0/")) {
                // SET (a, b) = (SELECT ..): the first column's has the sub-SELECT.
                Expr k = node_value(*a.value);
                k.args.clear();
                a.value = make_node(std::move(k));
            }
            r.push_back(std::move(a));
        }
        return r;
    }

    Expected<void> conflict(ConflictRef c, Modify& m, Query& q) const
    {
        m.conflict = c.update() ? 'u' : 'n';
        for (size_t i = 0; i < c.cols().size(); i++) {
            if (!c.cols()[i].empty()) {
                Expr k;
                k.kind = EK::column;
                k.text = c.cols()[i];
                m.keys.push_back(make_node(std::move(k)));
            }
            else if (i < c.exprs().size() && c.exprs()[i]) {
                m.keys.push_back(borrowed(c.exprs()[i]));
            }
        }
        m.keys_cond = c.index_where();
        m.constraint = c.constraint();
        if (!c.update()) return {};
        LOGOS_TRY(m.conflict_sets, sets(c.sets()));
        m.conflict_cond = c.where();
        auto x = std::make_shared<TableRef>(*target_);   // EXCLUDED: the row not inserted
        x->alias = "excluded";
        x->only = false;
        q.from.push_back(std::move(x));
        return {};
    }

    Expected<ModifyWhen> when(WhenRef w) const
    {
        ModifyWhen r;
        r.match = w.match();
        r.cond = w.cond();
        r.action = w.action();
        r.overriding = w.overriding();
        if (w.action() == 'u') { LOGOS_TRY(r.sets, sets(w.sets())); }
        if (w.action() == 'i') {
            for (size_t i = 0; i < w.values().size(); i++) {
                Assign a;
                if (i < w.cols().size()) { LOGOS_TRY(a, column(w.cols()[i])); }
                else if (w.cols().empty() && i < cols_.size()) a = numbered(i);   // no list: the first of the target's
                else return sql_error("42601", "INSERT has more expressions than target columns");
                a.value = borrowed(w.values()[i]);
                r.sets.push_back(std::move(a));
            }
        }
        return r;
    }
};

}   // namespace

namespace binder_impl {

std::vector<AssignItem> assignments_of(ExprRef v)
{
    std::vector<AssignItem> r;
    while (v.kind() == EK::func && (v.op() == "\x01array_set" || v.op() == "\x01field_set") && v.args().size() >= 2) {
        AssignItem x;
        if (v.op() == "\x01array_set") {
            for (size_t i = 2; i < v.args().size(); i++) x.path.push_back({{}, v.args()[i]});
            x.value = v.args()[1];
        }
        else {
            // c.f.g = v: c's f replaced by (c).f with its g replaced.
            ExprRef at = v;
            while (true) {
                x.path.push_back({std::string(at.text()), {}});
                const ExprRef in = at.args()[1];
                if (in.kind() != EK::func || in.op() != "\x01field_set" || in.args().size() < 2) break;
                at = in;
            }
            x.value = at.args()[1];
        }
        r.push_back(std::move(x));
        v = v.args()[0];   // the item before it, else the column
        if (v.kind() == EK::column) {
            std::ranges::reverse(r);
            return r;
        }
    }
    r.push_back({{}, v});
    std::ranges::reverse(r);
    return r;
}

size_t multiassign_width(ExprRef v)
{
    if (v.kind() != EK::func || v.op() != "\x01multiassign") return 0;
    const std::string_view t = v.text();
    const size_t slash = t.find('/');
    return slash == std::string_view::npos ? 0 : size_t(std::atoi(std::string(t.substr(slash + 1)).c_str()));
}

}   // namespace binder_impl

Expected<QueryH> modify_query(StoreAccess& st, DmlRef s)
{
    LOGOS_TRY(auto q, ModifyMaker(st).statement(s));
    QueryH h = written_query(*q);
    if (!h) return sql_error("XX000", "a statement that writes is not held by L2 as a query");
    return h;
}

Expected<QueryH> modifying_with(StoreAccess& st, QueryRef q)
{
    Query made = *query_ast(q, nullptr);
    LOGOS_TRY(made.with, ModifyMaker(st).ctes(q.with()));
    QueryH h = written_query(made);
    if (!h) return sql_error("XX000", "a query with data-modifying WITH queries is not held by L2");
    return h;
}

Expected<QueryH> stored_query(StoreAccess& st, const Stmt& s)
{
    if (s.kind == SK::insert || s.kind == SK::update || s.kind == SK::delete_ || s.kind == SK::merge) return modify_query(st, DmlRef(s));
    if (s.kind != SK::select) return QueryH();
    const QueryH q = statement_query(s);
    if (!q) return QueryH();
    for (const CteRef w: q->with()) {
        if (w.modifies()) return modifying_with(st, *q);
    }
    return q;
}

// The target's columns and the other ranges' joined, every expression of the statement over
// them, coerced to the column it is assigned to: a plan as a query's, for the laws. Its rows
// are RETURNING's.
Expected<RExpr> Binder::modify(QueryRef q, Scope* parent, std::vector<SExpr>* corr)
{
    struct Level {
        Binder& b;
        size_t mark;
        ~Level()
        {
            b.seen_.resize(mark);
            b.depth_--;
        }
    } level{*this, seen_.size()};
    depth_++;
    const ModifyRef m = q.modify();
    if (q.from().empty()) return sql_error("XX000", "a query that writes has no target");
    Scope s;
    s.parent = parent;
    s.corr = corr;
    s.query = q.id();
    TargetJoin join;
    LOGOS_TRY(auto plan, from_clause(q, s, &join));
    s.no_aggs = m.command() == 'i' ? "INSERT" : m.command() == 'm' ? "MERGE" : "UPDATE";

    std::vector<SExpr> out;
    std::vector<std::string> names;
    auto add = [&](SExpr e, std::string name) {
        out.push_back(std::move(e));
        names.push_back(std::move(name));
    };

    // What an expression sees: every range, the target alone, the others alone, none.
    enum class Sees : uint8_t { all, target, others, none };
    auto bound = [&](ExprRef e, Sees w) -> Expected<SExpr> {
        std::vector<std::pair<size_t, Rel>> away;
        for (size_t i = 0; i < s.rels.size(); i++) {
            const bool seen = w == Sees::all || (w == Sees::target && i == 0) || (w == Sees::others && i > 0);
            if (!seen) away.emplace_back(i, std::exchange(s.rels[i], Rel{}));
        }
        auto r = expr(e, s);
        for (auto& [i, rel]: away) s.rels[i] = std::move(rel);
        return r;
    };
    auto column = [&](std::string_view name) -> Expected<size_t> {
        const auto& cols = s.rels[0].cols;
        const auto it = std::ranges::find(cols, name);
        if (it == cols.end()) return sql_error("42703", std::format("column \"{}\" of relation \"{}\" does not exist", name, s.rels[0].alias));
        return size_t(it - cols.begin());
    };
    // `e` for the target's column `c`, `a` its item (its fields, its subscripts).
    auto coerced = [&](SExpr e, size_t c, const std::optional<AssignRef>& a) -> Expected<SExpr> {
        const SqlType type = s.rels[0].types[c];
        const std::string name = s.rels[0].cols[c];
        if (a && !a->fields().empty()) return bind_field_assignment(type, nullptr, a->fields(), 0, std::move(e), name);
        if (a && !a->subs().empty()) return bind_array_assignment(type, std::move(e), a->subs(), name);
        return coerce_assign(std::move(e), type, name);
    };
    // An item's column; the record has its type, for the fields the item names (S10).
    auto column_of = [&](AssignRef a) -> Expected<size_t> {
        LOGOS_TRY(const size_t c, column(a.name()));
        if (resolutions && !a.fields().empty()) resolutions->types[a.id()] = s.rels[0].types[c];
        return c;
    };
    auto assigned = [&](Assigns xs, Sees w, std::string_view what) -> Expected<void> {
        for (const AssignRef a: xs) {
            LOGOS_TRY(const size_t c, column_of(a));
            std::string name = std::format("{} {}", what, a.name());
            const ExprRef v = a.value();
            if (!v) return sql_error("XX000", std::format("column \"{}\" is assigned no value", a.name()));
            if (v.kind() == EK::default_) {
                const SqlType t = s.rels[0].types[c];
                add(constant(Value::null_of(t.id), t), name + " default");
                continue;
            }
            LOGOS_TRY(auto e, bound(v, w));
            LOGOS_TRY(e, coerced(std::move(e), c, a));
            add(std::move(e), std::move(name));
        }
        return {};
    };
    auto condition = [&](ExprRef e, Sees w, const char* what) -> Expected<void> {
        if (!e) return {};
        LOGOS_TRY(auto x, bound(e, w));
        LOGOS_TRY(x, boolean(x, what));
        add(std::move(x), what);
        return {};
    };

    if (m.command() == 'i') {
        const QueryRef src = m.source();
        // The columns given, or the first of the target's.
        struct To {
            size_t first{};
            std::optional<AssignRef> second;
        };
        auto item = [&](size_t i) -> Expected<To> {
            if (i < m.sets().size()) {
                LOGOS_TRY(const size_t c, column_of(m.sets()[i]));
                return To{c, m.sets()[i]};
            }
            if (!m.sets().empty() || i >= s.rels[0].cols.size()) return sql_error("42601", "INSERT has more expressions than target columns");
            return To{i, std::nullopt};
        };
        if (src && src.is_values() && src.with().empty() && src.order().empty() && !src.limit() && !src.offset()) {
            // VALUES: each bound to its column's type (transformInsertRow).
            for (const Exprs row: src.values()) {
                for (size_t i = 0; i < row.size(); i++) {
                    LOGOS_TRY(const auto to, item(i));
                    const SqlType t = s.rels[0].types[to.first];
                    if (row[i].kind() == EK::default_) {
                        add(constant(Value::null_of(t.id), t), "value default");
                        continue;
                    }
                    LOGOS_TRY(auto e, bound(row[i], Sees::none));
                    LOGOS_TRY(e, coerced(std::move(e), to.first, to.second));
                    add(std::move(e), "value " + s.rels[0].cols[to.first]);
                }
            }
        }
        else if (src) {
            LOGOS_TRY(auto rows, query(src, parent, corr));
            LOGOS_TRY(rows, unknowns_as_text(rows));
            const int lo = s.width;
            const auto types = rows->get_types();
            s.width += int(types.size());
            std::vector<SUnit> units{SUnit{plan, 0, lo}, SUnit{rows, lo, s.width}};
            LOGOS_TRY(plan, make::block(st_, std::move(units), {}, s.width));
            for (size_t i = 0; i < types.size(); i++) {
                LOGOS_TRY(const auto to, item(i));
                LOGOS_TRY(auto e, coerced(colref(lo + int(i), types[i]), to.first, to.second));
                add(std::move(e), "row " + s.rels[0].cols[to.first]);
            }
        }
        for (const ExprRef k: m.keys()) {
            LOGOS_TRY(auto e, bound(k, Sees::target));
            add(std::move(e), "conflict key");
        }
        LOGOS_TRY_VOID(condition(m.keys_cond(), Sees::target, "ON CONFLICT WHERE"));
        LOGOS_TRY_VOID(assigned(m.conflict_sets(), Sees::all, "conflict set"));
        LOGOS_TRY_VOID(condition(m.conflict_cond(), Sees::all, "WHERE"));
    }
    else if (m.command() == 'u') {
        LOGOS_TRY_VOID(assigned(m.sets(), Sees::all, "set"));
    }
    else if (m.command() == 'm') {
        for (const ModifyWhenRef w: m.whens()) {
            // MATCHED has both rows; NOT MATCHED BY SOURCE the target's, BY TARGET the source's.
            const Sees sees = w.match() == 'm' ? Sees::all : w.match() == 's' ? Sees::target : Sees::others;
            LOGOS_TRY_VOID(condition(w.cond(), sees, "MERGE WHEN"));
            LOGOS_TRY_VOID(assigned(w.sets(), sees, w.action() == 'i' ? "when insert" : "when update"));
        }
        // A MERGE's `*`: its source's columns, then its target's.
        std::ranges::stable_partition(s.star, [](const auto& x) { return x.first != 0; });
        merge_returning_++;
    }

    const size_t from = out.size();
    s.no_aggs = "RETURNING";
    if (m.command() == 'i') {   // no EXCLUDED
        s.rels.resize(1);
        std::erase_if(s.star, [](const auto& x) { return x.first != 0; });
    }
    auto items = [&]() -> Expected<void> {
        for (const ItemRef it: q.items()) {
            LOGOS_TRY(const bool is_star, star_items(it, s, out, names));
            if (is_star) continue;
            LOGOS_TRY(auto e, expr(it.expr(), s));
            if (e->get_type().id == TypeId::unknown) { LOGOS_TRY(e, coerce(e, SqlType{TypeId::text})); }
            names.push_back(it.alias().empty() ? col_name(*e, it.expr()) : std::string(it.alias()));
            out.push_back(std::move(e));
        }
        return {};
    }();
    if (m.command() == 'm') merge_returning_--;
    LOGOS_TRY_VOID(std::move(items));

    std::vector<SExpr> cols;
    for (size_t i = from; i < out.size(); i++) cols.push_back(colref(int(i), out[i]->get_type()));
    std::vector<std::string> col_names(names.begin() + ptrdiff_t(from), names.end());
    if (out.empty()) add(constant(Value::of_bool(true), SqlType{TypeId::boolean}), "");   // a DELETE without RETURNING
    return make::project(make::project(std::move(plan), std::move(out), std::move(names)), std::move(cols), std::move(col_names));
}

}   // namespace memoria::sql
