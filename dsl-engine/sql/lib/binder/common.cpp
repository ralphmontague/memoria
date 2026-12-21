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

// The binder (docs/sql-architecture-design.md, M1): its scopes, relations and units; collations.

#include "internal.hpp"

namespace memoria::sql {

// G15: a collation by its name: pg_catalog's (the built-ins), then a user
// one's by the scope (its schema's, or the search path's).
Expected<uint16_t> collation_named(std::string_view name, const TypeScope* scope)
{
    std::string_view schema, n = name;
    if (const auto dot = name.find('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        n = name.substr(dot + 1);
    }
    if (schema.empty() || schema == "pg_catalog") {
        if (auto c = builtin_collation(n)) return *c;
    }
    if (scope && schema != "pg_catalog") {
        if (auto c = scope->user_collation(schema, n)) return *c;
    }
    return sql_error("42704", std::format("collation \"{}\" for encoding \"UTF8\" does not exist", name));
}

CollationDesc collation_of_stmt(const ast::Stmt& s)
{
    CollationDesc d;
    d.provider = 'c';
    for (const auto& [k, v]: s.reloptions) {
        if (k == "provider") d.provider = v == "icu" ? 'i' : v == "builtin" ? 'b' : 'c';
        else if (k == "locale" || k == "lc_collate") d.locale = v;
        else if (k == "deterministic") d.deterministic = v == "true";
        else if (k == "rules") d.rules = v;
        else if (k == "version") d.version = v;
    }
    return d;
}

Expected<SqlType> type_named(const ast::TypeName& t, const TypeScope* scope)
{
    if (!t.collation.empty()) {
        // G15: COLLATE of a column's or a domain's type.
        ast::TypeName bare = t;
        bare.collation.clear();
        LOGOS_TRY(auto ty, type_named(bare, scope));
        auto at = [&](Expected<SqlType> r) -> Expected<SqlType> {
            if (!r && t.coll_pos) return Unexpected(with_position(std::move(r.error()), uint32_t(t.coll_pos)));
            return r;
        };
        if (!collatable(ty)) return at(sql_error("42804", std::format("collations are not supported by type {}", type_name(ty))));
        auto c = collation_named(t.collation, scope);
        if (!c) return at(Unexpected(std::move(c.error())));
        ty.coll = *c;
        return ty;
    }
    // H-R6: a time's, a timestamp's, an interval's precision past 6 is 6
    // (PostgreSQL's anytime_typmod_check, intervaltypmodin; their WARNING is
    // not given here).
    int32_t m1 = t.m1;
    if (m1 > 6 && (t.name.starts_with("time") || t.name.starts_with("interval"))) m1 = 6;
    auto type = type_of_name(t.name, m1, t.m2);
    if (!type && scope) {
        // A user type: "schema.name" as the grammar writes a qualified one; its array.
        std::string_view n = t.name;
        const bool array = n.ends_with("[]");
        if (array) n.remove_suffix(2);
        std::string_view schema;
        if (const auto dot = n.find('.'); dot != std::string_view::npos) {
            schema = n.substr(0, dot);
            n = n.substr(dot + 1);
        }
        if (auto u = scope->user_type(schema, n)) {
            type = array ? SqlType::array_of(*u) : *u;
        }
    }
    if (!type) {
        auto m = std::format("type \"{}\" does not exist", t.name);
        return t.pos ? sql_error_at("42704", std::move(m), uint32_t(t.pos)) : sql_error("42704", std::move(m));
    }
    const TypeId base = type->id == TypeId::array ? type->elem : type->id;
    if (base == TypeId::numeric && t.m1 >= 0) {
        // numerictypmodin's checks.
        if (t.m1 < 1 || t.m1 > Numeric::MAX_PRECISION) {
            return sql_error("22023", std::format("NUMERIC precision {} must be between 1 and {}", t.m1,
                                                  Numeric::MAX_PRECISION));
        }
        if (t.m2 != ast::NoMod && (t.m2 < Numeric::MIN_SCALE || t.m2 > Numeric::MAX_SCALE)) {
            return sql_error("22023", std::format("NUMERIC scale {} must be between {} and {}", t.m2,
                                                  Numeric::MIN_SCALE, Numeric::MAX_SCALE));
        }
    }
    if (is_bitstring(base) && t.m1 != -1 && t.m1 != ast::NoMod) {
        // anybit_typmodin's (MaxAttrSize * BITS_PER_BYTE).
        const char* name = base == TypeId::bit ? "bit" : "varbit";
        if (t.m1 < 1) return sql_error("22023", std::format("length for type {} must be at least 1", name));
        if (t.m1 > 83886080) return sql_error("22023", std::format("length for type {} cannot exceed 83886080", name));
    }
    if ((base == TypeId::varchar || base == TypeId::bpchar) && t.m1 >= 0) {
        // anychar_typmodin's.
        const char* name = base == TypeId::varchar ? "varchar" : "char";
        if (t.m1 < 1) return sql_error("22023", std::format("length for type {} must be at least 1", name));
        if (t.m1 > 10485760) {
            return sql_error("22023", std::format("length for type {} cannot exceed 10485760", name));
        }
    }
    return *type;
}

std::shared_ptr<const UserType> domain_named(const ast::TypeName& t, const TypeScope* scope)
{
    if (!scope || t.name.ends_with("[]") || type_of_name(t.name, t.m1, t.m2)) return nullptr;
    std::string_view n = t.name, schema;
    if (const auto dot = n.find('.'); dot != std::string_view::npos) {
        schema = n.substr(0, dot);
        n = n.substr(dot + 1);
    }
    auto u = scope->user_type_def(schema, n);
    return u && u->kind == 'd' ? u : nullptr;
}

// A column's or a star's qualifier names the relation: its alias, or
// schema.name for a relation not aliased.
bool qual_matches(const Rel& rel, std::string_view qual)
{
    if (rel.alias == qual) return true;
    return !rel.schema.empty() && qual.size() == rel.schema.size() + 1 + rel.alias.size() && qual.starts_with(rel.schema) &&
           qual[rel.schema.size()] == '.' && qual.ends_with(rel.alias);
}

void Binder::outer_ctes(const StmtCtes& c, size_t visible)
{
    // The statement's own binding (not one of its CTEs'): its reads of the
    // tables they write are of the snapshot before them.
    if (visible == c.with->size() && !c.written.empty()) snap_keys_ = &c.written;
    for (size_t i = 0; i < visible && i < c.with->size(); i++) {
        const auto& x = (*c.with)[i];
        auto d = std::make_shared<CteDef>();
        d->name = x.name;
        d->cols = x.cols;
        d->recursive = c.recursive;
        d->env = cte_env_;
        if (x.dml) {
            const auto& m = c.dml.at(i);
            d->dml = true;
            d->returning = m.returning;
            d->work_id = m.id;
            d->work_types = m.types;
            d->work_names = m.names;
            for (size_t k = 0; k < x.cols.size() && k < d->work_names.size(); k++) d->work_names[k] = x.cols[k];
        }
        else {
            d->q = x.query.get();
        }
        cte_env_.push_back(d.get());
        outer_defs_.push_back(std::move(d));
    }
}
namespace binder_impl {

BExprP mk(BK k, SqlType t)
{
    auto e = std::make_shared<BExpr>();
    e->kind = k;
    e->type = t;
    return e;
}

BExprP constant(Value v, SqlType t)
{
    auto e = mk(BK::constant, t);
    e->val = v;
    set_key(*e);
    return e;
}

BExprP colref(int slot, SqlType t, std::string name)
{
    auto e = mk(BK::column, t);
    e->index = slot;
    e->name = std::move(name);
    set_key(*e);
    return e;
}

CollState coll_state(const BExpr& e)
{
    switch (e.coll_how) {
        case CollExplicit: return {e.type.coll, CollExplicit, 0, e.coll_pos, 0};
        case CollConflict: return {e.coll_a, CollConflict, e.coll_b, e.coll_pos, e.coll_pos2};
        case CollClash: return {e.coll_a, CollClash, e.coll_b, e.coll_pos, e.coll_pos2};
        default: break;
    }
    if (collatable(e.type) && e.type.id != TypeId::unknown) return {e.type.coll, CollImplicit, 0, e.coll_pos, 0};
    return {};
}

void coll_merge(CollState& ctx, CollState st)
{
    if (ctx.how == CollClash) return;
    if (st.how > ctx.how) {
        ctx = st;
        return;
    }
    if (st.how != ctx.how || st.coll == ctx.coll) return;
    if (st.how == CollImplicit) {
        // A collation not the default beats the default.
        if (ctx.coll == 0) {
            ctx.coll = st.coll;
            ctx.pos = st.pos;
        }
        else if (st.coll != 0) {
            ctx = {ctx.coll, CollConflict, st.coll, ctx.pos, st.pos};
        }
    }
    else if (st.how == CollExplicit) {
        ctx = {ctx.coll, CollClash, st.coll, ctx.pos, st.pos};
    }
}

// The node's collations from its inputs (a leaf's are its type's); true: changed.
bool derive_coll(BExpr& e)
{
    if (e.coll_set) return false;
    switch (e.kind) {
        case BK::constant: case BK::column: case BK::outer: case BK::param: case BK::agg: case BK::window:
        case BK::srf: case BK::exists: case BK::scalar_sub: case BK::array_sub: case BK::dl:
            return false;
        default: break;
    }
    CollState loc;
    for (const auto& a: e.args) {
        if (a) coll_merge(loc, coll_state(*a));
    }
    if (e.lhs) coll_merge(loc, coll_state(*e.lhs));
    // A row value's items (in_sub's) are compared each with its own column: not merged.
    if (e.else_) coll_merge(loc, coll_state(*e.else_));
    const auto before = std::tuple(e.coll, e.type.coll, e.coll_how, e.coll_a, e.coll_b);
    e.coll = loc.how == CollConflict ? CollIndeterminate : loc.coll;
    e.coll_a = e.coll_b = 0;
    e.coll_how = 0;
    if (loc.how == CollClash || loc.how == CollConflict) {
        e.coll_a = loc.coll;
        e.coll_b = loc.coll2;
        e.coll_pos = loc.pos;
        e.coll_pos2 = loc.pos2;
    }
    else if (loc.how == CollExplicit) {
        e.coll_pos = loc.pos;
    }
    if (collatable(e.type)) {
        if (loc.how != 0) {
            e.type.coll = loc.how == CollConflict ? CollIndeterminate : loc.coll;
            e.coll_how = loc.how == CollImplicit ? 0 : loc.how;
        }
    }
    else if (loc.how == CollClash) {
        e.coll_how = CollClash;
    }
    return before != std::tuple(e.coll, e.type.coll, e.coll_how, e.coll_a, e.coll_b);
}

// G15: a sort's or a group's key of an indeterminate collation fails where
// it is written (PostgreSQL's TargetEntry case of assign_collations_walker).
Expected<void> key_collation_ok(const BExpr& e, ast::Pos at)
{
    if (e.coll_how != CollConflict && e.type.coll == CollIndeterminate && collatable(e.type)) {
        // A column of a conflict below (UNION ALL's): PostgreSQL's comparison fails where it runs.
        return sql_error_detail_hint("42P22", "could not determine which collation to use for string comparison", "",
                                     "Use the COLLATE clause to set the collation explicitly.");
    }
    if (e.coll_how != CollConflict) return {};
    auto err = sql_error_detail_hint("42P21", std::format("collation mismatch between implicit collations \"{}\" and \"{}\"",
                                                          collation_desc(e.coll_a).name, collation_desc(e.coll_b).name),
                                     "", "You can choose the collation by applying the COLLATE clause to one or both expressions.");
    if (e.coll_pos2) at = ast::Pos(e.coll_pos2);   // the second collation's (PostgreSQL's location2)
    if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
    return err;
}

BExprP call(Fn fn, SqlType t, std::vector<BExprP> args)
{
    auto e = mk(BK::call, t);
    e->fn = fn;
    e->args = std::move(args);
    derive_coll(*e);
    set_key(*e);
    return e;
}

// A range's or multirange's operation `f` (G14): Fn::range_fn, the RangeFn its first argument.
BExprP range_call_expr(int32_t f, SqlType t, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::range_fn, t, std::move(args));
}

bool ranged(SqlType t) noexcept
{
    return t.id == TypeId::range || t.id == TypeId::multirange;
}

// json's and jsonb's operation `f` (J2): Fn::json_fn, the JsonFn its first argument.
// PB1: json[b]_populate_record[set] of a record of no shape in a select list
// (get_record_type_from_argument's).
Unexpected no_row_type(std::string_view fname)
{
    // (PostgreSQL's as it runs: no position.)
    return Unexpected(unplaced(sql_error_detail_hint("0A000", std::format("could not determine row type for result of {}", fname), "",
                                                     "Provide a non-null record argument, or call the function in the FROM clause "
                                                     "using a column definition list.")
                                   .error()));
}

BExprP json_call_expr(JsonFn f, SqlType t, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::json_fn, t, std::move(args));
}

// PB3: a bit string function (Fn::bit_fn, the Op its first argument).
BExprP bit_call_expr(varbit::Op op, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(op)), SqlType{TypeId::int4}));
    return call(Fn::bit_fn, varbit::result_type(op), std::move(args));
}

