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

// The binder (docs/sql-architecture-design.md, M1): FROM.

#include "internal.hpp"
#include "relation.hpp"

namespace memoria::sql {

namespace binder_impl {

int work_reads(const SNode& e, int cte)
{
    int n = e.get_sub() ? work_reads(*e.get_sub(), cte) : 0;
    for (const auto& a: e.get_args()) n += a ? work_reads(*a, cte) : 0;
    for (const auto& a: e.get_items()) n += a ? work_reads(*a, cte) : 0;
    if (e.get_else()) n += work_reads(*e.get_else(), cte);
    if (e.get_lhs()) n += work_reads(*e.get_lhs(), cte);
    return n;
}

int work_reads(const RNode& p, int cte)
{
    int n = p.get_kind() == PK::worktable && p.get_cte() == cte;
    for (const auto& in: p.get_inputs()) n += work_reads(*in, cte);
    if (p.get_pred()) n += work_reads(*p.get_pred(), cte);
    for (const auto& e: p.get_exprs()) n += e ? work_reads(*e, cte) : 0;
    for (const auto& e: p.get_exprs2()) n += e ? work_reads(*e, cte) : 0;
    return n;
}

// PostgreSQL's checks of a recursive term (checkWellFormedRecursion): it reads
// the work table once, not in a subquery, not on an outer join's nullable
// side, not under an aggregate. Each would loop or be wrong.
Expected<void> check_recursive_term(const RNode& p, int cte, const std::string& name)
{
    auto err = [&](std::string m) { return sql_error("42P19", std::move(m)); };
    auto in_sub = [&](const SExpr& e) { return e && work_reads(*e, cte) > 0; };
    if (in_sub(p.get_pred())) return err(std::format("recursive reference to query \"{}\" must not appear within a subquery", name));
    for (const auto& e: p.get_exprs()) {
        if (in_sub(e)) return err(std::format("recursive reference to query \"{}\" must not appear within a subquery", name));
    }
    if (p.get_kind() == PK::aggregate && p.get_in() && work_reads(*p.get_in(), cte)) {
        return err("aggregate functions are not allowed in a recursive query's recursive term");
    }
    if (p.get_kind() == PK::join || p.get_kind() == PK::bind_join || p.get_kind() == PK::lateral) {
        const bool l = p.get_in() && work_reads(*p.get_in(), cte), r = p.get_in2() && work_reads(*p.get_in2(), cte);
        if ((p.get_join() == JoinKind::left && r) || (p.get_join() == JoinKind::right && l) || (p.get_join() == JoinKind::full && (l || r))) {
            return err(std::format("recursive reference to query \"{}\" must not appear within an outer join", name));
        }
    }
    for (const auto& in: p.get_inputs()) {
        LOGOS_TRY_VOID(check_recursive_term(*in, cte, name));
    }
    return {};
}
}   // namespace binder_impl

Expected<RExpr> Binder::unknowns_as_text(RExpr p)
{
    bool any = false;
    for (const auto& t: p->get_types()) any |= t.id == TypeId::unknown;
    if (!any) return p;
    std::vector<SExpr> cols;
    for (size_t i = 0; i < p->get_types().size(); i++) {
        auto c = colref(int(i), p->get_types()[i]);
        if (p->get_types()[i].id == TypeId::unknown) {
            LOGOS_TRY(c, coerce(c, SqlType{TypeId::text}));
        }
        cols.push_back(std::move(c));
    }
    auto pr = make::project(p, std::move(cols), p->get_names());
    pr->set_origins(p->get_origins());
    return pr;
}

// A WITH query read in a subquery of its level: its frame is of values that the queries in between hand on to `s`.
Expected<RExpr> Binder::cte_from_within(CteDef& c, Scope& s)
{
    std::vector<Scope*> way;                         // from `s` out to the level of the WITH
    for (Scope* p = &s; p && p->parent != c.parent; p = p->parent) way.push_back(p);
    std::vector<SExpr> frame;
    auto* const own = std::exchange(c.corr, &frame);
    auto plan = cte_plan(c);
    c.corr = own;
    if (!plan || frame.empty()) return plan;
    Scope* const level = way.back()->parent;
    if (!level) return sql_error("XX000", std::format("WITH query \"{}\": its level is not around", c.name));
    for (auto& e: frame) {
        e = from_around(e, *level);
        for (Scope* p: way | std::views::reverse) e = from_around(e, *p);
    }
    return make::lateral_join(make::lateral(std::move(*plan), std::move(frame)), nullptr, {}, JoinKind::inner);
}

// S15 (docs/sql-stored-expressions-design.md): a WITH query that nothing reads, bound for its errors
// and its record alone: it is not run, so it needs no privilege and no rows from before the statement.
Expected<void> Binder::cte_unread(CteDef& c)
{
    const size_t np = perms.size(), ns = snapshots.size();
    std::vector<SExpr> around;
    auto* const corr = std::exchange(c.corr, c.corr ? &around : nullptr);
    auto plan = cte_plan(c);
    c.corr = corr;
    perms.resize(np);
    snapshots.resize(ns);
    if (!plan) return Unexpected(std::move(plan.error()));
    if (c.cols.size() <= (*plan)->get_names().size()) return {};
    return sql_error_at("42P10", std::format("WITH query \"{}\" has {} columns available but {} columns specified", c.name,
                                             (*plan)->get_names().size(), c.cols.size()), uint32_t(c.pos));
}

Expected<RExpr> Binder::cte_plan(CteDef& c)
{
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    auto saved = cte_env_;
    cte_env_ = c.env;
    auto restore = [&] { cte_env_ = saved; };

    Scope sc;
    sc.parent = c.parent;
    sc.corr = c.corr;

    const QueryRef q = c.q;
    const bool recursive = c.recursive && q.op() == SetOp::union_ && q.order().empty() && !q.limit() && !q.offset() && !q.locking();
    if (!recursive) {
        if (c.recursive) cte_env_.push_back(&c);
        c.binding = c.recursive;
        auto p = query(q, c.parent, c.corr);
        c.binding = false;
        restore();
        if (!p) return p;
        return unknowns_as_text(*p);
    }

    // The body's own WITH: visible to both terms.
    std::vector<std::unique_ptr<CteDef>> inner;
    for (const auto& w: q.with()) {
        auto d = std::make_unique<CteDef>();
        d->name = w.name();
        d->pos = w.pos();
        d->cols = w.cols().strings();
        d->q = w.query();
        d->recursive = q.recursive();
        d->parent = c.parent;
        d->corr = c.corr;
        d->env = cte_env_;
        cte_env_.push_back(d.get());
        inner.push_back(std::move(d));
    }

    // The anchor, then the recursive term over the work table.
    cte_env_.push_back(&c);
    c.binding = c.in_anchor = true;
    auto anchor = query(q.left(), c.parent, c.corr);
    c.binding = c.in_anchor = false;
    cte_env_.pop_back();
    if (!anchor) {
        restore();
        return anchor;
    }
    auto anchor_text = unknowns_as_text(*anchor);
    if (!anchor_text) {
        restore();
        return anchor_text;
    }
    RExpr a = *anchor_text;
    c.work_id = next_cte_++;
    c.work_types = a->get_types();
    // Its column list names the anchor's first columns (Q-R11: it replaced
    // the names whole, a longer list read past the row).
    if (c.cols.size() > a->get_types().size()) {
        restore();
        return sql_error("42P10", std::format("WITH query \"{}\" has {} columns available but {} columns specified", c.name,
                                              a->get_types().size(), c.cols.size()));
    }
    c.work_names = a->get_names();
    for (size_t i = 0; i < c.cols.size(); i++) c.work_names[i] = c.cols[i];
    c.work_used = false;
    cte_env_.push_back(&c);
    auto rterm = query(q.right(), c.parent, c.corr);
    restore();
    if (!rterm) {
        c.work_id = 0;
        return rterm;
    }
    if (!c.work_used) {
        // A query of WITH RECURSIVE that does not read itself is not
        // recursive (PostgreSQL's): its UNION once.
        c.work_id = 0;
        cte_env_ = c.env;
        auto p = query(q, c.parent, c.corr);
        restore();
        return p;
    }
    RExpr r = *rterm;
    LOGOS_TRY_VOID(check_recursive_term(*r, c.work_id, c.name));
    if (work_reads(*r, c.work_id) > 1) {
        return sql_error("42P19", std::format("recursive reference to query \"{}\" must not appear more than once", c.name));
    }
    if (r->get_types().size() != a->get_types().size()) {
        return sql_error("42601", "each UNION query must have the same number of columns");
    }
    // The recursive term's types are the anchor's: the UNION's type of a
    // column must be the anchor's, typmod too (PostgreSQL's 42804; Q-R11: a
    // wider type was cast back each step, which could loop forever). An
    // integer of another width is cast back, checked (22003 past the
    // anchor's): `SELECT 37 UNION ALL SELECT bigint_id ...` is taken, where
    // PostgreSQL refuses it.
    bool cast_needed = false;
    for (size_t i = 0; i < a->get_types().size(); i++) {
        if (is_integer(a->get_types()[i].id) && is_integer(r->get_types()[i].id)) {
            if (r->get_types()[i].id != a->get_types()[i].id) cast_needed = true;
            continue;
        }
        const auto t = common_type(a->get_types()[i], r->get_types()[i]);
        const int mod = a->get_types()[i].mod == r->get_types()[i].mod ? a->get_types()[i].mod : -1;
        if (!t || t->id != a->get_types()[i].id || (t->id == TypeId::array && t->elem != a->get_types()[i].elem) || mod != a->get_types()[i].mod) {
            const SqlType overall{t ? t->id : r->get_types()[i].id, mod, t ? t->elem : r->get_types()[i].elem};
            return sql_error("42804", std::format("recursive query \"{}\" column {} has type {} in non-recursive term but type {} overall",
                                                  c.name, i + 1, tname(a->get_types()[i]), tname(overall)));
        }
        if (r->get_types()[i].id != a->get_types()[i].id) cast_needed = true;
    }
    if (cast_needed) {
        std::vector<SExpr> cols;
        for (size_t i = 0; i < a->get_types().size(); i++) {
            LOGOS_TRY(auto x, coerce(colref(int(i), r->get_types()[i]), a->get_types()[i]));
            cols.push_back(std::move(x));
        }
        r = make::project(r, std::move(cols), a->get_names(), a->get_types());
    }
    const int cte = std::exchange(c.work_id, 0);
    return make::recursive(a, r, q.all(), cte, c.name, c.work_names);
}

// A relation of FROM: a table, a view, a CTE, a subquery. Its plan's rows are
// the relation's columns; the scope gets its Rel.
// S20 (docs/sql-stored-expressions-design.md): the ranges of q's level that its locking clauses
// lock, in the order they are named (PostgreSQL's transformLockingClause).
Expected<void> Binder::locked_ranges(QueryRef q, std::vector<LockedRange>& out)
{
    std::vector<RangeRef> ranges;
    auto collect = [&](this auto&& self, RangeRef t) -> void {
        if (t.kind() != TableRef::K::join) return ranges.push_back(t);
        self(t.left());
        self(t.right());
    };
    for (const auto& t: q.from()) collect(t);
    // What has no rows of a table (a Datalog program: its own error).
    auto not_locked = [&](RangeRef t) -> const char* {
        if (t.kind() == TableRef::K::function) return t.has_jtable() ? "a table function" : "a function";
        return t.kind() == TableRef::K::table && cte_of(t) ? "a WITH query" : nullptr;
    };
    auto lock = [&](RangeRef t, RowLockRef c) {
        const auto it = std::ranges::find(out, t.id(), &LockedRange::range);
        if (it == out.end()) return (void)out.emplace_back(t.id(), c.strength(), c.wait());
        it->strength = std::max(it->strength, c.strength());
        it->wait = std::max(it->wait, c.wait());
    };
    for (const RowLockRef c: q.locks()) {
        if (c.of().empty()) {
            for (const auto& t: ranges) {
                if (!not_locked(t)) lock(t, c);
            }
        }
        for (const LockNameRef n: c.of()) {
            const auto it = std::ranges::find_if(ranges, [&](RangeRef t) { return names_range(n, t); });
            const uint32_t at = view_depth_ ? 0 : uint32_t(n.pos());
            if (it == ranges.end()) {
                if (!n.schema().empty()) return sql_error_at("42601", std::format("{} must specify unqualified relation names", c.words()), at);
                return sql_error_at("42P01", std::format("relation \"{}\" in {} clause not found in FROM clause", n.name(), c.words()), at);
            }
            if (const char* what = not_locked(*it)) return sql_error_at("0A000", std::format("{} cannot be applied to {}", c.words(), what), at);
            lock(*it, c);
        }
    }
    return {};
}

// The WITH query that a FROM item's name is of (null: none).
Binder::CteDef* Binder::cte_of(RangeRef t) const
{
    if (!t.schema().empty()) return nullptr;
    const ClosedTexts* closed = st_.catalog().closed_texts;
    if (closed && t.doc() != closed->doc && !(own_text && view_depth_ == 0)) closed = nullptr;
    for (CteDef* c: cte_env_ | std::views::reverse) {
        if (c->name == t.name() && !(closed && closed->hides(t.pos(), c->pos))) return c;
    }
    return nullptr;
}

// docs/sql-changes-design.md: a project_set over one row, as a function's of many columns; what gives its rows is the statement's.
Expected<RExpr> Binder::changes_of(RangeRef t, const std::vector<SExpr>& args)
{
    if (!may_listen || view_depth_) {
        return sql_error_detail_hint("0A000", "changes_of does not end, so it can only be in a SELECT that is sent to its client", "",
                                     "Listen to a materialized view WITH (incremental = true) that has the rest of the query.");
    }
    for (const auto& a: args) {
        if (a->get_kind() != BK::constant || a->get_val().null) {
            return sql_error("22023", "changes_of takes the relation's name and `start` as they are, not as values");
        }
    }
    const std::string_view start = args.size() > 1 ? args[1]->get_val().s : "rows";
    if (start != "rows" && start != "end") {
        return sql_error_detail_hint("22023", std::format("changes_of cannot start with \"{}\"", start), "", "It starts with 'rows' or at the 'end'.");
    }
    const std::string name(args[0]->get_val().s);
    const auto parts = name_parts(name);
    if (parts.empty() || parts.size() > 2) return sql_error("42602", std::format("invalid name \"{}\"", name));
    const std::string schema = parts.size() == 2 ? parts[0] : "", rel = parts.back();
    const auto key = st_.catalog().resolve(schema, rel);
    const auto tab = st_.catalog().table(key);
    if (!tab) {
        if (st_.catalog().view(key)) {
            return sql_error_detail_hint("42809", std::format("\"{}\" is a view: it has no rows of its own that change", rel), "",
                                         "Make it a materialized view WITH (incremental = true).");
        }
        if (st_.catalog().external(key)) return sql_error("42809", std::format("\"{}\" is a relation of the system: nobody is told of its changes", rel));
        return sql_error("42P01", std::format("relation \"{}\" does not exist", name));
    }
    if (!schema.empty()) need_schema(tab->schema, uint32_t(t.pos()));
    need_relation(tab->oid, 'r', tab->matview() ? "materialized view" : "table", tab->name, tab, nullptr);
    if (!tab->populated) {
        return sql_error_detail_hint("55000", std::format("materialized view \"{}\" has not been populated", tab->name), "",
                                     "Use the REFRESH MATERIALIZED VIEW command.");
    }
    listens = true;
    std::vector<RecordField> fields{{"change", SqlType{TypeId::int4}}, {"commit", SqlType{TypeId::int8}}};
    for (const auto& c: tab->cols) fields.push_back({c.name, c.type});
    const std::vector<SExpr> given{constant(Value::of_int(TypeId::int8, int64_t(tab->oid)), SqlType{TypeId::int8}),
                                   constant(Value::of_bool(start == "rows"), SqlType{TypeId::boolean})};
    const int32_t shape = record_shape(fields);
    std::vector<SSrf> srfs;
    std::vector<std::string> names;
    for (size_t i = 0; i < fields.size(); i++) {
        SSrf c;
        c.kind = SSrf::Kind::json_record;
        c.jrec = uint8_t(JrecChanges);
        c.shape = shape;
        c.col = int(i);
        c.type = fields[i].type;
        c.args = given;
        srfs.push_back(std::move(c));
        names.push_back(fields[i].name);
    }
    return make::project_set(make::one(), std::move(srfs), std::move(names));
}

Expected<RExpr> Binder::relation(RangeRef t, Scope& s)
{
    const bool around = std::exchange(locks_.range, locks_.level || (locks_.ranges && std::ranges::contains(*locks_.ranges, t.id(), &LockedRange::range)));
    auto r = relation_body(t, s);
    locks_.range = around;
    if (!r && t.pos() && !view_depth_ && t.kind() != TableRef::K::subquery && t.kind() != TableRef::K::join
        && t.kind() != TableRef::K::program) [[unlikely]] {
        return Unexpected(with_position(std::move(r.error()), t.pos()));
    }
    return r;
}

Expected<RExpr> Binder::relation_body(RangeRef t, Scope& s)
{
    if (t.has_col_defs() && t.kind() != TableRef::K::function) [[unlikely]] {
        // PB1: gram.y's alias_clause of a table or a subquery takes names only.
        const auto defs = t.col_defs();
        const auto& d = defs[0].type;
        const auto word = d.name.substr(0, d.name.find(' '));
        return sql_error_at("42601", std::format("syntax error at or near \"{}\"", word), d.pos);
    }
    RExpr plan;
    std::string alias = t.alias();
    std::string rel_schema;
    std::vector<SExpr> lat_corr;   // LATERAL's: its correlation values over the FROM's slots
    std::vector<ColumnOrigin> origins;
    std::vector<int> pk_cols;   // a table's primary key (F67)
    std::vector<int> not_null_cols;
    uint32_t table_oid = 0;
    std::string ext_key;
    std::shared_ptr<std::vector<uint8_t>> view_read;   // G7b2: a view's columns read
    auto own_origins = [&](uint64_t rid, size_t n) {
        table_oid = st_.catalog().pg_oid(rid);
        const uint32_t oid = st_.catalog().pg_oid(rid);
        for (size_t i = 0; i < n; i++) origins.push_back(ColumnOrigin{oid, int16_t(i + 1)});
    };
    if (t.kind() == TableRef::K::subquery && t.lateral()) {
        lateral_++;
        const char* const clause = std::exchange(s.no_aggs, "FROM clause of their own query level");
        auto lq = query(t.query(), &s, &lat_corr);
        s.no_aggs = clause;
        lateral_--;
        LOGOS_TRY(plan, std::move(lq));
        origins = plan->get_origins();
        if (alias.empty() || alias == "*subquery*") {
            alias = "";
        }
    }
    else if (t.kind() == TableRef::K::function) {
        // generate_series(start, stop[, step]) of integers or numerics, PostgreSQL's: its
        // arguments see the FROM's items before it (LATERAL), as a LATERAL
        // subquery's body does.
        Scope fs;
        fs.parent = &s;
        fs.corr = &lat_corr;
        fs.no_aggs = "functions in FROM";
        struct Clause {                              // an aggregate of the FROM's columns too
            const char*& is;
            int& lateral;
            const char* const was = std::exchange(is, "functions in FROM");
            const int around = lateral++;
            ~Clause()
            {
                is = was;
                lateral = around;
            }
        } const clause{s.no_aggs, lateral_};
        // Named and VARIADIC arguments as positional ones.
        std::vector<ExprRef> targs(t.args().begin(), t.args().end());
        const std::string fq = t.schema().empty() || t.schema() == "pg_catalog" ? t.name() : t.schema() + "." + t.name();
        const bool user = t.fn_rid() || user_named(fq);
        if (!user && (!t.arg_names().empty() || t.variadic() >= 0)) {
            const ExprRef fe = made_.call(t.name(), targs, t.pos(), t.arg_names().strings(), t.arg_name_pos(), t.variadic());
            LOGOS_TRY(auto n, named_args(fe, fs));
            if (n.kind() != EK::func) return sql_error("0A000", std::format("VARIADIC arguments of {} in FROM are not supported", t.name()));
            targs.assign(n.args().begin(), n.args().end());
        }
        std::vector<SExpr> args;
        for (ExprRef a: targs) {
            LOGOS_TRY(auto e, expr(a, fs));
            args.push_back(std::move(e));
        }
        // S11: the type whose fields the function's columns are, by the FROM item.
        auto gives = [&](const SqlType& type) {
            if (resolutions) [[unlikely]] resolutions->types[t.id()] = type;
        };
        // PB1: a column definition list's fields (its function's columns).
        LOGOS_TRY(const auto cdefs, col_def_fields(t));
        bool cdefs_taken = false;
        // G12: generate_subscripts(a, d[, reverse]) as generate_series over the dimension's bounds.
        bool subscripts = false;
        if (t.name() == "generate_subscripts" && (args.size() == 2 || args.size() == 3)) {
            LOGOS_TRY(subscripts, subscripts_as_series(args));
        }
        // string_to_table(...) as unnest(string_to_array(...)).
        bool split = false;
        std::string range_name = t.name();   // G14: unnest(multirange), range_minus_multi, ...
        LOGOS_TRY(const bool ranged_srf, range_srf(range_name, args));
        if (t.name() == "string_to_table" && (args.size() == 2 || args.size() == 3)) {
            LOGOS_TRY(auto sa, array_func("string_to_array", args, split));
            if (split && sa) args = {sa};
            else split = false;
        }
        auto arg_types = [&] {
            std::string r;
            for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->get_type());
            return r;
        };
        if (t.has_jtable()) {
            LOGOS_TRY(plan, json_table(t, fs));
            if (alias.empty()) alias = "json_table";
            if (t.col_aliases().size() > plan->get_types().size()) {
                return Unexpected(unplaced(sql_error("42P10", std::format("JSON_TABLE function has {} columns available but {} columns specified",
                                                                          plan->get_types().size(), t.col_aliases().size()))
                                               .error()));
            }
        }
        else if (t.name() == "pg_get_keywords" && (t.schema().empty() || t.schema() == "pg_catalog")) {
            // pg_get_keywords(): PostgreSQL's columns, the grammar's words.
            if (!args.empty()) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            std::vector<std::vector<SExpr>> rows;
            const SqlType text{TypeId::text};
            for (const auto& k: sql_keywords()) {
                const bool u = k.catcode == 'U';
                rows.push_back({constant(Value::of_text(TypeId::text, k.word), text),
                                      constant(Value::of_text(TypeId::text, u ? "U" : "R"), text),
                                      constant(Value::of_bool(k.bare), SqlType{TypeId::boolean}),
                                      constant(Value::of_text(TypeId::text, u ? "unreserved" : "reserved"), text),
                                      constant(Value::of_text(TypeId::text, k.bare ? "can be bare label" : "requires AS"), text)});
            }
            plan = make::values(std::move(rows), {text, text, SqlType{TypeId::boolean}, text, text},
                                {"word", "catcode", "barelabel", "catdesc", "baredesc"});
            if (alias.empty()) alias = t.name();
        }
        else if ((t.name() == "pg_available_extensions" || t.name() == "pg_available_extension_versions") &&
                 (t.schema().empty() || t.schema() == "pg_catalog")) {
            // E1 (docs/sql-fts-extensions-design.md): the built-in extensions,
            // the installed versions (psql's \dx).
            if (!args.empty()) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            std::vector<std::vector<SExpr>> rows;
            const SqlType name{TypeId::name}, text{TypeId::text}, boolean{TypeId::boolean};
            auto txt = [&](std::string_view v) { return constant(Value::of_text(TypeId::text, std::string(v)), text); };
            auto nm = [&](std::string_view v) { return constant(Value::of_text(TypeId::name, std::string(v)), name); };
            auto installed = [&](const BuiltinExtension& b) -> std::optional<std::string> {
                if (b.always) return std::string(b.default_version);
                if (auto x = st_.catalog().extension(b.name)) return x->version;
                return std::nullopt;
            };
            if (t.name() == "pg_available_extensions") {
                for (const auto& b: builtin_extensions()) {
                    const auto v = installed(b);
                    rows.push_back({nm(b.name), txt(b.default_version), v ? txt(*v) : constant(Value::null_of(TypeId::text), text),
                                          txt(b.comment)});
                }
                plan = make::values(std::move(rows), {name, text, text, text},
                                    {"name", "default_version", "installed_version", "comment"});
            }
            else {
                for (const auto& b: builtin_extensions()) {
                    const auto v = installed(b);
                    for (auto ver: b.versions) {
                        rows.push_back({nm(b.name), txt(ver), constant(Value::of_bool(v && *v == ver), boolean),
                                              constant(Value::of_bool(b.superuser), boolean), constant(Value::of_bool(b.trusted), boolean),
                                              constant(Value::of_bool(b.relocatable), boolean),
                                              b.always ? nm("pg_catalog") : constant(Value::null_of(TypeId::name), name),
                                              constant(Value::null_of(TypeId::array), SqlType::array_of(name)), txt(b.comment)});
                    }
                }
                plan = make::values(std::move(rows), {name, text, boolean, boolean, boolean, boolean, name, SqlType::array_of(name), text},
                                    {"name", "version", "installed", "superuser", "trusted", "relocatable", "schema", "requires", "comment"});
            }
            if (alias.empty()) alias = t.name();
        }
        else if ((t.name() == "aclexplode" || t.name() == "pg_options_to_table") && (t.schema().empty() || t.schema() == "pg_catalog")) {
            // CL7: aclexplode(aclitem[]): a project_set over one row, a column a
            // SrfCall; PB5: pg_options_to_table(text[]) as it (tsrf 1).
            const bool options = t.name() == "pg_options_to_table";
            const SqlType acls = SqlType::array_of(SqlType{options ? TypeId::text : TypeId::aclitem});
            if (args.size() != 1 || !(is_unknown(args[0]) || args[0]->get_type() == acls)) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            LOGOS_TRY(args[0], coerce(args[0], acls));
            const auto cols = options ? options_table_columns() : aclexplode_columns();
            std::vector<SSrf> srfs;
            std::vector<std::string> names;
            for (size_t i = 0; i < cols.size(); i++) {
                SSrf c;
                c.kind = SSrf::Kind::aclexplode;
                c.tsrf = options ? 1 : 0;
                c.col = int(i);
                c.type = cols[i].type;
                c.args = {args[0]};
                srfs.push_back(std::move(c));
                names.push_back(cols[i].name);
            }
            plan = make::project_set(make::one(), std::move(srfs), std::move(names));
            if (alias.empty()) alias = t.name();
        }
        else if (t.name() == "changes_of" && (t.schema().empty() || t.schema() == "pg_catalog")) {
            if (st_.in_step) [[unlikely]] { LOGOS_TRY_VOID(allowed_in_step(t.name())); }
            const auto text = [](const SExpr& a) { return is_unknown(a) || is_string(a->get_type().id); };
            if (args.empty() || args.size() > 2 || !std::ranges::all_of(args, text)) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            LOGOS_TRY(plan, changes_of(t, args));
            if (alias.empty()) alias = t.name();
        }
        else if (const int jr = json_record_fn(t.name()); jr >= 0 && (t.schema().empty() || t.schema() == "pg_catalog")) {
            // PB1 (docs/sql-pgboss-design.md): json[b]_to_record[set] (a column
            // definition list's columns), json[b]_populate_record[set] (its
            // base's type's): a project_set over one row, a column a SrfCall.
            if (st_.in_step) [[unlikely]] { LOGOS_TRY_VOID(allowed_in_step(t.name())); }
            const SqlType jt{jr & 32 ? TypeId::text : jr & 16 ? TypeId::int8 : jr & 1 ? TypeId::jsonb : TypeId::json};
            const bool populate = jr & 4;
            if (args.size() != (populate ? 2u : 1u) || !(is_unknown(args.back()) || args.back()->get_type().id == jt.id)) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            LOGOS_TRY(args.back(), coerce(args.back(), jt));
            if (jr & 32) { LOGOS_TRY_VOID(need_state(args.back())); }
            std::vector<RecordField> fields;
            int32_t bshape = -1;
            bool anon = false;
            if (populate) {
                if (is_unknown(args[0])) {
                    return sql_error("42804", "could not determine polymorphic type because input has type unknown");
                }
                if (args[0]->get_type().id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", t.name()));
                if (!record_shape_name(args[0]->get_type().mod)) {
                    // A record of no type (ROW(...), NULL::record): the result
                    // is record, its columns a column definition list's; a
                    // base's own shape matched against it as it runs.
                    if (!t.has_col_defs()) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos());
                    fields = cdefs;
                    cdefs_taken = true;
                    anon = true;
                    bshape = args[0]->get_type().mod;
                }
                else {
                    if (t.has_col_defs()) {
                        return sql_error_at("42601", "a column definition list is only allowed for functions returning \"record\"", t.col_defs_pos());
                    }
                    const auto fs = record_shape_fields(args[0]->get_type().mod);
                    fields.assign(fs.begin(), fs.end());
                    gives(args[0]->get_type());
                }
            }
            else {
                if (!t.has_col_defs()) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos());
                fields = cdefs;
                cdefs_taken = true;
            }
            const int32_t shape = record_shape(fields);
            std::vector<SSrf> srfs;
            std::vector<std::string> names;
            for (size_t i = 0; i < fields.size(); i++) {
                SSrf c;
                c.kind = SSrf::Kind::json_record;
                c.jrec = uint8_t(jr | (anon ? 8 : 0));
                c.shape = shape;
                c.bshape = bshape;
                c.col = int(i);
                c.type = fields[i].type;
                c.args = args;
                srfs.push_back(std::move(c));
                names.push_back(fields[i].name);
            }
            plan = make::project_set(make::one(), std::move(srfs), std::move(names));
            if (alias.empty()) alias = t.name();
        }
        else if (const auto js = json_srf_of(t.name())) {
            // json(b)_each, _object_keys, _array_elements (J2): a project_set over one
            // row, a function per column, their rows side by side.
            const SqlType jt{js->second ? TypeId::jsonb : TypeId::json};
            if (js->first == JsonSrf::path_query) {
                LOGOS_TRY(args, json_path_args(t.name(), std::move(args)));
            }
            else {
                if (args.size() != 1 || !(is_unknown(args[0]) || args[0]->get_type().id == jt.id)) {
                    return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
                }
                LOGOS_TRY(args[0], coerce(args[0], jt));
            }
            const auto cols = json_srf_columns(js->first, jt);
            std::vector<SSrf> srfs;
            std::vector<std::string> names;
            for (size_t i = 0; i < cols.size(); i++) {
                SSrf c;
                c.kind = SSrf::Kind::json;
                c.jsrf = js->first;
                c.col = int(i);
                c.type = cols[i].type;
                c.args = js->first == JsonSrf::path_query ? args : std::vector<SExpr>{args[0]};
                srfs.push_back(std::move(c));
                names.push_back(cols[i].name);
            }
            plan = make::project_set(make::one(), std::move(srfs), std::move(names));
            if (alias.empty()) alias = t.name();
            // A function without OUT parameters: its column is its alias
            // (json(b)_array_elements' is `value`).
            else if (t.col_aliases().empty() && js->first == JsonSrf::path_query) plan->set_name(0, alias);
        }
        else if ((t.name() == "regexp_matches" || t.name() == "regexp_split_to_table") && (args.size() == 2 || args.size() == 3)
                 && std::ranges::all_of(args, [](const SExpr& a) { return is_unknown(a) || is_string(a->get_type().id); })) {
            // docs/sql-regex-design.md, R2: regexp_matches a text[] a match;
            // regexp_split_to_table the pieces, unnest of regexp_split_to_array's.
            for (auto& a: args) {
                if (a->get_type().id != TypeId::text) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
                }
            }
            const SqlType texts = SqlType::array_of(SqlType{TypeId::text});
            const std::string name(alias.empty() || !t.col_aliases().empty() ? std::string(t.name()) : alias);
            if (t.name() == "regexp_matches") {
                SSrf c;
                c.kind = SSrf::Kind::regexp_matches;
                c.type = texts;
                c.args = std::move(args);
                plan = make::project_set(make::one(), {std::move(c)}, {name});
            }
            else {
                plan = make::series({call(Fn::regexp_split_table, texts, std::move(args))}, SqlType{TypeId::text}, name, true);
            }
            if (alias.empty()) alias = t.name();
        }
        else if ((t.name() == "unnest" && args.size() == 1 && args[0]->get_type().id == TypeId::tsvector)
                 || (tsearch::srf_of(t.name()) && (t.schema().empty() || t.schema() == "pg_catalog"))) {
            // FTS1: unnest(tsvector), FTS2: ts_parse, ts_token_type, ts_debug,
            // ts_stat: a project_set over one row, a column a SrfCall.
            const auto f = tsearch::srf_of(t.name()).value_or(tsearch::Srf::unnest);
            if (f != tsearch::Srf::unnest) {
                LOGOS_TRY_VOID(ts_srf_args(uint8_t(f), t.name(), args));
            }
            const auto cols = tsearch::srf_columns(f);
            std::vector<SSrf> srfs;
            std::vector<std::string> names;
            for (size_t i = 0; i < cols.size(); i++) {
                SSrf c;
                c.kind = SSrf::Kind::tsearch;
                c.tsrf = uint8_t(f);
                c.col = int(i);
                c.type = cols[i].type;
                c.args = args;
                srfs.push_back(std::move(c));
                names.push_back(cols[i].name);
            }
            plan = make::project_set(make::one(), std::move(srfs), std::move(names));
            if (alias.empty()) alias = t.name();
        }
        else if (t.name() == "unnest" || split || ranged_srf || (t.name() == "pg_listening_channels" && args.empty())) {
            // unnest(array): its elements, a row each; pg_listening_channels():
            // the session's channels' (docs/sql-notify-design.md).
            if (t.name() == "pg_listening_channels") {
                args.push_back(call(Fn::listening_channels, SqlType::array_of(SqlType{TypeId::text}), {}));
            }
            if (t.name() == "unnest" && args.size() >= 2
                && std::ranges::all_of(args, [](const SExpr& a) { return a->get_type().id == TypeId::array; })) {
                // H-R8: unnest(a, b, ...) in FROM (PostgreSQL's ROWS FROM of each
                // unnest): the arrays side by side, the shorter ones' rows NULL.
                std::vector<SSrf> srfs;
                std::vector<std::string> names;
                for (auto& a: args) {
                    SSrf c;
                    c.kind = SSrf::Kind::unnest;
                    const SqlType et = a->get_type().element();
                    c.type = et.id == TypeId::unknown ? SqlType{TypeId::text} : et;
                    c.args = {a};
                    names.push_back("unnest");
                    srfs.push_back(std::move(c));
                }
                plan = make::project_set(make::one(), std::move(srfs), std::move(names));
                if (alias.empty()) alias = t.name();
            }
            else if (args.size() != 1 || args[0]->get_type().id != TypeId::array) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            else {
                const SqlType et = args[0]->get_type().element();
                const std::string name(alias.empty() || !t.col_aliases().empty() ? std::string(t.name()) : alias);
                plan = make::series(std::move(args), et.id == TypeId::unknown ? SqlType{TypeId::text} : et, name, true);
                if (alias.empty()) alias = t.name();
            }
        }
        else if (t.name() != "generate_series" && !subscripts) {
            // Another function: a scalar one's value as one row, PostgreSQL's; a
            // composite's fields its columns (pg_input_error_info's).
            const ExprRef fe = user ? made_.call(fq, targs, t.pos(), t.arg_names().strings(), t.arg_name_pos(), t.variadic(), t.fn_rid())
                                    : made_.call(fq, targs, t.pos());
            // A user function's set (docs/sql-functions-design.md): a project_set
            // over one row, a column each of its result's.
            std::vector<SSrf> fsrfs;
            fs.srfs = &fsrfs;
            LOGOS_TRY(auto v, expr(fe, fs));
            fs.srfs = nullptr;
            if (resolutions) [[unlikely]] {   // M3 Q1: the call's, the FROM item's
                if (auto n = resolutions->nodes.extract(fe.id())) {
                    n.key() = t.id();
                    resolutions->nodes.insert(std::move(n));
                }
            }
            if (v->get_kind() == BK::srf && fsrfs.size() == 1 && fsrfs[0].kind == SSrf::Kind::partition) {
                // P1b: pg_partition_ancestors (a column), pg_partition_tree (its record's).
                std::vector<SSrf> srfs;
                std::vector<std::string> names;
                if (fsrfs[0].tsrf == 1) {
                    const auto cols = partition_tree_columns();
                    for (size_t i = 0; i < cols.size(); i++) {
                        SSrf c = fsrfs[0];
                        c.col = int(i);
                        c.type = cols[i].type;
                        srfs.push_back(std::move(c));
                        names.push_back(cols[i].name);
                    }
                }
                else {
                    SSrf c = fsrfs[0];
                    c.col = 0;
                    srfs.push_back(c);
                    names.push_back("relid");   // its OUT parameter's
                }
                plan = make::project_set(make::one(), std::move(srfs), std::move(names));
                if (alias.empty()) alias = t.name();
            }
            else if (v->get_kind() == BK::srf && fsrfs.size() == 1 && fsrfs[0].kind == SSrf::Kind::user) {
                SSrf base = fsrfs[0];
                LOGOS_TRY(base.ufn, col_defs_applied(t, base.ufn, cdefs));
                if (t.has_col_defs()) base.type = base.ufn->ret;
                cdefs_taken = true;
                const Function& uf = *base.ufn;
                gives(uf.ret);
                std::vector<SSrf> srfs;
                std::vector<std::string> names;
                if (uf.ret.id == TypeId::record && !uf.cols.empty()) {
                    for (size_t i = 0; i < uf.cols.size(); i++) {
                        SSrf c = base;
                        c.col = int(i);
                        c.type = uf.cols[i].second;
                        srfs.push_back(std::move(c));
                        names.push_back(uf.cols[i].first);
                    }
                }
                else {
                    SSrf c = base;
                    c.col = 0;
                    srfs.push_back(std::move(c));
                    // One OUT or TABLE column: its name; else the alias, the function's.
                    names.push_back(!uf.cols.empty() ? uf.cols[0].first : alias.empty() ? t.name() : alias);
                }
                plan = make::project_set(make::one(), std::move(srfs), std::move(names));
                if (alias.empty()) alias = t.name();
            }
            else {
            if (v->get_kind() == BK::srf) return sql_error("0A000", "set-returning functions must appear at top level of FROM");
            if (v->get_kind() == BK::call && v->get_fn() == Fn::user && v->get_ufn()) {
                LOGOS_TRY(auto uf, col_defs_applied(t, v->get_ufn(), cdefs));
                v->set_ufn(std::move(uf));
                if (t.has_col_defs()) v->set_type(v->get_ufn()->ret);
                cdefs_taken = true;
            }
            const auto fields = v->get_type().id == TypeId::record ? record_shape_fields(v->get_type().mod) : std::span<const RecordField>{};
            gives(v->get_type());
            std::vector<SExpr> cols;
            std::vector<std::string> names;
            if (!fields.empty()) {
                for (size_t i = 0; i < fields.size(); i++) {
                    cols.push_back(call(Fn::record_field, fields[i].type,
                                        {v, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})}));
                    names.push_back(fields[i].name);
                }
            }
            else {
                cols.push_back(std::move(v));
                names.push_back(alias.empty() ? std::string(t.name()) : alias);   // a scalar function's column is its alias
            }
            plan = make::project(make::one(), std::move(cols), std::move(names));
            if (alias.empty()) alias = t.name();
            }
        }
        else {
        bool ok = (t.name() == "generate_series" || subscripts) && (args.size() == 2 || args.size() == 3);
        TypeId rt = TypeId::int4;
        const auto ts = ok ? timestamp_series(args) : std::nullopt;
        if (ts) {
            rt = *ts;
        }
        else for (const auto& a: args) {
            const TypeId id = a->get_type().id;
            ok = ok && (is_integer(id) || id == TypeId::numeric || id == TypeId::unknown);
            if (id == TypeId::int8 && rt == TypeId::int4) rt = TypeId::int8;
            if (id == TypeId::numeric) rt = TypeId::numeric;
        }
        if (!ok) {
            return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
        }
        for (size_t i = 0; i < args.size(); i++) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{ts && i == 2 ? TypeId::interval : rt}));
        }
        // PostgreSQL: a scalar function's column is its alias.
        const std::string name(alias.empty() || !t.col_aliases().empty() ? std::string(t.name()) : alias);
        plan = make::series(std::move(args), SqlType{rt}, name);
        if (alias.empty()) alias = t.name();
        }
        if (t.has_col_defs() && !cdefs_taken) {
            return sql_error_at("42601", "a column definition list is only allowed for functions returning \"record\"", t.col_defs_pos());
        }
    }
    else if (t.kind() == TableRef::K::program) {
        LOGOS_TRY(plan, program(t));
    }
    else if (t.kind() == TableRef::K::subquery) {
        // Not LATERAL: the enclosing query's scope, this query's frame.
        from_sub_.push_back(depth_);
        locks_.next = locks_.range;
        auto sq = query(t.query(), s.parent, s.corr);
        from_sub_.pop_back();
        LOGOS_TRY(plan, std::move(sq));
        LOGOS_TRY(plan, unknowns_as_text(plan));
        origins = plan->get_origins();
        rel_schema = t.schema();   // run_merge's, of a table not aliased: s.t names it
        if (alias.empty() || alias == "*subquery*") {
            alias = "";
        }
    }
    else {
        const bool aliased = !alias.empty();
        if (alias.empty()) {
            alias = t.name();
        }
        CteDef* const cte = cte_of(t);
        const std::string key = cte ? std::string{} : st_.catalog().resolve(t.schema(), t.name());
        if (!aliased && !key.empty()) rel_schema = st_.catalog().schema_name(key_schema(key));
        if (!key.empty() && !t.schema().empty()) need_schema(key_schema(key), uint32_t(t.pos()));
        if (cte && cte->binding) {
            if (cte->in_anchor) {
                return sql_error("42P19", std::format("recursive reference to query \"{}\" must not appear within its non-recursive term",
                                                      cte->name));
            }
            const QueryRef cq = cte->q;
            if (cq.op() == SetOp::union_ && !cq.order().empty()) return sql_error("0A000", "ORDER BY in a recursive query is not implemented");
            if (cq.op() == SetOp::union_ && cq.limit()) return sql_error("0A000", "LIMIT in a recursive query is not implemented");
            if (cq.op() == SetOp::union_ && cq.offset()) return sql_error("0A000", "OFFSET in a recursive query is not implemented");
            if (cq.op() == SetOp::union_ && cq.locking()) {
                return sql_error("0A000", "FOR UPDATE/SHARE in a recursive query is not implemented");
            }
            return sql_error("42P19", std::format("recursive query \"{}\" does not have the form non-recursive-term UNION [ALL] recursive-term",
                                                  cte->name));
        }
        if (cte && cte->dml && !cte->returning) {
            return sql_error("0A000", std::format("WITH query \"{}\" does not have a RETURNING clause", cte->name));
        }
        if (resolutions) [[unlikely]] {   // M3 Q1
            if (cte) {
                resolved(t.id(), Resolution{.kind = Resolution::K::cte, .range = cte->q.id()});
            }
            else if (auto v = st_.catalog().view(key)) resolved(t.id(), Resolution{.kind = Resolution::K::relation, .rid = v->oid});
            else if (st_.catalog().external(key)) resolved(t.id(), Resolution{.kind = Resolution::K::system});
            else if (auto q = st_.catalog().sequence(key)) resolved(t.id(), Resolution{.kind = Resolution::K::relation, .rid = q->oid});
            else if (auto tb = st_.catalog().table(key)) resolved(t.id(), Resolution{.kind = Resolution::K::relation, .rid = tb->oid});
        }
        if (cte) {
            cte->read = true;
            if (cte->work_id) {
                cte->work_used = true;
                plan = make::worktable(cte->work_id, cte->work_types, cte->work_names);
            }
            else {
                LOGOS_TRY(plan, s.parent == cte->parent ? cte_plan(*cte) : cte_from_within(*cte, s));
                if (!cte->cols.empty()) {
                    if (cte->cols.size() > plan->get_names().size()) {
                        return sql_error("42P10", std::format("WITH query \"{}\" has {} columns available but {} columns specified",
                                                              cte->name, plan->get_names().size(), cte->cols.size()));
                    }
                    for (size_t i = 0; i < cte->cols.size(); i++) plan->set_name(i, cte->cols[i]);
                }
                origins = plan->get_origins();
            }
        }
        else if (auto v = st_.catalog().view(key)) {
            // A view reading itself (CREATE OR REPLACE VIEW makes one):
            // PostgreSQL's error, not an endless descent (Q-R7).
            if (std::ranges::find(view_keys_, key) != view_keys_.end()) {
                return sql_error("42P17", std::format("infinite recursion detected in rules for relation \"{}\"", v->name));
            }
            auto saved = cte_env_;
            cte_env_.clear();
            if (st_.catalog().has_roles()) [[unlikely]] view_read = std::make_shared<std::vector<uint8_t>>();
            need_relation(v->oid, 'r', "view", v->name, nullptr, view_read);   // G7b2
            view_depth_++;
            view_keys_.push_back(std::string(key));
            // Its relations: its owner's privileges and policies; H-R5: a
            // security_invoker view's the reader's (an enclosing view's owner).
            perm_as_.push_back(v->security_invoker() ? AsInvoker : st_.catalog().owner_of(v->oid));
            locks_.next = locks_.range;   // P1a: FOR UPDATE | SHARE reaches its relations (markQueryForLocking)
            auto p = query(*v->query, nullptr, nullptr);
            perm_as_.pop_back();
            view_keys_.pop_back();
            view_depth_--;
            cte_env_ = saved;
            LOGOS_TRY(plan, std::move(p));
            for (size_t i = 0; i < v->cols.size() && i < plan->get_names().size(); i++) plan->set_name(i, v->cols[i]);
            own_origins(v->oid, plan->get_names().size());   // PostgreSQL's: the view's columns, not its tables'
        }
        else if (auto ext = st_.catalog().external(key)) {
            plan = make::external(ext);
            ext_key = key;
            // CL6, and (SV1) the relations with secrets: a superuser's.
            const bool table = ext->name == "pg_authid" || ext->name == "pg_user_mapping";
            if ((table || ext->name == "pg_hba_file_rules") && st_.catalog().has_roles()) {
                PermNeed n;
                n.kind = '!';
                n.what = table ? "table" : "view";
                n.name = ext->name;
                n.privs = table ? priv::select : 0;
                if (auto as = perm_as()) n.as = *as;
                perms.push_back(std::move(n));
            }
        }
        else if (auto seq = st_.catalog().sequence(key)) {
            // A sequence's one row (SQ1).
            if (locks_.range) return Unexpected(unplaced(sql_error("42809", std::format("cannot lock rows in sequence \"{}\"", seq->name)).error()));
            LOGOS_TRY(auto ext, sequence_relation(seq));
            plan = make::external(ext);
            own_origins(seq->oid, ext->cols.size());
            need_relation(seq->oid, 's', "sequence", seq->name, nullptr, nullptr);   // G7b2
        }
        else if (auto tab = st_.catalog().table(key)) {
            if (!tab->populated && check_populated) {   // G11: ExecCheckRelationsScannable's
                return Unexpected(unplaced(sql_error_detail_hint("55000", std::format("materialized view \"{}\" has not been populated", tab->name),
                                                                 "", "Use the REFRESH MATERIALIZED VIEW command.").error()));
            }
            if (locks_.range && tab->matview()) {   // H-R7: CheckValidRowMarkRel's
                return Unexpected(unplaced(sql_error("42809", std::format("cannot lock rows in materialized view \"{}\"", tab->name)).error()));
            }
            if (locks_.range && !st_.catalog().temporary(key)) locks_rows = true;   // CC4: the transaction's first write
            plan = make::scan(tab);
            need_relation(tab->oid, 'r', tab->matview() ? "materialized view" : "table", tab->name, tab, plan->get_cols_used());   // G7b2
            own_origins(tab->oid, tab->cols.size());
            for (size_t i = 0; i < tab->cols.size(); i++) origins[origins.size() - tab->cols.size() + i].column = attnum_of(*tab, i);
            if (!tab->uniques.empty() && tab->uniques[0].primary) pk_cols = tab->uniques[0].cols;
            for (size_t i = 0; i < tab->cols.size(); i++) {
                if (tab->cols[i].not_null) not_null_cols.push_back(int(i));
            }
            // G16: its row security, a filter under the query's predicates (its
            // functions see no row the policies hide). The scan reads every
            // column (the policies' too); the filter keeps the columns the
            // query reads (G7b2's).
            if (tab->rls && !rls_off) {
                LOGOS_TRY(auto pred, rls_filter(*tab, locks_.range ? "wr" : "r", ""));
                auto used = plan->get_cols_used();
                plan->set_cols_used(nullptr);
                plan = make::filter(std::move(plan), std::move(pred));
                plan->set_cols_used(std::move(used));
            }
            // H-R1: a table that the statement's CTEs write, or that it
            // writes in parts, read by the statement: the rows the plan reads
            // before that (a work table; the plan reads every column).
            if ((snap_keys_ && snap_keys_->contains(key)) || (read_before && read_before->contains(key))) [[unlikely]] {
                const int work = -1000000 - int(snapshots.size());
                auto w = make::worktable(work, plan->get_types(), plan->get_names(), plan->get_cols_used());
                plan->set_cols_used(nullptr);
                snapshots.emplace_back(work, std::move(plan));
                plan = std::move(w);
            }
        }
        else {
            // Another session's temporary schema (docs/sql-temp-tables-design.md):
            // its relations are in that session's store, not seen here
            // (docs/session-store-design.md, SS-2), so whatever the name.
            if (st_.catalog().other_temp(t.schema())) {
                return sql_error("0A000", "cannot access temporary tables of other sessions");
            }
            return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(t.schema(), t.name())));
        }
    }

    if (t.ordinality()) {
        // WITH ORDINALITY: the rows numbered from 1 in the function's order (a
        // window's row_number over its rows; its sort is stable).
        if (t.kind() != TableRef::K::function) return sql_error_at("42601", "syntax error at or near \"WITH\"", t.pos());
        SWin w;
        w.fn = WinFn::row_number;
        w.type = SqlType{TypeId::int8};
        plan = make::window(std::move(plan), {std::move(w)}, "ordinality");
        if (!origins.empty()) origins.push_back(ColumnOrigin{});
    }

    for (const auto& r: s.rels) {
        if (!alias.empty() && r.alias == alias && r.schema == rel_schema) {
            return sql_error("42712", std::format("table name \"{}\" specified more than once", alias));
        }
    }

    {
        SeenRel x;
        x.ref = alias.empty() ? t.name() : alias;
        x.aliased = !t.alias().empty();
        if (t.kind() == TableRef::K::table) x.key = st_.catalog().resolve(t.schema(), t.name());
        x.depth = depth_;
        seen_.push_back(std::move(x));
    }
    Rel rel;
    rel.alias = alias;
    rel.schema = rel_schema;
    rel.cols = plan->get_names();
    if (t.col_aliases().size() > rel.cols.size()) {
        return sql_error("42P10", std::format("table \"{}\" has {} columns available but {} columns specified", alias,
                                              rel.cols.size(), t.col_aliases().size()));
    }
    if (table_oid && !t.col_aliases().empty()) rel.own = rel.cols;   // its row type is the relation's
    for (size_t i = 0; i < t.col_aliases().size(); i++) rel.cols[i] = t.col_aliases()[i];
    rel.types = plan->get_types();
    rel.offset = s.width;
    rel.hidden.assign(rel.cols.size(), false);
    rel.used = plan->get_cols_used();
    if (view_read) [[unlikely]] {
        view_read->assign(rel.cols.size(), uint8_t(0));
        rel.read = std::move(view_read);
    }
    rel.table_oid = table_oid;
    rel.ext_key = std::move(ext_key);
    rel.scalar = t.kind() == TableRef::K::function && rel.cols.size() == 1 && rel.types[0].id != TypeId::record;
    if (origins.size() == rel.cols.size()) rel.origins = std::move(origins);
    rel.pk = std::move(pk_cols);
    rel.not_null = std::move(not_null_cols);
    rel.ref = t.id();
    if (resolutions) [[unlikely]] resolutions->columns[t.id()] = rel.cols;   // M3 Q2
    s.width += int(rel.cols.size());
    const int ri = int(s.rels.size());
    for (size_t c = 0; c < rel.cols.size(); c++) s.star.emplace_back(ri, int(c));
    s.rels.push_back(std::move(rel));
    if (!lat_corr.empty()) {
        // The unit of a LATERAL subquery: joined per row of what it refers to.
        plan = make::lateral(std::move(plan), std::move(lat_corr));
    }
    return plan;
}


