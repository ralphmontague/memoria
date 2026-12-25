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

// The session (docs/sql-architecture-design.md, M1): user types (docs/sql-pg-gaps-design.md, G3).

#include "internal.hpp"
#include "../ir/l2_write.hpp"
#include "../analyze/l3.hpp"

namespace memoria::sql {

namespace session_impl {
   // H-R3: DROP TYPE ... CASCADE's columns

// The columns of tables that have the type (an enum, an array of it): (table's key, column).
std::vector<std::pair<std::string, std::string>> type_columns(const Storage& st, const UserType& u)
{
    std::vector<std::pair<std::string, std::string>> r;
    const uint32_t oid = st.catalog().pg_oid(u.oid);
    for (const auto& t: st.catalog().contents().tables) {
        for (const auto& c: t->cols) {
            const bool of = (c.type.id == TypeId::enum_ || (c.type.id == TypeId::array && c.type.elem == TypeId::enum_))
                         && enum_desc(c.type.mod).oid == oid;
            if (of) r.emplace_back(rel_key(t->schema, t->name), c.name);
        }
    }
    return r;
}

// H-R3: whether a value of type `t` holds one of the type (kind, mod): it is
// one, an array of one, a composite with an attribute that holds one.
bool type_holds(SqlType t, TypeId kind, int32_t mod, int depth = 0)
{
    if (depth > 32) return false;
    if (t.id == TypeId::array) t = SqlType(t.elem, t.mod);
    if (t.id == kind && t.mod == mod) return true;
    if (t.id == TypeId::record && t.mod >= 0) {
        for (const auto& f: record_shape_fields(t.mod)) {
            if (type_holds(f.type, kind, mod, depth + 1)) return true;
        }
    }
    return false;
}

// H-R3: a value of type `t` with each value of the type (kind, mod) in it
// changed by `fix`: in arrays (their dimensions kept), in composites' fields.
void map_typed(Value& v, SqlType t, TypeId kind, int32_t mod, const std::function<void(Value&)>& fix, TextPool& pool, int depth = 0)
{
    if (v.null || depth > 32) return;
    if (t.id == TypeId::array) {
        auto a = ArrayView::of(v.s);
        if (!a) return;
        const SqlType et(t.elem, t.mod);
        ArrayBuilder ab(a->elem());
        if (a->shaped()) ab.set_shape(a->shape());
        for (Value x: *a) {
            map_typed(x, et, kind, mod, fix, pool, depth + 1);
            ab.push(x);
        }
        v = std::move(ab).value(pool);
        return;
    }
    if (t.id == kind && t.mod == mod) {
        fix(v);
        return;
    }
    if (t.id == TypeId::record && t.mod >= 0) {
        auto fs = record_fields(v.s);
        const auto shape = record_shape_fields(t.mod);
        for (size_t i = 0; i < fs.size() && i < shape.size(); i++) map_typed(fs[i], shape[i].type, kind, mod, fix, pool, depth + 1);
        v = Value::of_text(TypeId::record, pool.keep(make_record(fs)));
    }
}

// H-R3: a type's change (`redefine`, the catalog's) with the tables' values of
// it rewritten by `fix`, wherever a column holds one (type_holds: the
// columns' types before the change).
Expected<void> rewrite_typed(Storage& st, TypeId kind, int32_t mod, const std::function<void(Value&, TextPool&)>& fix,
                             const std::function<Expected<void>()>& redefine)
{
    struct Of {
        std::string key;
        std::vector<std::pair<size_t, SqlType>> cols;
    };
    std::vector<Of> of;
    for (const auto& t: st.catalog().contents().tables) {
        Of o{rel_key(t->schema, t->name), {}};
        for (size_t i = 0; i < t->cols.size(); i++) {
            if (type_holds(t->cols[i].type, kind, mod)) o.cols.emplace_back(i, t->cols[i].type);
        }
        if (!o.cols.empty()) of.push_back(std::move(o));
    }
    LOGOS_TRY_VOID(redefine());
    TextPool pool;
    for (const auto& o: of) {
        auto t = st.catalog().table(o.key);
        if (!t) continue;
        LOGOS_TRY(auto all, st.read(*t));
        const auto& rows = all.first;
        auto nt = std::make_shared<Table>(*t);
        const std::function<void(Value&)> f = [&](Value& v) { fix(v, pool); };
        LOGOS_TRY_VOID(st.rebuild(o.key, nt, rows.size(), [&](size_t i, Row& row) {
            rows.decode(i, row);
            for (const auto& [c, ty]: o.cols) map_typed(row[c], ty, kind, mod, f, pool);
        }, all.second));
    }
    return {};
}

// G3b: a domain's checks and default bound as PostgreSQL's CREATE / ALTER DOMAIN
// does (VALUE its one column).
Expected<void> check_domain(Storage& st, const UserType& u)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    Table pt;
    pt.name = u.name;
    Column v;
    v.name = "value";
    v.type = u.base;
    pt.cols.push_back(v);
    for (const auto& c: u.checks) {
        if (expr_has_subquery(*c.expr)) return sql_error("0A000", "cannot use subquery in check constraint");
        // PostgreSQL's: no position (the check is the domain's, not the statement's).
        auto e = b.bind_check_over(*c.expr, pt);
        if (!e) return Unexpected(placeless(std::move(e.error())));
    }
    if (u.default_) {
        if (expr_has_subquery(*u.default_)) return sql_error("0A000", "cannot use subquery in DEFAULT expression");
        LOGOS_TRY(auto e, b.bind_scalar(*u.default_));
        LOGOS_TRY_VOID(b.coerce_assign(e, unmodified(u.base), u.name, true));
    }
    return {};
}

void type_dependents(Storage& st, const UserType& u, std::vector<TypeDependent>& out)
{
    const uint32_t oid = st.catalog().pg_oid(u.oid);
    // A type (not an array's) is this one (an enum's, a composite's; a domain's
    // columns are found by their domain).
    auto of = [&](SqlType t) {
        if (u.kind == 'e') return t.id == TypeId::enum_ && enum_desc(t.mod).oid == oid;
        if (u.kind == 'r') return (t.id == TypeId::range || t.id == TypeId::multirange) && range_desc(t.mod).oid == oid;   // G14
        if (u.kind == 'c') {
            const auto* n = t.id == TypeId::record ? record_shape_name(t.mod) : nullptr;
            return n && n->oid == oid;
        }
        return false;
    };
    auto of_array = [&](SqlType t) { return t.id == TypeId::array && of(t.element()); };
    const auto tables = st.catalog().contents().tables;
    const auto functions = st.catalog().contents().functions;
    // Its array type (made with it): the columns and functions of it, by their RIDs.
    std::vector<std::pair<uint64_t, std::function<void ()>>> arrays;
    for (const auto& t: tables) {
        arrays.emplace_back(t->oid, [&, t] {
            for (size_t i = t->cols.size(); i-- > 0;) {   // the last first (H-R3)
                const auto& c = t->cols[i];
                if ((!c.domain && !c.domain_elem && of_array(c.type)) || (u.kind == 'd' && c.domain_elem == u.oid)) {
                    out.push_back({t, i, std::format("column {} of table {} depends on type {}[]", c.name, t->name, u.name), true, 't', t->oid});
                }
            }
        });
    }
    for (const auto& f: functions) {
        bool uses = of_array(f->ret);
        for (const auto& a: f->args) uses = uses || of_array(a.type);
        if (uses && u.kind != 'd') {
            arrays.emplace_back(f->oid, [&, f] { out.push_back({nullptr, 0, std::format("{} depends on type {}[]", fn_object(*f), u.name), false, 'f', f->oid}); });
        }
    }
    std::ranges::stable_sort(arrays, {}, [](const auto& x) { return x.first; });
    for (auto& [r, fn]: arrays) fn();
    std::vector<std::pair<uint64_t, std::function<void ()>>> later;
    for (const auto& d: st.catalog().user_types()) {
        if (d->kind == 'd') {
            const bool over = u.kind == 'd' ? d->parent == u.oid : !d->parent && of(d->base);
            if (over) {
                later.emplace_back(d->oid, [&, d] {
                    out.push_back({nullptr, 0, std::format("type {} depends on type {}", d->name, u.name), false, 'd', d->oid});
                    type_dependents(st, *d, out);
                });
            }
        }
        else if (d->kind == 'r' && d->oid != u.oid && (of(d->base) || (u.kind == 'd' && d->base_name.name == u.name))) {
            // G14: a range over it.
            later.emplace_back(d->oid, [&, d] {
                out.push_back({nullptr, 0, std::format("type {} depends on type {}", d->name, u.name), false, 'd', d->oid});
                type_dependents(st, *d, out);
            });
        }
        else if (d->kind == 'c') {
            // A composite's attributes of it (PostgreSQL's "column f of composite type c"),
            // the last first (reportDependentObjects reads the sorted list backwards).
            for (size_t i = d->attrs.size(); i-- > 0;) {
                const bool uses = u.kind == 'd' ? d->attr_domains[i] == u.oid : of(d->attrs[i].type) || of_array(d->attrs[i].type);
                if (!uses) continue;
                later.emplace_back(d->oid, [&, d, i] {
                    out.push_back({nullptr, i, std::format("column {} of composite type {} depends on type {}{}", d->attrs[i].name, d->name,
                                                           u.name, of_array(d->attrs[i].type) ? "[]" : ""), false, 'c', d->oid});
                });
            }
        }
    }
    // The functions with an argument or a result of it (or of its array).
    for (const auto& f: functions) {
        bool uses = u.kind == 'd' ? f->ret_domain == u.oid : of(f->ret);
        for (const auto& a: f->args) uses = uses || (u.kind == 'd' ? a.domain == u.oid : of(a.type));
        if (uses) later.emplace_back(f->oid, [&, f] { out.push_back({nullptr, 0, std::format("{} depends on type {}", fn_object(*f), u.name), false, 'f', f->oid}); });
    }
    for (const auto& t: tables) {
        later.emplace_back(t->oid, [&, t] {
            for (size_t i = t->cols.size(); i-- > 0;) {   // the last first (H-R3)
                const auto& c = t->cols[i];
                const bool is = u.kind == 'd' ? c.domain == u.oid : !c.domain && of(c.type);
                if (!is) continue;
                // P1b: a partition key's column: the table with it ('T').
                auto keyed = partition_key_user(st, *t, c.name);
                if (keyed && !keyed->empty()) {
                    std::erase_if(out, [&](const TypeDependent& x) { return x.kind == 't' && x.rid == t->oid; });
                    out.push_back({t, i, std::format("table {} depends on type {}", t->name, u.name), false, 'T', t->oid});
                    return;
                }
                out.push_back({t, i, std::format("column {} of table {} depends on type {}", c.name, t->name, u.name), false, 't', t->oid});
            }
        });
    }
    std::ranges::stable_sort(later, {}, [](const auto& x) { return x.first; });
    for (auto& [r, f]: later) f();
}

// ALTER DOMAIN ... SET NOT NULL, ADD CHECK, VALIDATE: the columns' rows
// checked (PostgreSQL's validateDomainConstraint messages).
Expected<void> domain_rows(Prepared& p, const UserType& u, const ExprH& check)
{
    auto& st = *p.engine->st;
    Ctx ctx{&st, p.run_pool, p.params, {}, {}, {}};
    EngineSession session(*p.engine);
    ctx.session = &session;
    std::vector<TypeDependent> deps;
    type_dependents(st, u, deps);
    // H-R3: a column of an array of it (of a domain over it too) is not checked:
    // PostgreSQL's find_composite_type_dependencies refuses the change.
    for (const auto& dep: deps) {
        if (dep.table && dep.array) {
            return sql_error("0A000", std::format("cannot alter type \"{}\" because column \"{}.{}\" uses it", u.name, dep.table->name,
                                                  dep.table->cols[dep.col].name));
        }
    }
    for (const auto& dep: deps) {
        if (!dep.table) continue;
        const auto& t = dep.table;
        const auto& col = t->cols[dep.col];
        TextPool pool;
        std::vector<SqlType> pts;
        Binder b(st, pool, pts);
        LOGOS_TRY(auto c, b.bind_check_over(*domain_check_over(check, col.name), *t));
        LOGOS_TRY(auto e, compile(std::move(c)));
        bool bad = false;
        LOGOS_TRY_VOID(st.stream(*t, [&](int64_t, RowRef r) -> Expected<bool> {
            Row row(r.begin(), r.end());
            LOGOS_TRY(auto v, eval(*e, row, ctx));
            bad = !v.null && !v.b;
            return !bad;
        }));
        if (bad && !check) {
            return about(sql_error("23502", std::format("column \"{}\" of table \"{}\" contains null values", col.name, t->name)),
                         rel_object(&st, *t, col.name));
        }
        if (bad) {
            return about(sql_error("23514", std::format("column \"{}\" of table \"{}\" contains values that violate the new constraint",
                                                  col.name, t->name)), rel_object(&st, *t, col.name));
        }
    }
    return {};
}

Expected<void> create_type(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const TypeDefRef d(s);   // B5d
    const auto d_columns = d.columns();
    LOGOS_TRY(uint64_t schema, creation_schema(st, d, false));
    if (st.catalog().user_type_in(schema, d.name()) || st.catalog().table(rel_key(schema, d.name())) || st.catalog().view(rel_key(schema, d.name()))
        || type_of_name(d.name(), -1, -1)) {
        return sql_error("42710", std::format("type \"{}\" already exists", d.name()));
    }
    LOGOS_TRY(auto u, user_type_of(s, &st.catalog()));
    u->schema = schema;
    if (u->kind == 'e') {
        u->fresh = true;   // H-R3: its labels usable in this transaction
        st.enums_pending = true;
    }
    if (u->kind == 'd') { LOGOS_TRY_VOID(check_domain(st, *u)); }
    if (u->kind == 'r') {
        // G14: subtype_diff names a function (subtype, subtype) (findRangeSubtypeDiffFunction).
        for (const auto& c: d_columns) {
            if (c.name != "subtype_diff") continue;
            std::string_view fs, fn = c.type.name;
            if (const auto dot = fn.rfind('.'); dot != std::string_view::npos) {
                fs = fn.substr(0, dot);
                fn = fn.substr(dot + 1);
                if (fs == "pg_catalog") fs = {};
            }
            static constexpr std::pair<std::string_view, TypeId> builtins[] = {
                {"int4range_subdiff", TypeId::int4}, {"int8range_subdiff", TypeId::int8}, {"numrange_subdiff", TypeId::numeric},
                {"daterange_subdiff", TypeId::date}, {"tsrange_subdiff", TypeId::timestamp},
                {"tstzrange_subdiff", TypeId::timestamptz}, {"float8mi", TypeId::float8}, {"float4mi", TypeId::float4}};
            bool found = false;
            for (const auto& [n, t]: builtins) found |= fs.empty() && n == fn && u->base.id == t;
            uint64_t fso = 0;
            if (!fs.empty()) {
                auto o = st.catalog().schema_oid(fs);
                if (!o) return sql_error("3F000", std::format("schema \"{}\" does not exist", fs));
                fso = *o;
            }
            for (const auto& f: st.catalog().functions(fso, fn)) {
                const auto ins = f->inputs();
                if (f->kind == 'f' && ins.size() == 2 && ins[0]->type == u->base && ins[1]->type == u->base) {
                    if (f->ret.id != TypeId::float8) {
                        return sql_error("42P17", std::format("range subtype diff function {} must return type double precision",
                                                              c.type.name));
                    }
                    found = true;
                }
            }
            if (!found) {
                const auto tn = type_name(u->base);
                return sql_error("42883", std::format("function {}({}, {}) does not exist", c.type.name, tn, tn));
            }
        }
        // G14: its multirange's name (makeMultirangeTypeName's when not given), free.
        const bool given = !u->mr_name.empty();
        if (!given) {
            const auto at = d.name().find("range");
            u->mr_name = at == std::string::npos ? std::string(d.name()) + "_multirange" : std::string(d.name().substr(0, at)) + "multi" + std::string(d.name().substr(at));
        }
        u->mr_schema = schema;
        if (!u->mr_schema_name.empty()) {
            auto mo = st.catalog().schema_oid(u->mr_schema_name);
            if (!mo) return sql_error("3F000", std::format("schema \"{}\" does not exist", u->mr_schema_name));
            u->mr_schema = *mo;
        }
        if (u->mr_name == d.name() || st.catalog().user_type_in(u->mr_schema, u->mr_name) || st.catalog().table(rel_key(u->mr_schema, u->mr_name))
            || st.catalog().view(rel_key(u->mr_schema, u->mr_name)) || type_of_name(u->mr_name, -1, -1)) {
            const auto t = type_of_name(u->mr_name, -1, -1);
            // A built-in's name as PostgreSQL's catalog has it (int: int4).
            std::string shown = u->mr_name;
            if (t && given) {
                switch (t->id) {
                    case TypeId::int2: shown = "int2"; break;
                    case TypeId::int4: shown = "int4"; break;
                    case TypeId::int8: shown = "int8"; break;
                    case TypeId::float4: shown = "float4"; break;
                    case TypeId::float8: shown = "float8"; break;
                    case TypeId::boolean: shown = "bool"; break;
                    case TypeId::varchar: shown = "varchar"; break;
                    case TypeId::bpchar: shown = "bpchar"; break;
                    case TypeId::timestamptz: shown = "timestamptz"; break;
                    default: shown = type_name(*t);
                }
            }
            if (given) return sql_error("42710", std::format("type \"{}\" already exists", shown));
            return sql_error_detail_hint("42710", std::format("type \"{}\" already exists", shown),
                                         std::format("Failed while creating a multirange type for type \"{}\".", d.name()),
                                         "You can manually specify a multirange type name using the \"multirange_type_name\" attribute.");
        }
    }
    return st.create_type(std::move(u));
}

Expected<void> alter_type(Prepared& p)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const TypeDefRef d(s);   // B5d
    const std::vector<std::string> d_values = d.values().strings();
    auto old = st.catalog().user_type_named(d.schema(), d.name());
    if (!old) {
        if (!d.schema().empty() && !st.catalog().schema_oid(d.schema())) return sql_error("3F000", std::format("schema \"{}\" does not exist", d.schema()));
        return sql_error("42704", std::format("type \"{}\" does not exist", SessionCatalog::shown(d.schema(), d.name())));
    }
    if (d.alter_op().ends_with("_attribute")) {   // H-R3
        // PostgreSQL's: the type's relation looked up (an enum, a domain have none).
        if (old->kind != 'c') return sql_error("42P01", std::format("relation \"{}\" does not exist", old->name));
        return alter_composite(p, old, s);
    }
    if ((d.object_kind() == "domain") != (old->kind == 'd')) {
        if (old->kind == 'd') return sql_error("42809", std::format("\"{}\" is a domain", old->name));
        return sql_error("42809", std::format("{} is not a domain", old->name));
    }
    auto u = std::make_shared<UserType>(*old);
    if (old->kind == 'd') {
        // G3b: ALTER DOMAIN.
        if (d.alter_op() == "drop_constraint" && d.if_exists()
            && std::ranges::none_of(old->checks, [&](const UserType::Check& c) { return c.name == d.target(); })) {
            notice(p, "00000", std::format("constraint \"{}\" of domain \"{}\" does not exist, skipping", d.target(), old->name));
            return {};
        }
        LOGOS_TRY_VOID(apply_alter_type(*u, s));
        if (d.alter_op() == "add" || d.alter_op() == "set_default") { LOGOS_TRY_VOID(check_domain(st, *u)); }
        if (d.alter_op() == "set_not_null" && !old->not_null) { LOGOS_TRY_VOID(domain_rows(p, *u, nullptr)); }
        if ((d.alter_op() == "add" && !d.not_valid()) || d.alter_op() == "validate") {
            const auto& c = d.alter_op() == "add" ? u->checks.back()
                                                : *std::ranges::find_if(u->checks, [&](const UserType::Check& x) { return x.name == d.target(); });
            LOGOS_TRY_VOID(domain_rows(p, *u, c.expr));
        }
        return st.redefine_type(std::move(u));
    }
    if (d.alter_op() == "add_value" && d.if_not_exists() && u->labels.end() != std::ranges::find_if(u->labels, [&](const auto& x) {
            return x.second == d_values.at(0);
        })) {
        notice(p, "42710", std::format("enum label \"{}\" already exists, skipping", d_values.at(0)));
        return {};
    }
    LOGOS_TRY_VOID(apply_alter_type(*u, s));
    if (d.alter_op() == "add_value") {   // H-R3
        if (!u->fresh) u->pending.insert(d_values.at(0));
        st.enums_pending = true;
    }
    if (d.alter_op() != "rename_value") return st.redefine_type(std::move(u));
    // The labels are in the values (enum.hpp): the tables with a column that
    // holds the type (its array, a composite of it: H-R3) rewritten, the
    // label's key kept.
    const auto label = std::ranges::find_if(old->labels, [&](const auto& x) { return x.second == d_values.at(0); });
    const std::string from = enum_value(label->first, label->second), to = enum_value(label->first, d.target());
    return rewrite_typed(st, TypeId::enum_, old->mod, [&](Value& v, TextPool& pool) {
        if (v.s == from) v.s = pool.keep(to);
    }, [&] { return st.redefine_type(std::move(u)); });
}

