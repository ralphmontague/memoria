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

namespace memoria::sql {

namespace binder_impl {

// A plan reads its correlation frame (BK::outer) itself, not in a subquery's.
bool correlated(const BExpr& e)
{
    if (e.kind == BK::outer) return true;
    for (const auto& a: e.args) {
        if (a && correlated(*a)) return true;
    }
    for (const auto& a: e.items) {
        if (a && correlated(*a)) return true;
    }
    return (e.else_ && correlated(*e.else_)) || (e.lhs && correlated(*e.lhs));
}

bool correlated(const Plan& p)
{
    auto any = [](const std::vector<BExprP>& es) {
        for (const auto& e: es) {
            if (e && correlated(*e)) return true;
        }
        return false;
    };
    if ((p.pred && correlated(*p.pred)) || any(p.exprs) || any(p.exprs2)) return true;
    for (const auto& r: p.rows) {
        if (any(r)) return true;
    }
    // A LATERAL item's body and an apply's reads their own frame (made of in's
    // row by exprs, checked above), not this plan's (PB5: pg-boss's queue stats).
    if (p.kind == PK::lateral || p.kind == PK::apply) return p.in && correlated(*p.in);
    return (p.in && correlated(*p.in)) || (p.in2 && correlated(*p.in2));
}

int work_reads(const BExpr& e, int cte)
{
    int n = e.sub ? work_reads(*e.sub, cte) : 0;
    for (const auto& a: e.args) n += a ? work_reads(*a, cte) : 0;
    for (const auto& a: e.items) n += a ? work_reads(*a, cte) : 0;
    if (e.else_) n += work_reads(*e.else_, cte);
    if (e.lhs) n += work_reads(*e.lhs, cte);
    return n;
}

int work_reads(const Plan& p, int cte)
{
    int n = p.kind == PK::worktable && p.cte == cte;
    if (p.in) n += work_reads(*p.in, cte);
    if (p.in2) n += work_reads(*p.in2, cte);
    if (p.pred) n += work_reads(*p.pred, cte);
    for (const auto& e: p.exprs) n += e ? work_reads(*e, cte) : 0;
    for (const auto& e: p.exprs2) n += e ? work_reads(*e, cte) : 0;
    return n;
}

// PostgreSQL's checks of a recursive term (checkWellFormedRecursion): it reads
// the work table once, not in a subquery, not on an outer join's nullable
// side, not under an aggregate. Each would loop or be wrong.
Expected<void> check_recursive_term(const Plan& p, int cte, const std::string& name)
{
    auto err = [&](std::string m) { return sql_error("42P19", std::move(m)); };
    auto in_sub = [&](const BExprP& e) { return e && work_reads(*e, cte) > 0; };
    if (in_sub(p.pred)) return err(std::format("recursive reference to query \"{}\" must not appear within a subquery", name));
    for (const auto& e: p.exprs) {
        if (in_sub(e)) return err(std::format("recursive reference to query \"{}\" must not appear within a subquery", name));
    }
    if (p.kind == PK::aggregate && p.in && work_reads(*p.in, cte)) {
        return err("aggregate functions are not allowed in a recursive query's recursive term");
    }
    if (p.kind == PK::join || p.kind == PK::bind_join || p.kind == PK::lateral) {
        const bool l = p.in && work_reads(*p.in, cte), r = p.in2 && work_reads(*p.in2, cte);
        if ((p.join == JoinKind::left && r) || (p.join == JoinKind::right && l) || (p.join == JoinKind::full && (l || r))) {
            return err(std::format("recursive reference to query \"{}\" must not appear within an outer join", name));
        }
    }
    if (p.in) {
        LOGOS_TRY_VOID(check_recursive_term(*p.in, cte, name));
    }
    if (p.in2) {
        LOGOS_TRY_VOID(check_recursive_term(*p.in2, cte, name));
    }
    return {};
}
}   // namespace binder_impl

Expected<PlanP> Binder::unknowns_as_text(PlanP p)
{
    bool any = false;
    for (const auto& t: p->types) any |= t.id == TypeId::unknown;
    if (!any) return p;
    auto pr = std::make_shared<Plan>();
    pr->kind = PK::project;
    pr->in = p;
    pr->names = p->names;
    pr->origins = p->origins;
    for (size_t i = 0; i < p->types.size(); i++) {
        auto c = colref(int(i), p->types[i]);
        if (p->types[i].id == TypeId::unknown) {
            LOGOS_TRY(c, coerce(c, SqlType{TypeId::text}));
        }
        pr->types.push_back(c->type);
        pr->exprs.push_back(std::move(c));
    }
    return PlanP(pr);
}

Expected<PlanP> Binder::cte_plan(CteDef& c)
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
    PlanP a = *anchor_text;
    c.work_id = next_cte_++;
    c.work_types = a->types;
    // Its column list names the anchor's first columns (Q-R11: it replaced
    // the names whole, a longer list read past the row).
    if (c.cols.size() > a->types.size()) {
        restore();
        return sql_error("42P10", std::format("WITH query \"{}\" has {} columns available but {} columns specified", c.name,
                                              a->types.size(), c.cols.size()));
    }
    c.work_names = a->names;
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
    PlanP r = *rterm;
    LOGOS_TRY_VOID(check_recursive_term(*r, c.work_id, c.name));
    if (work_reads(*r, c.work_id) > 1) {
        return sql_error("42P19", std::format("recursive reference to query \"{}\" must not appear more than once", c.name));
    }
    if (r->types.size() != a->types.size()) {
        return sql_error("42601", "each UNION query must have the same number of columns");
    }
    // The recursive term's types are the anchor's: the UNION's type of a
    // column must be the anchor's, typmod too (PostgreSQL's 42804; Q-R11: a
    // wider type was cast back each step, which could loop forever). An
    // integer of another width is cast back, checked (22003 past the
    // anchor's): `SELECT 37 UNION ALL SELECT bigint_id ...` is taken, where
    // PostgreSQL refuses it.
    bool cast_needed = false;
    for (size_t i = 0; i < a->types.size(); i++) {
        if (is_integer(a->types[i].id) && is_integer(r->types[i].id)) {
            if (r->types[i].id != a->types[i].id) cast_needed = true;
            continue;
        }
        const auto t = common_type(a->types[i], r->types[i]);
        const int mod = a->types[i].mod == r->types[i].mod ? a->types[i].mod : -1;
        if (!t || t->id != a->types[i].id || (t->id == TypeId::array && t->elem != a->types[i].elem) || mod != a->types[i].mod) {
            const SqlType overall{t ? t->id : r->types[i].id, mod, t ? t->elem : r->types[i].elem};
            return sql_error("42804", std::format("recursive query \"{}\" column {} has type {} in non-recursive term but type {} overall",
                                                  c.name, i + 1, tname(a->types[i]), tname(overall)));
        }
        if (r->types[i].id != a->types[i].id) cast_needed = true;
    }
    if (cast_needed) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::project;
        p->in = r;
        p->types = a->types;
        p->names = a->names;
        for (size_t i = 0; i < a->types.size(); i++) {
            LOGOS_TRY(auto x, coerce(colref(int(i), r->types[i]), a->types[i]));
            p->exprs.push_back(x);
        }
        r = p;
    }
    auto p = std::make_shared<Plan>();
    p->kind = PK::recursive;
    p->in = a;
    p->in2 = r;
    p->all = q.all();
    p->cte = c.work_id;
    p->types = a->types;
    p->names = c.work_names;
    c.work_id = 0;
    return p;
}

// A relation of FROM: a table, a view, a CTE, a subquery. Its plan's rows are
// the relation's columns; the scope gets its Rel.
Expected<PlanP> Binder::relation(RangeRef t, Scope& s)
{
    auto r = relation_body(t, s);
    if (!r && t.pos() && !view_depth_ && t.kind() != TableRef::K::subquery && t.kind() != TableRef::K::join) [[unlikely]] {
        return Unexpected(with_position(std::move(r.error()), t.pos()));
    }
    return r;
}