// FTS1: tsvector's and tsquery's function `sig` (Fn::ts_fn, the signature's
// index its first argument).
BExprP ts_call_expr(int sig, std::vector<BExprP> args)
{
    const SqlType t = tsearch::kind_type(tsearch::signatures()[size_t(sig)].result);
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, sig), SqlType{TypeId::int4}));
    return call(Fn::ts_fn, t, std::move(args));
}

bool is_ts(TypeId t) noexcept
{
    return t == TypeId::tsvector || t == TypeId::tsquery;
}

std::string tname(SqlType t)
{
    return t.id == TypeId::unknown ? "unknown" : type_name(unmodified(t));
}

Unexpected no_operator(std::string_view op, SqlType a, SqlType b)
{
    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {} {}", tname(a), op, tname(b)), NoOperatorDetail, NoOperatorHint);
}

// PostgreSQL's function-not-found error for these arguments.
Unexpected no_function_for(std::string_view n, const std::vector<BExprP>& as)
{
    std::string sig;
    for (const auto& a: as) sig += (sig.empty() ? "" : ", ") + tname(a->type);
    return sql_error_detail_hint("42883", std::format("function {}({}) does not exist", n, sig),
                                 "No function of that name accepts the given argument types.",
                                 "You might need to add explicit type casts.");
}

