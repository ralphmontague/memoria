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

// The binder (docs/sql-architecture-design.md, M1): arrays (docs/sql-pg-compat-design.md, P1).

#include "internal.hpp"

namespace memoria::sql {

namespace binder_impl {

// An array's element type for an element of type `t`: its own (unknown: text).
SqlType elem_type_of(SqlType t)
{
    return t.id == TypeId::unknown ? SqlType{TypeId::text} : SqlType{t.id, t.mod};
}
}   // namespace binder_impl

Expected<SExpr> Binder::array_expr(ExprRef e, Scope& s)
{
    if (e.kind() == EK::array) {
        std::vector<SExpr> xs;
        bool subarrays = false;
        for (const auto& a: e.args()) {
            LOGOS_TRY(auto x, expr(a, s));
            subarrays |= x->get_type().id == TypeId::array;
            xs.push_back(std::move(x));
        }
        if (subarrays) {
            // G12: ARRAY[ARRAY[...], ...]: one dimension more, of the subarrays' type.
            for (auto& x: xs) {
                if (x->get_type().id == TypeId::array && x->get_type().elem == TypeId::unknown) {
                    // ARRAY[] inside: of its siblings' type (set below).
                    continue;
                }
                if (x->get_type().id != TypeId::array && !is_unknown(x)) {
                    return sql_error("42804", std::format("ARRAY types {} and {} cannot be matched", tname(x->get_type()),
                                                          tname((*std::ranges::find_if(xs, [](const auto& y) { return y->get_type().id == TypeId::array; }))->get_type())));
                }
            }
            std::vector<SExpr> typed;
            for (auto& x: xs) {
                if (!(x->get_type().id == TypeId::array && x->get_type().elem == TypeId::unknown)) typed.push_back(x);
            }
            if (typed.empty()) return sql_error("42P18", "cannot determine type of empty array");
            LOGOS_TRY(typed, unify(std::move(typed), "ARRAY"));
            const SqlType at = united_type(typed);
            for (auto& x: xs) {
                LOGOS_TRY(x, coerce(x, at));
            }
            return call(Fn::array_ctor, at, std::move(xs));
        }
        SqlType t{TypeId::unknown};
        if (!xs.empty()) {
            LOGOS_TRY(xs, unify(std::move(xs), "ARRAY"));
            t = elem_type_of(united_type(xs));
        }
        // ARRAY[] has no element type until a cast gives it one (PostgreSQL:
        // "cannot determine type of empty array" without the cast).
        return call(Fn::array_ctor, SqlType::array_of(t), std::move(xs));
    }
    if (e.kind() == EK::subscript) {
        // G12: a chain a[i][j]... is one subscript of an array (PostgreSQL's
        // A_Indirection); a jsonb's are applied one by one.
        std::vector<ExprRef> chain;
        ExprRef base = e;
        while (base.kind() == EK::subscript && (chain.empty() || !base.parens())) {
            chain.push_back(base);
            base = base.args()[0];
        }
        std::ranges::reverse(chain);
        LOGOS_TRY(auto a, expr(base, s));
        if (a->get_type().id == TypeId::array) {
            if (chain.size() > size_t(MaxArrayDims)) {   // H-R8: transformContainerSubscripts' (no position)
                return Unexpected(unplaced(sql_error("54000", std::format("number of array dimensions ({}) exceeds the maximum allowed ({})",
                                                                          chain.size(), MaxArrayDims)).error()));
            }
            auto index = [&](ExprRef x, int32_t open) -> Expected<SExpr> {
                if (!x) return constant(Value::of_int(TypeId::int4, open), SqlType{TypeId::int4});
                LOGOS_TRY(auto i, expr(x, s));
                return subscript_int(i);
            };
            const bool slice = std::ranges::any_of(chain, [](ExprRef x) { return x.star(); });
            std::vector<SExpr> args{a};
            for (ExprRef x: chain) {
                if (!slice) {
                    LOGOS_TRY(auto i, index(x.args()[1], 1));
                    args.push_back(i);
                }
                else if (!x.star()) {   // i as 1:i
                    LOGOS_TRY(auto i, index(x.args()[1], 1));
                    args.push_back(constant(Value::of_int(TypeId::int4, 1), SqlType{TypeId::int4}));
                    args.push_back(i);
                }
                else {
                    LOGOS_TRY(auto lo, index(x.args()[1], std::numeric_limits<int32_t>::min()));
                    LOGOS_TRY(auto hi, index(x.args()[2], std::numeric_limits<int32_t>::max()));
                    args.push_back(lo);
                    args.push_back(hi);
                }
            }
            if (!slice) return call(Fn::subscript, a->get_type().element(), std::move(args));
            return call(Fn::array_slice, a->get_type(), std::move(args));
        }
        for (ExprRef x: chain) {
            LOGOS_TRY(a, subscript_one(a, x, s));
        }
        return a;
    }
    // x op ANY | ALL (array)
    LOGOS_TRY(auto x, expr(e.args()[0], s));
    LOGOS_TRY(auto a, expr(e.args()[1], s));
    // The matches' operators (Q-R22): ~ ~* !~ !~* and LIKE's ~~ ~~* !~~ !~~*,
    // text against each element as text.
    LOGOS_TRY(auto ret, any_all_rest(e, x, a, s));
    return ret;
}

// A jsonb's subscript (and the errors of another type's).
Expected<SExpr> Binder::subscript_one(SExpr a, ExprRef e, Scope& s)
{
    {
        if (a->get_type().id == TypeId::jsonb) {
            // PostgreSQL's jsonb subscript: #> of a path of one, an integer's as its text.
            if (e.star()) return sql_error("42804", "jsonb subscript does not support slices");
            LOGOS_TRY(auto i, expr(e.args()[1], s));
            if (is_unknown(i) || is_string(i->get_type().id)) {
                LOGOS_TRY(i, coerce(i, SqlType{TypeId::text}));
            }
            else if (i->get_type().id == TypeId::int2 || i->get_type().id == TypeId::int4) {
                auto c = mk(BK::cast, SqlType{TypeId::text});
                c->set_args({i});
                set_key(*c);
                i = c;
            }
            else {
                return sql_error_detail_hint("42804", std::format("subscript type {} is not supported", tname(i->get_type())), "",
                                             "jsonb subscript must be coercible to either integer or text.");
            }
            auto path = call(Fn::array_ctor, SqlType::array_of(SqlType{TypeId::text}), {i});
            return json_call_expr(JsonFn::path, SqlType{TypeId::jsonb}, {a, path});
        }
        if (a->get_type().id == TypeId::name && !e.star() && e.args().size() == 2) {
            // name is PostgreSQL's char[64] (pg_dump's typname[0] = '_').
            LOGOS_TRY(auto i, expr(e.args()[1], s));
            LOGOS_TRY(i, coerce(i, SqlType{TypeId::int4}));
            return call(Fn::name_byte, SqlType{TypeId::char_}, {a, i});
        }
        return sql_error("42804", std::format("cannot subscript type {} because it does not support subscripting", tname(a->get_type())));
    }
}

Expected<SExpr> Binder::any_all_rest(ExprRef e, SExpr x, SExpr a, Scope& s)
{
    static const std::pair<std::string_view, int> matches[] = {
        {"~", AnyMatchRegex}, {"~*", AnyMatchRegex | AnyMatchFold}, {"!~", AnyMatchRegex | AnyMatchNot},
        {"!~*", AnyMatchRegex | AnyMatchFold | AnyMatchNot}, {"~~", AnyMatchLike}, {"~~*", AnyMatchLike | AnyMatchFold},
        {"!~~", AnyMatchLike | AnyMatchNot}, {"!~~*", AnyMatchLike | AnyMatchFold | AnyMatchNot}};
    for (auto [o, m]: matches) {
        if (o != e.op()) continue;
        if (is_unknown(a)) {
            LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{TypeId::text})));
        }
        if (a->get_type().id != TypeId::array) return sql_error("42809", "op ANY/ALL (array) requires array on right side");
        const SqlType elem = a->get_type().element();
        if (!(is_string(x->get_type().id) || is_unknown(x)) || !(is_string(elem.id) || elem.id == TypeId::unknown)) {
            return no_operator(e.op(), x->get_type(), elem);
        }
        const auto width = x->get_type().id == TypeId::bpchar ? x->get_type().mod : -1;
        LOGOS_TRY(x, coerce(x, SqlType{TypeId::text}));
        if (width >= 0) x = call(Fn::rpad, SqlType{TypeId::text}, {x, constant(Value::of_int(TypeId::int4, width), SqlType{TypeId::int4})});
        if (elem.id != TypeId::text) {
            LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{TypeId::text})));
        }
        auto r = mk(BK::any_array, SqlType{TypeId::boolean});
        r->set_fn(Fn::regex);
        r->set_index(m);
        r->set_negated(e.text() == "all");
        r->set_args({x, a});
        set_key(*r);
        return r;
    }
    if (is_ts(x->get_type().id) && (e.op() == "@@" || e.op() == "@@@" || e.op() == "@>" || e.op() == "<@")) {
        // FTS2: tsvector @@ ANY (tsquery[]) and the tsqueries' boolean
        // operators: an element's call (an unknown array: the operator's
        // other side).
        const TypeId other = x->get_type().id == TypeId::tsvector || e.op() == "@>" || e.op() == "<@" ? TypeId::tsquery : TypeId::tsvector;
        if (is_unknown(a)) {
            LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{other})));
        }
        if (a->get_type().id != TypeId::array) return sql_error("42809", "op ANY/ALL (array) requires array on right side");
        const int sig = tsearch::operator_signature(e.op(), x->get_type().id, a->get_type().element().id);
        if (sig < 0) return no_operator(e.op(), x->get_type(), a->get_type().element());
        auto r = mk(BK::any_array, SqlType{TypeId::boolean});
        r->set_fn(Fn::ts_fn);
        r->set_negated(e.text() == "all");
        r->set_args({x, a, constant(Value::of_int(TypeId::int4, sig), SqlType{TypeId::int4})});
        set_key(*r);
        return r;
    }
    if (is_unknown(a)) {
        LOGOS_TRY(a, coerce(a, SqlType::array_of(unmodified(elem_type_of(x->get_type())))));
    }
    if (a->get_type().id != TypeId::array) {
        return sql_error("42809", std::format("op ANY/ALL (array) requires array on right side"));
    }
    SqlType elem = unmodified(a->get_type().element());
    if (elem.id == TypeId::unknown) elem = elem_type_of(x->get_type());
    if (is_unknown(x)) {
        LOGOS_TRY(x, coerce(x, elem));
    }
    const auto ct = compare_type(x->get_type(), elem);
    if (!ct) return no_operator(e.op(), x->get_type(), elem);
    LOGOS_TRY(x, coerce(x, *ct));
    LOGOS_TRY(a, coerce(a, SqlType::array_of(*ct)));
    static const std::pair<std::string_view, Fn> ops[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    auto r = mk(BK::any_array, SqlType{TypeId::boolean});
    bool found = false;
    for (auto [o, f]: ops) {
        if (o == e.op()) {
            r->set_fn(f);
            found = true;
        }
    }
    static constexpr std::string_view valued[] = {"||", "+", "-", "*", "/", "%", "^", "&", "|", "#", "<<", ">>"};
    if (!found && std::ranges::find(valued, std::string_view(e.op())) != std::end(valued)) {
        return sql_error("42809", "op ANY/ALL (array) requires operator to yield boolean");
    }
    if (!found) return sql_error_detail_hint("42883", std::format("operator does not exist: {} {} {}", tname(x->get_type()), e.op(), tname(elem)), NoOperatorDetail, NoOperatorHint);
    r->set_negated(e.text() == "all");
    r->set_args({x, a});
    set_key(*r);
    return r;
}