Expected<PlanP> Binder::relation_body(RangeRef t, Scope& s)
{
    if (t.has_col_defs() && t.kind() != TableRef::K::function) [[unlikely]] {
        // PB1: gram.y's alias_clause of a table or a subquery takes names only.
        const auto defs = t.col_defs();
        const auto& d = defs[0].type;
        const auto word = d.name.substr(0, d.name.find(' '));
        return sql_error_at("42601", std::format("syntax error at or near \"{}\"", word), d.pos);
    }
    PlanP plan;
    std::string alias = t.alias();
    std::string rel_schema;
    std::vector<BExprP> lat_corr;   // LATERAL's: its correlation values over the FROM's slots
    std::vector<ColumnOrigin> origins;
    std::vector<int> pk_cols;   // a table's primary key (F67)
    std::vector<int> not_null_cols;
    uint32_t table_oid = 0;
    std::string ext_key;
    auto own_origins = [&](uint64_t rid, size_t n) {
        table_oid = st_.catalog().pg_oid(rid);
        const uint32_t oid = st_.catalog().pg_oid(rid);
        for (size_t i = 0; i < n; i++) origins.push_back(ColumnOrigin{oid, int16_t(i + 1)});
    };
    if (t.kind() == TableRef::K::subquery && t.lateral()) {
        lateral_++;
        auto lq = query(t.query(), &s, &lat_corr);
        lateral_--;
        LOGOS_TRY(plan, std::move(lq));
        origins = plan->origins;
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
        // Named and VARIADIC arguments as positional ones.
        std::vector<ExprRef> targs(t.args().begin(), t.args().end());
        const std::string fq = t.schema().empty() || t.schema() == "pg_catalog" ? t.name() : t.schema() + "." + t.name();
        const bool user = user_named(fq);
        if (!user && (!t.arg_names().empty() || t.variadic() >= 0)) {
            const ExprRef fe = made_.call(t.name(), targs, t.pos(), t.arg_names().strings(), t.arg_name_pos(), t.variadic());
            LOGOS_TRY(auto n, named_args(fe, fs));
            if (n.kind() != EK::func) return sql_error("0A000", std::format("VARIADIC arguments of {} in FROM are not supported", t.name()));
            targs.assign(n.args().begin(), n.args().end());
        }
        std::vector<BExprP> args;
        for (ExprRef a: targs) {
            LOGOS_TRY(auto e, expr(a, fs));
            args.push_back(std::move(e));
        }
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
            for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->type);
            return r;
        };
        if (t.has_jtable()) {
            LOGOS_TRY(plan, json_table(t, fs));
            if (alias.empty()) alias = "json_table";
            if (t.col_aliases().size() > plan->types.size()) {
                return Unexpected(unplaced(sql_error("42P10", std::format("JSON_TABLE function has {} columns available but {} columns specified",
                                                                          plan->types.size(), t.col_aliases().size()))
                                               .error()));
            }
        }
        else if (t.name() == "pg_get_keywords" && (t.schema().empty() || t.schema() == "pg_catalog")) {
            // pg_get_keywords(): PostgreSQL's columns, the grammar's words.
            if (!args.empty()) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            plan = std::make_shared<Plan>();
            plan->kind = PK::values;
            const SqlType text{TypeId::text};
            for (const auto& k: sql_keywords()) {
                const bool u = k.catcode == 'U';
                plan->rows.push_back({constant(Value::of_text(TypeId::text, k.word), text),
                                      constant(Value::of_text(TypeId::text, u ? "U" : "R"), text),
                                      constant(Value::of_bool(k.bare), SqlType{TypeId::boolean}),
                                      constant(Value::of_text(TypeId::text, u ? "unreserved" : "reserved"), text),
                                      constant(Value::of_text(TypeId::text, k.bare ? "can be bare label" : "requires AS"), text)});
            }
            plan->types = {text, text, SqlType{TypeId::boolean}, text, text};
            plan->names = {"word", "catcode", "barelabel", "catdesc", "baredesc"};
            if (alias.empty()) alias = t.name();
        }
        else if ((t.name() == "pg_available_extensions" || t.name() == "pg_available_extension_versions") &&
                 (t.schema().empty() || t.schema() == "pg_catalog")) {
            // E1 (docs/sql-fts-extensions-design.md): the built-in extensions,
            // the installed versions (psql's \dx).
            if (!args.empty()) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            plan = std::make_shared<Plan>();
            plan->kind = PK::values;
            const SqlType name{TypeId::name}, text{TypeId::text}, boolean{TypeId::boolean};
            auto txt = [&](std::string_view v) { return constant(Value::of_text(TypeId::text, std::string(v)), text); };
            auto nm = [&](std::string_view v) { return constant(Value::of_text(TypeId::name, std::string(v)), name); };
            auto installed = [&](const BuiltinExtension& b) -> std::optional<std::string> {
                if (b.name == "plpgsql") return std::string("1.0");
                if (auto x = st_.catalog().extension(b.name)) return x->version;
                return std::nullopt;
            };
            if (t.name() == "pg_available_extensions") {
                for (const auto& b: builtin_extensions()) {
                    const auto v = installed(b);
                    plan->rows.push_back({nm(b.name), txt(b.default_version), v ? txt(*v) : constant(Value::null_of(TypeId::text), text),
                                          txt(b.comment)});
                }
                plan->types = {name, text, text, text};
                plan->names = {"name", "default_version", "installed_version", "comment"};
            }
            else {
                for (const auto& b: builtin_extensions()) {
                    const auto v = installed(b);
                    for (auto ver: b.versions) {
                        plan->rows.push_back({nm(b.name), txt(ver), constant(Value::of_bool(v && *v == ver), boolean),
                                              constant(Value::of_bool(b.superuser), boolean), constant(Value::of_bool(b.trusted), boolean),
                                              constant(Value::of_bool(b.relocatable), boolean),
                                              b.name == "plpgsql" ? nm("pg_catalog") : constant(Value::null_of(TypeId::name), name),
                                              constant(Value::null_of(TypeId::array), SqlType::array_of(name)), txt(b.comment)});
                    }
                }
                plan->types = {name, text, boolean, boolean, boolean, boolean, name, SqlType::array_of(name), text};
                plan->names = {"name", "version", "installed", "superuser", "trusted", "relocatable", "schema", "requires", "comment"};
            }
            if (alias.empty()) alias = t.name();
        }
        else if ((t.name() == "aclexplode" || t.name() == "pg_options_to_table") && (t.schema().empty() || t.schema() == "pg_catalog")) {
            // CL7: aclexplode(aclitem[]): a project_set over one row, a column a
            // SrfCall; PB5: pg_options_to_table(text[]) as it (tsrf 1).
            const bool options = t.name() == "pg_options_to_table";
            const SqlType acls = SqlType::array_of(SqlType{options ? TypeId::text : TypeId::aclitem});
            if (args.size() != 1 || !(is_unknown(args[0]) || args[0]->type == acls)) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            LOGOS_TRY(args[0], coerce(args[0], acls));
            const auto cols = options ? options_table_columns() : aclexplode_columns();
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < cols.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::aclexplode;
                c.tsrf = options ? 1 : 0;
                c.col = int(i);
                c.type = cols[i].type;
                c.args = {args[0]};
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(cols[i].type);
                plan->names.push_back(cols[i].name);
            }
            if (alias.empty()) alias = t.name();
        }
        else if (const int jr = json_record_fn(t.name()); jr >= 0 && (t.schema().empty() || t.schema() == "pg_catalog")) {
            // PB1 (docs/sql-pgboss-design.md): json[b]_to_record[set] (a column
            // definition list's columns), json[b]_populate_record[set] (its
            // base's type's): a project_set over one row, a column a SrfCall.
            const SqlType jt{jr & 1 ? TypeId::jsonb : TypeId::json};
            const bool populate = jr & 4;
            if (args.size() != (populate ? 2u : 1u) || !(is_unknown(args.back()) || args.back()->type.id == jt.id)) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            LOGOS_TRY(args.back(), coerce(args.back(), jt));
            std::vector<RecordField> fields;
            int32_t bshape = -1;
            bool anon = false;
            if (populate) {
                if (is_unknown(args[0])) {
                    return sql_error("42804", "could not determine polymorphic type because input has type unknown");
                }
                if (args[0]->type.id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", t.name()));
                if (!record_shape_name(args[0]->type.mod)) {
                    // A record of no type (ROW(...), NULL::record): the result
                    // is record, its columns a column definition list's; a
                    // base's own shape matched against it as it runs.
                    if (!t.has_col_defs()) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos());
                    fields = cdefs;
                    cdefs_taken = true;
                    anon = true;
                    bshape = args[0]->type.mod;
                }
                else {
                    if (t.has_col_defs()) {
                        return sql_error_at("42601", "a column definition list is only allowed for functions returning \"record\"", t.col_defs_pos());
                    }
                    const auto fs = record_shape_fields(args[0]->type.mod);
                    fields.assign(fs.begin(), fs.end());
                }
            }
            else {
                if (!t.has_col_defs()) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos());
                fields = cdefs;
                cdefs_taken = true;
            }
            const int32_t shape = record_shape(fields);
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < fields.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::json_record;
                c.jrec = uint8_t(jr | (anon ? 8 : 0));
                c.shape = shape;
                c.bshape = bshape;
                c.col = int(i);
                c.type = fields[i].type;
                c.args = args;
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(fields[i].type);
                plan->names.push_back(fields[i].name);
            }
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
                if (args.size() != 1 || !(is_unknown(args[0]) || args[0]->type.id == jt.id)) {
                    return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
                }
                LOGOS_TRY(args[0], coerce(args[0], jt));
            }
            const auto cols = json_srf_columns(js->first, jt);
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < cols.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::json;
                c.jsrf = js->first;
                c.col = int(i);
                c.type = cols[i].type;
                c.args = js->first == JsonSrf::path_query ? args : std::vector<BExprP>{args[0]};
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(cols[i].type);
                plan->names.push_back(cols[i].name);
            }
            if (alias.empty()) alias = t.name();
            // A function without OUT parameters: its column is its alias
            // (json(b)_array_elements' is `value`).
            else if (t.col_aliases().empty() && js->first == JsonSrf::path_query) plan->names = {alias};
        }
        else if ((t.name() == "regexp_matches" || t.name() == "regexp_split_to_table") && (args.size() == 2 || args.size() == 3)
                 && std::ranges::all_of(args, [](const BExprP& a) { return is_unknown(a) || is_string(a->type.id); })) {
            // docs/sql-regex-design.md, R2: regexp_matches a text[] a match;
            // regexp_split_to_table the pieces, unnest of regexp_split_to_array's.
            for (auto& a: args) {
                if (a->type.id != TypeId::text) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
                }
            }
            const SqlType texts = SqlType::array_of(SqlType{TypeId::text});
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->in = one;
            if (t.name() == "regexp_matches") {
                plan->kind = PK::project_set;
                SrfCall c;
                c.kind = SrfCall::Kind::regexp_matches;
                c.type = texts;
                c.args = std::move(args);
                plan->srfs.push_back(std::move(c));
                plan->types = {texts};
            }
            else {
                plan->kind = PK::range;
                plan->series = true;
                plan->unnest = true;
                plan->exprs = {call(Fn::regexp_split_table, texts, std::move(args))};
                plan->types = {SqlType{TypeId::text}};
            }
            plan->names = {alias.empty() || !t.col_aliases().empty() ? t.name() : alias};
            if (alias.empty()) alias = t.name();
        }
        else if ((t.name() == "unnest" && args.size() == 1 && args[0]->type.id == TypeId::tsvector)
                 || (tsearch::srf_of(t.name()) && (t.schema().empty() || t.schema() == "pg_catalog"))) {
            // FTS1: unnest(tsvector), FTS2: ts_parse, ts_token_type, ts_debug,
            // ts_stat: a project_set over one row, a column a SrfCall.
            const auto f = tsearch::srf_of(t.name()).value_or(tsearch::Srf::unnest);
            if (f != tsearch::Srf::unnest) {
                LOGOS_TRY_VOID(ts_srf_args(uint8_t(f), t.name(), args));
            }
            const auto cols = tsearch::srf_columns(f);
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project_set;
            plan->in = one;
            for (size_t i = 0; i < cols.size(); i++) {
                SrfCall c;
                c.kind = SrfCall::Kind::tsearch;
                c.tsrf = uint8_t(f);
                c.col = int(i);
                c.type = cols[i].type;
                c.args = args;
                plan->srfs.push_back(std::move(c));
                plan->types.push_back(cols[i].type);
                plan->names.push_back(cols[i].name);
            }
            if (alias.empty()) alias = t.name();
        }
        else if (t.name() == "unnest" || split || ranged_srf || (t.name() == "pg_listening_channels" && args.empty())) {
            // unnest(array): its elements, a row each; pg_listening_channels():
            // the session's channels' (docs/sql-notify-design.md).
            if (t.name() == "pg_listening_channels") {
                args.push_back(call(Fn::listening_channels, SqlType::array_of(SqlType{TypeId::text}), {}));
            }
            if (t.name() == "unnest" && args.size() >= 2
                && std::ranges::all_of(args, [](const BExprP& a) { return a->type.id == TypeId::array; })) {
                // H-R8: unnest(a, b, ...) in FROM (PostgreSQL's ROWS FROM of each
                // unnest): the arrays side by side, the shorter ones' rows NULL.
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::project_set;
                plan->in = one;
                for (auto& a: args) {
                    SrfCall c;
                    c.kind = SrfCall::Kind::unnest;
                    const SqlType et = a->type.element();
                    c.type = et.id == TypeId::unknown ? SqlType{TypeId::text} : et;
                    c.args = {a};
                    plan->types.push_back(c.type);
                    plan->names.push_back("unnest");
                    plan->srfs.push_back(std::move(c));
                }
                if (alias.empty()) alias = t.name();
            }
            else if (args.size() != 1 || args[0]->type.id != TypeId::array) {
                return missing_function(std::format("{}({})", t.name(), arg_types()), t.name(), args.size());
            }
            else {
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::range;
                plan->series = true;
                plan->unnest = true;
                plan->in = one;
                const SqlType et = args[0]->type.element();
                plan->exprs = std::move(args);
                plan->types = {et.id == TypeId::unknown ? SqlType{TypeId::text} : et};
                plan->names = {t.name()};
                if (alias.empty()) alias = t.name();
                else if (t.col_aliases().empty()) plan->names = {alias};
            }
        }
        else if (t.name() != "generate_series" && !subscripts) {
            // Another function: a scalar one's value as one row, PostgreSQL's; a
            // composite's fields its columns (pg_input_error_info's).
            const ExprRef fe = user ? made_.call(fq, targs, t.pos(), t.arg_names().strings(), t.arg_name_pos(), t.variadic()) : made_.call(fq, targs, t.pos());
            // A user function's set (docs/sql-functions-design.md): a project_set
            // over one row, a column each of its result's.
            std::vector<SrfCall> fsrfs;
            fs.srfs = &fsrfs;
            LOGOS_TRY(auto v, expr(fe, fs));
            fs.srfs = nullptr;
            if (resolutions) [[unlikely]] {   // M3 Q1: the call's, the FROM item's
                if (auto n = resolutions->nodes.extract(fe.id())) {
                    n.key() = t.id();
                    resolutions->nodes.insert(std::move(n));
                }
            }
            if (v->kind == BK::srf && fsrfs.size() == 1 && fsrfs[0].kind == SrfCall::Kind::partition) {
                // P1b: pg_partition_ancestors (a column), pg_partition_tree (its record's).
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::project_set;
                plan->in = one;
                if (fsrfs[0].tsrf == 1) {
                    const auto cols = partition_tree_columns();
                    for (size_t i = 0; i < cols.size(); i++) {
                        SrfCall c = fsrfs[0];
                        c.col = int(i);
                        c.type = cols[i].type;
                        plan->srfs.push_back(std::move(c));
                        plan->types.push_back(cols[i].type);
                        plan->names.push_back(cols[i].name);
                    }
                }
                else {
                    SrfCall c = fsrfs[0];
                    c.col = 0;
                    plan->srfs.push_back(c);
                    plan->types.push_back(c.type);
                    plan->names.push_back("relid");   // its OUT parameter's
                }
                if (alias.empty()) alias = t.name();
            }
            else if (v->kind == BK::srf && fsrfs.size() == 1 && fsrfs[0].kind == SrfCall::Kind::user) {
                SrfCall base = fsrfs[0];
                LOGOS_TRY(base.ufn, col_defs_applied(t, base.ufn, cdefs));
                if (t.has_col_defs()) base.type = base.ufn->ret;
                cdefs_taken = true;
                const Function& uf = *base.ufn;
                auto one = std::make_shared<Plan>();
                one->kind = PK::one;
                plan = std::make_shared<Plan>();
                plan->kind = PK::project_set;
                plan->in = one;
                if (uf.ret.id == TypeId::record && !uf.cols.empty()) {
                    for (size_t i = 0; i < uf.cols.size(); i++) {
                        SrfCall c = base;
                        c.col = int(i);
                        c.type = uf.cols[i].second;
                        plan->srfs.push_back(std::move(c));
                        plan->types.push_back(uf.cols[i].second);
                        plan->names.push_back(uf.cols[i].first);
                    }
                }
                else {
                    SrfCall c = base;
                    c.col = 0;
                    plan->srfs.push_back(std::move(c));
                    plan->types.push_back(base.type);
                    // One OUT or TABLE column: its name; else the alias, the function's.
                    plan->names.push_back(!uf.cols.empty() ? uf.cols[0].first : alias.empty() ? t.name() : alias);
                }
                if (alias.empty()) alias = t.name();
            }
            else {
            if (v->kind == BK::srf) return sql_error("0A000", "set-returning functions must appear at top level of FROM");
            if (v->kind == BK::call && v->fn == Fn::user && v->ufn) {
                LOGOS_TRY(v->ufn, col_defs_applied(t, v->ufn, cdefs));
                if (t.has_col_defs()) v->type = v->ufn->ret;
                cdefs_taken = true;
            }
            auto one = std::make_shared<Plan>();
            one->kind = PK::one;
            plan = std::make_shared<Plan>();
            plan->kind = PK::project;
            plan->in = one;
            const auto fields = v->type.id == TypeId::record ? record_shape_fields(v->type.mod) : std::span<const RecordField>{};
            if (!fields.empty()) {
                for (size_t i = 0; i < fields.size(); i++) {
                    plan->exprs.push_back(call(Fn::record_field, fields[i].type,
                                               {v, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})}));
                    plan->types.push_back(fields[i].type);
                    plan->names.push_back(fields[i].name);
                }
            }
            else {
                plan->types = {v->type};
                plan->exprs.push_back(std::move(v));
                plan->names = {alias.empty() ? t.name() : alias};   // a scalar function's column is its alias
            }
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
            const TypeId id = a->type.id;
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
        auto one = std::make_shared<Plan>();
        one->kind = PK::one;
        plan = std::make_shared<Plan>();
        plan->kind = PK::range;
        plan->series = true;
        plan->in = one;
        plan->exprs = std::move(args);
        plan->types = {SqlType{rt}};
        plan->names = {t.name()};
        if (alias.empty()) alias = t.name();
        else if (t.col_aliases().empty()) plan->names = {alias};   // PostgreSQL: a scalar function's column is its alias
        }
        if (t.has_col_defs() && !cdefs_taken) {
            return sql_error_at("42601", "a column definition list is only allowed for functions returning \"record\"", t.col_defs_pos());
        }
    }
    else if (t.kind() == TableRef::K::subquery) {
        // Not LATERAL: the enclosing query's scope, this query's frame.
        from_sub_.push_back(depth_);
        auto sq = query(t.query(), s.parent, s.corr);
        from_sub_.pop_back();
        LOGOS_TRY(plan, std::move(sq));
        LOGOS_TRY(plan, unknowns_as_text(plan));
        origins = plan->origins;
        if (alias.empty() || alias == "*subquery*") {
            alias = "";
        }
    }
    else {
        const bool aliased = !alias.empty();
        if (alias.empty()) {
            alias = t.name();
        }
        CteDef* cte = nullptr;
        for (auto it = cte_env_.rbegin(); it != cte_env_.rend() && t.schema().empty(); ++it) {
            if ((*it)->name == t.name()) {
                cte = *it;
                break;
            }
        }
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
            if (cte->work_id) {
                cte->work_used = true;
                plan = std::make_shared<Plan>();
                plan->kind = PK::worktable;
                plan->cte = cte->work_id;
                plan->types = cte->work_types;
                plan->names = cte->work_names;
            }
            else {
                LOGOS_TRY(plan, cte_plan(*cte));
                if (s.parent != cte->parent && correlated(*plan)) {
                    // Its correlation frame is its own level's, not this one's.
                    return sql_error("0A000", std::format("WITH query \"{}\" refers to an outer query's columns: it is read "
                                                          "only at the level of its WITH, not in a subquery", cte->name));
                }
                if (!cte->cols.empty()) {
                    if (cte->cols.size() > plan->names.size()) {
                        return sql_error("42P10", std::format("WITH query \"{}\" has {} columns available but {} columns specified",
                                                              cte->name, plan->names.size(), cte->cols.size()));
                    }
                    for (size_t i = 0; i < cte->cols.size(); i++) plan->names[i] = cte->cols[i];
                }
                origins = plan->origins;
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
            need_relation(v->oid, 'r', "view", v->name, nullptr, nullptr);   // G7b2
            view_depth_++;
            view_keys_.push_back(std::string(key));
            // Its relations: its owner's privileges and policies; H-R5: a
            // security_invoker view's the reader's (an enclosing view's owner).
            perm_as_.push_back(v->security_invoker() ? AsInvoker : st_.catalog().owner_of(v->oid));
            view_locking_ = locking_;   // P1a: FOR UPDATE | SHARE reaches its relations (markQueryForLocking)
            auto p = query(*v->query, nullptr, nullptr);
            perm_as_.pop_back();
            view_keys_.pop_back();
            view_depth_--;
            cte_env_ = saved;
            LOGOS_TRY(plan, std::move(p));
            for (size_t i = 0; i < v->cols.size() && i < plan->names.size(); i++) plan->names[i] = v->cols[i];
            own_origins(v->oid, plan->names.size());   // PostgreSQL's: the view's columns, not its tables'
        }
        else if (auto ext = st_.catalog().external(key)) {
            plan = std::make_shared<Plan>();
            plan->kind = PK::external;
            plan->ext = ext;
            ext_key = key;
            if (ext->name == "pg_hba_file_rules" && st_.catalog().has_roles()) {   // CL6
                PermNeed n;
                n.kind = 'S';
                n.name = ext->name;
                perms.push_back(std::move(n));
            }
            plan->pattern = scan_pattern_of(*ext);
            plan->types = ext->types;
            plan->names = ext->cols;
        }
        else if (auto seq = st_.catalog().sequence(key)) {
            // A sequence's one row (SQ1).
            LOGOS_TRY(auto ext, sequence_relation(seq));
            plan = std::make_shared<Plan>();
            plan->kind = PK::external;
            plan->ext = ext;
            plan->pattern = scan_pattern_of(*ext);
            plan->types = ext->types;
            plan->names = ext->cols;
            own_origins(seq->oid, ext->cols.size());
            need_relation(seq->oid, 's', "sequence", seq->name, nullptr, nullptr);   // G7b2
        }
        else if (auto tab = st_.catalog().table(key)) {
            if (!tab->populated && check_populated) {   // G11: ExecCheckRelationsScannable's
                return Unexpected(unplaced(sql_error_detail_hint("55000", std::format("materialized view \"{}\" has not been populated", tab->name),
                                                                 "", "Use the REFRESH MATERIALIZED VIEW command.").error()));
            }
            if (locking_ && tab->matview()) {   // H-R7: CheckValidRowMarkRel's
                return Unexpected(unplaced(sql_error("42809", std::format("cannot lock rows in materialized view \"{}\"", tab->name)).error()));
            }
            if (locking_ && !st_.catalog().temporary(key)) locks_rows = true;   // CC4: the transaction's first write
            plan = std::make_shared<Plan>();
            plan->kind = PK::scan;
            plan->table = tab;
            for (const auto& c: tab->cols) {
                plan->types.push_back(c.type);
                plan->names.push_back(c.name);
            }
            plan->cols_used = std::make_shared<std::vector<uint8_t>>(tab->cols.size(), uint8_t(0));
            need_relation(tab->oid, 'r', tab->matview() ? "materialized view" : "table", tab->name, tab, plan->cols_used);   // G7b2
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
                LOGOS_TRY(auto pred, rls_filter(*tab, locking_ ? "wr" : "r", ""));
                auto f = std::make_shared<Plan>();
                f->kind = PK::filter;
                f->types = plan->types;
                f->names = plan->names;
                f->cols_used = std::exchange(plan->cols_used, nullptr);
                f->pred = std::move(pred);
                f->in = std::move(plan);
                plan = std::move(f);
            }
            // H-R1: a table the statement's CTEs write, read by the
            // statement: the rows the plan reads before they run (a work
            // table; the plan reads every column).
            if (snap_keys_ && snap_keys_->contains(key)) {
                auto w = std::make_shared<Plan>();
                w->kind = PK::worktable;
                w->cte = -1000000 - int(snapshots.size());
                w->types = plan->types;
                w->names = plan->names;
                w->cols_used = std::exchange(plan->cols_used, nullptr);
                snapshots.emplace_back(w->cte, std::move(plan));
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
        auto wp = std::make_shared<Plan>();
        wp->kind = PK::window;
        wp->in = plan;
        wp->types = plan->types;
        wp->names = plan->names;
        WinSpec w;
        w.fn = WinFn::row_number;
        w.type = SqlType{TypeId::int8};
        wp->types.push_back(w.type);
        wp->names.push_back("ordinality");
        wp->wins.push_back(std::move(w));
        if (!origins.empty()) origins.push_back(ColumnOrigin{});
        plan = wp;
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
    rel.cols = plan->names;
    if (t.col_aliases().size() > rel.cols.size()) {
        return sql_error("42P10", std::format("table \"{}\" has {} columns available but {} columns specified", alias,
                                              rel.cols.size(), t.col_aliases().size()));
    }
    for (size_t i = 0; i < t.col_aliases().size(); i++) rel.cols[i] = t.col_aliases()[i];
    rel.types = plan->types;
    rel.offset = s.width;
    rel.hidden.assign(rel.cols.size(), false);
    rel.used = plan->cols_used;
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
        auto u = std::make_shared<Plan>();
        u->kind = PK::lateral;
        u->in2 = plan;
        u->exprs = std::move(lat_corr);
        u->types = plan->types;
        u->names = plan->names;
        u->join = JoinKind::inner;
        plan = u;
    }
    return plan;
}
namespace binder_impl {

bool is_lateral_unit(const PlanP& p)
{
    return p && p->kind == PK::lateral && !p->in;
}

// A LATERAL unit joined to `in` (null: alone), its frame's values remapped to in's row.
PlanP lateral_join(const PlanP& unit, PlanP in, const std::vector<int>& map, ast::JoinKind join)
{
    if (!in) {
        in = std::make_shared<Plan>();
        in->kind = PK::one;
    }
    auto j = std::make_shared<Plan>();
    j->kind = PK::lateral;
    j->join = join;
    j->in = in;
    j->in2 = unit->in2;
    for (const auto& e: unit->exprs) j->exprs.push_back(remap(e, map));
    j->types = in->types;
    j->types.insert(j->types.end(), unit->types.begin(), unit->types.end());
    j->names = in->names;
    j->names.insert(j->names.end(), unit->names.begin(), unit->names.end());
    return j;
}
}   // namespace binder_impl