// G14: the range or multirange type a constructor's name names (a built-in's,
// a user range's or its multirange's), if any.
std::optional<SqlType> range_type_named(const Storage& st, std::string_view name)
{
    if (auto t = builtin_range_named(name)) return t;
    std::string_view schema, n = name;
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        n = name.substr(dot + 1);
    }
    auto t = st.user_type(schema, n);
    if (t && (t->id == TypeId::range || t->id == TypeId::multirange)) return t;
    return std::nullopt;
}

// json has no equality and no order (no btree or hash operator class in
// PostgreSQL): grouping, DISTINCT, UNION, sorting refuse it, as PostgreSQL's.
bool unordered(SqlType t) noexcept
{
    // jsonpath neither (Q-R24)
    return t.id == TypeId::json || t.id == TypeId::jsonpath || (t.id == TypeId::array && (t.elem == TypeId::json || t.elem == TypeId::jsonpath));
}

Expected<void> needs_equality(SqlType t)
{
    if (unordered(t)) return sql_error("42883", std::format("could not identify an equality operator for type {}", tname(t)));
    return {};
}

Expected<void> needs_order(SqlType t)
{
    if (unordered(t)) {
        return sql_error_detail_hint("42883", std::format("could not identify an ordering operator for type {}", tname(t)), {},
                                     "Use an explicit ordering operator or modify the query.");
    }
    return {};
}