// H-R3: a composite's CREATE TYPE as its attributes are (an altered one's SQL:
// not its ALTERs replayed, which name types that may be gone).
std::string composite_sql(const Storage& st, const UserType& u)
{
    std::string out = std::format("CREATE TYPE {} AS (", sql_ident(u.name));
    for (size_t i = 0; i < u.attrs.size(); i++) {
        out += std::format("{}{} {}", i ? ", " : "", sql_ident(u.attrs[i].name),
                           type_sql(st, u.attrs[i].type, i < u.attr_domains.size() ? u.attr_domains[i] : 0));
    }
    return out + ")";
}

// H-R3: ALTER TYPE's attribute commands on a composite: its values in the
// tables given the new attributes (an added one NULL), as PostgreSQL's rows
// read after it (they are not rewritten there; a row's missing attribute reads
// NULL, a dropped one is gone).
Expected<void> alter_composite(Prepared& p, const std::shared_ptr<const UserType>& old, const Stmt& s)
{
    const TypeDefRef d(s);   // B5d
    auto& st = *p.engine->st;
    auto u = std::make_shared<UserType>(*old);
    std::vector<std::string> skipped;
    LOGOS_TRY_VOID(apply_alter_type(*u, s, &st.catalog(), &skipped));
    u->sql = composite_sql(st, *u);
    for (const auto& n: skipped) notice(p, "00000", std::format("column \"{}\" of relation \"{}\" does not exist, skipping", n, old->name));
    std::vector<const Stmt*> cmds{&s};
    const auto more = statements_of(s);   // B6d: the item's
    for (const auto& m: more) cmds.push_back(m.get());
    if (std::ranges::any_of(cmds, [](const Stmt* c) { return TypeDefRef(*c).alter_op() == "type_attribute"; })) {
        // find_composite_type_dependencies: a column that holds the type.
        std::vector<TypeDependent> deps;
        type_dependents(st, *old, deps);
        std::string user;
        for (const auto& d: deps) {
            if (d.kind == 't' && d.table) {
                user = std::format("{}.{}", d.table->name, d.table->cols[d.col].name);
                break;
            }
        }
        for (const auto& t: st.catalog().contents().tables) {
            if (!user.empty()) break;
            for (const auto& c: t->cols) {
                if (type_holds(c.type, TypeId::record, old->mod)) {
                    user = std::format("{}.{}", t->name, c.name);
                    break;
                }
            }
        }
        if (!user.empty()) return sql_error("0A000", std::format("cannot alter type \"{}\" because column \"{}\" uses it", old->name, user));
    }
    // The new attributes' places in the old (-1: added).
    std::vector<std::string> names;
    std::vector<int> origin;
    for (size_t i = 0; i < old->attrs.size(); i++) {
        names.push_back(old->attrs[i].name);
        origin.push_back(int(i));
    }
    for (const Stmt* cs: cmds) {
        const TypeDefRef c(*cs);   // B5d
        auto at = std::ranges::find(names, c.column());
        if (c.alter_op() == "add_attribute") {
            names.emplace_back(c.column());
            origin.push_back(-1);
        }
        else if (c.alter_op() == "drop_attribute" && at != names.end()) {
            origin.erase(origin.begin() + (at - names.begin()));
            names.erase(at);
        }
        else if (c.alter_op() == "rename_attribute" && at != names.end()) {
            *at = c.target();
        }
    }
    bool same = origin.size() == old->attrs.size();
    for (size_t i = 0; same && i < origin.size(); i++) same = origin[i] == int(i);
    if (same) return st.redefine_type(std::move(u));
    std::vector<TypeId> added;
    for (const auto& a: u->attrs) added.push_back(a.type.id);
    return rewrite_typed(st, TypeId::record, old->mod, [&](Value& v, TextPool& pool) {
        const auto fs = record_fields(v.s);
        std::vector<Value> out;
        for (size_t j = 0; j < origin.size(); j++) {
            const int k = origin[j];
            out.push_back(k >= 0 && size_t(k) < fs.size() ? fs[size_t(k)] : Value::null_of(added[j]));
        }
        v = Value::of_text(TypeId::record, pool.keep(make_record(out)));
    }, [&] { return st.redefine_type(std::move(u)); });
}