bool key_compatible(SqlType col, SqlType val)
{
    return col.id == val.id || (is_integer(col.id) && is_integer(val.id));
}

// A conjunct a GIN index reads for (G3): `col op x`, `col` an indexed column of the
// table (its slots `of_table`'s, `lo` its first), `x` over no slot; nothing else.
std::shared_ptr<const GinRead> gin_read(const BExpr& e, const std::vector<GinIndex>& gins, const std::function<bool(int)>& of_table, int lo)
{
    if (e.kind != BK::call && e.kind != BK::like) return nullptr;
    BExprP col, val;
    std::optional<GinStrategy> st;
    if (e.fn == Fn::json_fn && e.args.size() == 3 && e.args[0]->kind == BK::constant) {
        const auto f = JsonFn(e.args[0]->val.i);
        st = f == JsonFn::contains ? std::optional(GinStrategy::contains)
             : f == JsonFn::exists ? std::optional(GinStrategy::exists)
             : f == JsonFn::exists_any ? std::optional(GinStrategy::exists_any)
             : f == JsonFn::exists_all ? std::optional(GinStrategy::exists_all)
             : f == JsonFn::path_exists ? std::optional(GinStrategy::path_exists)
             : f == JsonFn::path_match ? std::optional(GinStrategy::path_match) : std::nullopt;
        col = e.args[1];
        val = e.args[2];
    }
    else if (e.fn == Fn::array_contains && e.args.size() == 2) {
        st = GinStrategy::contains;
        col = e.args[0];
        val = e.args[1];
    }
    else if ((e.fn == Fn::array_overlap || e.fn == Fn::eq) && e.args.size() == 2 && e.args[0]->type.id == TypeId::array) {
        st = e.fn == Fn::eq ? GinStrategy::equal : GinStrategy::overlap;
        col = e.args[0];
        val = e.args[1];
        if (col->kind != BK::column) std::swap(col, val);
    }
    else if (e.args.size() == 2 && (e.fn == Fn::trgm_similarity_op || e.fn == Fn::trgm_word_similarity_op
                                    || e.fn == Fn::trgm_word_similarity_commutator_op || e.fn == Fn::trgm_strict_word_similarity_op
                                    || e.fn == Fn::trgm_strict_word_similarity_commutator_op)) {
        // R2 (docs/sql-fts-extensions-design.md): pg_trgm's operators; `x <% col`
        // is `col %> x`, `%` either way round.
        const bool word = e.fn == Fn::trgm_word_similarity_op || e.fn == Fn::trgm_word_similarity_commutator_op;
        const bool strict = e.fn == Fn::trgm_strict_word_similarity_op || e.fn == Fn::trgm_strict_word_similarity_commutator_op;
        st = word ? GinStrategy::word_similarity : strict ? GinStrategy::strict_word_similarity : GinStrategy::similarity;
        const bool col_right = e.fn == Fn::trgm_word_similarity_op || e.fn == Fn::trgm_strict_word_similarity_op;
        col = e.args[col_right ? 1 : 0];
        val = e.args[col_right ? 0 : 1];
        if (e.fn == Fn::trgm_similarity_op && col->kind != BK::column) std::swap(col, val);
    }
    else if (e.fn == Fn::eq && e.args.size() == 2 && is_string(e.args[0]->type.id) && is_string(e.args[1]->type.id)) {
        st = GinStrategy::equal;   // R2: a text's = by gin_trgm_ops
        col = e.args[0];
        val = e.args[1];
        if (col->kind != BK::column) std::swap(col, val);
    }
    if (e.fn == Fn::ts_fn && e.args.size() == 3 && e.args[0]->kind == BK::constant) {
        // FTS4: tsvector @@ tsquery either way round (tsvector_ops); a tsquery's
        // col @> x, x <@ col (tsquery_ops' contains), col <@ x, x @> col (contained).
        const auto name = tsearch::signatures()[size_t(e.args[0]->val.i)].name;
        const bool first = e.args[1]->kind == BK::column;
        if (name == "ts_match_vq" || name == "ts_match_qv") {
            st = GinStrategy::ts_match;
            col = e.args[name == "ts_match_vq" ? 1 : 2];
            val = e.args[name == "ts_match_vq" ? 2 : 1];
        }
        else if (name == "tsq_mcontains" || name == "tsq_mcontained") {
            col = e.args[first ? 1 : 2];
            val = e.args[first ? 2 : 1];
            st = (name == "tsq_mcontains") == first ? GinStrategy::contains : GinStrategy::contained;
        }
    }
    if ((e.fn == Fn::regex || e.fn == Fn::regex_i) && e.kind == BK::call && e.args.size() == 2) {
        // R2b: col ~ x, col ~* x (gin_trgm_ops).
        st = e.fn == Fn::regex ? GinStrategy::regex : GinStrategy::iregex;
        col = e.args[0];
        val = e.args[1];
    }
    if (e.kind == BK::like && !e.negated && e.args.size() == 2) {
        // R2: LIKE, ILIKE (no ESCAPE: the pattern's escape is the backslash).
        st = e.flag ? GinStrategy::ilike : GinStrategy::like;
        col = e.args[0];
        val = e.args[1];
    }
    // R2: a varchar column as text (binary-coercible, PostgreSQL's): the column.
    if (st && col && col->kind == BK::cast && col->args.size() == 1 && col->args[0]->kind == BK::column
        && is_string(col->type.id) && col->type.id != TypeId::bpchar && col->args[0]->type.id == TypeId::varchar) {
        col = col->args[0];
    }
    if (!st || !col) return nullptr;
    std::vector<int> vs;
    slots_of(*val, vs);
    if (!vs.empty()) return nullptr;
    // FTS4: an expression of the table's columns an index's expression
    // (to_tsvector('english', body)): its key with the table's slots as the
    // index's (bound over the table alone).
    std::string expr_key;
    if (col->kind != BK::column) {
        std::vector<int> cs;
        slots_of(*col, cs);
        if (cs.empty() || !std::ranges::all_of(cs, of_table)) return nullptr;
        if (std::ranges::none_of(gins, [](const GinIndex& g) { return g.ix != nullptr; })) return nullptr;
        std::vector<int> map(size_t(*std::ranges::max_element(cs)) + 1, -1);
        for (int c: cs) map[size_t(c)] = c - lo;
        expr_key = remap(col, map)->key;
    }
    else if (!of_table(col->index)) {
        return nullptr;
    }
    const int local = col->kind == BK::column ? col->index - lo : -1;
    for (const auto& g: gins) {
        if (!gin_supports(GinOpclass(g.opclass), *st)) continue;
        if (local >= 0 ? g.col != local : (!g.ix || g.expr_key != expr_key)) continue;
        auto r = std::make_shared<GinRead>();
        r->ctr = g.ctr;
        r->opclass = g.opclass;
        r->strategy = uint8_t(*st);
        r->col = uint32_t(local);
        r->query = val;
        r->index = g.name;
        return r;
    }
    return nullptr;
}