namespace binder_impl {


}   // namespace binder_impl

// A FROM item: units and conjuncts for the inner joins (flatten), one plan for
// an outer join.
Expected<RExpr> Binder::from_item(RangeRef t, Scope& s, std::vector<SExpr>& conjuncts, bool flatten,
                                  std::vector<SUnit>* units)
{
    if (t.kind() != TableRef::K::join) {
        const int lo = s.width;
        LOGOS_TRY(auto p, relation(t, s));
        if (t.only() && t.kind() == TableRef::K::table) {
            // P1b: ONLY a partitioned table (or partition): its own rows, none.
            const auto key = st_.catalog().resolve(t.schema(), t.name());
            auto rt = key.empty() ? nullptr : st_.catalog().table(key);
            if (rt && rt->part_spec) {
                p = make::filter(p, constant(Value::of_bool(false), SqlType{TypeId::boolean}));
            }
        }
        if (flatten) units->push_back(SUnit{p, lo, s.width});
        return p;
    }

    const bool inner = t.join() == JoinKind::inner || t.join() == JoinKind::cross;
    const int lo = s.width;
    const size_t rel_lo = s.rels.size();
    // Inside an outer join nothing is flattened: these stay empty.
    std::vector<SExpr> own;
    std::vector<SUnit> sub_units;
    const bool flat = flatten && inner;
    LOGOS_TRY(auto left, from_item(t.left(), s, flat ? conjuncts : own, flat, flat ? units : &sub_units));
    const int mid = s.width;
    const size_t rel_mid = s.rels.size();
    LOGOS_TRY(auto right, from_item(t.right(), s, flat ? conjuncts : own, flat, flat ? units : &sub_units));
    // The sides an outer join null-extends.
    if (t.join() == JoinKind::left || t.join() == JoinKind::full) {
        for (size_t r = rel_mid; r < s.rels.size(); r++) s.rels[r].nullable = true;
    }
    if (t.join() == JoinKind::right || t.join() == JoinKind::full) {
        for (size_t r = rel_lo; r < rel_mid; r++) s.rels[r].nullable = true;
    }

    // USING and NATURAL: equalities of the named columns; the right's copy hidden.
    std::vector<std::string> using_cols = t.using_cols().strings();
    if (t.natural()) {
        for (size_t r = rel_lo; r < rel_mid; r++) {
            for (const auto& c: s.rels[r].cols) {
                for (size_t r2 = rel_mid; r2 < s.rels.size(); r2++) {
                    if (std::find(s.rels[r2].cols.begin(), s.rels[r2].cols.end(), c) != s.rels[r2].cols.end()
                        && std::find(using_cols.begin(), using_cols.end(), c) == using_cols.end()) {
                        using_cols.push_back(c);
                    }
                }
            }
        }
    }
    SExpr cond;
    if (t.natural() && using_cols.empty() && !inner) cond = constant(Value::of_bool(true), SqlType{TypeId::boolean});   // ON true
    std::vector<std::pair<int, int>> using_first;
    // A USING column is the left's copy (an inner or a left join), the right's
    // (a right join) or COALESCE of both (a full join: new slots after the
    // sides', made by a projection over the join).
    std::vector<std::pair<SExpr, SExpr>> merged;
    std::vector<Resolutions::Merged>* record = nullptr;   // S19
    if (resolutions && (t.natural() || !using_cols.empty())) [[unlikely]] {
        record = &resolutions->merged[t.id()];
        record->clear();
    }
    for (size_t i = 0; i < using_cols.size(); i++) {
        if (std::ranges::find(using_cols.begin(), using_cols.begin() + ptrdiff_t(i), using_cols[i]) != using_cols.begin() + ptrdiff_t(i)) {
            return sql_error("42701", std::format("column name \"{}\" appears more than once in USING clause", using_cols[i]));
        }
    }
    for (const auto& name: using_cols) {
        // The side's column of the name, the only one (PostgreSQL's transformFromClauseItem).
        auto find_in = [&](size_t from, size_t to, std::string_view side) -> Expected<std::pair<int, int>> {
            std::pair<int, int> at{-1, -1};
            for (size_t r = from; r < to; r++) {
                for (size_t c = 0; c < s.rels[r].cols.size(); c++) {
                    if (s.rels[r].cols[c] != name || s.rels[r].hidden[c]) continue;
                    if (at.first >= 0) {
                        return sql_error("42702", std::format("common column name \"{}\" appears more than once in {} table", name, side));
                    }
                    at = {int(r), int(c)};
                }
            }
            if (at.first < 0) {
                return sql_error("42703", std::format("column \"{}\" specified in USING clause does not exist in {} table", name, side));
            }
            return at;
        };
        LOGOS_TRY(const auto l_at, find_in(rel_lo, rel_mid, "left"));
        LOGOS_TRY(const auto r_at, find_in(rel_mid, s.rels.size(), "right"));
        const auto [lr, lc] = l_at;
        const auto [rr, rc] = r_at;
        if (record) [[unlikely]] {
            const auto side = [&](int r, int c) {
                return Resolution{.kind = Resolution::K::column, .col = c, .level = s.query, .range = s.rels[size_t(r)].ref};
            };
            record->push_back({name, side(lr, lc), side(rr, rc)});
        }
        s.rels[size_t(lr)].mark(size_t(lc));
        s.rels[size_t(rr)].mark(size_t(rc));
        auto a = colref(s.rels[size_t(lr)].offset + lc, s.rels[size_t(lr)].types[size_t(lc)]);
        auto b = colref(s.rels[size_t(rr)].offset + rc, s.rels[size_t(rr)].types[size_t(rc)]);
        LOGOS_TRY(auto eq, binop("=", a, b));
        cond = cond ? call(Fn::and_, SqlType{TypeId::boolean}, {cond, eq}) : eq;
        if (t.join() == JoinKind::full) {
            s.rels[size_t(lr)].hidden[size_t(lc)] = true;
            s.rels[size_t(rr)].hidden[size_t(rc)] = true;
            merged.emplace_back(a, b);
        }
        else if (t.join() == JoinKind::right) {
            s.rels[size_t(lr)].hidden[size_t(lc)] = true;
            using_first.emplace_back(rr, rc);
        }
        else {
            s.rels[size_t(rr)].hidden[size_t(rc)] = true;
            using_first.emplace_back(lr, lc);
        }
    }
    std::vector<SExpr> merged_exprs;
    if (!merged.empty()) {
        Rel m;
        m.offset = s.width;
        m.ref = t.id();
        if (resolutions) [[unlikely]] resolutions->columns[t.id()] = using_cols;   // M3 Q2: a join's, its USING columns
        for (size_t i = 0; i < merged.size(); i++) {
            LOGOS_TRY(auto both, unify({merged[i].first, merged[i].second}, "JOIN/USING"));
            const SqlType type = united_type(both);
            auto c = call(Fn::coalesce, type, std::move(both));
            m.cols.push_back(using_cols[i]);
            m.types.push_back(c->get_type());
            m.hidden.push_back(false);
            merged_exprs.push_back(std::move(c));
            using_first.emplace_back(int(s.rels.size()), int(i));
        }
        s.width += int(merged.size());
        s.rels.push_back(std::move(m));
    }
    if (!using_first.empty()) {
        // '*': the USING columns first, then the others of both sides.
        std::vector<std::pair<int, int>> star;
        for (auto x: using_first) star.push_back(x);
        for (auto x: s.star) {
            if (x.first < int(rel_lo)) continue;
            if (std::find(using_first.begin(), using_first.end(), x) != using_first.end()) continue;
            if (s.rels[size_t(x.first)].hidden[size_t(x.second)]) continue;
            star.push_back(x);
        }
        std::vector<std::pair<int, int>> head;
        for (auto x: s.star) {
            if (x.first < int(rel_lo)) head.push_back(x);
        }
        head.insert(head.end(), star.begin(), star.end());
        s.star = std::move(head);
    }
    auto item_of = [&](int slot) {
        std::string name;
        for (const auto& r: s.rels) {
            if (slot >= r.offset && slot < r.offset + int(r.cols.size())) name = r.alias;
        }
        return name;
    };
    if (t.on()) {
        auto saved = s.no_aggs;
        s.no_aggs = "JOIN conditions";
        auto aggs = s.aggs;
        s.aggs = nullptr;
        auto on = expr(t.on(), s);
        s.aggs = aggs;
        s.no_aggs = saved;
        LOGOS_TRY(auto c, std::move(on));
        LOGOS_TRY(c, boolean(c, "JOIN/ON"));
        // The ON sees its join's sides only: a FROM item before them (`a, b
        // left join c on ... a.x`) is PostgreSQL's 42P01 (Q-R14: its slot
        // shifted below the join's, a crash or wrong rows).
        std::vector<int> sl;
        slots_of(*c, sl);
        for (int x: sl) {
            if (x >= lo) continue;
            return sql_error("42P01", std::format("invalid reference to FROM-clause entry for table \"{}\"", item_of(x)));
        }
        cond = cond ? call(Fn::and_, SqlType{TypeId::boolean}, {cond, c}) : c;
    }

    if (flat) {
        if (cond) conjuncts_of(cond, conjuncts);
        return RExpr{};
    }

    // An outer join, or a join inside one: one plan of slots lo..width, its
    // sides' plans joined here (their conjuncts are this join's ON).
    RExpr lp = left, rp = right;
    // A LATERAL side may read a FROM item outside this join (`a, LATERAL f(a.x) b LEFT JOIN c
    // ON ...`): the join is a LATERAL unit then, and its frame is the query's own and those
    // columns.
    std::vector<SExpr> frame;
    bool reads_outside = false;
    auto outer_at = [](size_t i, const SExpr& e) {
        auto o = mk(BK::outer, e->get_type());
        o->set_index(int(i));
        o->set_name(e->get_name());
        set_key(*o);
        return o;
    };
    auto from_frame = [&](const SExpr& column) -> SExpr {
        if (column->get_index() >= lo) return column;
        if (!std::exchange(reads_outside, true) && s.corr) {
            for (size_t i = 0; i < s.corr->size(); i++) frame.push_back(outer_at(i, (*s.corr)[i]));
        }
        const auto at = std::ranges::find_if(frame, [&](const SExpr& f) { return same_node(*f, *column); });
        const size_t i = size_t(at - frame.begin());
        if (at == frame.end()) frame.push_back(column);
        return outer_at(i, column);
    };
    auto of_this_join = [&](const RExpr& unit) {
        std::vector<SExpr> reads;
        for (const auto& e: unit->get_exprs()) reads.push_back(with_columns<SExpr>(e, from_frame));
        return make::lateral(unit->get_in2(), std::move(reads));
    };
    auto slots_read = [](const RExpr& unit) {
        std::vector<int> sl;
        for (const auto& e: unit->get_exprs()) slots_of(*e, sl);
        return sl;
    };
    auto whole = [&](RExpr p) {
        if (reads_outside) p = make::lateral(std::move(p), std::move(frame));
        if (flatten) units->push_back(SUnit{p, lo, s.width});
        return p;
    };
    std::vector<int> shift(size_t(s.width), 0);
    for (int i = 0; i < s.width; i++) shift[size_t(i)] = i - lo;
    if (lateral_unit(lp)) {
        lp = make::lateral_join(of_this_join(lp), nullptr, shift, JoinKind::inner);
    }
    if (lateral_unit(rp)) {
        rp = of_this_join(rp);
        const bool either = t.join() == JoinKind::right || t.join() == JoinKind::full;
        if (const auto sl = slots_read(rp); either && !sl.empty()) {
            return sql_error_detail("42P10", std::format("invalid reference to FROM-clause entry for table \"{}\"", item_of(sl[0])),
                                    "The combining JOIN type must be INNER or LEFT for a LATERAL reference.");
        }
        if (!either) {
            auto p = make::lateral_join(rp, lp, shift, t.join() == JoinKind::left ? JoinKind::left : JoinKind::inner);
            if (cond) p->set_pred(remap(cond, shift));
            return whole(p);
        }
        rp = make::lateral_join(rp, nullptr, shift, JoinKind::inner);
    }
    auto p = make::outer_join(st_, t.join(), lp, rp, cond, lo, mid, s.width);
    if (!merged_exprs.empty()) {
        // The full join's USING columns after its sides' (slots lo + lw + rw ...).
        std::vector<int> map(size_t(s.width), 0);
        for (int i = 0; i < s.width; i++) map[size_t(i)] = i - lo;
        std::vector<SExpr> cols;
        std::vector<std::string> names;
        for (size_t i = 0; i < p->get_types().size(); i++) {
            cols.push_back(colref(int(i), p->get_types()[i]));
            names.emplace_back(i < p->get_names().size() ? p->get_names()[i] : std::string());
        }
        for (size_t i = 0; i < merged_exprs.size(); i++) {
            cols.push_back(remap(merged_exprs[i], map));
            names.push_back(using_cols[i]);
        }
        return whole(make::project(p, std::move(cols), std::move(names)));
    }
    return whole(p);
}