Expected<bool> Binder::range_srf(std::string& name, std::vector<SExpr>& args)
{
    if (name == "unnest" && args.size() == 1 && args[0]->get_type().id == TypeId::multirange) {
        const SqlType t = args[0]->get_type();
        args = {range_call_expr(int32_t(RangeFn::to_array), SqlType{TypeId::array, t.mod, TypeId::range}, std::move(args))};
        return true;
    }
    if ((name == "range_minus_multi" || name == "multirange_minus_multi") && args.size() == 2) {
        const TypeId want = name == "range_minus_multi" ? TypeId::range : TypeId::multirange;
        const SqlType t = args[0]->get_type().id == want ? args[0]->get_type() : args[1]->get_type();
        if (t.id != want) return no_function_for(name, args);
        for (auto& a: args) {
            if (is_unknown(a)) { LOGOS_TRY(a, coerce(a, t)); }
            if (a->get_type() != t) return no_function_for(name, args);
        }
        args = {range_call_expr(int32_t(RangeFn::minus_multi), SqlType{TypeId::array, t.mod, want}, std::move(args))};
        name = "unnest";
        return true;
    }
    return false;
}

// G14: a range's or multirange's operators (range_ops.c, multirangetypes.c).
Expected<SExpr> Binder::range_binop(std::string_view op, SExpr a, SExpr b)
{
    if (!ranged(a->get_type()) && !ranged(b->get_type())) return no_operator(op, a->get_type(), b->get_type());
    const SqlType rt = ranged(a->get_type()) ? a->get_type() : b->get_type();
    const SqlType sub = range_desc(rt.mod).subtype;
    const SqlType boolean{TypeId::boolean};
    // An unknown literal: the other side's type.
    if (is_unknown(a) && ranged(b->get_type())) { LOGOS_TRY(a, coerce(a, b->get_type())); }
    if (is_unknown(b) && ranged(a->get_type())) { LOGOS_TRY(b, coerce(b, a->get_type())); }
    const bool same = a->get_type() == b->get_type();
    const bool one_type = ranged(a->get_type()) && ranged(b->get_type()) && a->get_type().mod == b->get_type().mod;
    auto pred = [&](RangePred p, SExpr x, SExpr y) {
        return range_call_expr(int32_t(RangeFn::range_pred) + int32_t(p), boolean, {std::move(x), std::move(y)});
    };
    static const std::pair<std::string_view, Fn> cmps[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    for (auto [name, fn]: cmps) {
        if (op == name) {
            if (!same) return no_operator(op, a->get_type(), b->get_type());
            return call(fn, boolean, {a, b});
        }
    }
    if (op == "@>" || op == "<@") {
        SExpr whole = op == "@>" ? a : b, part = op == "@>" ? b : a;
        if (!ranged(whole->get_type())) return no_operator(op, a->get_type(), b->get_type());
        if (ranged(part->get_type())) {
            if (whole->get_type().mod != part->get_type().mod) return no_operator(op, a->get_type(), b->get_type());
        }
        else {
            // H-R9: anyrange @> anyelement: the element of the subtype itself
            // (polymorphic matching casts nothing; an unknown literal is read).
            if (!is_unknown(part) && part->get_type().id != sub.id) return no_operator(op, a->get_type(), b->get_type());
            auto c = coerce(part, sub);
            if (!c) return no_operator(op, a->get_type(), b->get_type());
            part = *c;
        }
        return pred(RangePred::contains, whole, part);
    }
    static const std::pair<std::string_view, RangePred> preds[] = {
        {"&&", RangePred::overlaps}, {"<<", RangePred::before}, {">>", RangePred::after},
        {"&<", RangePred::overleft}, {"&>", RangePred::overright}, {"-|-", RangePred::adjacent}};
    for (auto [name, p]: preds) {
        if (op == name) {
            if (!one_type) return no_operator(op, a->get_type(), b->get_type());
            return pred(p, a, b);
        }
    }
    static const std::pair<std::string_view, RangeFn> sets[] = {
        {"+", RangeFn::union_}, {"*", RangeFn::intersect}, {"-", RangeFn::minus}};
    for (auto [name, f]: sets) {
        if (op == name) {
            if (!same) return no_operator(op, a->get_type(), b->get_type());
            return range_call_expr(int32_t(f), a->get_type(), {a, b});
        }
    }
    return no_operator(op, a->get_type(), b->get_type());
}

Expected<SExpr> Binder::array_binop(std::string_view op, SExpr a, SExpr b)
{
    // An unknown literal beside an array is an array of its type (PostgreSQL's
    // anyarray resolution).
    if (is_unknown(a) && b->get_type().id == TypeId::array) {
        LOGOS_TRY(a, coerce(a, b->get_type().elem == TypeId::unknown ? SqlType::array_of(SqlType{TypeId::text}) : SqlType::array_of(unmodified(b->get_type().element()))));
    }
    if (is_unknown(b) && a->get_type().id == TypeId::array) {
        LOGOS_TRY(b, coerce(b, a->get_type().elem == TypeId::unknown ? SqlType::array_of(SqlType{TypeId::text}) : SqlType::array_of(unmodified(a->get_type().element()))));
    }
    const bool aa = a->get_type().id == TypeId::array, ba = b->get_type().id == TypeId::array;
    // Both arrays in their elements' common type.
    auto both = [&]() -> Expected<SqlType> {
        if (!aa || !ba) return no_operator(op, a->get_type(), b->get_type());
        auto t = common_type(a->get_type(), b->get_type());
        if (!t) return no_operator(op, a->get_type(), b->get_type());
        if (t->elem == TypeId::unknown) t = SqlType::array_of(SqlType{TypeId::text});
        LOGOS_TRY(a, coerce(a, *t));
        LOGOS_TRY(b, coerce(b, *t));
        return *t;
    };
    static const std::pair<std::string_view, Fn> cmps[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    for (auto [name, fn]: cmps) {
        if (op == name) {
            LOGOS_TRY(auto t, both());
            (void)t;
            return call(fn, SqlType{TypeId::boolean}, {a, b});
        }
    }
    if (op == "@>" || op == "<@" || op == "&&") {
        LOGOS_TRY(auto t, both());
        (void)t;
        if (op == "<@") return call(Fn::array_contains, SqlType{TypeId::boolean}, {b, a});
        return call(op == "@>" ? Fn::array_contains : Fn::array_overlap, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "||") {
        if (aa && ba) {
            LOGOS_TRY(auto t, both());
            return call(Fn::array_cat, t, {a, b});
        }
        // array || element, element || array: the element in the array's type.
        SExpr arr = aa ? a : b;
        SExpr el = aa ? b : a;
        SqlType et = unmodified(arr->get_type().element());
        if (et.id == TypeId::unknown) et = elem_type_of(el->get_type());
        if (is_unknown(el)) {
            LOGOS_TRY(el, coerce(el, et));
        }
        auto ct = common_type(et, el->get_type());
        if (!ct) return no_operator(op, a->get_type(), b->get_type());
        LOGOS_TRY(el, coerce(el, *ct));
        LOGOS_TRY(arr, coerce(arr, SqlType::array_of(*ct)));
        // (no typmod: the element need not have it, and a function's result has none)
        if (aa) return call(Fn::array_append, unmodified(arr->get_type()), {arr, el});
        return call(Fn::array_prepend, unmodified(arr->get_type()), {el, arr});
    }
    return no_operator(op, a->get_type(), b->get_type());
}

Expected<SExpr> Binder::array_func(const std::string& name, std::vector<SExpr>& args, bool& found)
{
    found = true;
    auto nofn = [&] {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->get_type());
        return missing_function(r + ")", name, args.size());
    };
    auto array_arg = [&](size_t i) -> Expected<void> {
        if (i >= args.size()) return nofn();
        if (is_unknown(args[i])) return nofn();   // PostgreSQL: could not determine polymorphic type
        if (args[i]->get_type().id != TypeId::array) return nofn();
        return {};
    };
    auto int_arg = [&](size_t i) -> Expected<void> {
        if (i >= args.size() || !(is_unknown(args[i]) || is_integer(args[i]->get_type().id))) return nofn();
        LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
        return {};
    };
    auto text_arg = [&](size_t i) -> Expected<void> {
        if (i >= args.size() || !(is_unknown(args[i]) || is_string(args[i]->get_type().id) || args[i]->get_type().id == TypeId::char_)) return nofn();
        LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
        return {};
    };
    const SqlType i4{TypeId::int4};
    if ((name == "array_length" || name == "array_lower" || name == "array_upper") && args.size() == 2) {
        LOGOS_TRY_VOID(array_arg(0));
        LOGOS_TRY_VOID(int_arg(1));
        const Fn fn = name == "array_length" ? Fn::array_length : name == "array_lower" ? Fn::array_lower : Fn::array_upper;
        return call(fn, i4, args);
    }
    if ((name == "cardinality" || name == "array_ndims") && args.size() == 1) {
        LOGOS_TRY_VOID(array_arg(0));
        return call(name == "cardinality" ? Fn::cardinality : Fn::array_ndims, i4, args);
    }
    if ((name == "array_append" || name == "array_prepend" || name == "array_cat") && args.size() == 2) {
        if (name == "array_cat") {
            // H-R8: anycompatiblearray twice: an unknown one the other's type.
            if (is_unknown(args[0]) && !is_unknown(args[1]) && args[1]->get_type().id == TypeId::array) {
                LOGOS_TRY(args[0], coerce(args[0], unmodified(args[1]->get_type())));
            }
            if (is_unknown(args[1]) && !is_unknown(args[0]) && args[0]->get_type().id == TypeId::array) {
                LOGOS_TRY(args[1], coerce(args[1], unmodified(args[0]->get_type())));
            }
            LOGOS_TRY_VOID(array_arg(0));
            LOGOS_TRY_VOID(array_arg(1));
        }
        else {
            const size_t a = name == "array_append" ? 0 : 1;
            LOGOS_TRY_VOID(array_arg(a));
            // anycompatible: an unknown one is an element, not an array as to `||`.
            if (is_unknown(args[1 - a])) {
                LOGOS_TRY(args[1 - a], coerce(args[1 - a], unmodified(args[a]->get_type().element())));
            }
        }
        return array_binop("||", args[0], args[1]);
    }
    // An array and an element of it: the common type (array_position's, G12's others).
    auto array_and_elem = [&](size_t ai, size_t ei) -> Expected<void> {
        // anycompatiblearray, anycompatible: an unknown array of the element's type.
        if (is_unknown(args[ai]) && !is_unknown(args[ei])) {
            LOGOS_TRY(args[ai], coerce(args[ai], SqlType::array_of(unmodified(args[ei]->get_type()))));
        }
        LOGOS_TRY_VOID(array_arg(ai));
        SqlType et = unmodified(args[ai]->get_type().element());
        if (is_unknown(args[ei])) {
            LOGOS_TRY(args[ei], coerce(args[ei], et));
        }
        const auto ct = compare_type(et, args[ei]->get_type());
        if (!ct) return nofn();
        LOGOS_TRY(args[ai], coerce(args[ai], SqlType::array_of(*ct)));
        LOGOS_TRY(args[ei], coerce(args[ei], *ct));
        return {};
    };
    if ((name == "array_position" && (args.size() == 2 || args.size() == 3)) || (name == "array_positions" && args.size() == 2)) {
        LOGOS_TRY_VOID(array_and_elem(0, 1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(int_arg(2));
        }
        if (name == "array_positions") return call(Fn::array_positions, SqlType::array_of(i4), args);
        return call(Fn::array_position, i4, args);
    }
    if ((name == "array_remove" && args.size() == 2) || (name == "array_replace" && args.size() == 3)) {
        LOGOS_TRY_VOID(array_and_elem(0, 1));
        if (args.size() == 3) {
            LOGOS_TRY(args[2], coerce(args[2], unmodified(args[0]->get_type().element())));
        }
        return call(name == "array_remove" ? Fn::array_remove : Fn::array_replace, unmodified(args[0]->get_type()), args);
    }
    if (name == "array_dims" && args.size() == 1) {
        LOGOS_TRY_VOID(array_arg(0));
        return call(Fn::array_dims, SqlType{TypeId::text}, args);
    }
    if (name == "array_sort" && args.size() >= 1 && args.size() <= 3) {
        // array_sort(anyarray [, descending [, nulls_first]]) (PostgreSQL 19's).
        LOGOS_TRY_VOID(array_arg(0));
        for (size_t i = 1; i < args.size(); i++) {
            if (!is_unknown(args[i]) && args[i]->get_type().id != TypeId::boolean) return nofn();
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::boolean}));
        }
        return call(Fn::array_sort, unmodified(args[0]->get_type()), args);
    }
    if ((name == "array_shuffle" && args.size() == 1) || (name == "array_sample" && args.size() == 2)) {
        LOGOS_TRY_VOID(array_arg(0));
        if (args.size() == 2) {
            LOGOS_TRY_VOID(int_arg(1));
        }
        // Volatile: each call its own (random()'s).
        auto r = call(name == "array_shuffle" ? Fn::array_shuffle : Fn::array_sample, unmodified(args[0]->get_type()), args);
        auto c = clone(r);
        own_key(c);
        return c;
    }
    if (name == "width_bucket" && args.size() == 2 && (args[1]->get_type().id == TypeId::array || is_unknown(args[1]))) {
        // width_bucket(anycompatible, anycompatiblearray): thresholds' bucket.
        LOGOS_TRY_VOID(array_and_elem(1, 0));
        return call(Fn::width_bucket_array, SqlType{TypeId::int4}, args);
    }
    if ((name == "trim_array" && args.size() == 2) || (name == "array_reverse" && args.size() == 1)) {
        LOGOS_TRY_VOID(array_arg(0));
        if (args.size() == 2) {
            LOGOS_TRY_VOID(int_arg(1));
        }
        return call(name == "trim_array" ? Fn::trim_array : Fn::array_reverse, unmodified(args[0]->get_type()), args);
    }
    if (name == "array_fill" && (args.size() == 2 || args.size() == 3)) {
        if (is_unknown(args[0])) {
            return sql_error("42804", "could not determine polymorphic type because input has type unknown");
        }
        if (args[0]->get_type().id == TypeId::array) return nofn();
        for (size_t i = 1; i < args.size(); i++) {
            if (is_unknown(args[i])) {
                LOGOS_TRY(args[i], coerce(args[i], SqlType::array_of(i4)));
            }
            if (args[i]->get_type().id != TypeId::array || !(is_integer(args[i]->get_type().elem))) return nofn();
            LOGOS_TRY(args[i], coerce(args[i], SqlType::array_of(i4)));
        }
        return call(Fn::array_fill, SqlType::array_of(unmodified(elem_type_of(args[0]->get_type()))), args);
    }
    if (name == "array_to_string" && (args.size() == 2 || args.size() == 3)) {
        LOGOS_TRY_VOID(array_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(text_arg(2));
        }
        return call(Fn::array_to_string, SqlType{TypeId::text}, args);
    }
    if (name == "string_to_array" && (args.size() == 2 || args.size() == 3)) {
        LOGOS_TRY_VOID(text_arg(0));
        LOGOS_TRY_VOID(text_arg(1));
        if (args.size() == 3) {
            LOGOS_TRY_VOID(text_arg(2));
        }
        return call(Fn::string_to_array, SqlType::array_of(SqlType{TypeId::text}), args);
    }
    found = false;
    return SExpr{};
}
}   // namespace memoria::sql