IndexRead choose_index(StoreAccess& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs, size_t need_from,
                       const std::vector<ColumnBound>& ranges)
{
    const int64_t rows = std::max<int64_t>(1, t.size_hint - 1);
    IndexRead best;
    for (const auto& [ctr, cols]: st.catalog().indexes_of(t)) {
        IndexRead ch;
        ch.ctr = ctr;
        bool needed = need_from >= eqs.size();
        for (int c: cols) {
            size_t at = eqs.size();
            for (size_t i = 0; i < eqs.size(); i++) {
                if (eqs[i].first == uint32_t(c)) {
                    at = i;
                    break;
                }
            }
            if (at == eqs.size()) break;
            needed = needed || at >= need_from;
            ch.cols.push_back(uint32_t(c));
            ch.vals.push_back(eqs[at].second);
        }
        if (!needed) continue;
        bool unique = false;
        for (const auto& k: t.uniques) unique = unique || (k.ctr == ctr && k.cols.size() == ch.cols.size());
        ch.est = unique ? 1 : ch.cols.empty() ? rows : std::max<int64_t>(1, rows / int64_t(10 * ch.cols.size()));
        // The next column's values (IN), else its range (not with a unique
        // key bound whole).
        if (!unique && ch.cols.size() < cols.size()) {
            const uint32_t next = uint32_t(cols[ch.cols.size()]);
            for (const auto& b: ranges) {
                if (b.col != next || b.items.empty()) continue;
                ch.in_items = b.items;
                ch.cols.push_back(next);
                bool unique_in = false;
                for (const auto& k: t.uniques) unique_in = unique_in || (k.ctr == ctr && k.cols.size() == ch.cols.size());
                const int64_t one = unique_in ? 1 : std::max<int64_t>(1, rows / int64_t(10 * ch.cols.size()));
                ch.est = std::min(rows, one * int64_t(b.items.size()));
                break;
            }
        }
        if (!unique && ch.in_items.empty() && ch.cols.size() < cols.size()) {
            const uint32_t next = uint32_t(cols[ch.cols.size()]);
            for (const auto& b: ranges) {
                if (b.col != next || !b.items.empty()) continue;
                if ((b.op == Fn::gt || b.op == Fn::ge) && !ch.lo) {
                    ch.lo = b.val;
                    ch.lo_strict = b.op == Fn::gt;
                }
                if ((b.op == Fn::lt || b.op == Fn::le) && !ch.hi) {
                    ch.hi = b.val;
                    ch.hi_strict = b.op == Fn::lt;
                }
            }
            if (ch.lo || ch.hi) {
                ch.cols.push_back(next);
                ch.est = std::max<int64_t>(1, ch.est / (ch.lo && ch.hi ? 10 : 3));
            }
        }
        if (ch.cols.empty()) continue;
        if (!best.ctr || ch.est < best.est) best = std::move(ch);
    }
    return best;
}