bool is_unknown(const BExprP& e)
{
    return e->type.id == TypeId::unknown;
}

// The type an arithmetic operator works in.
std::optional<TypeId> arith_type(TypeId a, TypeId b)
{
    if (!is_numeric_category(a) || !is_numeric_category(b)) {
        return std::nullopt;
    }
    if (is_integer(a) && is_integer(b)) {
        return std::max(a, b);
    }
    if (is_float(a) || is_float(b)) {
        return a == TypeId::float4 && b == TypeId::float4 ? TypeId::float4 : TypeId::float8;
    }
    return TypeId::numeric;
}

// The casts between dates, times, timestamps and intervals (PostgreSQL's).
bool datetime_castable(TypeId from, TypeId to)
{
    auto stamp = [](TypeId t) { return t == TypeId::date || t == TypeId::timestamp || t == TypeId::timestamptz; };
    if (stamp(from) && stamp(to)) return true;
    if ((from == TypeId::timestamp || from == TypeId::timestamptz) && to == TypeId::time) return true;
    return (from == TypeId::time && to == TypeId::interval) || (from == TypeId::interval && to == TypeId::time);
}

// The type a comparison works in.
std::optional<TypeId> compare_type(TypeId a, TypeId b)
{
    if (a == b) {
        return a;
    }
    if (is_numeric_category(a) && is_numeric_category(b)) {
        if (is_integer(a) && is_integer(b)) {
            return std::max(a, b);
        }
        if (is_float(a) || is_float(b)) {
            return TypeId::float8;
        }
        return TypeId::numeric;
    }
    if (is_string(a) && is_string(b)) {
        return TypeId::text;
    }
    if ((a == TypeId::oid && is_integer(b)) || (b == TypeId::oid && is_integer(a))) {
        return TypeId::int8;   // PostgreSQL's oid = int4 (an implicit cast), wide enough for both
    }
    // A reg type is an oid (binary coercible, as PostgreSQL's).
    if ((is_reg(a) || a == TypeId::oid) && (is_reg(b) || b == TypeId::oid)) return TypeId::oid;
    if ((is_reg(a) && is_integer(b)) || (is_reg(b) && is_integer(a))) return TypeId::int8;
    return datetime_common(a, b);
}