Expected<void> drop_types(Prepared& p, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const TypeDefRef d(s);   // B5d
    const bool domains = d.object_kind() == "domain";
    std::vector<std::shared_ptr<const UserType>> drop;
    for (size_t i = 0; i < d.names().size(); i++) {
        auto u = st.catalog().user_type_named(d.schemas()[i], d.names()[i]);
        if (!u) {
            const auto [what, code] = drop_missing(st, domains ? "type" : "type", d.schemas()[i], d.names()[i], "42704");
            if (d.if_exists()) {
                notice(p, "00000", std::format("{}, skipping", what));
                continue;
            }
            return sql_error(code, what);
        }
        if (u->kind == 'r' && d.names()[i] != u->name) {   // G14: a range's multirange
            return sql_error_detail_hint("2BP01", std::format("cannot drop type {} because type {} requires it", d.names()[i], u->name), "",
                                         std::format("You can drop type {} instead.", u->name));
        }
        if (domains && u->kind != 'd') return sql_error("42809", std::format("\"{}\" is not a domain", u->name));
        drop.push_back(std::move(u));
    }
    for (const auto& u: drop) {
        std::vector<TypeDependent> deps;
        type_dependents(st, *u, deps);
        std::vector<std::string> lines;
        for (const auto& d: deps) {
            const bool dropped = std::ranges::any_of(drop, [&](const auto& x) {
                return d.line.starts_with(std::format("type {} depends", x->name)) || d.line.find(std::format(" of composite type {} depends", x->name)) != std::string::npos;
            });
            if (!dropped) lines.push_back(d.line);
        }
        if (lines.empty()) continue;
        if (!d.cascade()) {
            std::string detail;
            for (const auto& l: lines) detail += (detail.empty() ? "" : "\n") + l;
            return sql_error_detail_hint("2BP01", std::format("cannot drop type {} because other objects depend on it", u->name),
                                         detail, "Use DROP ... CASCADE to drop the dependent objects too.");
        }
        // H-R3: CASCADE: the columns dropped (their tables altered, as
        // ALTER TABLE DROP COLUMN ... CASCADE), the functions, the types over
        // it; a composite's attribute is not (ALTER TYPE DROP ATTRIBUTE: 0A000).
        std::vector<std::string> what;
        for (const auto& d: deps) {
            if (std::ranges::find(lines, d.line) == lines.end()) continue;
            what.push_back(d.line.substr(0, d.line.find(" depends on ")));
        }
        cascade_notice(p, what);
        const StmtP whole = p.stmt;
        for (const auto& d: deps) {   // P1b: a partitioned table of a key's column of it
            if (d.kind != 'T' || std::ranges::find(lines, d.line) == lines.end()) continue;
            auto t = st.catalog().table_of_rid(d.rid);
            if (!t) continue;
            LOGOS_TRY(auto stmts, parse_sql(std::format("DROP TABLE {}.{} CASCADE", sql_ident(st.catalog().schema_name(t->schema)), sql_ident(t->name))));
            p.stmt = stmts.at(0);
            const auto notices = p.notices.size();
            auto r = run_ddl(p, ctx);
            p.notices.resize(notices);
            p.stmt = whole;
            if (!r) return r;
        }
        for (const auto& d: deps) {
            if (d.kind != 't' || std::ranges::find(lines, d.line) == lines.end()) continue;
            auto t = st.catalog().table_of_rid(d.rid);
            if (!t || d.col >= t->cols.size()) continue;
            const auto& col = d.table->cols[d.col];
            if (t->find(col.name) < 0) continue;   // gone with another
            LOGOS_TRY(auto stmts, parse_sql(std::format("ALTER TABLE {}.{} DROP COLUMN {} CASCADE", sql_ident(st.catalog().schema_name(t->schema)),
                                                        sql_ident(t->name), sql_ident(col.name))));
            p.stmt = stmts.at(0);
            const auto notices = p.notices.size();
            auto r = run_ddl(p, ctx);
            p.notices.resize(notices);   // the cascade's notice above is the statement's
            p.stmt = whole;
            if (!r) return r;
        }
        // The composites' attributes of it dropped (ALTER TYPE ... DROP ATTRIBUTE).
        std::map<uint64_t, std::vector<std::string>> attrs;
        for (const auto& d: deps) {
            if (d.kind != 'c' || std::ranges::find(lines, d.line) == lines.end()) continue;
            auto c = st.catalog().user_type_by_rid(d.rid);
            if (c && d.col < c->attrs.size()) attrs[d.rid].push_back(c->attrs[d.col].name);
        }
        for (const auto& [rid, names]: attrs) {
            auto c = st.catalog().user_type_by_rid(rid);
            if (!c) continue;
            std::string text = std::format("ALTER TYPE {}.{}", sql_ident(st.catalog().schema_name(c->schema)), sql_ident(c->name));
            for (size_t i = 0; i < names.size(); i++) text += std::format("{} DROP ATTRIBUTE IF EXISTS {}", i ? "," : "", sql_ident(names[i]));
            LOGOS_TRY(auto stmts, parse_sql(text));
            const auto notices = p.notices.size();
            LOGOS_TRY_VOID(alter_composite(p, c, *stmts.at(0)));
            p.notices.resize(notices);
        }
        for (const auto& d: deps) {
            if (d.kind != 'f' || std::ranges::find(lines, d.line) == lines.end()) continue;
            if (std::ranges::any_of(st.catalog().contents().functions, [&](const auto& f) { return f->oid == d.rid; })) {
                LOGOS_TRY_VOID(st.drop_function(d.rid));
            }
        }
        // The types over it: the deepest first.
        for (auto it = deps.rbegin(); it != deps.rend(); ++it) {
            if (it->kind != 'd' || std::ranges::find(lines, it->line) == lines.end()) continue;
            if (st.catalog().user_type_by_rid(it->rid)) { LOGOS_TRY_VOID(st.drop_type(it->rid)); }
        }
    }
    for (const auto& u: drop) {
        LOGOS_TRY_VOID(st.drop_type(u->oid));
    }
    return {};
}

Expected<void> create_sequence(Prepared& p)
{
    auto& st = *p.engine->st;
    const NamedRef s(*p.stmt);   // B5b
    const auto s_seq = s.seq();
    LOGOS_TRY(uint64_t schema, creation_schema(st, s, s.temp()));
    if (name_taken(st, schema, s.name())) {
        if (s.if_not_exists()) {
            notice(p, "42P07", std::format("relation \"{}\" already exists, skipping", s.name()));
            return {};
        }
        return sql_error("42P07", std::format("relation \"{}\" already exists", s.name()));
    }
    LOGOS_TRY(auto def, sequence_of(s_seq, nullptr, std::nullopt, nullptr));
    auto q = std::make_shared<Sequence>(std::move(def));
    q->name = s.name();
    q->schema = schema;
    q->sql = sequence_sql(*q, st.catalog().schema_name(schema));
    for (const auto& o: s_seq) {
        if (o.name != "owned_by") continue;
        LOGOS_TRY(auto owner, owned_by_of(st, o, schema));
        q->owner = owner.first;
        q->owner_col = owner.second;
    }
    return st.create_sequence(std::move(q));
}

// ALTER SEQUENCE: the definition (transactional), RESTART the state (not).
// ALTER SEQUENCE's options (OWNED BY aside) and RESTART applied to a
// sequence; an identity column's ALTER COLUMN SET option | RESTART (SQ3).
Expected<void> change_sequence(Storage& st, const std::string& key, const Sequence& old, std::span<const SeqOpt> opts)
{
    LOGOS_TRY(auto now, st.sequence_value(old));
    std::optional<int64_t> restart;
    LOGOS_TRY(auto def, sequence_of(opts, &old, now.last, &restart));
    def.sql = sequence_sql(def, st.catalog().schema_name(def.schema));
    if (def.sql != old.sql) {
        LOGOS_TRY_VOID(st.redefine_sequence(key, std::make_shared<Sequence>(def)));
    }
    if (restart) {
        LOGOS_TRY_VOID(st.setval(def, *restart, false, false));
    }
    return {};
}

Expected<void> alter_sequence(Prepared& p)
{
    auto& st = *p.engine->st;
    const NamedRef s(*p.stmt);   // B5b
    const auto s_seq = s.seq();
    const auto key = st.catalog().resolve(s.schema(), s.name());
    const auto shown = SessionCatalog::shown(s.schema(), s.name());
    if (key.empty()) {
        if (s.if_exists()) {
            notice(p, "00000", std::format("relation \"{}\" does not exist, skipping", shown));
            return {};
        }
        return sql_error("42P01", std::format("relation \"{}\" does not exist", shown));
    }
    auto old = st.catalog().sequence(key);
    if (!old) return sql_error("42809", std::format("\"{}\" is not a sequence", shown));
    for (const auto& o: s_seq) {
        if (o.name != "owned_by") continue;
        if (old->identity) {
            // SQ3: PostgreSQL's process_owned_by.
            auto t = st.catalog().table_of_rid(old->owner);
            return sql_error_detail("0A000", "cannot change ownership of identity sequence",
                                    std::format("Sequence \"{}\" is linked to table \"{}\".", old->name, t ? t->name : std::string()));
        }
        LOGOS_TRY(auto owner, owned_by_of(st, o, old->schema));
        LOGOS_TRY_VOID(st.relink_sequence(key, owner.first, owner.second, old->defaults));
        old = st.catalog().sequence(key);
    }
    return change_sequence(st, key, *old, s_seq);
}

// A foreign key's column not in its table: a system column's own error
// (transformColumnNameList), else "does not exist".
Unexpected fk_missing_column(const std::string& c)
{
    static constexpr std::string_view system[] = {"tableoid", "ctid", "xmin", "cmin", "xmax", "cmax"};
    if (std::ranges::find(system, c) != std::end(system)) return sql_error("0A000", "system columns cannot be used in foreign keys");
    return sql_error("42703", std::format("column \"{}\" referenced in foreign key constraint does not exist", c));
}