std::vector<ColumnBound> column_ranges(const BExprP& pred, const std::function<bool (const std::vector<int>&)>& values_ok)
{
    auto taken = [&](const std::vector<int>& vs) { return values_ok ? values_ok(vs) : vs.empty(); };
    std::vector<ColumnBound> r;
    std::vector<BExprP> cs;
    std::function<void (const BExprP&)> walk = [&](const BExprP& e) {
        if (e->kind == BK::call && e->fn == Fn::and_) {
            walk(e->args[0]);
            walk(e->args[1]);
        }
        else {
            cs.push_back(e);
        }
    };
    walk(pred);
    for (const auto& c: cs) {
        if (c->kind == BK::in_list && !c->negated && c->args[0]->kind == BK::column && !collate_nondeterministic(c->coll)) {
            const BExprP& col = c->args[0];
            ColumnBound b{uint32_t(col->index), Fn::eq, nullptr, {}};
            bool ok = true;
            for (size_t i = 1; i < c->args.size() && ok; i++) {
                std::vector<int> vs;
                slots_of(*c->args[i], vs);
                ok = taken(vs) && key_compatible(col->type, c->args[i]->type);
                b.items.push_back(c->args[i]);
            }
            if (ok && !b.items.empty()) r.push_back(std::move(b));
            continue;
        }
        if (c->kind != BK::call || !(c->fn == Fn::lt || c->fn == Fn::le || c->fn == Fn::gt || c->fn == Fn::ge)) continue;
        // G15 (C2): a key's order is its bytes'; another collation's order is a filter's.
        if (c->coll != 0 && (c->coll == CollIndeterminate || !collation_desc(c->coll).bytes_order())) continue;
        for (int side = 0; side < 2; side++) {
            const BExprP& col = c->args[size_t(side)];
            const BExprP& val = c->args[size_t(1 - side)];
            if (col->kind != BK::column) continue;
            std::vector<int> vs;
            slots_of(*val, vs);
            if (!taken(vs) || !key_compatible(col->type, val->type)) continue;
            Fn op = c->fn;
            if (side == 1) {   // value op column: the column's op flipped
                op = op == Fn::lt ? Fn::gt : op == Fn::le ? Fn::ge : op == Fn::gt ? Fn::lt : Fn::le;
            }
            r.push_back(ColumnBound{uint32_t(col->index), op, val});
        }
    }
    return r;
}

std::vector<std::pair<uint32_t, BExprP>> column_equalities(const BExprP& pred)
{
    std::vector<std::pair<uint32_t, BExprP>> r;
    std::vector<BExprP> cs;
    std::function<void (const BExprP&)> walk = [&](const BExprP& e) {
        if (e->kind == BK::call && e->fn == Fn::and_) {
            walk(e->args[0]);
            walk(e->args[1]);
        }
        else {
            cs.push_back(e);
        }
    };
    walk(pred);
    for (const auto& c: cs) {
        // G15b: a nondeterministic collation's equality is not the keys' (bytes').
        if (c->kind != BK::call || c->fn != Fn::eq || collate_nondeterministic(c->coll)) continue;
        for (int side = 0; side < 2; side++) {
            const BExprP& col = c->args[size_t(side)];
            const BExprP& val = c->args[size_t(1 - side)];
            if (col->kind != BK::column) continue;
            std::vector<int> vs;
            slots_of(*val, vs);
            if (!vs.empty() || !key_compatible(col->type, val->type)) continue;
            r.emplace_back(uint32_t(col->index), val);
        }
    }
    return r;
}
namespace binder_impl {

void conjuncts_of(const BExprP& e, std::vector<BExprP>& out)
{
    if (e->kind == BK::call && e->fn == Fn::and_) {
        conjuncts_of(e->args[0], out);
        conjuncts_of(e->args[1], out);
    }
    else {
        out.push_back(e);
    }
}

PlanP filter(PlanP in, BExprP pred)
{
    auto p = std::make_shared<Plan>();
    p->kind = PK::filter;
    p->in = in;
    p->pred = std::move(pred);
    p->types = in->types;
    p->names = in->names;
    return p;
}

BExprP and_all(const std::vector<BExprP>& cs)
{
    BExprP r;
    for (const auto& c: cs) {
        r = r ? call(Fn::and_, SqlType{TypeId::boolean}, {r, c}) : c;
    }
    return r;
}
}   // namespace binder_impl

