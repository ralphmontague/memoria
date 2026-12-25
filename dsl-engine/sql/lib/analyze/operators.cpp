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

// The binder (docs/sql-architecture-design.md, M1): operators.

#include "internal.hpp"

namespace memoria::sql {

// ---- operators

Expected<BExprP> Binder::binop(std::string_view op, BExprP a, BExprP b)
{
    // N-R1: the operands' types as written, unknown included (PostgreSQL's
    // "operator does not exist: text % unknown").
    const SqlType a0 = a->get_type(), b0 = b->get_type();
    {
        const auto textual = [](const BExprP& x) { return is_unknown(x) || is_string(x->get_type().id); };
        if (textual(a) && textual(b)) {
            if (const auto fo = trgm_operator(op)) {
                const Fn f = *fo;
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
                LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
                const bool dist = f == Fn::trgm_similarity_dist || f == Fn::trgm_word_similarity_dist_op
                    || f == Fn::trgm_word_similarity_dist_commutator_op || f == Fn::trgm_strict_word_similarity_dist_op
                    || f == Fn::trgm_strict_word_similarity_dist_commutator_op;
                return call(f, dist ? SqlType{TypeId::float4} : SqlType{TypeId::boolean}, {a, b});
            }
        }
    }
    if (is_ts(a->get_type().id) || is_ts(b->get_type().id)
        || ((op == "@@" || op == "@@@") && (is_string(a->get_type().id) || is_unknown(a)) && (is_string(b->get_type().id) || is_unknown(b)))) {
        LOGOS_TRY(auto r, ts_binop(op, a, b));
        if (r) return r;
    }
    if (is_bitstring(a->get_type().id) || is_bitstring(b->get_type().id)) [[unlikely]] {
        LOGOS_TRY(auto r, bit_binop(op, a, b));
        if (r) return r;
    }
    if (op == "and" || op == "or") {
        LOGOS_TRY(a, boolean(a, op == "and" ? "AND" : "OR"));
        LOGOS_TRY(b, boolean(b, op == "and" ? "AND" : "OR"));
        return call(op == "and" ? Fn::and_ : Fn::or_, SqlType{TypeId::boolean}, {a, b});
    }
    if (a->get_type().id == TypeId::json || a->get_type().id == TypeId::jsonb || b->get_type().id == TypeId::json || b->get_type().id == TypeId::jsonb
        || ((op == "@?" || op == "@@") && is_unknown(a))) {
        LOGOS_TRY(auto r, json_binop(op, a, b));
        if (r) return r;
    }
    if (ranged(a->get_type()) || ranged(b->get_type()) || op == "-|-" || op == "&<" || op == "&>") return range_binop(op, a, b);
    if (a->get_type().id == TypeId::array || b->get_type().id == TypeId::array || op == "@>" || op == "<@" || op == "&&") {
        return array_binop(op, a, b);
    }
    if (op == "||" && (a->get_type().id == TypeId::bytea || b->get_type().id == TypeId::bytea)
        && (a->get_type().id == TypeId::bytea || is_unknown(a)) && (b->get_type().id == TypeId::bytea || is_unknown(b))) {
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::bytea}));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::bytea}));
        return call(Fn::bytea_concat, SqlType{TypeId::bytea}, {a, b});
    }
    if (op == "~" || op == "~*" || op == "!~" || op == "!~*") {
        // POSIX regular expressions' matches (docs 6.6): text ~ text.
        if (!(is_string(a->get_type().id) || is_unknown(a)) || !(is_string(b->get_type().id) || is_unknown(b))) {
            return no_operator(op, a->get_type(), b->get_type());
        }
        const auto width = a->get_type().id == TypeId::bpchar ? a->get_type().mod : -1;
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
        // bpcharregexeq's: a char(n) with its padding (Q-R22).
        if (width >= 0) a = call(Fn::rpad, SqlType{TypeId::text}, {a, constant(Value::of_int(TypeId::int4, width), SqlType{TypeId::int4})});
        auto m = call(op.find('*') != std::string_view::npos ? Fn::regex_i : Fn::regex, SqlType{TypeId::boolean}, {a, b});
        if (op[0] == '!') return call(Fn::not_, SqlType{TypeId::boolean}, {m});
        return m;
    }
    if (op == "||") {
        const bool sa = is_string(a->get_type().id) || is_unknown(a);
        const bool sb = is_string(b->get_type().id) || is_unknown(b);
        if (!sa && !sb) {
            return no_operator(op, a->get_type(), b->get_type());
        }
        // anynonarray || text: the other side's text.
        auto text = [&](BExprP e) -> Expected<BExprP> {
            if (e->get_type().id == TypeId::text) return e;
            if (is_unknown(e)) return coerce(e, SqlType{TypeId::text});
            // H-R10: a string type's collation kept (textcat over varchar's
            // RelabelType: varchar COLLATE "x" || text COLLATE "C" conflicts).
            if (is_string(e->get_type().id)) {
                SqlType t{TypeId::text};
                t.coll = e->get_type().coll;
                return coerce(e, t);
            }
            auto c = mk(BK::cast, SqlType{TypeId::text});
            c->set_args({e});
            set_key(*c);
            return c;
        };
        LOGOS_TRY(a, text(a));
        LOGOS_TRY(b, text(b));
        return call(Fn::concat, SqlType{TypeId::text}, {a, b});
    }

    // timestamp + unknown: the unknown an interval (no timestamp + timestamp);
    // date + unknown and time + unknown: not unique, as PostgreSQL's.
    if (op == "+" && is_unknown(a) != is_unknown(b)) {
        const TypeId known = is_unknown(a) ? b->get_type().id : a->get_type().id;
        if (known == TypeId::timestamp || known == TypeId::timestamptz) {
            if (is_unknown(a)) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::interval}));
            }
            else {
                LOGOS_TRY(b, coerce(b, SqlType{TypeId::interval}));
            }
        }
        else if (known == TypeId::date || known == TypeId::time) {
            return sql_error("42725", std::format("operator is not unique: {} + {}", tname(a->get_type()), tname(b->get_type())));
        }
    }

    if ((unordered(a->get_type()) || unordered(b->get_type())) &&
        (op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=")) {
        return no_operator(op, a->get_type(), b->get_type());
    }

    // An unknown takes the other side's type.
    if (is_unknown(a) && is_unknown(b)) {
        if (op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=") {
            LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
        }
        else {
            return sql_error_detail_hint("42725", std::format("operator is not unique: unknown {} unknown", op),
                                         "Could not choose a best candidate operator.", "You might need to add explicit type casts.");
        }
    }
    else if (is_unknown(a)) {
        LOGOS_TRY(a, coerce(a, b->get_type().id == TypeId::bpchar ? SqlType{TypeId::bpchar} : unmodified(b->get_type())));
    }
    else if (is_unknown(b)) {
        LOGOS_TRY(b, coerce(b, a->get_type().id == TypeId::bpchar ? SqlType{TypeId::bpchar} : unmodified(a->get_type())));
    }

    static const std::pair<std::string_view, Fn> cmps[] = {
        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
    for (auto [name, fn]: cmps) {
        if (op == name) {
            if (a->get_type().id == TypeId::record && b->get_type().id == TypeId::record && a->get_type().mod >= 0 && b->get_type().mod >= 0) {
                // record_eq's and record_cmp's checks, made where both shapes
                // are known (Q-R28: a whole row and a ROW() of other shapes compared).
                const auto fa = record_shape_fields(a->get_type().mod);
                const auto fb = record_shape_fields(b->get_type().mod);
                if (fa.size() != fb.size()) {
                    return sql_error("42804", "cannot compare record types with different numbers of columns");
                }
                for (size_t i = 0; i < fa.size(); i++) {
                    if (fa[i].type.id != fb[i].type.id && fa[i].type.id != TypeId::unknown && fb[i].type.id != TypeId::unknown) {
                        return sql_error("42804", std::format("cannot compare dissimilar column types {} and {} at record column {}",
                                                              tname(SqlType{fa[i].type.id}), tname(SqlType{fb[i].type.id}), i + 1));
                    }
                }
            }
            if (a->get_type().id == TypeId::enum_ || b->get_type().id == TypeId::enum_) {
                // G3a: an enum's comparison is with its own type's values only (enum_eq, ...).
                if (a->get_type().id != b->get_type().id || enum_desc(a->get_type().mod).oid != enum_desc(b->get_type().mod).oid) {
                    return no_operator(op, a->get_type(), b->get_type());
                }
                return call(fn, SqlType{TypeId::boolean}, {a, b});
            }
            auto t = compare_type(a->get_type().id, b->get_type().id);
            if (!t) {
                return no_operator(op, a->get_type(), b->get_type());
            }
            if (*t == TypeId::bpchar && a->get_type().id == b->get_type().id) {
                // char(n) = char(m): their own comparison, pads ignored.
                return call(fn, SqlType{TypeId::boolean}, {a, b});
            }
            LOGOS_TRY(a, coerce(a, SqlType{*t}));
            LOGOS_TRY(b, coerce(b, SqlType{*t}));
            return call(fn, SqlType{TypeId::boolean}, {a, b});
        }
    }

    // Dates, times, timestamps and intervals (R5): PostgreSQL's operators.
    if (op == "+" || op == "-" || op == "*" || op == "/") {
        const TypeId ta = a->get_type().id, tb = b->get_type().id;
        const bool ia = ta == TypeId::interval, ib = tb == TypeId::interval;
        if (ia || ib || is_datetime(ta) || is_datetime(tb)) {
            auto two = [&](Fn fn, TypeId rt, BExprP x, BExprP y) -> Expected<BExprP> {
                return call(fn, SqlType{rt}, {std::move(x), std::move(y)});
            };
            auto ts_of = [&](BExprP x) -> Expected<BExprP> {
                if (x->get_type().id == TypeId::date) return coerce(x, SqlType{TypeId::timestamp});
                return x;
            };
            auto stamp = [](TypeId t) { return t == TypeId::date || t == TypeId::timestamp || t == TypeId::timestamptz; };
            auto small_int = [](TypeId t) { return t == TypeId::int2 || t == TypeId::int4; };
            if (op == "+") {
                if (ta == TypeId::date && small_int(tb)) {
                    LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
                    return two(Fn::date_pli, TypeId::date, a, b);
                }
                if (tb == TypeId::date && small_int(ta)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::int4}));
                    return two(Fn::date_pli, TypeId::date, b, a);
                }
                if (stamp(ta) && ib) {
                    LOGOS_TRY(auto x, ts_of(a));
                    const TypeId rt = x->get_type().id;
                    return two(Fn::ts_pl_iv, rt, x, b);
                }
                if (stamp(tb) && ia) {
                    LOGOS_TRY(auto x, ts_of(b));
                    const TypeId rt = x->get_type().id;
                    return two(Fn::ts_pl_iv, rt, x, a);
                }
                if (ta == TypeId::date && tb == TypeId::time) return two(Fn::date_pl_time, TypeId::timestamp, a, b);
                if (tb == TypeId::date && ta == TypeId::time) return two(Fn::date_pl_time, TypeId::timestamp, b, a);
                if (ta == TypeId::time && ib) return two(Fn::time_pl_iv, TypeId::time, a, b);
                if (tb == TypeId::time && ia) return two(Fn::time_pl_iv, TypeId::time, b, a);
                if (ia && ib) return two(Fn::iv_pl, TypeId::interval, a, b);
            }
            else if (op == "-") {
                if (ta == TypeId::date && tb == TypeId::date) return two(Fn::date_mi, TypeId::int4, a, b);
                if (ta == TypeId::date && small_int(tb)) {
                    LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
                    return two(Fn::date_mii, TypeId::date, a, b);
                }
                if (stamp(ta) && ib) {
                    LOGOS_TRY(auto x, ts_of(a));
                    const TypeId rt = x->get_type().id;
                    return two(Fn::ts_mi_iv, rt, x, b);
                }
                if (auto c = datetime_common(ta, tb)) {
                    LOGOS_TRY(a, coerce(a, SqlType{*c == TypeId::date ? TypeId::timestamp : *c}));
                    LOGOS_TRY(b, coerce(b, SqlType{*c == TypeId::date ? TypeId::timestamp : *c}));
                    return two(Fn::ts_mi, TypeId::interval, a, b);
                }
                if (ta == TypeId::time && tb == TypeId::time) return two(Fn::time_mi, TypeId::interval, a, b);
                if (ta == TypeId::time && ib) return two(Fn::time_mi_iv, TypeId::time, a, b);
                if (ia && ib) return two(Fn::iv_mi, TypeId::interval, a, b);
            }
            else if (op == "*") {
                if (ia && is_numeric_category(tb)) {
                    LOGOS_TRY(b, coerce(b, SqlType{TypeId::float8}));
                    return two(Fn::iv_mul, TypeId::interval, a, b);
                }
                if (ib && is_numeric_category(ta)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::float8}));
                    return two(Fn::iv_mul, TypeId::interval, b, a);
                }
            }
            else if (ia && is_numeric_category(tb)) {
                LOGOS_TRY(b, coerce(b, SqlType{TypeId::float8}));
                return two(Fn::iv_div, TypeId::interval, a, b);
            }
            return no_operator(op, a->get_type(), b->get_type());
        }
    }

    if (op == "&" || op == "|" || op == "#" || op == "<<" || op == ">>") {
        // Integers' bitwise operators: the operands' common integer type; a
        // shift's count an int4, the result the left side's type.
        const bool shift = op == "<<" || op == ">>";
        if (is_unknown(a)) {
            LOGOS_TRY(a, coerce(a, SqlType{shift || !is_integer(b->get_type().id) ? TypeId::int4 : b->get_type().id}));
        }
        if (is_unknown(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{shift || !is_integer(a->get_type().id) ? TypeId::int4 : a->get_type().id}));
        }
        if (!is_integer(a->get_type().id) || !is_integer(b->get_type().id)) {
            return no_operator(op, a->get_type(), b->get_type());
        }
        if (shift) {
            // int4's count only: int8 does not cast to it implicitly (Q-R34).
            if (b->get_type().id == TypeId::int8) return no_operator(op, a->get_type(), b->get_type());
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
            const SqlType ta = a->get_type();
            return call(op == "<<" ? Fn::bit_shl : Fn::bit_shr, ta, {a, b});
        }
        const SqlType t{a->get_type().id == TypeId::int8 || b->get_type().id == TypeId::int8 ? TypeId::int8
                        : a->get_type().id == TypeId::int4 || b->get_type().id == TypeId::int4 ? TypeId::int4 : TypeId::int2};
        LOGOS_TRY(a, coerce(a, t));
        LOGOS_TRY(b, coerce(b, t));
        return call(op == "&" ? Fn::bit_and : op == "|" ? Fn::bit_or : Fn::bit_xor, t, {a, b});
    }

    static const std::pair<std::string_view, Fn> ariths[] = {
        {"+", Fn::add}, {"-", Fn::sub}, {"*", Fn::mul}, {"/", Fn::div}, {"%", Fn::mod}, {"^", Fn::pow}};
    for (auto [name, fn]: ariths) {
        if (op == name) {
            auto t = arith_type(a->get_type().id, b->get_type().id);
            if (!t) {
                return no_operator(op, a0, b0);
            }
            if (fn == Fn::pow) {
                t = *t == TypeId::numeric ? TypeId::numeric : TypeId::float8;
            }
            if (fn == Fn::mod && is_float(*t)) {
                return no_operator(op, SqlType{*t}, SqlType{*t});
            }
            LOGOS_TRY(a, coerce(a, SqlType{*t}));
            LOGOS_TRY(b, coerce(b, SqlType{*t}));
            return call(fn, SqlType{*t}, {a, b});
        }
    }
    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {} {}", tname(a0), op, tname(b0)), NoOperatorDetail, NoOperatorHint);
}
}   // namespace memoria::sql