// FK1: the foreign keys `defs` of the table `key` made (CREATE TABLE's,
// ALTER TABLE ADD's): the parent resolved, its key found, the types
// compared; `check_rows`: the table's rows checked (ALTER TABLE ADD without
// NOT VALID).
Expected<void> create_fkeys(Storage& st, const std::string& key, const std::vector<FkDef>& defs, bool check_rows, Ctx& ctx, bool only)
{
    for (const auto& d: defs) {
        auto t = st.catalog().table(key);
        // The parent: by the search path; the table being made is one too.
        const auto pkey = st.catalog().resolve(d.schema, d.table);
        std::shared_ptr<const Table> parent = st.catalog().table(pkey);
        if (!parent) {
            if (!pkey.empty()) return sql_error("42809", std::format("referenced relation \"{}\" is not a table", d.table));
            return sql_error("42P01", std::format("relation \"{}\" does not exist", SessionCatalog::shown(d.schema, d.table)));
        }
        if (only && t->part_spec) {   // P1c4a (ATAddForeignKeyConstraint)
            return sql_error("42809", std::format("cannot use ONLY for foreign key on partitioned table \"{}\" referencing relation \"{}\"",
                                                  t->name, parent->name));
        }
        const bool tmp = st.catalog().temporary(key);
        if (tmp != st.catalog().temporary(pkey)) {
            return sql_error("42P16", tmp ? "constraints on temporary tables may reference only temporary tables"
                                                      : "constraints on permanent tables may reference only permanent tables");
        }
        ForeignKey fk;
        std::vector<int> cols, pcols;
        for (const auto& c: d.cols) {
            const int i = t->find(c);
            if (i < 0) return fk_missing_column(c);
            cols.push_back(i);
        }
        if (d.parent_cols.empty()) {
            // Its primary key.
            const auto pk = std::ranges::find_if(parent->uniques, [](const UniqueKey& u) { return u.primary; });
            if (pk == parent->uniques.end()) {
                return sql_error("42704", std::format("there is no primary key for referenced table \"{}\"", parent->name));
            }
            pcols = pk->cols;
        }
        else {
            for (const auto& c: d.parent_cols) {
                const int i = parent->find(c);
                if (i < 0) return fk_missing_column(c);
                if (std::ranges::find(pcols, i) != pcols.end()) {
                    return sql_error("42830", "foreign key referenced-columns list must not contain duplicates");
                }
                pcols.push_back(i);
            }
        }
        // A unique key of the parent of exactly those columns (any order),
        // before the counts (transformFkeyCheckAttrs, then the count's 42830).
        if (!d.parent_cols.empty() && std::ranges::none_of(parent->uniques, [&](const UniqueKey& u) {
                return u.cols.size() == pcols.size() && std::ranges::all_of(pcols, [&](int c) { return std::ranges::find(u.cols, c) != u.cols.end(); });
            })) {
            return sql_error("42830", std::format("there is no unique constraint matching given keys for referenced table \"{}\"", parent->name));
        }
        if (cols.size() != pcols.size()) {
            return sql_error("42830", "number of referencing and referenced columns for foreign key disagree");
        }
        for (size_t i = 0; i < cols.size(); i++) {
            fk.cols.push_back(attnum_of(*t, size_t(cols[i])));
            fk.parent_cols.push_back(attnum_of(*parent, size_t(pcols[i])));
        }
        for (const auto& c: d.delete_set_cols) {
            const int i = t->find(c);
            if (i < 0) return fk_missing_column(c);
            // validateFkOnDeleteSetColumns
            if (std::ranges::find(cols, i) == cols.end()) {
                return sql_error("42P10", std::format("column \"{}\" referenced in ON DELETE SET action must be part of foreign key", c));
            }
            if (std::ranges::find(fk.delete_set_cols, attnum_of(*t, size_t(i))) == fk.delete_set_cols.end()) {
                fk.delete_set_cols.push_back(attnum_of(*t, size_t(i)));
            }
        }
        // H-R4: ATAddForeignKeyConstraint's restrictions on generated columns.
        for (int i: cols) {
            const auto& c = t->cols[size_t(i)];
            if (!c.generated) continue;
            if (d.on_update == 'n' || d.on_update == 'd' || d.on_update == 'c') {
                return sql_error("42601", "invalid ON UPDATE action for foreign key constraint containing generated column");
            }
            if (d.on_delete == 'n' || d.on_delete == 'd') {
                return sql_error("42601", "invalid ON DELETE action for foreign key constraint containing generated column");
            }
            if (c.gen_kind == 'v') return sql_error("0A000", "foreign key constraints on virtual generated columns are not supported");
        }
        fk.parent = parent->oid;
        fk.match = d.match;
        fk.on_delete = d.on_delete;
        fk.on_update = d.on_update;
        fk.deferrable = d.deferrable;
        fk.deferred = d.deferred;
        // NOT ENFORCED is never valid; a new table's key is valid whatever
        // NOT VALID says (transformFKConstraints).
        fk.enforced = !d.not_enforced;
        fk.validated = fk.enforced && (!check_rows || !d.not_valid);
        // The name: given, or <table>_<columns>_fkey (ChooseForeignKeyConstraintNameAddition).
        auto taken = [&](const std::string& n) {
            return std::ranges::any_of(t->checks, [&](const Table::Check& x) { return x.name == n; })
                || std::ranges::any_of(t->uniques, [&](const UniqueKey& x) { return x.name == n; })
                || std::ranges::any_of(t->fkeys, [&](const ForeignKey& x) { return x.name == n; });
        };
        fk.name = d.name;
        if (!fk.name.empty() && taken(fk.name)) {
            return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", fk.name, t->name));
        }
        if (fk.name.empty()) {
            std::string joined;   // (ChooseForeignKeyConstraintNameAddition: no numbers)
            for (const auto& c: d.cols) joined += (joined.empty() ? "" : "_") + c;
            fk.name = choose_name(t->name, joined, "fkey", taken);
        }
        // A unique key of the parent of those columns (any order), and
        // comparable types.
        t->fkeys.push_back(fk);   // (a copy: fk_target reads it)
        auto tg = fk_target(st, *t, t->fkeys.back());
        t->fkeys.pop_back();
        if (!tg) {
            return sql_error("42830", std::format("there is no unique constraint matching given keys for referenced table \"{}\"", parent->name));
        }
        for (size_t i = 0; i < cols.size(); i++) {
            const SqlType a = t->cols[size_t(cols[i])].type, b = parent->cols[size_t(pcols[i])].type;
            if (!fk_comparable(a, b)) {
                return sql_error_detail("42804", std::format("foreign key constraint \"{}\" cannot be implemented", fk.name),
                                        std::format("Key columns \"{}\" of the referencing table and \"{}\" of the referenced table are of "
                                                    "incompatible types: {} and {}.", t->cols[size_t(cols[i])].name,
                                                    parent->cols[size_t(pcols[i])].name,
                                                    // format_type_be's: no modifier
                                                    type_name(unmodified(a)), type_name(unmodified(b))));
            }
            // G15b: PostgreSQL's (ATAddForeignKeyConstraint): a nondeterministic
            // collation's equality on one side only would match other rows.
            const uint16_t ca = collatable(a) ? a.coll : 0, cb = collatable(b) ? b.coll : 0;
            if (ca != cb && (collate_nondeterministic(ca) || collate_nondeterministic(cb))) {
                return sql_error_detail("42804", std::format("foreign key constraint \"{}\" cannot be implemented", fk.name),
                                        std::format("Key columns \"{}\" of the referencing table and \"{}\" of the referenced table have "
                                                    "incompatible collations: \"{}\" and \"{}\".  If either collation is nondeterministic, "
                                                    "then both collations have to be the same.", t->cols[size_t(cols[i])].name,
                                                    parent->cols[size_t(pcols[i])].name, collation_desc(ca).name, collation_desc(cb).name));
            }
        }
        // The table's rows (ALTER TABLE ADD): each references a parent row
        // (P1c4a: a partitioned table's are its leaves', by their clones).
        if (check_rows && fk.validated && !t->part_spec) {
            Table probe = *t;
            probe.fkeys = {fk};
            LOGOS_TRY(auto all, st.read(*t));
            LOGOS_TRY_VOID(fk_check_children(st, probe, all.first, nullptr, ctx, true));
        }
        fk.sql = std::format("ALTER TABLE {}.{} ADD CONSTRAINT {} {}", sql_ident(st.catalog().schema_name(t->schema)), sql_ident(t->name),
                             sql_ident(fk.name), fk_definition(st, *t, fk));
        const std::string made = fk.name;
        LOGOS_TRY_VOID(st.create_fkey(key, std::move(fk)));
        if (t->part_spec) {   // P1c4a: cloned into its partitions
            auto nt = st.catalog().table(key);
            LOGOS_TRY(auto parts, partition_keys_of(st, *nt));
            const ForeignKey made_fk = *std::ranges::find(nt->fkeys, made, &ForeignKey::name);
            for (const auto& ck: parts) { LOGOS_TRY_VOID(fk_clone_into(st, made_fk, ck, check_rows, ctx)); }
        }
    }
    return fk_ref_parts_refreshed(st);   // P1c4b
}

// P1c4a (docs/sql-fts-extensions-design.md): the foreign key `pfk` of a
// partition's parent in the partition `ckey`: its own foreign key of the
// same definition and no parent attached (tryAttachPartitionForeignKey;
// validated when `pfk` is and it is not), else a clone of the name (another
// when the partition has it), its rows checked when `check_rows`; a
// partitioned partition's partitions next (CloneFkReferencing).
Expected<void> fk_clone_into(Storage& st, const ForeignKey& pfk, const std::string& ckey, bool check_rows, Ctx& ctx)
{
    auto c = st.catalog().table(ckey);
    if (!c) return {};
    if (pfk.parent == c->oid) {
        return sql_error("0A000", std::format("cannot attach table \"{}\" as a partition because it is referenced by foreign key \"{}\"",
                                              c->name, pfk.name));
    }
    auto validate = [&](const Table& tbl, const ForeignKey& f) -> Expected<void> {
        if (tbl.part_spec) return {};
        Table probe = tbl;
        probe.fkeys = {f};
        LOGOS_TRY(auto all, st.read(tbl));
        return fk_check_children(st, probe, all.first, nullptr, ctx, true);
    };
    // Its foreign keys by name (RelationGetFKeyList's order: pg_constraint's
    // index on conrelid, contypid, conname).
    std::vector<const ForeignKey*> mine;
    for (const auto& f: c->fkeys) mine.push_back(&f);
    std::ranges::sort(mine, {}, &ForeignKey::name);
    for (const ForeignKey* op: mine) {
        const ForeignKey& own = *op;
        if (!own.parent_fk.empty() || own.parent != pfk.parent || own.cols != pfk.cols || own.parent_cols != pfk.parent_cols) continue;
        if (own.enforced != pfk.enforced) {
            return sql_error("42P17", std::format("constraint \"{}\" enforceability conflicts with constraint \"{}\" on relation \"{}\"",
                                                  pfk.name, own.name, c->name));
        }
        if (own.deferrable != pfk.deferrable || own.deferred != pfk.deferred || own.on_update != pfk.on_update
            || own.on_delete != pfk.on_delete || own.match != pfk.match) {
            continue;
        }
        const std::string name = own.name;
        if (pfk.validated && !own.validated) {
            // Its rows (a partitioned one's leaves') checked, then valid.
            std::function<Expected<void>(const std::string&, const std::string&)> valid_tree;
            valid_tree = [&](const std::string& k, const std::string& n) -> Expected<void> {
                auto x = st.catalog().table(k);
                auto f = std::ranges::find(x->fkeys, n, &ForeignKey::name);
                if (f == x->fkeys.end() || f->validated) return {};
                LOGOS_TRY_VOID(validate(*x, *f));
                ForeignKey v = *f;
                v.validated = true;
                LOGOS_TRY_VOID(st.drop_fkey(k, n));
                LOGOS_TRY_VOID(st.create_fkey(k, std::move(v)));
                if (x->part_spec) {
                    LOGOS_TRY(auto parts, partition_keys_of(st, *st.catalog().table(k)));
                    for (const auto& pk: parts) {
                        auto y = st.catalog().table(pk);
                        for (const auto& g: y->fkeys) {
                            if (g.parent_fk == n) { LOGOS_TRY_VOID(valid_tree(pk, g.name)); }
                        }
                    }
                }
                return {};
            };
            LOGOS_TRY_VOID(valid_tree(ckey, name));
        }
        return st.set_fkey_links(ckey, name, pfk.name, {});
    }
    ForeignKey nf = pfk;
    nf.oid = 0;
    nf.parent_fk = pfk.name;
    nf.ref_parts.clear();
    auto taken = [&](const std::string& n) {
        return std::ranges::any_of(c->checks, [&](const Table::Check& x) { return x.name == n; })
            || std::ranges::any_of(c->uniques, [&](const UniqueKey& x) { return x.name == n; })
            || std::ranges::any_of(c->fkeys, [&](const ForeignKey& x) { return x.name == n; });
    };
    if (taken(nf.name)) {
        std::string joined;   // (ChooseForeignKeyConstraintNameAddition: no numbers)
        for (int16_t a: nf.cols) {
            const int i = column_at(*c, a);
            joined += (joined.empty() ? "" : "_") + (i >= 0 ? c->cols[size_t(i)].name : std::string());
        }
        nf.name = choose_name(c->name, joined, "fkey", taken);
    }
    nf.sql = std::format("ALTER TABLE {}.{} ADD CONSTRAINT {} {}", sql_ident(st.catalog().schema_name(c->schema)), sql_ident(c->name),
                         sql_ident(nf.name), fk_definition(st, *c, nf));
    if (check_rows && nf.validated && nf.enforced) { LOGOS_TRY_VOID(validate(*c, nf)); }
    const std::string name = nf.name;
    LOGOS_TRY_VOID(st.create_fkey(ckey, std::move(nf)));
    if (!c->part_spec) return {};
    auto nc = st.catalog().table(ckey);
    LOGOS_TRY(auto parts, partition_keys_of(st, *nc));
    const ForeignKey made = *std::ranges::find(nc->fkeys, name, &ForeignKey::name);
    for (const auto& pk: parts) { LOGOS_TRY_VOID(fk_clone_into(st, made, pk, check_rows, ctx)); }
    return {};
}