Expected<RExpr> Binder::from_clause(QueryRef q, Scope& s, TargetJoin* target)
{
    std::vector<SUnit> units;
    std::vector<SExpr> conjuncts;
    Rel own;   // the target's, away while the others are bound
    for (const auto& t: q.from()) {
        const auto before = target && units.empty() ? std::exchange(read_before, nullptr) : read_before;   // (the target: by its key)
        auto p = from_item(t, s, conjuncts, true, &units);
        read_before = before;
        LOGOS_TRY_VOID(std::move(p));
        if (target && units.size() == 1) {
            own = std::exchange(s.rels[0], Rel{});
            seen_.pop_back();   // (note_target's is there)
        }
    }
    if (target) {
        for (const auto& r: s.rels) {
            if (!r.alias.empty() && r.alias == own.alias && r.schema == own.schema) {
                return sql_error("42712", std::format("table name \"{}\" specified more than once", r.alias));
            }
        }
        s.rels[0] = std::move(own);
    }
    if (q.where()) {
        auto saved = s.aggs;
        s.aggs = nullptr;
        s.no_aggs = "WHERE";
        auto w = expr(q.where(), s);
        s.aggs = saved;
        LOGOS_TRY(auto c, std::move(w));
        LOGOS_TRY(c, boolean(c, "WHERE", leftmost_pos(q.where())));
        conjuncts_of(c, conjuncts);
    }
    if (target) target->conjuncts = conjuncts;

    return make::block(st_, std::move(units), std::move(conjuncts), s.width);
}
}   // namespace memoria::sql

