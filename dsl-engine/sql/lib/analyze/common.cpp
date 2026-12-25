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

CollationDesc collation_of_stmt(NamedRef s)
{
    CollationDesc d;
    d.provider = 'c';
    for (const auto& [k, v]: s.reloptions()) {
        if (k == "provider") d.provider = v == "icu" ? 'i' : v == "builtin" ? 'b' : 'c';
        else if (k == "locale" || k == "lc_collate") d.locale = v;
        else if (k == "deterministic") d.deterministic = v == "true";
        else if (k == "rules") d.rules = v;
        else if (k == "version") d.version = v;
    }
    return d;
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
    if (visible == c.with.size() && !c.written.empty()) snap_keys_ = &c.written;
    for (size_t i = 0; i < visible && i < c.with.size(); i++) {
        const CteRef x = c.with[i];
        auto d = std::make_shared<CteDef>();
        d->name = x.name();
        d->cols = x.cols().strings();
        d->recursive = c.recursive;
        d->env = cte_env_;
        if (x.modifies()) {
            const auto& m = c.dml.at(i);
            d->dml = true;
            d->returning = m.returning;
            d->work_id = m.id;
            d->work_types = m.types;
            d->work_names = m.names;
            for (size_t k = 0; k < d->cols.size() && k < d->work_names.size(); k++) d->work_names[k] = d->cols[k];
        }
        else {
            d->q = x.query();
        }
        cte_env_.push_back(d.get());
        outer_defs_.push_back(std::move(d));
    }
}
namespace binder_impl {

SExpr mk(BK k, SqlType t)
{
    return new_scalar(k, t);
}

void own_key(SExpr& e)
{
    e->set_key(std::string(e->get_key()) + std::format("#{}", reinterpret_cast<uintptr_t>(node_id(e))));
}

SExpr constant(Value v, SqlType t)
{
    auto e = mk(BK::constant, t);
    e->set_val(v);
    set_key(*e);
    return e;
}

SExpr colref(int slot, SqlType t, std::string name)
{
    auto e = mk(BK::column, t);
    e->set_index(slot);
    e->set_name(std::move(name));
    set_key(*e);
    return e;
}

template <class N> CollState coll_state(const N& e)
{
    switch (e.get_coll_how()) {
        case CollExplicit: return {e.get_type().coll, CollExplicit, 0, e.get_coll_pos(), 0};
        case CollConflict: return {e.get_coll_a(), CollConflict, e.get_coll_b(), e.get_coll_pos(), e.get_coll_pos2()};
        case CollClash: return {e.get_coll_a(), CollClash, e.get_coll_b(), e.get_coll_pos(), e.get_coll_pos2()};
        default: break;
    }
    if (collatable(e.get_type()) && e.get_type().id != TypeId::unknown) return {e.get_type().coll, CollImplicit, 0, e.get_coll_pos(), 0};
    return {};
}
template CollState coll_state(const BExpr&);
#ifdef MEMORIA_SQL_BIND_L4
template CollState coll_state(const SNode&);
#endif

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
template <class N> bool derive_coll(N& e)
{
    if (e.get_coll_set()) return false;
    switch (e.get_kind()) {
        case BK::constant: case BK::column: case BK::outer: case BK::param: case BK::agg: case BK::window:
        case BK::srf: case BK::exists: case BK::scalar_sub: case BK::array_sub: case BK::dl:
            return false;
        default: break;
    }
    CollState loc;
    for (const auto& a: e.get_args()) {
        if (a) coll_merge(loc, coll_state(*a));
    }
    if (e.get_lhs()) coll_merge(loc, coll_state(*e.get_lhs()));
    // A row value's items (in_sub's) are compared each with its own column: not merged.
    if (e.get_else()) coll_merge(loc, coll_state(*e.get_else()));
    const auto before = std::tuple(e.get_coll(), e.get_type().coll, e.get_coll_how(), e.get_coll_a(), e.get_coll_b());
    e.set_coll(loc.how == CollConflict ? CollIndeterminate : loc.coll);
    e.set_coll_ab(0, 0);
    e.set_coll_how(0);
    if (loc.how == CollClash || loc.how == CollConflict) {
        e.set_coll_ab(loc.coll, loc.coll2);
        e.set_coll_pos(loc.pos);
        e.set_coll_pos2(loc.pos2);
    }
    else if (loc.how == CollExplicit) {
        e.set_coll_pos(loc.pos);
    }
    if (collatable(e.get_type())) {
        if (loc.how != 0) {
            e.set_type_coll(loc.how == CollConflict ? CollIndeterminate : loc.coll);
            e.set_coll_how(loc.how == CollImplicit ? 0 : loc.how);
        }
    }
    else if (loc.how == CollClash) {
        e.set_coll_how(CollClash);
    }
    return before != std::tuple(e.get_coll(), e.get_type().coll, e.get_coll_how(), e.get_coll_a(), e.get_coll_b());
}
template bool derive_coll(BExpr&);
#ifdef MEMORIA_SQL_BIND_L4
template bool derive_coll(SNode&);
#endif

// G15: a sort's or a group's key of an indeterminate collation fails where
// it is written (PostgreSQL's TargetEntry case of assign_collations_walker).
Expected<void> key_collation_ok(const SNode& e, Pos at)
{
    if (e.get_coll_how() != CollConflict && e.get_type().coll == CollIndeterminate && collatable(e.get_type())) {
        // A column of a conflict below (UNION ALL's): PostgreSQL's comparison fails where it runs.
        return sql_error_detail_hint("42P22", "could not determine which collation to use for string comparison", "",
                                     "Use the COLLATE clause to set the collation explicitly.");
    }
    if (e.get_coll_how() != CollConflict) return {};
    auto err = sql_error_detail_hint("42P21", std::format("collation mismatch between implicit collations \"{}\" and \"{}\"",
                                                          collation_desc(e.get_coll_a()).name, collation_desc(e.get_coll_b()).name),
                                     "", "You can choose the collation by applying the COLLATE clause to one or both expressions.");
    if (e.get_coll_pos2()) at = Pos(e.get_coll_pos2());   // the second collation's (PostgreSQL's location2)
    if (at) return Unexpected(with_position(std::move(err.error()), uint32_t(at)));
    return err;
}

SExpr call(Fn fn, SqlType t, std::vector<SExpr> args)
{
    auto e = mk(BK::call, t);
    e->set_fn(fn);
    e->set_args(std::move(args));
    derive_coll(*e);
    set_key(*e);
    return e;
}

// A range's or multirange's operation `f` (G14): Fn::range_fn, the RangeFn its first argument.
SExpr range_call_expr(int32_t f, SqlType t, std::vector<SExpr> args)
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

SExpr json_call_expr(JsonFn f, SqlType t, std::vector<SExpr> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::json_fn, t, std::move(args));
}