// P1c4b (docs/sql-fts-extensions-design.md): each foreign key referencing a
// partitioned table has a constraint for each partition of it (PostgreSQL's
// addFkRecurseReferenced: depth first in partition-bound order; a
// partition's clone has none): ForeignKey::ref_parts made again after a
// change of the trees or of the keys, a partition's name kept, a new one
// <name>_<n> (ChooseConstraintName: the first not taken in the referencing
// table's schema).
Expected<void> fk_ref_parts_refreshed(Storage& st)
{
    struct Todo {
        std::string key;
        std::string name, parent_fk;
        uint64_t schema{};
        std::vector<std::pair<uint64_t, std::string>> want;
    };
    std::vector<Todo> todo;
    std::unordered_map<uint64_t, std::unordered_set<std::string>> taken;   // a schema's constraint names
    std::vector<std::pair<uint64_t, std::pair<std::shared_ptr<const Table>, const ForeignKey*>>> fks;
    for (const auto& t: st.catalog().contents().tables) {
        auto& names = taken[t->schema];
        for (const auto& c: t->checks) names.insert(c.name);
        for (const auto& u: t->uniques) names.insert(u.name);
        for (const auto& f: t->fkeys) {
            names.insert(f.name);
            for (const auto& [rid, n]: f.ref_parts) names.insert(n);
            fks.push_back({f.oid, {t, &f}});
        }
    }
    std::ranges::sort(fks, {}, [](const auto& x) { return x.first; });
    for (const auto& [oid, tf]: fks) {
        const auto& [t, f] = tf;
        std::vector<uint64_t> parts;
        auto r = st.catalog().table_of_rid(f->parent);
        const bool clone = !f->parent_fk.empty() && t->partition();
        if (r && r->part_spec && !clone) {
            LOGOS_TRY(auto tree, partition_tree(st, r->oid));
            if (tree) {
                std::function<void(const PartNode&)> walk = [&](const PartNode& n) {
                    for (size_t i: n.order) {
                        parts.push_back(n.children[i].oid);
                        if (n.children[i].sub) walk(*n.children[i].sub);
                    }
                };
                if (auto nd = tree->nodes.find(r->oid); nd != tree->nodes.end()) walk(*nd->second);
            }
        }
        std::vector<std::pair<uint64_t, std::string>> want;
        for (uint64_t rid: parts) {
            auto old = std::ranges::find(f->ref_parts, rid, &std::pair<uint64_t, std::string>::first);
            if (old != f->ref_parts.end()) want.emplace_back(rid, old->second);
            else want.emplace_back(rid, std::string());
        }
        // The new ones chosen (a gone one's name free only after the
        // statement: DetachPartitionFinalize makes a detached key's
        // constraints before it drops those for the detached partition).
        auto& names = taken[t->schema];
        // The name asked: a partition attached or made later takes, with its
        // partitions, the constraint of its parent (CloneFkReferenced: the
        // nearest ancestor's that had one; the referenced table's: the key's
        // own, as addFkRecurseReferenced's when the key is made); taken in
        // the table: ChooseConstraintName(<asked>, NULL, "").
        for (auto& [rid, n]: want) {
            if (!n.empty()) continue;
            std::string base = f->name;
            for (auto part = st.catalog().table_of_rid(rid); part && part->partition() && part->part_parent != f->parent;) {
                auto had = std::ranges::find(f->ref_parts, part->part_parent, &std::pair<uint64_t, std::string>::first);
                if (had != f->ref_parts.end()) {
                    base = had->second;
                    break;
                }
                part = st.catalog().table_of_rid(part->part_parent);
            }
            for (int i = 1;; i++) {
                std::string c = std::format("{}_{}", base, i);
                if (c.size() > 63) c = std::format("{}_{}", base.substr(0, 63 - std::to_string(i).size() - 1), i);
                if (names.insert(c).second) {
                    n = std::move(c);
                    break;
                }
            }
        }
        if (want != f->ref_parts) todo.push_back(Todo{rel_key(t->schema, t->name), f->name, f->parent_fk, t->schema, std::move(want)});
    }
    for (auto& x: todo) { LOGOS_TRY_VOID(st.set_fkey_links(x.key, x.name, x.parent_fk, std::move(x.want))); }
    return {};
}

// P1c4b: a partition detached is no row of its ancestors: none of its rows'
// keys may be referenced by a foreign key of an ancestor
// (RI_PartitionRemove_Check; its error names the key's constraint for it).
Expected<void> fk_partition_removable(Storage& st, const Table& part, Ctx& ctx)
{
    LOGOS_TRY(auto tree, partition_tree(st, part.oid));
    if (!tree) return {};
    std::vector<std::shared_ptr<const Table>> ups;
    for (uint64_t at = part.part_parent; at;) {
        auto a = st.catalog().table_of_rid(at);
        if (!a) break;
        ups.push_back(a);
        at = a->partition() ? a->part_parent : 0;
    }
    std::vector<std::shared_ptr<Table>> leaves;
    for (const auto& a: ups) {
        auto refs = st.catalog().referencing(a->oid);
        std::erase_if(refs, [](const auto& r) { return !r.second->enforced; });
        if (refs.empty()) continue;
        if (leaves.empty()) { LOGOS_TRY(leaves, leaves_of(st, part)); }
        for (const auto& [child, fk]: refs) {
            ChildRefs cr{st.catalog().table(rel_key(child->schema, child->name)), fk};
            LOGOS_TRY_VOID(child_refs_init(st, cr));
            std::string name = fk->name;
            for (const auto& [rid, n]: fk->ref_parts) {
                if (rid == part.oid) name = n;
            }
            Row x;
            for (const auto& lf: leaves) {
                LOGOS_TRY(auto all, st.read(*lf));
                Row r(lf->cols.size());
                for (size_t i = 0; i < all.first.size(); i++) {
                    if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
                    all.first.decode(i, r);
                    const Row& o = rel_row(*tree, lf->oid, a->oid, r, x);
                    Row key;
                    bool null = false;
                    for (int c: cr.tg.key->cols) {
                        null = null || o[size_t(c)].null;
                        key.push_back(o[size_t(c)]);
                    }
                    if (null) continue;
                    LOGOS_TRY(auto ids, child_rows(st, cr, key, ctx));
                    if (ids.empty()) continue;
                    // N-R7: the referencing columns named (ri_ReportViolation's partgone).
                    Row cr_row(child->cols.size());
                    for (size_t i = 0; i < cr.tg.child_cols.size(); i++) cr_row[size_t(cr.tg.child_cols[i])] = o[size_t(cr.tg.parent_cols[i])];
                    return about(sql_error_detail("23503", std::format("removing partition \"{}\" violates foreign key constraint \"{}\"", part.name, name),
                                                  std::format("{} is still referenced from table \"{}\".",
                                                              fk_key_detail(*child, cr.tg.child_cols, cr_row), child->name)),
                                 rel_object(&st, *child, {}, fk->name));
                }
            }
        }
    }
    return {};
}

// P1c4a: the parent's foreign keys in a partition made or attached.
Expected<void> partition_fkeys_cloned(Storage& st, const Table& t, const std::string& ckey, bool check_rows, Ctx& ctx)
{
    std::vector<ForeignKey> fks = t.fkeys;   // (a copy: the catalog changes below; by name, CloneFkReferencing's)
    std::ranges::sort(fks, {}, &ForeignKey::name);
    for (const auto& f: fks) { LOGOS_TRY_VOID(fk_clone_into(st, f, ckey, check_rows, ctx)); }
    return {};
}

// P1c4a: a detached partition's clones of its parent's foreign keys its own
// (DetachPartitionFinalize: conparentid 0, conislocal).
Expected<void> partition_fkeys_detached(Storage& st, const Table& t, const std::string& ckey)
{
    auto c = st.catalog().table(ckey);
    if (!c) return {};
    const std::vector<ForeignKey> fks = c->fkeys;
    for (const auto& f: fks) {
        if (f.parent_fk.empty() || std::ranges::find(t.fkeys, f.parent_fk, &ForeignKey::name) == t.fkeys.end()) continue;
        LOGOS_TRY_VOID(st.set_fkey_links(ckey, f.name, "", {}));
    }
    return {};
}

// P1c4a: the clones of the foreign key `name` of `t` in its partitions (and
// theirs), dropped.
Expected<void> fkey_clones_dropped(Storage& st, const Table& t, const std::string& name)
{
    if (!t.part_spec) return {};
    LOGOS_TRY(auto parts, partition_keys_of(st, t));
    for (const auto& pk: parts) {
        auto c = st.catalog().table(pk);
        if (!c) continue;
        std::vector<std::string> mine;
        for (const auto& f: c->fkeys) {
            if (f.parent_fk == name) mine.push_back(f.name);
        }
        for (const auto& n: mine) {
            LOGOS_TRY_VOID(fkey_clones_dropped(st, *c, n));
            LOGOS_TRY_VOID(st.drop_fkey(pk, n));
        }
    }
    return {};
}

// FK3: PostgreSQL's CheckTableNotInUse: a table a deferred check is kept on
// (a child's new key: the child; a parent's old key: the parent) is not
// altered, truncated or dropped (55006).
Expected<void> not_in_use(Prepared& p, const Table& t, std::string_view what)
{
    // F5: a statement on it running its triggers (PostgreSQL's CheckTableNotInUse).
    if (std::ranges::find(p.engine->busy, t.oid) != p.engine->busy.end()) {
        return sql_error("55006", std::format("cannot {} \"{}\" because it is being used by active queries in this session", what, t.name));
    }
    const auto& d = p.engine->fk_defer;
    if (d.pending.empty()) return {};
    auto& st = *p.engine->st;
    for (const auto& [at, keys]: d.pending) {
        const auto [oid, side, sub] = at;
        for (const auto& c: st.catalog().contents().tables) {
            for (const auto& fk: c->fkeys) {
                if (fk.oid != oid || (side == 'c' ? c->oid : fk.parent) != t.oid) continue;
                return sql_error("55006", std::format("cannot {} \"{}\" because it has pending trigger events", what, t.name));
            }
        }
    }
    return {};
}