// generate_series(start, stop, step) of timestamps, PostgreSQL's: of
// timestamp when its bounds are timestamps, else of timestamptz (dates are
// cast to it, its category's preferred type); the step an interval.
std::optional<TypeId> timestamp_series(const std::vector<BExprP>& args)
{
    if (args.size() != 3) return std::nullopt;
    const TypeId s = args[2]->type.id;
    if (s != TypeId::interval && s != TypeId::unknown) return std::nullopt;
    bool any = false, all_ts = true;
    for (size_t i = 0; i < 2; i++) {
        const TypeId t = args[i]->type.id;
        if (t == TypeId::unknown) continue;
        if (t != TypeId::date && t != TypeId::timestamp && t != TypeId::timestamptz) return std::nullopt;
        any = true;
        all_ts &= t == TypeId::timestamp;
    }
    if (!any) return std::nullopt;
    return all_ts ? TypeId::timestamp : TypeId::timestamptz;
}

std::string col_name(const BExpr& e, const Expr& a)
{
    switch (a.kind) {
        case EK::column: return a.text;
        case EK::func: {
            // A qualified function's column is its name's.
            const auto dot = a.op.rfind('.');
            return dot == std::string::npos ? a.op : a.op.substr(dot + 1);
        }
        case EK::field: return a.text;
        case EK::collate: return col_name(e, *a.args[0]);
        case EK::json_ctor:
            // PostgreSQL's FigureColname: the form's name; FORMAT JSON's, its value's.
            if (a.json->form == "format_json") return col_name(e, *a.args[0]);
            return a.json->form;
        case EK::row: return "row";
        case EK::array: return "array";
        case EK::cast: {
            // PostgreSQL's FigureColname: the operand's name when it has a
            // strong one (a column's, a function's, ...); else the type's
            // (an array's: its elements'). A cast's strength is its operand's
            // (H-R3: m::text::mood is "m").
            {
                // H-R9: FigureColnameInternal's strength through a chain of
                // casts: the innermost operand's strong name (a column's, a
                // call's: int4range(1, 5)::int4multirange::text is int4range).
                const Expr* in = a.args[0].get();
                while (in && in->kind == EK::cast && !in->args.empty()) in = in->args[0].get();
                if (in != a.args[0].get() && in && in->kind == EK::column && !in->star) return in->text;
                if (in != a.args[0].get() && in && in->kind == EK::func) {
                    auto inner = col_name(e, *in);
                    if (inner != "?column?") return inner;
                }
            }
            if (e.kind == BK::call && e.fn == Fn::domain_check) {
                // A domain's: its name as written, unqualified (G3b).
                std::string_view n = a.type.name;
                if (const auto dot = n.rfind('.'); dot != std::string_view::npos) n.remove_prefix(dot + 1);
                if (a.args[0]->kind != EK::case_ && a.args[0]->kind != EK::cast) {
                    auto inner = col_name(*e.args[0], *a.args[0]);
                    if (inner != "?column?") return inner;
                }
                return std::string(n);
            }
            // A cast's operand that is a cast names weakly (FigureColname's strength 1).
            if (a.args[0]->kind != EK::case_ && a.args[0]->kind != EK::cast) {
                auto inner = col_name(e, *a.args[0]);
                if (inner != "?column?") return inner;
            }
            {
                if (e.type.is_vector()) return e.type.elem == TypeId::int2 ? "int2vector" : "oidvector";
                const TypeId t = e.type.id == TypeId::array ? e.type.elem : e.type.id;
                switch (t) {
                    case TypeId::int2: return "int2";
                    case TypeId::int4: return "int4";
                    case TypeId::int8: return "int8";
                    case TypeId::float4: return "float4";
                    case TypeId::float8: return "float8";
                    case TypeId::boolean: return "bool";
                    case TypeId::varchar: return "varchar";
                    case TypeId::bpchar: return "bpchar";
                    case TypeId::date: return "date";
                    case TypeId::time: return "time";
                    case TypeId::timestamp: return "timestamp";
                    case TypeId::timestamptz: return "timestamptz";
                    case TypeId::interval: return "interval";
                    case TypeId::bytea: return "bytea";
                    case TypeId::char_: return "char";
                    case TypeId::varbit: return "varbit";   // PB3 (bit's own name "bit")
                    case TypeId::range: case TypeId::multirange:
                    case TypeId::enum_: case TypeId::record: {
                        // G14: a built-in range's name (a user range's is quoted
                        // as format_type's, its column name is not).
                        if (t == TypeId::range && e.type.mod < BuiltinRanges) return range_desc(e.type.mod).name;
                        if (t == TypeId::multirange && e.type.mod < BuiltinRanges) return range_desc(e.type.mod).mr_name;
                        if (t == TypeId::record && !record_shape_name(e.type.mod)) return "record";
                        // A user type's: its name as written, unqualified (G3a, G3c).
                        std::string_view n = a.type.name;
                        while (n.ends_with("[]")) n.remove_suffix(2);
                        if (const auto dot = n.rfind('.'); dot != std::string_view::npos) n.remove_prefix(dot + 1);
                        return std::string(n);
                    }
                    default: return type_name(SqlType{t});
                }
            }
        }
        case EK::subscript:
            // A subscript's column is its operand's (an array's; a jsonb's, the
            // operand after the JsonFn's code).
            if (e.kind == BK::call && e.fn == Fn::json_fn) return col_name(*e.args[1], *a.args[0]);
            if (e.kind == BK::call && (e.fn == Fn::subscript || e.fn == Fn::array_slice) && !e.args.empty()) {
                // G12: a[i][j] is one call; its operand the innermost subscript's.
                const Expr* x = a.args[0].get();
                while (x->kind == EK::subscript && !x->args.empty()) x = x->args[0].get();
                return col_name(*e.args[0], *x);
            }
            return e.args.empty() ? std::string("?column?") : col_name(*e.args[0], *a.args[0]);
        case EK::case_: {
            // PostgreSQL's FigureColname: its ELSE's name when that is strong (a
            // column's, a function's, a row's, ...), else "case" (Q-R28).
            const Expr* x = a.else_.get();
            // A cast's strength is its operand's when that is strong.
            while (x && (x->kind == EK::case_ || x->kind == EK::collate || x->kind == EK::cast)) {
                x = x->kind == EK::case_ ? x->else_.get() : x->args[0].get();
            }
            if (x) {
                switch (x->kind) {
                    case EK::column: case EK::func: case EK::field: case EK::row: case EK::array: case EK::exists:
                        return col_name(e, *x);
                    case EK::subquery: {
                        // Its query's column, whatever it is ("?column?" too).
                        const BExpr* b = x == a.else_.get() ? e.else_.get() : nullptr;
                        while (b && b->kind == BK::cast && !b->args.empty()) b = b->args[0].get();
                        return b && b->sub && !b->sub->names.empty() ? b->sub->names[0] : std::string("?column?");
                    }
                    case EK::json_ctor:
                        if (x->json->form != "format_json") return col_name(e, *x);
                        break;
                    default: break;
                }
            }
            return "case";
        }
        case EK::exists: return "exists";
        case EK::subquery:
            // PostgreSQL's: a scalar subquery's column is its query's.
            if (e.sub && !e.sub->names.empty() && e.sub->names[0].find('?') == std::string::npos) return e.sub->names[0];
            return "?column?";
        default: return "?column?";
    }
}

bool contains_agg(const BExpr& e)
{
    if (e.kind == BK::agg) {
        return true;
    }
    for (const auto& a: e.args) {
        if (a && contains_agg(*a)) return true;
    }
    if (e.lhs && contains_agg(*e.lhs)) return true;
    for (const auto& a: e.items) {
        if (contains_agg(*a)) return true;
    }
    if (e.else_ && contains_agg(*e.else_)) return true;
    return false;
}
}   // namespace binder_impl

}   // namespace memoria::sql