// A FROM item: units and conjuncts for the inner joins (flatten), one plan for
// an outer join.
Expected<PlanP> Binder::from_item(RangeRef t, Scope& s, std::vector<BExprP>& conjuncts, bool flatten,
                                  std::vector<Unit>* units)
{
    if (t.kind() != TableRef::K::join) {
        const int lo = s.width;
        LOGOS_TRY(auto p, relation(t, s));
        if (t.only() && t.kind() == TableRef::K::table) {
            // P1b: ONLY a partitioned table (or partition): its own rows, none.
            const auto key = st_.catalog().resolve(t.schema(), t.name());
            auto rt = key.empty() ? nullptr : st_.catalog().table(key);
            if (rt && rt->part_spec) {
                p = filter(p, constant(Value::of_bool(false), SqlType{TypeId::boolean}));
            }
        }
        if (flatten) units->push_back(Unit{p, lo, s.width});
        return p;
    }

    const bool inner = t.join() == JoinKind::inner || t.join() == JoinKind::cross;
    const int lo = s.width;
    const size_t rel_lo = s.rels.size();
    // Inside an outer join nothing is flattened: these stay empty.
    std::vector<BExprP> own;
    std::vector<Unit> sub_units;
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
    BExprP cond;
    std::vector<std::pair<int, int>> using_first;
    // A USING column is the left's copy (an inner or a left join), the right's
    // (a right join) or COALESCE of both (a full join: new slots after the
    // sides', made by a projection over the join).
    std::vector<std::pair<BExprP, BExprP>> merged;
    for (const auto& name: using_cols) {
        auto find_in = [&](size_t from, size_t to) -> std::pair<int, int> {
            for (size_t r = from; r < to; r++) {
                for (size_t c = 0; c < s.rels[r].cols.size(); c++) {
                    if (s.rels[r].cols[c] == name && !s.rels[r].hidden[c]) return {int(r), int(c)};
                }
            }
            return {-1, -1};
        };
        auto [lr, lc] = find_in(rel_lo, rel_mid);
        auto [rr, rc] = find_in(rel_mid, s.rels.size());
        if (lr < 0 || rr < 0) {
            return sql_error("42703", std::format("column \"{}\" specified in USING clause does not exist in {} table", name,
                                                  lr < 0 ? "left" : "right"));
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
    std::vector<BExprP> merged_exprs;
    if (!merged.empty()) {
        Rel m;
        m.offset = s.width;
        m.ref = t.id();
        if (resolutions) [[unlikely]] resolutions->columns[t.id()] = using_cols;   // M3 Q2: a join's, its USING columns
        for (size_t i = 0; i < merged.size(); i++) {
            LOGOS_TRY(auto both, unify({merged[i].first, merged[i].second}, "JOIN/USING"));
            const SqlType type = both[0]->type;
            auto c = call(Fn::coalesce, type, std::move(both));
            m.cols.push_back(using_cols[i]);
            m.types.push_back(c->type);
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
            std::string name;
            for (const auto& r: s.rels) {
                if (x >= r.offset && x < r.offset + int(r.cols.size())) name = r.alias;
            }
            return sql_error("42P01", std::format("invalid reference to FROM-clause entry for table \"{}\"", name));
        }
        cond = cond ? call(Fn::and_, SqlType{TypeId::boolean}, {cond, c}) : c;
    }

    if (flat) {
        if (cond) conjuncts_of(cond, conjuncts);
        return PlanP{};
    }

    // An outer join, or a join inside one: one plan of slots lo..width, its
    // sides' plans joined here (their conjuncts are this join's ON).
    PlanP lp = left, rp = right;
    auto deps_in = [&](const PlanP& u, int from, int to) {
        for (const auto& e: u->exprs) {
            std::vector<int> sl;
            slots_of(*e, sl);
            for (int x: sl) {
                if (x < from || x >= to) return false;
            }
        }
        return true;
    };
    std::vector<int> shift(size_t(s.width), 0);
    for (int i = 0; i < s.width; i++) shift[size_t(i)] = i - lo;
    if (is_lateral_unit(lp)) {
        if (!deps_in(lp, 0, 0)) {
            return sql_error("0A000", "a LATERAL subquery refers to a FROM item outside its join");
        }
        lp = lateral_join(lp, nullptr, shift, JoinKind::inner);
    }
    if (is_lateral_unit(rp)) {
        if (t.join() == JoinKind::right || t.join() == JoinKind::full) {
            return sql_error("42601", "The combining JOIN type must be INNER or LEFT for a LATERAL reference.");
        }
        if (!deps_in(rp, lo, mid)) {
            return sql_error("0A000", "a LATERAL subquery refers to a FROM item outside its join");
        }
        auto p = lateral_join(rp, lp, shift, t.join() == JoinKind::left ? JoinKind::left : JoinKind::inner);
        if (cond) p->pred = remap(cond, shift);
        if (flatten) units->push_back(Unit{p, lo, s.width});
        return PlanP(p);
    }
    auto p = std::make_shared<Plan>();
    p->kind = PK::join;
    p->join = t.join();
    p->in = lp;
    p->in2 = rp;
    p->types = lp->types;
    p->types.insert(p->types.end(), rp->types.begin(), rp->types.end());
    p->names = lp->names;
    p->names.insert(p->names.end(), rp->names.begin(), rp->names.end());
    // Hash keys: the equalities between the sides.
    std::vector<BExprP> cs, rest;
    if (cond) conjuncts_of(cond, cs);
    const int lw = int(lp->types.size());
    for (auto& c: cs) {
        bool key = false;
        if (c->kind == BK::call && c->fn == Fn::eq && !collate_nondeterministic(c->coll)) {
            std::vector<int> sa, sb;
            slots_of(*c->args[0], sa);
            slots_of(*c->args[1], sb);
            auto side = [&](const std::vector<int>& v) {
                int r = 0;
                for (int x: v) r |= (x - lo) < lw ? 1 : 2;
                return r;
            };
            const int a = side(sa), b = side(sb);
            if ((a == 1 && b == 2) || (a == 2 && b == 1)) {
                std::vector<int> lmap(size_t(s.width), 0), rmap(size_t(s.width), 0);
                for (int i = 0; i < s.width; i++) {
                    lmap[size_t(i)] = i - lo;
                    rmap[size_t(i)] = i - lo - lw;
                }
                auto le = a == 1 ? c->args[0] : c->args[1];
                auto re = a == 1 ? c->args[1] : c->args[0];
                p->exprs.push_back(remap(le, lmap));
                p->exprs2.push_back(remap(re, rmap));
                key = true;
            }
        }
        if (!key) rest.push_back(c);
    }
    if (!rest.empty()) {
        std::vector<int> map(size_t(s.width), 0);
        for (int i = 0; i < s.width; i++) map[size_t(i)] = i - lo;
        p->pred = remap(and_all(rest), map);
    }
    if (p->join == JoinKind::cross) p->join = JoinKind::inner;
    if (!merged_exprs.empty()) {
        // The full join's USING columns after its sides' (slots lo + lw + rw ...).
        std::vector<int> map(size_t(s.width), 0);
        for (int i = 0; i < s.width; i++) map[size_t(i)] = i - lo;
        auto pr = std::make_shared<Plan>();
        pr->kind = PK::project;
        pr->in = p;
        for (size_t i = 0; i < p->types.size(); i++) {
            pr->exprs.push_back(colref(int(i), p->types[i]));
            pr->names.push_back(i < p->names.size() ? p->names[i] : std::string());
        }
        for (size_t i = 0; i < merged_exprs.size(); i++) {
            pr->exprs.push_back(remap(merged_exprs[i], map));
            pr->names.push_back(using_cols[i]);
        }
        for (const auto& e: pr->exprs) pr->types.push_back(e->type);
        if (flatten) units->push_back(Unit{pr, lo, s.width});
        return PlanP(pr);
    }

    // A LEFT join of a table by an index (C5): per left row, its key's
    // equalities, IN list or range to values of the left row. When there is no
    // hash key (a nested loop otherwise), or the left side is a table few
    // beside the right.
    if (p->join == JoinKind::left && rp->kind == PK::scan && rp->table && !rp->index && !rp->part) {
        auto of_left = [&](const std::vector<int>& vs) {
            bool ok = !vs.empty();
            for (int x: vs) ok = ok && x >= lo && x < mid;
            return ok;
        };
        std::vector<int> lmap(size_t(s.width), 0);
        for (int i = 0; i < s.width; i++) lmap[size_t(i)] = i - lo;
        std::vector<std::pair<uint32_t, BExprP>> eqs;
        std::vector<ColumnBound> ranges;
        for (auto& c: cs) {
            if (c->kind == BK::call && c->fn == Fn::eq && !collate_nondeterministic(c->coll)) {
                for (int side = 0; side < 2; side++) {
                    const BExprP& col = c->args[size_t(side)];
                    const BExprP& val = c->args[size_t(1 - side)];
                    if (col->kind != BK::column || col->index < mid || col->index >= s.width) continue;
                    std::vector<int> vs;
                    slots_of(*val, vs);
                    if (!of_left(vs) || !key_compatible(col->type, val->type)) continue;
                    eqs.emplace_back(uint32_t(col->index - mid), remap(val, lmap));
                }
            }
            for (auto& b: column_ranges(c, of_left)) {
                if (int(b.col) < mid || int(b.col) >= s.width) continue;
                b.col -= uint32_t(mid);
                if (b.val) b.val = remap(b.val, lmap);
                for (auto& it: b.items) it = remap(it, lmap);
                ranges.push_back(std::move(b));
            }
        }
        const int64_t right_rows = table_rows(st_, *rp->table);
        const int64_t left_rows = lp->kind == PK::scan && lp->table && !lp->index && !lp->part ? table_rows(st_, *lp->table) : 1000;
        // E2: a partitioned table's leaves by the left row's values.
        std::shared_ptr<const PartRead> pr;
        if (rp->table->part_spec && !(eqs.empty() && ranges.empty())) {
            pr = choose_part_read(st_, *rp->table, eqs, 0, ranges);
            if (pr && (!pr->joined || (!p->exprs.empty() && left_rows * 8 > right_rows))) pr = nullptr;
        }
        auto ch = rp->table->part_spec ? IndexRead{} : choose_index(st_, *rp->table, eqs, 0, ranges);
        if (pr) {
            auto sp = std::make_shared<Plan>(*rp);
            sp->part = std::move(pr);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->join = JoinKind::left;
            j->in = lp;
            j->in2 = sp;
            j->types = p->types;
            j->names = p->names;
            if (cond) j->pred = remap(cond, lmap);
            p = j;
        }
        else if (ch.ctr && (p->exprs.empty() || left_rows * 8 <= right_rows)) {
            auto sp = std::make_shared<Plan>(*rp);
            sp->index = ch.ctr;
            sp->bind_cols = std::move(ch.cols);
            sp->exprs = std::move(ch.vals);
            sp->lo = ch.lo;
            sp->hi = ch.hi;
            sp->lo_strict = ch.lo_strict;
            sp->hi_strict = ch.hi_strict;
            sp->in_items = std::move(ch.in_items);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->join = JoinKind::left;
            j->in = lp;
            j->in2 = sp;
            j->types = p->types;
            j->names = p->names;
            if (cond) j->pred = remap(cond, lmap);   // the whole ON, checked again after the read
            p = j;
        }
    }
    if (flatten) units->push_back(Unit{p, lo, s.width});
    return p;
}

Expected<PlanP> Binder::from_clause(QueryRef q, Scope& s)
{
    std::vector<Unit> units;
    std::vector<BExprP> conjuncts;
    for (const auto& t: q.from()) {
        LOGOS_TRY(auto p, from_item(t, s, conjuncts, true, &units));
        (void)p;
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

    if (units.empty()) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::one;
        if (!conjuncts.empty()) {
            return filter(p, and_all(conjuncts));
        }
        return p;
    }

    // Each conjunct's units.
    struct Conj {
        BExprP e;
        UnitSet units{};
        bool used{};
    };
    std::vector<Conj> cs;
    auto unit_of = [&](int slot) {
        for (size_t u = 0; u < units.size(); u++) {
            if (slot >= units[u].lo && slot < units[u].hi) return int(u);
        }
        return 0;
    };
    for (auto& c: conjuncts) {
        std::vector<int> sl;
        slots_of(*c, sl);
        UnitSet m;
        for (int x: sl) m |= UnitSet::bit(size_t(unit_of(x)));
        cs.push_back(Conj{c, m});
    }

    // Greedy: the first unit, then a unit with an equality to what is joined.
    std::vector<int> map(size_t(s.width), -1);   // canonical slot -> slot of the joined row
    UnitSet joined;
    int width = 0;
    PlanP plan;
    auto place = [&](size_t u) {
        for (int i = units[u].lo; i < units[u].hi; i++) map[size_t(i)] = width + (i - units[u].lo);
        width += units[u].hi - units[u].lo;
        joined |= UnitSet::bit(u);
    };
    auto is_equi = [&](const Conj& c, size_t u) {
        if (c.e->kind != BK::call || c.e->fn != Fn::eq || collate_nondeterministic(c.e->coll)) return false;
        std::vector<int> sa, sb;
        slots_of(*c.e->args[0], sa);
        slots_of(*c.e->args[1], sb);
        if (sa.empty() || sb.empty()) return false;
        UnitSet ma, mb;
        for (int x: sa) ma |= UnitSet::bit(size_t(unit_of(x)));
        for (int x: sb) mb |= UnitSet::bit(size_t(unit_of(x)));
        const UnitSet um = UnitSet::bit(u);
        if (is_lateral_unit(units[u].plan)) return false;
        return (ma == um && (mb & ~joined) == 0) || (mb == um && (ma & ~joined) == 0);
    };
    auto apply_ready = [&]() {
        std::vector<BExprP> ready;
        for (auto& c: cs) {
            if (!c.used && (c.units & ~joined) == 0) {
                c.used = true;
                ready.push_back(remap(c.e, map));
            }
        }
        if (!ready.empty()) plan = filter(plan, and_all(ready));
    };

    // External relations (R3): an equality of a column to what does not depend
    // on the FROM's row binds it; to what is joined before, a bind join may.
    auto is_ext = [&](size_t u) { return units[u].plan->kind == PK::external; };
    // The (column, value) equalities of unit u's columns, the values over no
    // slots or (`over_joined`) over the joined units' slots only.
    auto ext_eqs = [&](size_t u, bool over_joined) {
        std::vector<std::pair<uint32_t, BExprP>> r;
        for (auto& c: cs) {
            if (c.e->kind != BK::call || c.e->fn != Fn::eq || collate_nondeterministic(c.e->coll)) continue;
            for (int side = 0; side < 2; side++) {
                const BExprP& col = c.e->args[size_t(side)];
                const BExprP& val = c.e->args[size_t(1 - side)];
                if (col->kind != BK::column || unit_of(col->index) != int(u)) continue;
                std::vector<int> vs;
                slots_of(*val, vs);
                bool ok = over_joined ? !vs.empty() : vs.empty();
                for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                if (!ok) continue;
                const uint32_t ci = uint32_t(col->index - units[u].lo);
                if (col->type.id != units[u].plan->ext->types[ci].id) continue;
                r.emplace_back(ci, over_joined ? remap(val, map) : val);
            }
        }
        return r;
    };
    // The cheapest pattern whose columns the equalities give (all of `need` used
    // when not empty); -1 when none.
    auto best_pattern = [&](size_t u, const std::vector<std::pair<uint32_t, BExprP>>& eqs, uint64_t need) {
        const auto ps = units[u].plan->ext->rel->patterns();
        uint64_t have = 0;
        for (auto& [c, e]: eqs) have |= uint64_t(1) << c;
        int32_t best = -1;
        for (size_t i = 0; i < ps.size(); i++) {
            const uint64_t eq = ps[i].eq.bits();
            if ((eq & ~have) || (need && !(eq & need))) continue;
            if (best < 0 || ps[i].cost < ps[size_t(best)].cost) best = int32_t(i);
        }
        return best;
    };
    auto bind = [&](Plan& p, int32_t pattern, const std::vector<std::pair<uint32_t, BExprP>>& eqs) {
        p.pattern = pattern;
        p.bind_cols.clear();
        p.exprs.clear();
        for (auto c: p.ext->rel->patterns()[size_t(pattern)].eq.indices()) {
            for (auto& [ec, e]: eqs) {
                if (ec == c) {
                    p.bind_cols.push_back(uint32_t(c));
                    p.exprs.push_back(e);
                    break;
                }
            }
        }
    };
    std::vector<std::vector<std::pair<uint32_t, BExprP>>> fixed(units.size());
    std::vector<double> standalone(units.size(), 0);   // its pattern's cost; -1 none
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_ext(u)) continue;
        auto p = std::make_shared<Plan>(*units[u].plan);
        fixed[u] = ext_eqs(u, false);
        const int32_t pat = best_pattern(u, fixed[u], 0);
        if (pat >= 0) {
            bind(*p, pat, fixed[u]);
            standalone[u] = p->ext->rel->patterns()[size_t(pat)].cost;
        }
        else {
            p->pattern = -1;
            standalone[u] = -1;
        }
        units[u].plan = p;
    }
    // Tables (C5): an equality of an index's leading columns to what does not
    // depend on the FROM's row reads the table by the index; to what is joined
    // before, an index nested loop may read it per row. The equalities stay
    // conjuncts (checked again after the read).
    auto is_tab = [&](size_t u) { return units[u].plan->kind == PK::scan && units[u].plan->table; };
    auto tab_size = [&](size_t u) { return table_rows(st_, *units[u].plan->table); };
    auto tab_eqs = [&](size_t u, bool over_joined) {
        std::vector<std::pair<uint32_t, BExprP>> r;
        for (auto& c: cs) {
            if (c.e->kind != BK::call || c.e->fn != Fn::eq || collate_nondeterministic(c.e->coll)) continue;
            for (int side = 0; side < 2; side++) {
                const BExprP& col = c.e->args[size_t(side)];
                const BExprP& val = c.e->args[size_t(1 - side)];
                if (col->kind != BK::column || unit_of(col->index) != int(u)) continue;
                std::vector<int> vs;
                slots_of(*val, vs);
                bool ok = over_joined ? !vs.empty() : vs.empty();
                for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                if (!ok || !key_compatible(col->type, val->type)) continue;
                r.emplace_back(uint32_t(col->index - units[u].lo), over_joined ? remap(val, map) : val);
            }
        }
        return r;
    };
    using IndexChoice = IndexRead;
    auto by_index = [&](size_t u, IndexChoice ch) {
        auto p = std::make_shared<Plan>(*units[u].plan);
        p->gin = nullptr;
        p->index = ch.ctr;
        p->bind_cols = std::move(ch.cols);
        p->exprs = std::move(ch.vals);
        p->lo = ch.lo;
        p->hi = ch.hi;
        p->lo_strict = ch.lo_strict;
        p->hi_strict = ch.hi_strict;
        p->in_items = std::move(ch.in_items);
        return p;
    };
    // The ranges `column op value` of unit u's columns, the values over no slots.
    auto tab_ranges = [&](size_t u) {
        std::vector<ColumnBound> r;
        for (auto& c: cs) {
            if (c.units != UnitSet::bit(u)) continue;
            for (auto& b: column_ranges(c.e)) {
                if (unit_of(int(b.col)) != int(u)) continue;
                b.col -= uint32_t(units[u].lo);
                r.push_back(std::move(b));
            }
        }
        return r;
    };
    std::vector<int64_t> est(units.size(), 1000);   // a unit's rows, estimated
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_tab(u)) continue;
        est[u] = tab_size(u);
        auto eqs = tab_eqs(u, false);
        if (units[u].plan->table->part_spec) {
            // E2: a partitioned table's leaves pruned, each by its index.
            if (auto pr = choose_part_read(st_, *units[u].plan->table, eqs, eqs.size(), tab_ranges(u))) {
                auto p = std::make_shared<Plan>(*units[u].plan);
                p->part = pr;
                est[u] = std::min(est[u], pr->est);
                units[u].plan = p;
            }
            continue;
        }
        auto ch = choose_index(st_, *units[u].plan->table, eqs, eqs.size(), tab_ranges(u));
        if (ch.ctr) {
            est[u] = ch.est;
            units[u].plan = by_index(u, std::move(ch));
            continue;
        }
        // Else a GIN index's conjunct (G3).
        const auto gins = st_.gin_indexes_of(*units[u].plan->table);
        if (gins.empty()) continue;
        for (auto& c: cs) {
            if (c.units != UnitSet::bit(u)) continue;
            auto g = gin_read(*c.e, gins, [&](int slot) { return unit_of(slot) == int(u); }, units[u].lo);
            if (!g) continue;
            auto p = std::make_shared<Plan>(*units[u].plan);
            p->index = g->ctr;
            p->gin = std::move(g);
            est[u] = std::max<int64_t>(1, tab_size(u) / 10);
            units[u].plan = p;
            break;
        }
    }

    // LATERAL units: placed after the units they refer to, never by a hash join.
    std::vector<UnitSet> deps(units.size());
    for (size_t u = 0; u < units.size(); u++) {
        if (!is_lateral_unit(units[u].plan)) continue;
        for (const auto& e: units[u].plan->exprs) {
            std::vector<int> sl;
            slots_of(*e, sl);
            for (int x: sl) deps[u] |= UnitSet::bit(size_t(unit_of(x)));
        }
    }
    auto placeable = [&](size_t u) {
        return (!is_ext(u) || standalone[u] >= 0) && (deps[u] & ~joined) == 0;
    };

    // First a unit of ours (an external one may then be bound by it), else the
    // cheapest external one that reads alone.
    size_t first = units.size();
    for (size_t u = 0; u < units.size() && first == units.size(); u++) {
        if (!is_ext(u) && placeable(u)) first = u;
    }
    for (size_t u = 0; u < units.size() && first == units.size(); u++) {
        if (placeable(u)) first = u;
    }
    for (size_t u = 0; u < units.size(); u++) {
        if (first < units.size() && is_ext(first) && placeable(u) && standalone[u] < standalone[first]) first = u;
    }
    // A table read by an index before a table scanned.
    if (first < units.size() && is_tab(first)) {
        for (size_t u = 0; u < units.size(); u++) {
            if (is_tab(u) && placeable(u) && (units[u].plan->index || units[u].plan->part) && est[u] < est[first]) first = u;
        }
    }
    if (first == units.size()) first = 0;
    int64_t left_est = est[first];
    place(first);
    plan = is_lateral_unit(units[first].plan) ? lateral_join(units[first].plan, nullptr, map, JoinKind::inner)
                                              : units[first].plan;
    apply_ready();
    for (size_t step = 1; step < units.size(); step++) {
        // A bind join, when it reads an external relation cheaper.
        bool bound = false;
        for (size_t u = 0; u < units.size() && !bound; u++) {
            if (joined.test(u) || !is_ext(u)) continue;
            auto eqs = fixed[u];
            uint64_t need = 0;
            for (auto& [c, e]: ext_eqs(u, true)) {
                eqs.emplace_back(c, e);
                need |= uint64_t(1) << c;
            }
            if (!need) continue;
            const int32_t pat = best_pattern(u, eqs, need);
            if (pat < 0) continue;
            const double cost = units[u].plan->ext->rel->patterns()[size_t(pat)].cost;
            if (standalone[u] >= 0 && cost >= standalone[u]) continue;
            auto ep = std::make_shared<Plan>(*units[u].plan);
            bind(*ep, pat, eqs);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->in = plan;
            j->in2 = ep;
            j->types = plan->types;
            j->types.insert(j->types.end(), ep->types.begin(), ep->types.end());
            j->names = plan->names;
            j->names.insert(j->names.end(), ep->names.begin(), ep->names.end());
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            bound = true;
        }
        if (bound) continue;

        // An index nested loop (C5): the left side few beside the table. Its
        // key: equalities, then the next column's IN list or range, to values
        // of the rows joined before (and constants).
        for (size_t u = 0; u < units.size() && !bound; u++) {
            if (joined.test(u) || !is_tab(u)) continue;
            auto eqs = tab_eqs(u, false);
            const size_t from = eqs.size();
            for (auto& e: tab_eqs(u, true)) eqs.push_back(std::move(e));
            const UnitSet self = UnitSet::bit(u);
            std::vector<ColumnBound> ranges;
            for (auto& c: cs) {
                if (c.used || !(c.units & self) || (c.units & ~(joined | self)) != 0 || c.units == self) continue;
                auto over_joined = [&](const std::vector<int>& vs) {
                    bool ok = !vs.empty();
                    for (int x: vs) ok = ok && joined.test(size_t(unit_of(x)));
                    return ok;
                };
                for (auto& b: column_ranges(c.e, over_joined)) {
                    if (unit_of(int(b.col)) != int(u)) continue;
                    b.col -= uint32_t(units[u].lo);
                    if (b.val) b.val = remap(b.val, map);
                    for (auto& it: b.items) it = remap(it, map);
                    ranges.push_back(std::move(b));
                }
            }
            if (eqs.size() == from && ranges.empty()) continue;
            if (units[u].plan->table->part_spec) {
                // E2: a partitioned table's leaves by the joined row's values:
                // each leaf's index, or the pruning, reads by them.
                auto pr = choose_part_read(st_, *units[u].plan->table, eqs, from, ranges);
                // Every leaf by its index: as a table's index (its rows few beside
                // the table's); by the pruning alone, a leaf's scan a row: the
                // rows so read few.
                if (!pr || !pr->joined || left_est * 8 > tab_size(u) || (!pr->ix_joined && left_est * pr->est > tab_size(u) * 4)) continue;
                left_est = std::max<int64_t>(1, left_est * pr->est);
                auto sp = std::make_shared<Plan>(*units[u].plan);
                sp->part = std::move(pr);
                auto j = std::make_shared<Plan>();
                j->kind = PK::bind_join;
                j->in = plan;
                j->in2 = sp;
                j->types = plan->types;
                j->types.insert(j->types.end(), sp->types.begin(), sp->types.end());
                j->names = plan->names;
                j->names.insert(j->names.end(), sp->names.begin(), sp->names.end());
                place(u);
                std::vector<BExprP> ready;
                for (auto& c: cs) {
                    if (!c.used && (c.units & ~joined) == 0) {
                        c.used = true;
                        ready.push_back(remap(c.e, map));
                    }
                }
                if (!ready.empty()) j->pred = and_all(ready);
                plan = j;
                bound = true;
                continue;
            }
            auto ch = choose_index(st_, *units[u].plan->table, eqs, from, ranges);
            // Of the joined values: an equality (choose_index's need_from), or the range or IN list.
            const bool joined_key = eqs.size() > from || ch.lo || ch.hi || !ch.in_items.empty();
            if (!ch.ctr || !joined_key || left_est * 8 > tab_size(u)) continue;
            left_est = std::max<int64_t>(1, left_est * ch.est);
            auto sp = std::make_shared<Plan>(*units[u].plan);
            sp->gin = nullptr;
            sp->index = ch.ctr;
            sp->bind_cols = std::move(ch.cols);
            sp->exprs = std::move(ch.vals);
            sp->lo = ch.lo;   // a standalone choice's range is of another index
            sp->hi = ch.hi;
            sp->lo_strict = ch.lo_strict;
            sp->hi_strict = ch.hi_strict;
            sp->in_items = std::move(ch.in_items);
            auto j = std::make_shared<Plan>();
            j->kind = PK::bind_join;
            j->in = plan;
            j->in2 = sp;
            j->types = plan->types;
            j->types.insert(j->types.end(), sp->types.begin(), sp->types.end());
            j->names = plan->names;
            j->names.insert(j->names.end(), sp->names.begin(), sp->names.end());
            place(u);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            bound = true;
        }
        if (bound) continue;

        size_t next = 0;
        bool found = false;
        for (size_t u = 0; u < units.size() && !found; u++) {
            if ((joined & UnitSet::bit(u)) || !placeable(u)) continue;
            for (auto& c: cs) {
                if (!c.used && is_equi(c, u)) {
                    next = u;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            for (size_t u = 0; u < units.size() && !found; u++) {
                if (!(joined & UnitSet::bit(u)) && placeable(u)) {
                    next = u;
                    found = true;
                }
            }
        }
        if (!found) {
            for (size_t u = 0; u < units.size(); u++) {
                if (!(joined & UnitSet::bit(u))) {
                    next = u;   // an external relation its run refuses: the message there
                    break;
                }
            }
        }
        const Unit& un = units[next];
        left_est = std::max(left_est, est[next]);
        if (is_lateral_unit(un.plan)) {
            auto j = lateral_join(un.plan, plan, map, JoinKind::inner);
            place(next);
            std::vector<BExprP> ready;
            for (auto& c: cs) {
                if (!c.used && (c.units & ~joined) == 0) {
                    c.used = true;
                    ready.push_back(remap(c.e, map));
                }
            }
            if (!ready.empty()) j->pred = and_all(ready);
            plan = j;
            continue;
        }
        auto j = std::make_shared<Plan>();
        j->kind = PK::join;
        j->join = JoinKind::inner;
        j->in = plan;
        j->in2 = un.plan;
        j->types = plan->types;
        j->types.insert(j->types.end(), un.plan->types.begin(), un.plan->types.end());
        j->names = plan->names;
        j->names.insert(j->names.end(), un.plan->names.begin(), un.plan->names.end());
        std::vector<int> local(size_t(s.width), 0);
        for (int i = un.lo; i < un.hi; i++) local[size_t(i)] = i - un.lo;
        for (auto& c: cs) {
            if (c.used || !is_equi(c, next)) continue;
            std::vector<int> sa;
            slots_of(*c.e->args[0], sa);
            const bool a_is_new = unit_of(sa[0]) == int(next);
            auto le = a_is_new ? c.e->args[1] : c.e->args[0];
            auto re = a_is_new ? c.e->args[0] : c.e->args[1];
            j->exprs.push_back(remap(le, map));
            j->exprs2.push_back(remap(re, local));
            c.used = true;
        }
        place(next);
        // The rest that the join makes ready: its residual.
        std::vector<BExprP> ready;
        for (auto& c: cs) {
            if (!c.used && (c.units & ~joined) == 0) {
                c.used = true;
                ready.push_back(remap(c.e, map));
            }
        }
        if (!ready.empty()) j->pred = and_all(ready);
        plan = j;
    }

    // Back to the canonical order of slots.
    bool identity = true;
    for (int i = 0; i < s.width; i++) {
        if (map[size_t(i)] != i) identity = false;
    }
    if (!identity) {
        auto p = std::make_shared<Plan>();
        p->kind = PK::project;
        p->in = plan;
        p->types.resize(size_t(s.width));
        p->names.resize(size_t(s.width));
        for (int i = 0; i < s.width; i++) {
            p->types[size_t(i)] = plan->types[size_t(map[size_t(i)])];
            p->names[size_t(i)] = plan->names[size_t(map[size_t(i)])];
            p->exprs.push_back(colref(map[size_t(i)], p->types[size_t(i)]));
        }
        plan = p;
    }
    return plan;
}
}   // namespace memoria::sql