// G2: a CHECK's rows: each row of the table meets it (PostgreSQL's
// validateCheckConstraint: NULL meets it).
// P1c1: the relation a row of `t` is in: a partitioned table's its leaf's
// (PostgreSQL validates each leaf: its errors name it).
std::string row_relation(Storage& st, const Table& t, const Row& row, Ctx& ctx)
{
    if (!t.part_spec) return t.name;
    auto tree = partition_tree(st, t.oid);
    if (!tree || !*tree) return t.name;
    Row scratch;
    auto leaf = partition_route(**tree, rel_row(**tree, t.oid, (*tree)->root->oid, row, scratch), ctx, nullptr);
    if (!leaf || !*leaf) return t.name;
    auto it = (*tree)->rels.find(*leaf);
    return it == (*tree)->rels.end() ? t.name : it->second.name;
}

Expected<void> check_rows(Storage& st, const Table& t, size_t check, Ctx& ctx)
{
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    LOGOS_TRY(auto checks, compile(b.bind_checks(t)));
    // By its name: a domain's constraints are first in `checks` (G3b).
    const auto at = std::ranges::find_if(checks, [&](const auto& x) { return x.first == t.checks.at(check).name; });
    if (at == checks.end()) return {};
    const auto& [name, e] = *at;
    bool bad = false;
    Row failing;
    LOGOS_TRY_VOID(st.stream(t, [&](int64_t, RowRef r) -> Expected<bool> {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        LOGOS_TRY(auto v, eval(*e, r, ctx));
        bad = !v.null && !v.b;
        if (bad) failing.assign(r.begin(), r.end());
        return !bad;
    }));
    if (bad) {
        return about(sql_error("23514", std::format("check constraint \"{}\" of relation \"{}\" is violated by some row", name,
                                                    row_relation(st, t, failing, ctx))),
                     rel_object(&st, t, {}, name));
    }
    return {};
}

// G2: no two of the rows have one key of u (NULLs distinct): PostgreSQL's
// index build's 23505 (`name` the index's).
Expected<void> unique_rows(const Table& t, const UniqueKey& u, const Rows& rows, Ctx& ctx)
{
    RowSet seen = key_set(t, u);
    Row k(u.cols.size()), r(t.cols.size());
    for (size_t i = 0; i < rows.size(); i++) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        bool null = false;
        for (size_t j = 0; j < u.cols.size(); j++) {
            k[j] = rows.cell(i, size_t(u.cols[j]));
            null |= k[j].null;
        }
        if (null) continue;
        LOGOS_TRY(bool fresh, seen.insert(k));
        if (!fresh) {
            rows.decode(i, r);
            return about(sql_error_detail("23505", std::format("could not create unique index \"{}\"", u.name),
                                          std::format("{} is duplicated.", fk_key_detail(t, u.cols, r))),
                         rel_object(storage_of(ctx.st), t, {}, u.name));
        }
    }
    return {};
}
namespace view_text {

size_t skip_space(std::string_view t, size_t i)
{
    while (i < t.size() && std::isspace(uint8_t(t[i]))) i++;
    return i;
}

// An identifier at i: [begin, end) and its name (a bare one lower-cased).
std::optional<std::tuple<size_t, size_t, std::string>> ident_at(std::string_view t, size_t i)
{
    if (i >= t.size()) return std::nullopt;
    if (t[i] == '"') {
        std::string n;
        size_t j = i + 1;
        for (; j < t.size(); j++) {
            if (t[j] == '"') {
                if (j + 1 < t.size() && t[j + 1] == '"') {
                    n += '"';
                    j++;
                    continue;
                }
                return std::make_tuple(i, j + 1, n);
            }
            n += t[j];
        }
        return std::nullopt;
    }
    auto first = [](char c) { return std::isalpha(uint8_t(c)) || c == '_' || uint8_t(c) >= 0x80; };
    if (!first(t[i])) return std::nullopt;
    size_t j = i;
    std::string n;
    while (j < t.size() && (first(t[j]) || std::isdigit(uint8_t(t[j])) || t[j] == '$')) {
        n += char(std::tolower(uint8_t(t[j])));
        j++;
    }
    return std::make_tuple(i, j, n);
}
}   // namespace view_text

Expected<std::string> view_text_rewritten(const std::string& sql, uint32_t base, const Binder::ViewText& vt, const std::string& new_col)
{
    using namespace view_text;
    std::string_view t = sql;
    std::vector<std::tuple<size_t, size_t, std::string>> at;
    for (const auto& [pos, text]: vt.star_text) {
        if (pos < base || text.empty()) continue;
        size_t i = pos - base;
        // the item: [qualifier.]*
        while (i < t.size() && t[i] != '*') {
            auto id = ident_at(t, i);
            if (!id) break;
            i = skip_space(t, std::get<1>(*id));
            if (i < t.size() && t[i] == '.') i = skip_space(t, i + 1);
            else break;
        }
        if (i < t.size() && t[i] == '*') at.emplace_back(pos - base, i + 1 - (pos - base), text);
    }
    for (uint32_t pos: vt.col_refs) {
        if (pos < base) continue;
        size_t i = pos - base;
        std::optional<std::tuple<size_t, size_t, std::string>> last;
        while (auto id = ident_at(t, i)) {
            last = id;
            size_t j = skip_space(t, std::get<1>(*id));
            if (j < t.size() && t[j] == '.') i = skip_space(t, j + 1);
            else break;
        }
        if (!last || std::get<2>(*last) != vt.col) continue;
        std::string text = sql_ident(new_col);
        if (vt.named_items.contains(pos)) text += " AS " + sql_ident(vt.col);
        at.emplace_back(std::get<0>(*last), std::get<1>(*last) - std::get<0>(*last), std::move(text));
    }
    std::ranges::sort(at);
    std::string out = sql;
    for (size_t k = at.size(); k-- > 0;) {
        if (k + 1 < at.size() && std::get<0>(at[k]) + std::get<1>(at[k]) > std::get<0>(at[k + 1])) continue;   // overlapping: kept
        out.replace(std::get<0>(at[k]), std::get<1>(at[k]), std::get<2>(at[k]));
    }
    return out;
}

// P1c2b: ALTER TABLE [ONLY] p ADD PRIMARY KEY | UNIQUE of a partitioned
// table `nt` (its key `name`): a primary key's columns NOT NULL (ONLY: in
// each partition already: ATPrepAddPrimaryKey; else made so, its rows
// checked), then the key in each partition (DefineIndex's recursion; ONLY:
// none, the key invalid when it has partitions).
Expected<void> add_partitioned_key(Prepared& p, const std::string& key, std::shared_ptr<Table> nt, const std::string& name, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    auto t = st.catalog().table(key);
    const UniqueKey u = *key_of_name(*nt, name);
    LOGOS_TRY(auto parts, partition_keys_of(st, *t));
    if (u.primary) {
        for (int c: u.cols) {
            if (t->cols[size_t(c)].not_null) continue;
            const std::string col = t->cols[size_t(c)].name;
            if (ar.only()) {
                for (const auto& k: parts) {
                    auto pt = st.catalog().table(k);
                    const int pc = pt ? pt->find(col) : -1;
                    if (pc < 0 || !pt->cols[size_t(pc)].not_null) {
                        return sql_error("XX000", std::format("column \"{}\" of table \"{}\" is not marked NOT NULL", col, pt ? pt->name : k));
                    }
                }
                continue;
            }
            LOGOS_TRY(auto leaves, leaves_of(st, *t));
            for (const auto& lf: leaves) {
                const int lc = lf->find(col);
                if (lc < 0 || lf->cols[size_t(lc)].not_null) continue;
                bool null = false;
                LOGOS_TRY_VOID(st.stream(*lf, [&](int64_t, RowRef r) -> Expected<bool> {
                    null = r[size_t(lc)].null;
                    return !null;
                }));
                if (null) {
                    return about(sql_error("23502", std::format("column \"{}\" of relation \"{}\" contains null values", col, lf->name)),
                                 rel_object(&st, *lf, col));
                }
            }
        }
    }
    (void)ctx;
    LOGOS_TRY_VOID(st.redefine(key, nt));
    if (ar.only()) {
        if (!parts.empty()) { LOGOS_TRY_VOID(st.set_key_tree(key, name, u.parent, u.made_inh, true)); }
        return {};
    }
    auto t2 = st.catalog().table(key);
    LOGOS_TRY(bool valid, key_partitions(st, *t2, name));
    if (!valid) { LOGOS_TRY_VOID(st.set_key_tree(key, name, u.parent, u.made_inh, true)); }
    return {};
}

// G2: ALTER TABLE ADD PRIMARY KEY | UNIQUE | CHECK, the table's own: its name
// chosen here (past the schema's relations', PostgreSQL's) and written in the
// table's SQL, the rows checked; a key's container made (the table rebuilt).
Expected<void> add_table_constraint(Prepared& p, const std::string& key, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    auto t = st.catalog().table(key);
    // B5g3: its fields to change (the key's or the check's name, its text), then its item
    // written again (seal_alter).
    auto a = std::make_shared<Draft>(alter_unsealed(s));
    std::string name;
    if (!a->unique_keys.empty()) {
        if (a->unique_keys.size() != 1 || !a->checks.empty()) return sql_error("42601", "ADD CONSTRAINT adds one constraint");
        name = a->key_names.empty() ? std::string() : a->key_names[0];
        // A key's index is a relation: its name taken by one (the table's own
        // key's too) is PostgreSQL's 42P07, before the constraints' 42710.
        if (!name.empty() && name_taken(st, t->schema, name)) {
            return sql_error("42P07", std::format("relation \"{}\" already exists", name));
        }
        if (name.empty()) {
            Table probe = *t;
            LOGOS_TRY(auto u, table_key(probe, t->name, a->unique_keys[0], a->has_pk, {},
                                        [&](const std::string& n) { return name_taken(st, t->schema, n); }, key_include(*a, 0)));
            name = u.name;
        }
        a->key_names = {name};
    }
    else {
        name = a->checks.at(0).name;
        if (name.empty()) name = check_name(*t, t->name, *a->checks[0].expr);
        a->checks[0].name = name;
        if (t->part_spec) {
            // P1c1: a partition's CHECK of the name: merged into the new one
            // when of its expression (MergeWithExistingConstraint), else 42710.
            const ExprRef added = *a->checks[0].expr;
            LOGOS_TRY_VOID(each_partition_own(st, t->oid, [&](const Table& v, std::vector<ColumnDef>&,
                                                              std::vector<CheckDef>& checks, std::vector<PartKeySql>&) -> Expected<void> {
                auto it = std::ranges::find(checks, name, &CheckDef::name);
                if (it == checks.end()) return {};
                if (!l3::same(*it->expr, added, l3::Scope{&v})) {
                    return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", name, v.name));
                }
                notice(p, "00000", std::format("merging constraint \"{}\" with inherited definition", name), {}, "NOTICE");
                checks.erase(it);
                return {};
            }));
            t = st.catalog().table(key);
        }
    }
    a->alter_text = std::format("ALTER TABLE {} ADD CONSTRAINT {} {}{}", sql_ident(t->name), sql_ident(name), ar.constraint_text(),
                                ar.not_valid() ? " NOT VALID" : "");
    const bool adds_key = !a->unique_keys.empty(), adds_pk = a->has_pk;
    const StmtP sealed = seal_alter(*a);
    auto nt = std::make_shared<Table>(*t);
    LOGOS_TRY_VOID(apply_alter(*nt, *sealed, &st.catalog()));
    unqualify_checks(*nt);
    if (adds_key && t->part_spec) {   // P1b: the partition keys' columns in the key
        const auto& u = adds_pk ? nt->uniques.front() : nt->uniques.back();
        LOGOS_TRY_VOID(check_part_unique(st, *nt, nullptr, u.cols, u.primary ? "PRIMARY KEY" : "UNIQUE"));
    }
    if (!adds_key) {
        if (!ar.not_valid()) { LOGOS_TRY_VOID(check_rows(st, *nt, nt->checks.size() - 1, ctx)); }
        return st.redefine(key, nt);
    }
    // The key's rows: no two rows have one key (PostgreSQL's index build, its
    // phase 2), then a primary key's columns hold no NULL (phase 3's scan).
    const auto it = std::ranges::find(nt->uniques, name, &UniqueKey::name);
    const UniqueKey& u = *it;
    if (t->part_spec) return add_partitioned_key(p, key, nt, name, ctx);   // P1c2b
    LOGOS_TRY(auto all, st.read(*t));
    const auto& rows = all.first;
    LOGOS_TRY_VOID(unique_rows(*nt, u, rows, ctx));
    for (int c: u.cols) {
        if (!u.primary || t->cols[size_t(c)].not_null) continue;
        for (size_t i = 0; i < rows.size(); i++) {
            if (rows.cell(i, size_t(c)).null) {
                return about(sql_error("23502", std::format("column \"{}\" of relation \"{}\" contains null values", t->cols[size_t(c)].name, t->name)),
                             rel_object(&st, *t, t->cols[size_t(c)].name));
            }
        }
    }
    return st.rebuild(key, nt, rows.size(), [&](size_t i, Row& row) { rows.decode(i, row); }, all.second);
}