// PB3: a bit string function (Fn::bit_fn, the Op its first argument).
SExpr bit_call_expr(varbit::Op op, std::vector<SExpr> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(op)), SqlType{TypeId::int4}));
    return call(Fn::bit_fn, varbit::result_type(op), std::move(args));
}

// FTS1: tsvector's and tsquery's function `sig` (Fn::ts_fn, the signature's
// index its first argument).
SExpr ts_call_expr(int sig, std::vector<SExpr> args)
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
Unexpected no_function_for(std::string_view n, const std::vector<SExpr>& as)
{
    std::string sig;
    for (const auto& a: as) sig += (sig.empty() ? "" : ", ") + tname(a->get_type());
    return sql_error_detail_hint("42883", std::format("function {}({}) does not exist", n, sig),
                                 "No function of that name accepts the given argument types.",
                                 "You might need to add explicit type casts.");
}

// G14: the range or multirange type a constructor's name names (a built-in's,
// a user range's or its multirange's), if any.
std::optional<SqlType> range_type_named(const StoreAccess& st, std::string_view name)
{
    if (auto t = builtin_range_named(name)) return t;
    std::string_view schema, n = name;
    if (const auto dot = name.rfind('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        n = name.substr(dot + 1);
    }
    auto t = st.catalog().user_type(schema, n);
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

bool is_unknown(const SExpr& e)
{
    return e->get_type().id == TypeId::unknown;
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
std::optional<TypeId> timestamp_series(const std::vector<SExpr>& args)
{
    if (args.size() != 3) return std::nullopt;
    const TypeId s = args[2]->get_type().id;
    if (s != TypeId::interval && s != TypeId::unknown) return std::nullopt;
    bool any = false, all_ts = true;
    for (size_t i = 0; i < 2; i++) {
        const TypeId t = args[i]->get_type().id;
        if (t == TypeId::unknown) continue;
        if (t != TypeId::date && t != TypeId::timestamp && t != TypeId::timestamptz) return std::nullopt;
        any = true;
        all_ts &= t == TypeId::timestamp;
    }
    if (!any) return std::nullopt;
    return all_ts ? TypeId::timestamp : TypeId::timestamptz;
}

std::string col_name(const SNode& e, ExprRef a)
{
    switch (a.kind()) {
        case EK::column: return std::string(a.text());
        case EK::func: {
            // A qualified function's column is its name's.
            const auto dot = a.op().rfind('.');
            return std::string(dot == std::string::npos ? a.op() : a.op().substr(dot + 1));
        }
        case EK::field: return std::string(a.text());
        case EK::collate: return col_name(e, a.args()[0]);
        case EK::json_ctor:
            // PostgreSQL's FigureColname: the form's name; FORMAT JSON's, its value's.
            if (a.json()->form == "format_json") return col_name(e, a.args()[0]);
            return a.json()->form;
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
                ExprRef in = a.args()[0];
                while (in && in.kind() == EK::cast && !in.args().empty()) in = in.args()[0];
                if (in != a.args()[0] && in && in.kind() == EK::column && !in.star()) return std::string(in.text());
                if (in != a.args()[0] && in && in.kind() == EK::func) {
                    auto inner = col_name(e, in);
                    if (inner != "?column?") return inner;
                }
            }
            if (e.get_kind() == BK::call && e.get_fn() == Fn::domain_check) {
                // A domain's: its name as written, unqualified (G3b). type() is a value:
                // kept, so that n does not view a destroyed one.
                const TypeName ty = a.type();
                std::string_view n = ty.name;
                if (const auto dot = n.rfind('.'); dot != std::string_view::npos) n.remove_prefix(dot + 1);
                if (a.args()[0].kind() != EK::case_ && a.args()[0].kind() != EK::cast) {
                    auto inner = col_name(*e.get_args()[0], a.args()[0]);
                    if (inner != "?column?") return inner;
                }
                return std::string(n);
            }
            // A cast's operand that is a cast names weakly (FigureColname's strength 1).
            if (a.args()[0].kind() != EK::case_ && a.args()[0].kind() != EK::cast) {
                auto inner = col_name(e, a.args()[0]);
                if (inner != "?column?") return inner;
            }
            {
                if (e.get_type().is_vector()) return e.get_type().elem == TypeId::int2 ? "int2vector" : "oidvector";
                const TypeId t = e.get_type().id == TypeId::array ? e.get_type().elem : e.get_type().id;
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
                        if (t == TypeId::range && e.get_type().mod < BuiltinRanges) return range_desc(e.get_type().mod).name;
                        if (t == TypeId::multirange && e.get_type().mod < BuiltinRanges) return range_desc(e.get_type().mod).mr_name;
                        if (t == TypeId::record && !record_shape_name(e.get_type().mod)) return "record";
                        // A user type's: its name as written, unqualified (G3a, G3c).
                        const TypeName ty = a.type();   // a value: kept while n views it
                        std::string_view n = ty.name;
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
            if (e.get_kind() == BK::call && e.get_fn() == Fn::json_fn) return col_name(*e.get_args()[1], a.args()[0]);
            if (e.get_kind() == BK::call && (e.get_fn() == Fn::subscript || e.get_fn() == Fn::array_slice) && !e.get_args().empty()) {
                // G12: a[i][j] is one call; its operand the innermost subscript's.
                ExprRef x = a.args()[0];
                while (x.kind() == EK::subscript && !x.args().empty()) x = x.args()[0];
                return col_name(*e.get_args()[0], x);
            }
            return e.get_args().empty() ? std::string("?column?") : col_name(*e.get_args()[0], a.args()[0]);
        case EK::case_: {
            // PostgreSQL's FigureColname: its ELSE's name when that is strong (a
            // column's, a function's, a row's, ...), else "case" (Q-R28).
            ExprRef x = a.else_();
            // A cast's strength is its operand's when that is strong.
            while (x && (x.kind() == EK::case_ || x.kind() == EK::collate || x.kind() == EK::cast)) {
                x = x.kind() == EK::case_ ? x.else_() : x.args()[0];
            }
            if (x) {
                switch (x.kind()) {
                    case EK::column: case EK::func: case EK::field: case EK::row: case EK::array: case EK::exists:
                        return col_name(e, x);
                    case EK::subquery: {
                        // Its query's column, whatever it is ("?column?" too).
                        SExpr b = x == a.else_() ? SExpr(e.get_else()) : SExpr();
                        while (b && b->get_kind() == BK::cast && !b->get_args().empty()) b = SExpr(b->get_args()[0]);
                        return b && b->get_sub() && !b->get_sub()->get_names().empty() ? std::string(b->get_sub()->get_names()[0]) : std::string("?column?");
                    }
                    case EK::json_ctor:
                        if (x.json()->form != "format_json") return col_name(e, x);
                        break;
                    default: break;
                }
            }
            return "case";
        }
        case EK::exists: return "exists";
        case EK::subquery:
            // PostgreSQL's: a scalar subquery's column is its query's.
            if (e.get_sub() && !e.get_sub()->get_names().empty() && e.get_sub()->get_names()[0].find('?') == std::string::npos) return std::string(e.get_sub()->get_names()[0]);
            return "?column?";
        default: return "?column?";
    }
}

bool contains_agg(const SNode& e)
{
    if (e.get_kind() == BK::agg) {
        return true;
    }
    for (const auto& a: e.get_args()) {
        if (a && contains_agg(*a)) return true;
    }
    if (e.get_lhs() && contains_agg(*e.get_lhs())) return true;
    for (const auto& a: e.get_items()) {
        if (contains_agg(*a)) return true;
    }
    if (e.get_else() && contains_agg(*e.get_else())) return true;
    return false;
}
}   // namespace binder_impl

}   // namespace memoria::sql