// G2: ALTER COLUMN TYPE's rows: each row's value converted (USING's
// expression over the old row, else the column, by an assignment cast:
// PostgreSQL's), the new rows checked (NOT NULL, the checks, the keys over
// the column); the column's default and its foreign keys' types checked.
// G2c: the conversion of ALTER COLUMN TYPE's column (USING's or an assignment
// cast) and its default's, checked before the table's checks and generated
// columns are bound again (PostgreSQL's ATPrepAlterColumnType, phase 1).
Expected<BExprP> type_conversion(const Table& t, const Table& nt, const Stmt& s, Binder& b)
{
    const AlterRef ar(s);   // B5g3
    const auto ar_using_expr = ar.using_expr();
    const auto i = size_t(t.find(ar.column()));
    const SqlType to = nt.cols[i].type;
    const auto tn = type_name(to);
    auto src = ar_using_expr;
    if (!src) {
        ast::Expr c;
        c.kind = EK::column;
        c.text = ar.column();
        src = make_node(std::move(c));
    }
    LOGOS_TRY(auto e, b.bind_over_table(*src, t, ""));
    auto conv = b.coerce_assign(e, to, ar.column());
    if (!conv) {
        if (sqlstate(conv.error()) != "42804") return std::unexpected(std::move(conv.error()));
        if (ar_using_expr) {
            return sql_error_detail_hint("42804", std::format("result of USING clause for column \"{}\" cannot be cast automatically to type {}",
                                                              ar.column(), tn), {}, "You might need to add an explicit cast.");
        }
        return sql_error_detail_hint("42804", std::format("column \"{}\" cannot be cast automatically to type {}", ar.column(), tn), {},
                                     std::format("You might need to specify \"USING {}::{}\".", sql_ident(ar.column()), tn));
    }
    if (const auto& d = nt.cols[i].default_) {
        LOGOS_TRY(auto de, b.bind_scalar(*d));
        if (!b.coerce_assign(de, to, ar.column(), true)) {
            return sql_error("42804", std::format("default for column \"{}\" cannot be cast automatically to type {}", ar.column(), tn));
        }
    }
    return compile(std::move(*conv));
}

Expected<Rows> alter_column_type(Storage& st, const Table& t, const Table& nt, const Stmt& s, const Rows& rows, const BExprP& conv,
                                 const RowChecks& checks, Ctx& ctx)
{
    const AlterRef ar(s);   // B5g3
    const auto i = size_t(t.find(ar.column()));
    const SqlType to = nt.cols[i].type;
    // Its foreign keys' columns still comparable (PostgreSQL's ATPostAlterTypeCleanup
    // makes them again).
    const int16_t attnum = attnum_of(t, i);
    auto incompatible = [&](const ForeignKey& fk, const Table& child, int cc, const Table& parent, int pc) {
        const SqlType a = child.cols[size_t(cc)].type, p = parent.cols[size_t(pc)].type;
        return sql_error_detail("42804", std::format("foreign key constraint \"{}\" cannot be implemented", fk.name),
                                std::format("Key columns \"{}\" of the referencing table and \"{}\" of the referenced table are of "
                                            "incompatible types: {} and {}.", child.cols[size_t(cc)].name, parent.cols[size_t(pc)].name,
                                            type_name(unmodified(a)), type_name(unmodified(p))));
    };
    for (const auto& fk: nt.fkeys) {
        const auto parent = fk.parent == t.oid ? std::shared_ptr<const Table>(&nt, [](const Table*) {}) : st.catalog().table_of_rid(fk.parent);
        if (!parent) continue;
        for (size_t k = 0; k < fk.cols.size(); k++) {
            const int cc = column_at(nt, fk.cols[k]), pc = column_at(*parent, fk.parent_cols[k]);
            if (cc < 0 || pc < 0 || (fk.cols[k] != attnum && !(fk.parent == t.oid && fk.parent_cols[k] == attnum))) continue;
            if (!fk_comparable(nt.cols[size_t(cc)].type, parent->cols[size_t(pc)].type)) return incompatible(fk, nt, cc, *parent, pc);
        }
    }
    for (const auto& [child, fk]: st.catalog().referencing(t.oid)) {
        if (child->oid == t.oid) continue;   // its own: above
        for (size_t k = 0; k < fk->cols.size(); k++) {
            if (fk->parent_cols[k] != attnum) continue;
            const int cc = column_at(*child, fk->cols[k]);
            if (cc >= 0 && !fk_comparable(child->cols[size_t(cc)].type, to)) return incompatible(*fk, *child, cc, nt, int(i));
        }
    }
    // The rows' checks: PostgreSQL's messages of a table's rows (ATRewriteTable's).
    Rows out(types_of(nt));
    Row r(t.cols.size());
    for (size_t n = 0; n < rows.size(); n++) {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        rows.decode(n, r);
        LOGOS_TRY(auto v, eval(*conv, r, ctx));
        r[i] = v;
        for (const auto& [name, ce]: checks) {   // G4: the generated columns' again
            if (!name.starts_with('\x02')) continue;
            LOGOS_TRY(r[size_t(std::stoul(name.substr(1)))], eval(*ce, r, ctx));
        }
        for (size_t c = 0; c < nt.cols.size(); c++) {
            if (r[c].null && nt.cols[c].not_null) {
                return about(sql_error("23502", std::format("column \"{}\" of relation \"{}\" contains null values", nt.cols[c].name, nt.name)),
                             rel_object(&st, nt, nt.cols[c].name));
            }
        }
        for (const auto& [name, ce]: checks) {
            if (name.starts_with('\x02')) continue;
            LOGOS_TRY(auto ok, eval(*ce, r, ctx));
            if (!ok.null && !ok.b) {
                if (auto d = domain_of_check(name)) return domain_violation(d->first, d->second);
                return sql_error("23514", std::format("check constraint \"{}\" of relation \"{}\" is violated by some row", name, nt.name));
            }
        }
        LOGOS_TRY(uint32_t k, out.append(r));
        (void)k;
    }
    for (const auto& u: nt.uniques) {
        if (std::ranges::find(u.cols, int(i)) != u.cols.end()) { LOGOS_TRY_VOID(unique_rows(nt, u, out, ctx)); }
    }
    return out;
}

// G2: ALTER TABLE DROP CONSTRAINT of a key of the table's own: the foreign
// keys referencing it dropped with CASCADE, else 2BP01; the table rebuilt
// without its container.
Expected<void> drop_table_key(Prepared& p, const std::string& key, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    auto t = st.catalog().table(key);
    std::vector<std::pair<std::string, std::string>> gone;   // (table key, fk)
    std::vector<std::pair<uint64_t, std::string>> deps;      // (fk's OID, its line)
    for (const auto& [child, fk]: st.catalog().referencing(t->oid)) {
        LOGOS_TRY(auto tg, fk_target(st, *child, *fk));
        if (!tg.key || tg.key->name != ar.column()) continue;
        deps.emplace_back(fk->oid, std::format("constraint {} on table {} depends on index {}", fk->name, child->name, ar.column()));
        gone.emplace_back(rel_key(child->schema, child->name), fk->name);
    }
    std::ranges::sort(deps);
    if (!deps.empty() && !ar.cascade()) {
        std::string detail;
        for (const auto& [o, d]: deps) detail += (detail.empty() ? "" : "\n") + d;
        return sql_error_detail_hint("2BP01", std::format("cannot drop constraint {} on table {} because other objects depend on it",
                                                          ar.column(), t->name),
                                     detail, "Use DROP ... CASCADE to drop the dependent objects too.");
    }
    std::vector<std::string> named;
    for (const auto& [ck, n]: gone) {
        auto c = st.catalog().table(ck);
        named.push_back(std::format("constraint {} on table {}", n, c->name));
        LOGOS_TRY_VOID(fkey_clones_dropped(st, *c, n));   // P1c4a
        LOGOS_TRY_VOID(st.drop_fkey(ck, n));
    }
    cascade_notice(p, named);
    t = st.catalog().table(key);
    auto nt = std::make_shared<Table>(*t);
    LOGOS_TRY_VOID(apply_alter(*nt, s, &st.catalog()));
    LOGOS_TRY(auto all, st.read(*t));
    const auto& rows = all.first;
    return st.rebuild(key, nt, rows.size(), [&](size_t i, Row& row) { rows.decode(i, row); }, all.second);
}

// FK1: ALTER TABLE ADD CONSTRAINT, DROP CONSTRAINT, VALIDATE CONSTRAINT
// (foreign keys; G2: the table's own keys and checks, its SQL's).
Expected<void> alter_constraint(Prepared& p, const std::string& key, Ctx& ctx)
{
    auto& st = *p.engine->st;
    const Stmt& s = *p.stmt;
    const AlterRef ar(s);   // B5g3
    const auto ar_unique_keys = ar.unique_keys();
    const auto ar_checks = ar.checks();
    const auto ar_fkeys = ar.fkeys();
    auto t = st.catalog().table(key);
    if (ar.alter_op() == "add_constraint") {
        if (!ar_unique_keys.empty() || !ar_checks.empty()) return add_table_constraint(p, key, ctx);
        return create_fkeys(st, key, ar_fkeys, true, ctx, ar.only());
    }
    if (ar.alter_op() == "rename_constraint") {
        // H-R2: a key's index is renamed with it: its new name a relation's.
        if (std::ranges::any_of(t->uniques, [&](const UniqueKey& u) { return u.name == ar.column(); }) && name_taken(st, t->schema, ar.target())) {
            return sql_error("42P07", std::format("relation \"{}\" already exists", ar.target()));
        }
        if (auto f = std::ranges::find(t->fkeys, ar.column(), &ForeignKey::name); f != t->fkeys.end()) {
            if (std::ranges::any_of(t->checks, [&](const Table::Check& x) { return x.name == ar.target(); })
                || std::ranges::any_of(t->uniques, [&](const UniqueKey& x) { return x.name == ar.target(); })
                || std::ranges::any_of(t->fkeys, [&](const ForeignKey& x) { return x.name == ar.target(); })
                || std::ranges::any_of(t->cols, [&](const Column& x) { return x.nn_name == ar.target(); })) {
                return sql_error("42710", std::format("constraint \"{}\" for relation \"{}\" already exists", ar.target(), t->name));
            }
            ForeignKey nf = *f;
            nf.name = ar.target();
            LOGOS_TRY_VOID(st.drop_fkey(key, ar.column()));
            LOGOS_TRY_VOID(st.create_fkey(key, std::move(nf)));
            // P1c4a: its clones keep their names, linked to the new one
            // (PostgreSQL's by OID; a foreign key's rename does not recurse).
            if (t->part_spec) {
                LOGOS_TRY(auto parts, partition_keys_of(st, *t));
                for (const auto& pk: parts) {
                    auto c = st.catalog().table(pk);
                    if (!c) continue;
                    for (const auto& g: std::vector<ForeignKey>(c->fkeys)) {
                        if (g.parent_fk == ar.column()) { LOGOS_TRY_VOID(st.set_fkey_links(pk, g.name, ar.target(), g.ref_parts)); }
                    }
                }
            }
            return {};
        }
        const UniqueKey* rk = key_of_name(*t, ar.column());
        const bool made_inh = rk && rk->made_inh, invalid = rk && rk->invalid;
        LOGOS_TRY_VOID(alter_by_text(st, *t, std::format("ALTER TABLE {} RENAME CONSTRAINT {} TO {}", sql_ident(t->name), sql_ident(ar.column()),
                                                         sql_ident(ar.target()))));
        if (rk && (made_inh || invalid)) { LOGOS_TRY_VOID(st.set_key_tree(key, ar.target(), {}, made_inh, invalid)); }   // P1c2b
        if (rk && t->part_spec) { LOGOS_TRY_VOID(relink_keys(st, *st.catalog().table(key), ar.column(), ar.target())); }
        return {};
    }
    const auto fk = std::ranges::find(t->fkeys, ar.column(), &ForeignKey::name);
    // P1c4: a constraint derived from another (a partition's clone, a
    // referenced partition's): ALTER CONSTRAINT refused (ATExecAlterConstraint),
    // DROP CONSTRAINT too (an inherited one).
    {
        const ForeignKey* owner = nullptr;
        for (const auto& f: t->fkeys) {
            for (const auto& [rid, n]: f.ref_parts) {
                if (n == ar.column() && fk == t->fkeys.end()) owner = &f;
            }
        }
        const bool clone = fk != t->fkeys.end() && !fk->parent_fk.empty() && t->partition();
        if ((owner || clone) && ar.alter_op() == "alter_constraint" && !ar_fkeys.at(0).alter_enforceability) {
            // The topmost: the owner, or up the clones' parents.
            std::string top = owner ? owner->name : fk->parent_fk, table = t->name;
            if (!owner) {
                for (auto at = st.catalog().table_of_rid(t->part_parent); at;) {
                    table = at->name;
                    auto f = std::ranges::find(at->fkeys, top, &ForeignKey::name);
                    if (f == at->fkeys.end() || f->parent_fk.empty() || !at->partition()) break;
                    top = f->parent_fk;
                    at = st.catalog().table_of_rid(at->part_parent);
                }
            }
            return sql_error_detail_hint("55000", std::format("cannot alter constraint \"{}\" on relation \"{}\"", ar.column(), t->name),
                                         std::format("Constraint \"{}\" is derived from constraint \"{}\" of relation \"{}\".", ar.column(), top, table),
                                         "You may alter the constraint it derives from instead.");
        }
        if (owner && ar.alter_op() == "drop_constraint") {
            return sql_error("42P16", std::format("cannot drop inherited constraint \"{}\" of relation \"{}\"", ar.column(), t->name));
        }
    }
    const bool other = std::ranges::any_of(t->checks, [&](const Table::Check& x) { return x.name == ar.column(); })
                    || std::ranges::any_of(t->uniques, [&](const UniqueKey& x) { return x.name == ar.column() && !st.catalog().index(rel_key(t->schema, x.name)); });
    if (fk == t->fkeys.end()) {
        if (other && ar.alter_op() == "validate_constraint") {
            // G2: a CHECK added NOT VALID: its rows checked now.
            const auto c = std::ranges::find(t->checks, ar.column(), &Table::Check::name);
            if (c == t->checks.end() || c->validated) return {};   // a key: always valid
            LOGOS_TRY_VOID(check_rows(st, *t, size_t(c - t->checks.begin()), ctx));
            return alter_by_text(st, *t, std::format("ALTER TABLE {} VALIDATE CONSTRAINT {}", sql_ident(t->name), sql_ident(ar.column())));
        }
        if (other && ar.alter_op() == "alter_constraint_inherit") {
            return sql_error("42809", std::format("constraint \"{}\" of relation \"{}\" is not a not-null constraint", ar.column(), t->name));
        }
        if (other && ar.alter_op() == "alter_constraint" && ar_fkeys.at(0).alter_deferrability) {
            return sql_error("42809", std::format("constraint \"{}\" of relation \"{}\" is not a foreign key constraint", ar.column(), t->name));
        }
        if (other && ar.alter_op() == "alter_constraint" && ar_fkeys.at(0).alter_enforceability) {
            const bool check = std::ranges::any_of(t->checks, [&](const Table::Check& x) { return x.name == ar.column(); });
            if (check) return sql_error("0A000", "ALTER CONSTRAINT ... [NOT] ENFORCED of a check constraint is not supported yet");
            return sql_error_detail_hint("42809", std::format("cannot alter enforceability of constraint \"{}\" of relation \"{}\"", ar.column(), t->name),
                                         "", "Only foreign key and check constraints can change enforceability.");
        }
        if (other && ar.alter_op() == "alter_constraint") return {};
        if (other && ar.alter_op() == "drop_constraint" && std::ranges::any_of(t->checks, [&](const Table::Check& x) { return x.name == ar.column(); })) {
            LOGOS_TRY_VOID(not_in_use(p, *t, "ALTER TABLE"));
            // K-R5: a CHECK's (P1c1: this subcommand's text: the statement's
            // ran all of its DROPs at the first, the second's then missing).
            return alter_by_text(st, *t, std::format("ALTER TABLE {} DROP CONSTRAINT {}", sql_ident(t->name), sql_ident(ar.column())));
        }
        if (other && ar.alter_op() == "drop_constraint") {
            LOGOS_TRY_VOID(not_in_use(p, *t, "ALTER TABLE"));
            if (t->part_spec) { LOGOS_TRY_VOID(drop_attached_keys(st, *t, ar.column())); }   // P1c2b
            return drop_table_key(p, key, ctx);
        }
        if (ar.column_if()) {
            notice(p, "00000", std::format("constraint \"{}\" of relation \"{}\" does not exist, skipping", ar.column(), t->name));
            return {};
        }
        return sql_error("42704", std::format("constraint \"{}\" of relation \"{}\" does not exist", ar.column(), t->name));
    }
    if (ar.alter_op() == "drop_constraint") {
        // The referenced table is altered too (its triggers, PostgreSQL's).
        if (auto parent = st.catalog().table_of_rid(fk->parent)) {
            LOGOS_TRY_VOID(not_in_use(p, *parent, "ALTER TABLE"));
        }
        // P1c4a: a clone is its parent's (ATExecDropConstraint's); a
        // partitioned table's drops its clones.
        if (!fk->parent_fk.empty() && t->partition()) {
            return sql_error("42P16", std::format("cannot drop inherited constraint \"{}\" of relation \"{}\"", ar.column(), t->name));
        }
        // Its clones' tables too (ATExecDropConstraint's recursion: CheckTableNotInUse of each).
        std::function<Expected<void>(const Table&, const std::string&)> free = [&](const Table& x, const std::string& n) -> Expected<void> {
            if (!x.part_spec) return {};
            LOGOS_TRY(auto parts, partition_keys_of(st, x));
            for (const auto& pk: parts) {
                auto c = st.catalog().table(pk);
                if (!c) continue;
                for (const auto& g: c->fkeys) {
                    if (g.parent_fk != n) continue;
                    LOGOS_TRY_VOID(not_in_use(p, *c, "ALTER TABLE"));
                    LOGOS_TRY_VOID(free(*c, g.name));
                }
            }
            return {};
        };
        LOGOS_TRY_VOID(free(*t, ar.column()));
        LOGOS_TRY_VOID(fkey_clones_dropped(st, *t, ar.column()));
        return st.drop_fkey(key, ar.column());
    }
    if (ar.alter_op() == "alter_constraint_inherit") {
        return sql_error("42809", std::format("constraint \"{}\" of relation \"{}\" is not a not-null constraint", ar.column(), t->name));
    }
    if (ar.alter_op() == "alter_constraint") {
        // FK3: the attributes given (PostgreSQL's ATExecAlterConstraint), the
        // object made again (as VALIDATE's). ENFORCED again checks the rows
        // (the key then valid); NOT ENFORCED makes it not valid.
        const FkDef& d = ar_fkeys.at(0);
        ForeignKey v = *fk;
        if (d.alter_deferrability) {
            v.deferrable = d.deferrable;
            v.deferred = d.deferred;
        }
        if (d.alter_enforceability && d.not_enforced == fk->enforced) {
            v.enforced = !d.not_enforced;
            v.validated = v.enforced;
        }
        if (v.deferrable == fk->deferrable && v.deferred == fk->deferred && v.enforced == fk->enforced) return {};
        // P1c4a: its clones too (ATExecAlterConstraint's recursion); ENFORCED
        // checks each leaf's rows.
        return fk_tree_alter(st, key, ar.column(), [&](const Table& tbl, ForeignKey& x) -> Expected<void> {
            const bool check = v.enforced && !x.enforced;
            x.deferrable = v.deferrable;
            x.deferred = v.deferred;
            x.enforced = v.enforced;
            x.validated = v.validated;
            if (check) { LOGOS_TRY_VOID(fk_rows_checked(st, tbl, x, ctx)); }
            return {};
        });
    }
    // VALIDATE: the rows checked, the key marked valid (P1c4a: a partitioned
    // table's clones too, each leaf's rows).
    if (!fk->enforced) return sql_error("55000", "cannot validate NOT ENFORCED constraint");
    if (fk->validated) return {};
    return fk_tree_alter(st, key, ar.column(), [&](const Table& tbl, ForeignKey& x) -> Expected<void> {
        if (x.validated) return {};
        LOGOS_TRY_VOID(fk_rows_checked(st, tbl, x, ctx));
        x.validated = true;
        return {};
    });
}

// P1c4a: a table's rows checked by its foreign key `fk` (a partitioned
// table's: none, its leaves' clones check theirs).
Expected<void> fk_rows_checked(Storage& st, const Table& t, const ForeignKey& fk, Ctx& ctx)
{
    if (t.part_spec) return {};
    Table probe = t;
    probe.fkeys = {fk};
    LOGOS_TRY(auto all, st.read(t));
    return fk_check_children(st, probe, all.first, nullptr, ctx, true);
}

// P1c4a: `change` applied to the foreign key `name` of the table `key` and
// to its clones below it, each made again (its object rewritten).
Expected<void> fk_tree_alter(Storage& st, const std::string& key, const std::string& name,
                             const std::function<Expected<void>(const Table&, ForeignKey&)>& change)
{
    auto t = st.catalog().table(key);
    auto f = std::ranges::find(t->fkeys, name, &ForeignKey::name);
    if (f == t->fkeys.end()) return {};
    ForeignKey v = *f;
    LOGOS_TRY_VOID(change(*t, v));
    v.sql = std::format("ALTER TABLE {}.{} ADD CONSTRAINT {} {}", sql_ident(st.catalog().schema_name(t->schema)), sql_ident(t->name),
                        sql_ident(v.name), fk_definition(st, *t, v));
    LOGOS_TRY_VOID(st.drop_fkey(key, name));
    LOGOS_TRY_VOID(st.create_fkey(key, std::move(v)));
    if (!t->part_spec) return {};
    LOGOS_TRY(auto parts, partition_keys_of(st, *st.catalog().table(key)));
    for (const auto& pk: parts) {
        auto c = st.catalog().table(pk);
        if (!c) continue;
        for (const auto& g: std::vector<ForeignKey>(c->fkeys)) {
            if (g.parent_fk == name) { LOGOS_TRY_VOID(fk_tree_alter(st, pk, g.name, change)); }
        }
    }
    return {};
}
}   // namespace session_impl

}   // namespace memoria::sql

