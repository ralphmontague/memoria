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

// The binder (docs/sql-architecture-design.md, M1): json and jsonb (docs/sql-json-design.md, J2).

#include "internal.hpp"

namespace memoria::sql {

namespace binder_impl {

bool is_json_type(TypeId t) noexcept
{
    return t == TypeId::json || t == TypeId::jsonb;
}

// A JsonFn's result for its json or jsonb argument.
SqlType json_result(JsonFn f, SqlType jt)
{
    switch (f) {
        case JsonFn::field: case JsonFn::element: case JsonFn::path: return jt;
        case JsonFn::field_text: case JsonFn::element_text: case JsonFn::path_text: case JsonFn::typeof_:
            return SqlType{TypeId::text};
        case JsonFn::array_length: return SqlType{TypeId::int4};
        case JsonFn::strip_nulls: return jt;
        case JsonFn::pretty: return SqlType{TypeId::text};
        case JsonFn::contains: case JsonFn::contained: case JsonFn::exists: case JsonFn::exists_any:
        case JsonFn::exists_all:
            return SqlType{TypeId::boolean};
        default: return SqlType{TypeId::jsonb};
    }
}
}   // namespace binder_impl

Expected<SExpr> Binder::ts_binop(std::string_view op, SExpr a, SExpr b)
{
    // FTS1: @@ (@@@) of a tsvector and a tsquery either way, tsvector || tsvector,
    // tsquery's ||, &&, <->, @>, <@; comparisons are the generic ones.
    static constexpr std::string_view ops[] = {"@@", "@@@", "||", "&&", "<->", "@>", "<@"};
    if (std::ranges::find(ops, op) == std::end(ops)) return SExpr{};
    const bool match = op == "@@" || op == "@@@";
    // FTS2: text @@ tsquery and text @@ text (to_tsvector's, the default
    // configuration's). An unknown left side of a tsquery or of a string is
    // text (the string category's preference), as an unknown right side of
    // a string.
    auto stringish = [](const SExpr& e) { return is_string(e->get_type().id) || is_unknown(e); };
    if (match && stringish(a) && (b->get_type().id == TypeId::tsquery || stringish(b))) {
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
        const bool tt = b->get_type().id != TypeId::tsquery;
        if (tt) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::text}));
        }
        return ts_call_expr(tt ? tsearch::match_text_signature(true) : tsearch::match_text_signature(false), {a, b});
    }
    // An unknown side: the other side's candidates' type.
    auto other = [&](TypeId known) { return !match ? known : known == TypeId::tsvector ? TypeId::tsquery : TypeId::tsvector; };
    if (is_unknown(a) && is_ts(b->get_type().id)) {
        LOGOS_TRY(a, coerce(a, SqlType{other(b->get_type().id)}));
    }
    else if (is_unknown(b) && is_ts(a->get_type().id)) {
        LOGOS_TRY(b, coerce(b, SqlType{other(a->get_type().id)}));
    }
    const int sig = tsearch::operator_signature(op, a->get_type().id, b->get_type().id);
    if (sig < 0) {
        if (op == "||" && (is_string(a->get_type().id) || is_string(b->get_type().id))) return SExpr{};   // anynonarray || text
        return no_operator(op, a->get_type(), b->get_type());
    }
    return ts_call_expr(sig, {a, b});
}

// PB3: varbit.c's operators (pg_operator's: =, <>, <, <=, >, >= of bit and of
// varbit, the order bitcmp's; &, |, #, ~, <<, >> of bit; || of varbit). An
// unknown side is the other's type of any length.
Expected<SExpr> Binder::bit_binop(std::string_view op, SExpr a, SExpr b)
{
    const bool cmp = op == "=" || op == "<>" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
    const bool logic = op == "&" || op == "|" || op == "#";
    const bool shift = op == "<<" || op == ">>";
    if (!(cmp || logic || shift || op == "||")) return SExpr{};
    if (shift) {
        if (!is_bitstring(a->get_type().id)) return SExpr{};
        if (is_unknown(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
        }
        if (!is_integer(b->get_type().id)) return no_operator(op, a->get_type(), b->get_type());
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
        return bit_call_expr(op == "<<" ? varbit::Op::shl : varbit::Op::shr, {a, b});
    }
    // The other side: a bit string, or unknown (its input of the known side's type).
    auto side = [&](SExpr& x, const SExpr& other) -> Expected<bool> {
        if (is_bitstring(x->get_type().id)) return true;
        if (!is_unknown(x)) return false;
        LOGOS_TRY(x, coerce(x, SqlType{op == "||" ? TypeId::varbit : logic ? TypeId::bit : other->get_type().id}));
        return true;
    };
    LOGOS_TRY(bool ok_a, side(a, b));
    LOGOS_TRY(bool ok_b, side(b, a));
    if (!ok_a || !ok_b) {
        if (op == "||") return SExpr{};   // anynonarray || text
        return no_operator(op, a->get_type(), b->get_type());
    }
    if (op == "||") return bit_call_expr(varbit::Op::cat, {a, b});
    if (cmp && a->get_type().id != b->get_type().id) {
        // varbit's operator, the bit side by the implicit cast.
        LOGOS_TRY(a, coerce(a, SqlType{TypeId::varbit}));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::varbit}));
        return binop(op, a, b);
    }
    if (logic) return bit_call_expr(op == "&" ? varbit::Op::and_ : op == "|" ? varbit::Op::or_ : varbit::Op::xor_, {a, b});
    return SExpr{};   // a comparison: the values' (varbit::compare)
}

// PB3: the bit string functions of pg_proc (varbit.c's), an argument a bit
// string; none: not one of them.
Expected<SExpr> Binder::bit_func(const std::string& name, std::vector<SExpr>& args)
{
    using varbit::Op;
    auto bits = [&](size_t i) -> Expected<bool> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::bit}));
        }
        return is_bitstring(args[i]->get_type().id);
    };
    auto int4 = [&](size_t i) -> Expected<bool> {
        if (is_unknown(args[i]) || is_integer(args[i]->get_type().id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
            return true;
        }
        return false;
    };
    auto made = [&](Op op, std::initializer_list<char> kinds) -> Expected<SExpr> {
        if (args.size() != kinds.size()) return SExpr{};
        size_t i = 0;
        for (char k: kinds) {
            LOGOS_TRY(bool ok, k == 'b' ? bits(i) : int4(i));
            if (!ok) return SExpr{};
            i++;
        }
        return bit_call_expr(op, args);
    };
    if (name == "length" || name == "bit_length") return made(Op::length, {'b'});
    if (name == "octet_length") return made(Op::octet_length, {'b'});
    if (name == "bit_count") return made(Op::bit_count, {'b'});
    if (name == "get_bit") return made(Op::get_bit, {'b', 'i'});
    if (name == "set_bit") return made(Op::set_bit, {'b', 'i', 'i'});
    if (name == "substring") return args.size() == 2 ? made(Op::substr_no_len, {'b', 'i'}) : made(Op::substr, {'b', 'i', 'i'});
    if (name == "position") return made(Op::position, {'b', 'b'});
    if (name == "bitcmp") return made(Op::cmp, {'b', 'b'});
    if (name == "overlay") return args.size() == 3 ? made(Op::overlay_no_len, {'b', 'b', 'i'}) : made(Op::overlay, {'b', 'b', 'i', 'i'});
    return SExpr{};
}

Expected<void> Binder::ts_srf_args(uint8_t f, std::string_view name, std::vector<SExpr>& args)
{
    std::vector<SqlType> given;
    for (const auto& a: args) given.push_back(is_unknown(a) ? SqlType{TypeId::unknown} : a->get_type());
    const auto want = tsearch::srf_args(tsearch::Srf(f), given);
    if (!want) {
        std::string r = std::string(name) + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->get_type());
        return missing_function(r + ")", name, args.size());
    }
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(args[i], coerce(args[i], (*want)[i]));
    }
    return {};
}

Expected<SExpr> Binder::ts_func(const std::string& name, std::vector<SExpr>& args)
{
    const auto sigs = tsearch::signatures_of(name);
    if (sigs.empty()) return SExpr{};
    // length is text's too: a tsvector's when its argument is one.
    const bool shared = name == "length";
    auto fits = [](char kind, SqlType t) {
        switch (kind) {
            case 't': case 's': return is_string(t.id);
            // regconfig, regdictionary: an OID's types (a name: a literal, unknown)
            case 'g': case 'd': return t.id == TypeId::oid || t.id == TypeId::int2 || t.id == TypeId::int4 || t.id == TypeId::int8;
            case 'j': return t.id == TypeId::json;
            case 'J': return t.id == TypeId::jsonb;
            case 'i': return t.id == TypeId::int2 || t.id == TypeId::int4;
            case 'T': return t.id == TypeId::array && (is_string(t.elem) || t.elem == TypeId::unknown);
            case 'f': return t.id == TypeId::array && (is_numeric_category(t.elem) || t.elem == TypeId::unknown);
            case 'C': return t.id == TypeId::array && t.elem == TypeId::unknown;
            default: return false;
        }
    };
    int best = -1, best_exact = -1;
    for (int sg: sigs) {
        const auto& sig = tsearch::signatures()[size_t(sg)];
        if (sig.args.size() != args.size()) continue;
        int exact = 0;
        bool ok = true;
        for (size_t i = 0; i < args.size() && ok; i++) {
            if (is_unknown(args[i])) continue;
            const SqlType kt = tsearch::kind_type(sig.args[i]);
            const SqlType at = args[i]->get_type();
            if (at.id == kt.id && (kt.id != TypeId::array || at.elem == kt.elem)) {
                exact++;
                continue;
            }
            ok = fits(sig.args[i], at);
        }
        if (!ok || (shared && exact == 0)) continue;
        if (exact > best_exact) best = sg, best_exact = exact;
    }
    if (best < 0) {
        if (shared) return SExpr{};
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->get_type());
        return missing_function(r + ")", name, args.size());
    }
    const auto& sig = tsearch::signatures()[size_t(best)];
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(args[i], coerce(args[i], tsearch::kind_type(sig.args[i])));
    }
    return ts_call_expr(best, std::move(args));
}

Expected<SExpr> Binder::json_binop(std::string_view op, SExpr a, SExpr b)
{
    const TypeId ta = a->get_type().id, tb = b->get_type().id;
    const SqlType text{TypeId::text}, jsonb{TypeId::jsonb};
    const SqlType texts = SqlType::array_of(text);
    auto text_like = [](const SExpr& e) { return is_string(e->get_type().id) || is_unknown(e); };
    auto int_like = [](const SExpr& e) { return e->get_type().id == TypeId::int2 || e->get_type().id == TypeId::int4; };
    auto text_array = [](const SExpr& e) {
        return is_unknown(e) || (e->get_type().id == TypeId::array && (is_string(e->get_type().elem) || e->get_type().elem == TypeId::unknown));
    };
    auto jsonb_like = [](const SExpr& e) { return e->get_type().id == TypeId::jsonb || is_unknown(e); };
    if (is_json_type(ta) && (op == "->" || op == "->>")) {
        const bool t = op == "->>";
        if (int_like(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
            const JsonFn f = t ? JsonFn::element_text : JsonFn::element;
            return json_call_expr(f, json_result(f, a->get_type()), {a, b});
        }
        if (text_like(b)) {
            LOGOS_TRY(b, coerce(b, text));
            const JsonFn f = t ? JsonFn::field_text : JsonFn::field;
            return json_call_expr(f, json_result(f, a->get_type()), {a, b});
        }
        return SExpr{};
    }
    if (is_json_type(ta) && (op == "#>" || op == "#>>")) {
        if (!text_array(b)) return SExpr{};
        LOGOS_TRY(b, coerce(b, texts));
        const JsonFn f = op == "#>>" ? JsonFn::path_text : JsonFn::path;
        return json_call_expr(f, json_result(f, a->get_type()), {a, b});
    }
    // unknown @? (unknown | jsonpath) and unknown @@ jsonpath: jsonb's, the
    // only candidates (Q-R24; unknown @@ unknown is PostgreSQL's text search).
    if (is_unknown(a) && ((op == "@?" && (is_unknown(b) || tb == TypeId::jsonpath)) || (op == "@@" && tb == TypeId::jsonpath))) {
        LOGOS_TRY(a, coerce(a, jsonb));
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::jsonpath}));
        return json_call_expr(op == "@?" ? JsonFn::path_exists : JsonFn::path_match, SqlType{TypeId::boolean}, {a, b});
    }
    // jsonb's own operators have no json form: an unknown operand is not cast
    // to json (Q-R23: "invalid input syntax for type json" of the literal).
    static constexpr std::string_view jsonb_only[] = {"?", "?|", "?&", "@>", "<@", "-", "#-", "@?", "@@"};
    if ((ta == TypeId::json || tb == TypeId::json) && std::ranges::find(jsonb_only, op) != std::end(jsonb_only)) {
        return no_operator(op, a->get_type(), b->get_type());
    }
    if (ta != TypeId::jsonb && tb != TypeId::jsonb) return SExpr{};
    if (op == "@>" || op == "<@") {
        if (!jsonb_like(a) || !jsonb_like(b)) return SExpr{};
        LOGOS_TRY(a, coerce(a, jsonb));
        LOGOS_TRY(b, coerce(b, jsonb));
        return json_call_expr(op == "@>" ? JsonFn::contains : JsonFn::contained, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "||") {
        if (!jsonb_like(a) || !jsonb_like(b)) return SExpr{};   // jsonb || text: text's
        LOGOS_TRY(a, coerce(a, jsonb));
        LOGOS_TRY(b, coerce(b, jsonb));
        return json_call_expr(JsonFn::concat, jsonb, {a, b});
    }
    if (ta != TypeId::jsonb) return SExpr{};
    if (op == "?") {
        if (!text_like(b)) return SExpr{};
        LOGOS_TRY(b, coerce(b, text));
        return json_call_expr(JsonFn::exists, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "@?" || op == "@@") {
        // jsonb_path_exists_opr, jsonb_path_match_opr: no vars, silent.
        if (!(is_unknown(b) || b->get_type().id == TypeId::jsonpath)) return SExpr{};
        LOGOS_TRY(b, coerce(b, SqlType{TypeId::jsonpath}));
        return json_call_expr(op == "@?" ? JsonFn::path_exists : JsonFn::path_match, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "?|" || op == "?&") {
        if (!text_array(b)) return SExpr{};
        LOGOS_TRY(b, coerce(b, texts));
        return json_call_expr(op == "?|" ? JsonFn::exists_any : JsonFn::exists_all, SqlType{TypeId::boolean}, {a, b});
    }
    if (op == "-") {
        if (int_like(b)) {
            LOGOS_TRY(b, coerce(b, SqlType{TypeId::int4}));
            return json_call_expr(JsonFn::delete_index, jsonb, {a, b});
        }
        if (tb == TypeId::array && text_array(b)) {
            LOGOS_TRY(b, coerce(b, texts));
            return json_call_expr(JsonFn::delete_keys, jsonb, {a, b});
        }
        if (text_like(b)) {
            LOGOS_TRY(b, coerce(b, text));
            return json_call_expr(JsonFn::delete_key, jsonb, {a, b});
        }
        return SExpr{};
    }
    if (op == "#-") {
        if (!text_array(b)) return SExpr{};
        LOGOS_TRY(b, coerce(b, texts));
        return json_call_expr(JsonFn::delete_path, jsonb, {a, b});
    }
    return SExpr{};
}

Expected<SExpr> Binder::json_value_arg(SExpr e)
{
    if (is_unknown(e)) {
        LOGOS_TRY(e, coerce(e, SqlType{TypeId::text}));
    }
    const int32_t mod = e->get_type().mod;
    return json_call_expr(JsonFn::to_json, SqlType{TypeId::json},
                          {e, constant(Value::of_int(TypeId::int4, mod), SqlType{TypeId::int4})});
}

Expected<SExpr> Binder::json_key_arg(SExpr e)
{
    const TypeId t = e->get_type().id;
    if (t == TypeId::array || t == TypeId::record || t == TypeId::json || t == TypeId::jsonb) {
        return sql_error("22023", "key value must be scalar, not array, composite, or json");
    }
    if (is_unknown(e) || t == TypeId::text) return coerce(e, SqlType{TypeId::text});
    auto c = mk(BK::cast, SqlType{TypeId::text});
    c->set_args({e});
    set_key(*c);
    return c;
}
namespace binder_impl {

// An input's ENCODING: PostgreSQL converts the bytea from it (pg_convert_from);
// UTF16 and UTF32 are no server encodings (Q-R24: they were taken as UTF8).
Expected<void> json_source_encoding(const JsonFormat& f)
{
    if (f.encoding.size() == 5 && (strcasecmp(f.encoding.c_str(), "utf16") == 0 || strcasecmp(f.encoding.c_str(), "utf32") == 0)) {
        return Unexpected(unplaced(sql_error("22023", std::format("invalid source encoding name \"UTF{}\"", f.encoding.substr(3))).error()));
    }
    return {};
}

// PostgreSQL's json_encoding: utf8, utf16, utf32 (gram.y's check).
Expected<void> json_encoding_check(const JsonFormat& f)
{
    if (!f.encoding.empty() && f.encoding != "utf8" && f.encoding != "utf16" && f.encoding != "utf32") {
        return sql_error_at("22023", std::format("unrecognized JSON encoding: {}", f.encoding), f.enc_pos);
    }
    return {};
}

SExpr bool_const(bool b)
{
    return constant(Value::of_bool(b), SqlType{TypeId::boolean});
}
}   // namespace binder_impl

Expected<SExpr> Binder::json_formatted(SExpr v, const JsonFormat& f, bool implicit, uint32_t pos)
{
    if (is_unknown(v)) {
        LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
    }
    const TypeId t = v->get_type().id;
    if (f.json) {
        LOGOS_TRY_VOID(json_encoding_check(f));
        if (!f.encoding.empty() && t != TypeId::bytea) {
            return sql_error_at("42804", "JSON ENCODING clause is only allowed for bytea input type", f.pos);
        }
        LOGOS_TRY_VOID(json_source_encoding(f));
    }
    else if (!implicit) {
        return v;
    }
    if (t == TypeId::json || t == TypeId::jsonb) return v;
    if (t != TypeId::bytea && !is_string(t)) {
        return sql_error_at("42804", f.json ? "cannot use non-string types with explicit FORMAT JSON clause"
                                            : "cannot use non-string types with implicit FORMAT JSON clause",
                            f.json ? f.pos : pos);
    }
    if (t == TypeId::bytea) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
    return json_call_expr(JsonFn::parse, SqlType{TypeId::json}, {v, bool_const(false)});
}

Expected<SExpr> Binder::json_returning(SExpr v, const JsonClause& j)
{
    if (!j.returning) return v;
    LOGOS_TRY(auto t, type_named(j.ret, &st_.catalog()));
    if (t.id == v->get_type().id && (t.mod < 0 || t.mod == v->get_type().mod)) return v;
    if (t.id == TypeId::bytea) {
        // convert_to(text, 'UTF8')
        auto c = mk(BK::cast, SqlType{TypeId::text});
        c->set_args({v});
        set_key(*c);
        return json_call_expr(JsonFn::to_bytes, t, {c});
    }
    if (t.id == TypeId::json || t.id == TypeId::jsonb || is_string(t.id)) {
        auto c = mk(BK::cast, t);
        c->set_flag(is_string(t.id));   // an assignment's: a length past varchar(n)'s an error
        c->set_args({v});
        set_key(*c);
        return c;
    }
    return sql_error_at("42846", std::format("cannot cast type {} to {}", tname(v->get_type()), type_name(SqlType{t.id})), j.ret_pos);
}

Expected<SExpr> Binder::json_ctor(ExprRef e, Scope& s)
{
    const auto jp = e.json();
    const auto& j = *jp;
    const std::string& form = j.form;
    if (form == "json_exists" || form == "json_value" || form == "json_query") return json_func(e, s);
    if (form == "format_json") {
        LOGOS_TRY(auto v, expr(e.args()[0], s));
        return json_formatted(v, j.formats[0], false, e.args()[0].pos());
    }
    // RETURNING's type and format (transformJsonOutput, checkJsonOutputFormat).
    std::optional<SqlType> ret;
    if (j.returning) {
        LOGOS_TRY(auto t, type_named(j.ret, &st_.catalog()));
        ret = t;
        const auto& f = j.ret_format;
        if (f.json) {
            LOGOS_TRY_VOID(json_encoding_check(f));
            if (form == "json_serialize" || form == "json_object" || form == "json_array" || form == "json_objectagg"
                || form == "json_arrayagg") {
                if (!f.encoding.empty() && t.id != TypeId::bytea) {
                    return sql_error_at("0A000", "cannot set JSON encoding for non-bytea output types", f.pos);
                }
                if (!f.encoding.empty() && f.encoding != "utf8") {
                    return Unexpected(with_position(
                        sql_error_detail_hint("0A000", "unsupported JSON encoding", "", "Only UTF8 JSON encoding is supported.").error(),
                        f.pos));
                }
            }
        }
    }
    for (const auto& f: j.formats) {
        LOGOS_TRY_VOID(json_encoding_check(f));
    }
    const bool pairs = form == "json_object" || form == "json_objectagg";
    // The values' formats; a constructor's type jsonb when RETURNING says or,
    // without RETURNING, an argument is jsonb (transformJsonConstructorOutput).
    auto out_type = [&](const std::vector<SExpr>& xs) {
        if (ret) return ret->id == TypeId::jsonb ? TypeId::jsonb : TypeId::json;
        for (const auto& x: xs) {
            if (x->get_type().id == TypeId::jsonb) return TypeId::jsonb;
        }
        return TypeId::json;
    };

    if (form == "json") {
        LOGOS_TRY(auto v, expr(e.args()[0], s));
        if (is_unknown(v)) {
            LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        }
        const TypeId t = v->get_type().id;
        const auto& f = j.format;
        LOGOS_TRY_VOID(json_encoding_check(f));
        if (j.unique == 1) {
            if (t == TypeId::bytea) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
            else if (!f.encoding.empty()) {
                return sql_error_at("0A000", "cannot use JSON FORMAT ENCODING clause for non-bytea input types", f.pos);
            }
            if (!is_string(v->get_type().id) && v->get_type().id != TypeId::text) {
                return sql_error_at("42804", "cannot use non-string types with WITH UNIQUE KEYS clause", e.pos());
            }
            return json_call_expr(JsonFn::parse, SqlType{TypeId::json}, {v, bool_const(true)});
        }
        if (!f.encoding.empty() && t != TypeId::bytea) {
            return sql_error_at("42804", "JSON ENCODING clause is only allowed for bytea input type", f.pos);
        }
        LOGOS_TRY_VOID(json_source_encoding(f));
        if (t == TypeId::json) return v;
        if (t == TypeId::jsonb) {
            auto c = mk(BK::cast, SqlType{TypeId::json});
            c->set_args({v});
            set_key(*c);
            return c;
        }
        if (t == TypeId::bytea) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
        else if (!is_string(t)) {
            return sql_error_at("42846", std::format("cannot cast type {} to json", tname(v->get_type())), e.args()[0].pos());
        }
        return json_call_expr(JsonFn::parse, SqlType{TypeId::json}, {v, bool_const(false)});
    }
    if (form == "json_scalar") {
        LOGOS_TRY(auto v, expr(e.args()[0], s));
        return json_value_arg(v);
    }
    if (form == "json_serialize") {
        if (ret && ret->id != TypeId::bytea && !is_string(ret->id)) {
            return Unexpected(unplaced(
                sql_error_detail_hint("42804",
                                      std::format("cannot use type {} in RETURNING clause of JSON_SERIALIZE()", type_name(SqlType{ret->id})),
                                      "", "Try returning a string type or bytea.")
                    .error()));
        }
        LOGOS_TRY(auto v, expr(e.args()[0], s));
        LOGOS_TRY(v, json_formatted(v, j.format, true, e.args()[0].pos()));
        auto c = mk(BK::cast, SqlType{TypeId::text});
        c->set_args({v});
        set_key(*c);
        SExpr r = c;
        if (!ret) return r;
        return json_returning(r, j);
    }
    if (form == "json_object" || (form == "json_array" && !e.query())) {
        std::vector<SExpr> xs;
        for (size_t i = 0; i < e.args().size(); i++) {
            LOGOS_TRY(auto v, expr(e.args()[i], s));
            if (pairs && i % 2 == 0) {
                xs.push_back(std::move(v));
                continue;
            }
            LOGOS_TRY(v, json_formatted(v, j.formats[i], false, e.args()[i].pos()));
            xs.push_back(std::move(v));
        }
        const SqlType rt{out_type(xs)};
        std::vector<SExpr> args;
        const bool absent = j.absent < 0 ? form == "json_array" : j.absent == 1;
        args.push_back(bool_const(absent));
        if (pairs) args.push_back(bool_const(j.unique == 1));
        for (size_t i = 0; i < xs.size(); i++) {
            if (pairs && i % 2 == 0) {
                // PostgreSQL's is the constructor's, at run time: no position.
                auto k = json_key_arg(xs[i]);
                if (!k) return Unexpected(unplaced(std::move(k.error())));
                args.push_back(std::move(*k));
            }
            else {
                LOGOS_TRY(auto v, json_value_arg(xs[i]));
                args.push_back(std::move(v));
            }
        }
        auto r = json_call_expr(pairs ? JsonFn::sql_object : JsonFn::sql_array, rt, std::move(args));
        return json_returning(r, j);
    }
    if (form == "json_arrayagg" || form == "json_objectagg") {
        // The aggregate of PostgreSQL's transformJsonArrayAgg, transformJsonObjectAgg:
        // its value as FORMAT JSON makes it (format_json), its kind by the type.
        const size_t vi = pairs ? 1 : 0;
        std::vector<ExprRef> call_args;
        if (pairs) call_args.push_back(e.args()[0]);
        {
            JsonClause fj;
            fj.form = "format_json";
            fj.formats.push_back(j.formats[vi]);
            const ExprRef v = e.args()[vi];
            call_args.push_back(made_.json(std::array{v}, fj, v.pos()));
        }
        TypeId kind = TypeId::json;
        if (ret) kind = ret->id == TypeId::jsonb ? TypeId::jsonb : TypeId::json;
        else {
            // The arguments' types (a jsonb one: jsonb), bound apart.
            std::vector<SExpr> xs;
            for (ExprRef a: call_args) {
                LOGOS_TRY(auto v, expr(a, s));
                xs.push_back(std::move(v));
            }
            kind = out_type(xs);
        }
        const bool absent = j.absent < 0 ? form == "json_arrayagg" : j.absent == 1;
        std::string name = kind == TypeId::jsonb ? "jsonb" : "json";
        if (pairs) name += j.unique == 1 ? "_object_agg_unique" : "_object_agg";
        else name += "_agg";
        if (absent) name += "_strict";
        if (e.over() && !e.agg_order().empty()) {
            return sql_error_at("0A000", "aggregate ORDER BY is not implemented for window functions", e.pos());
        }
        LOGOS_TRY(auto r, expr(made_.call_with_clauses(e, name, call_args, e.pos()), s));
        return json_returning(r, j);
    }
    if (form == "json_array" && e.query()) {
        // transformJsonArrayQueryConstructor: COALESCE((SELECT JSON_ARRAYAGG(q.a ...)
        // FROM (query) q(a)), '[]'); the query of one column.
        {
            std::vector<SExpr> corr;
            LOGOS_TRY(auto p, query(e.query(), &s, &corr));
            if (p->get_types().size() != 1) return sql_error_at("42601", "subquery must return only one column", e.pos());
        }
        const ExprRef col = made_.column("q", "a", e.pos());
        JsonClause aj = j;
        aj.form = "json_arrayagg";
        aj.formats = {j.format};
        const ExprRef agg = made_.json(std::array{col}, aj, e.pos());
        auto from = std::make_shared<ast::TableRef>();
        from->kind = ast::TableRef::K::subquery;
        from->pos = e.pos();
        from->query = query_ast(e.query(), nullptr);   // B3d3: an L2 one's made (the statement keeps its items)
        from->alias = "q";
        from->col_aliases = {"a"};
        auto sel = std::make_shared<ast::Query>();
        sel->pos = e.pos();
        sel->items.push_back(ast::SelectItem{ExprBuilder::held(agg), "", false, ""});
        sel->from.push_back(from);
        const ExprRef co_args[] = {made_.subquery(sel, e.pos()), made_.literal(Lit::string, "[]", 0)};
        // The record's entries the query's bound above (B3d3: the made query's an AST copy of
        // an L2 one, its levels not the tree's): the made nodes' none.
        struct Unrecorded {
            Resolutions*& r;
            Resolutions* was;
            ~Unrecorded() { r = was; }
        } unrecorded{resolutions, std::exchange(resolutions, nullptr)};
        return expr(made_.call("coalesce", co_args, e.pos()), s);
    }
    return sql_error("0A000", std::format("{} is not supported", form));
}

// An expression's leftmost position (PostgreSQL's exprLocation of an operator's).
Pos leftmost_pos(ExprRef x)
{
    Pos p = x.pos();
    for (const auto& a: x.args()) {
        if (a && a.pos() && a.pos() < p) p = std::min(p, leftmost_pos(a));
    }
    return p;
}
namespace binder_impl {

bool has_subplan_or_agg(const SNode& e)
{
    switch (e.get_kind()) {
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub: case BK::agg: case BK::window: case BK::srf:
            return true;
        default: break;
    }
    for (const auto& a: e.get_args()) {
        if (a && has_subplan_or_agg(*a)) return true;
    }
    if (e.get_lhs() && has_subplan_or_agg(*e.get_lhs())) return true;
    if (e.get_else() && has_subplan_or_agg(*e.get_else())) return true;
    for (const auto& a: e.get_items()) {
        if (a && has_subplan_or_agg(*a)) return true;
    }
    return false;
}

bool has_column_ref(const SNode& e)
{
    if (e.get_kind() == BK::column || e.get_kind() == BK::outer) return true;
    for (size_t i = 0; i < row_args(e); i++) {
        if (e.get_args()[i] && has_column_ref(*e.get_args()[i])) return true;
    }
    if (e.get_lhs() && has_column_ref(*e.get_lhs())) return true;
    if (e.get_else() && has_column_ref(*e.get_else())) return true;
    for (const auto& a: e.get_items()) {
        if (a && has_column_ref(*a)) return true;
    }
    return false;
}

bool reads_own_column(const SNode& e)
{
    if (e.get_kind() == BK::column) return true;
    for (size_t i = 0; i < row_args(e); i++) {
        if (e.get_args()[i] && reads_own_column(*e.get_args()[i])) return true;
    }
    const auto items = e.get_items();
    return (e.get_lhs() && reads_own_column(*e.get_lhs())) || (e.get_else() && reads_own_column(*e.get_else())) ||
           std::ranges::any_of(items, [](const auto& a) { return a && reads_own_column(*a); });
}
}   // namespace binder_impl

// A SQL/JSON function's context item: jsonb (a string's text parsed, json's cast;
// transformJsonValueExpr's).
Expected<SExpr> Binder::json_context(ExprRef x, const JsonFormat& f, Scope& s)
{
    LOGOS_TRY(auto v, expr(x, s));
    if (is_unknown(v)) {
        LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
    }
    if (f.json) {
        LOGOS_TRY_VOID(json_encoding_check(f));
        if (!f.encoding.empty() && v->get_type().id != TypeId::bytea) {
            return sql_error_at("42804", "JSON ENCODING clause is only allowed for bytea input type", f.pos);
        }
        LOGOS_TRY_VOID(json_source_encoding(f));
    }
    if (v->get_type().id == TypeId::bytea && f.json) v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
    if (v->get_type().id != TypeId::jsonb) {
        if (v->get_type().id != TypeId::json && !is_string(v->get_type().id)) {
            return sql_error_at("42846", std::format("cannot cast type {} to jsonb", tname(v->get_type())), x.pos());
        }
        auto c = mk(BK::cast, SqlType{TypeId::jsonb});
        c->set_args({v});
        set_key(*c);
        v = c;
    }
    return v;
}

// JSON_TABLE (J4.3): transformJsonTable's. A project_set over one row, a SrfCall a
// column sharing the rows.
// PB1: a cast's type: a type, else a table's or a view's row type (its
// pg_type row's OIDs and name: null::t, ROW(...)::t; a column of one is not
// had: its table's changes are not followed).
Expected<SqlType> Binder::cast_type_named(const TypeName& tn)
{
    auto t = type_named(tn, &st_.catalog());
    if (t || sqlstate(t.error()) != "42704" || !tn.collation.empty() || tn.name.ends_with("[]")) return t;
    std::string_view n = tn.name, schema;
    if (const auto dot = n.find('.'); dot != std::string_view::npos) {
        schema = n.substr(0, dot);
        n = n.substr(dot + 1);
    }
    const std::string key = st_.catalog().resolve(schema, n);
    if (key.empty()) return t;
    auto tab = st_.catalog().table(key);
    if (!tab) return t;
    std::vector<RecordField> fields;
    for (const auto& c: tab->cols) fields.push_back(RecordField{c.name, c.type});
    const std::string sn = st_.catalog().schema_name(tab->schema);
    RecordName name{st_.catalog().key_pg_oid(tab->oid, 't'), st_.catalog().key_pg_oid(tab->oid, 'a'),
                    sn == "public" || sn.empty() ? sql_ident(tab->name) : std::format("{}.{}", sql_ident(sn), sql_ident(tab->name))};
    return SqlType{TypeId::record, record_shape(fields, name)};
}

Expected<std::vector<RecordField>> Binder::col_def_fields(RangeRef t)
{
    std::vector<RecordField> r;
    // N-R8: transformRangeFunction's, then CheckAttributeNamesTypes' (the types first).
    if (t.has_col_defs() && t.ordinality()) {
        return Unexpected(with_position(sql_error_detail_hint("42601", "WITH ORDINALITY cannot be used with a column definition list", "",
                                                              "Put the column definition list inside ROWS FROM().").error(),
                                        uint32_t(t.col_defs_pos())));
    }
    for (const auto& d: t.col_defs()) {
        LOGOS_TRY(auto ty, type_named(d.type, &st_.catalog()));
        r.push_back(RecordField{d.name, ty});
    }
    for (size_t i = 0; i < r.size(); i++) {
        for (size_t j = 0; j < i; j++) {
            if (r[j].name == r[i].name) return Unexpected(unplaced(sql_error("42701", std::format("column name \"{}\" specified more than once", r[i].name)).error()));
        }
    }
    return r;
}

// PB1: a function returning record without OUT parameters takes a column
// definition list (its copy's cols, as a function of OUT parameters: its
// body's result checked against them, PostgreSQL's expectedDesc); another
// function none.
Expected<FunctionP> Binder::col_defs_applied(RangeRef t, const FunctionP& f, std::span<const RecordField> defs)
{
    if (!anonymous_record(*f)) {
        if (!t.has_col_defs()) return f;
        const bool outs = std::ranges::any_of(f->args, [](const auto& a) { return a.mode == 'o' || a.mode == 'b' || a.mode == 't'; });
        return sql_error_at("42601", outs ? "a column definition list is redundant for a function with OUT parameters"
                                          : "a column definition list is only allowed for functions returning \"record\"",
                            t.col_defs_pos());
    }
    if (!t.has_col_defs()) return sql_error_at("42601", "a column definition list is required for functions returning \"record\"", t.pos());
    auto g = std::make_shared<Function>(*f);
    for (const auto& d: defs) g->cols.emplace_back(d.name, d.type);
    g->ret = SqlType{TypeId::record, record_shape(defs)};
    g->col_defs = true;
    g->poly_key += std::format("|d{}", g->ret.mod);
    g->pl_key = nullptr;
    return g;
}

Expected<RExpr> Binder::json_table(RangeRef t, Scope& fs)
{
    const auto jtp = t.jtable();   // B3d4: an L2 range's made: held
    const auto& jt = *jtp;
    if (!jt.on_error.kind.empty() && jt.on_error.kind != "error" && jt.on_error.kind != "empty_array") {
        return Unexpected(with_position(sql_error_detail_hint("42601", "invalid ON ERROR behavior",
                                                              "Only EMPTY [ ARRAY ] or ERROR is allowed in the top-level ON ERROR clause.", "")
                                            .error(),
                                        jt.on_error.pos));
    }
    if (jt.path->kind() != EK::literal || jt.path->lit() != Lit::string) {
        return sql_error_at("0A000", "only string constants are supported in JSON_TABLE path specification", leftmost_pos(*jt.path));
    }
    // The names of the columns and the paths: distinct (CheckDuplicateColumnOrPathNames).
    std::vector<std::string> seen{jt.path_name.empty() ? std::string("json_table_path_0") : jt.path_name};
    std::function<Expected<void>(const std::vector<JsonTableCol>&)> check = [&](const std::vector<JsonTableCol>& cols) -> Expected<void> {
        for (const auto& c: cols) {
            if (c.kind == JsonTableCol::K::nested && c.name.empty()) {
                LOGOS_TRY_VOID(check(c.cols));
                continue;
            }
            if (std::ranges::find(seen, c.name) != seen.end()) {
                return sql_error_at("42712", std::format("duplicate JSON_TABLE column or path name: {}", c.name), c.pos);
            }
            seen.push_back(c.name);
            if (c.kind == JsonTableCol::K::nested) {
                LOGOS_TRY_VOID(check(c.cols));
            }
        }
        return {};
    };
    LOGOS_TRY_VOID(check(jt.cols));
    std::vector<SExpr> args;
    LOGOS_TRY(auto item, json_context(*jt.context, jt.format, fs));
    args.push_back(item);
    JsonColumnCtx cctx;
    {
        auto c0 = mk(BK::column, SqlType{TypeId::jsonb});
        c0->set_index(0);
        set_key(*c0);
        cctx.item = c0;
    }
    for (size_t i = 0; i < jt.passing.size(); i++) {
        LOGOS_TRY(auto v, expr(*jt.passing[i], fs));
        if (is_unknown(v)) {
            LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        }
        if (jt.formats[i].json) {
            LOGOS_TRY(v, json_formatted(v, jt.formats[i], false, jt.passing[i]->pos()));
        }
        args.push_back(v);
        auto ci = mk(BK::column, v->get_type());
        ci->set_index(int(i + 1));
        set_key(*ci);
        cctx.passing.push_back(ci);
    }
    auto spec = std::make_shared<JsonTableSpecT<SExpr>>();
    spec->names = jt.names;
    spec->error_on_error = jt.on_error.kind == "error";
    std::vector<std::string> names;
    std::vector<SqlType> types;
    auto path_of = [&](const std::string& text, Pos pos) -> Expected<Value> {
        auto v = cast(Value::of_text(TypeId::text, pool_.keep(text)), SqlType{TypeId::jsonpath}, pool_);
        if (!v) return Unexpected(with_position(std::move(v.error()), pos));
        return *v;
    };
    std::function<Expected<std::shared_ptr<const JsonTablePlan>>(const std::vector<JsonTableCol>&, const std::string&, Pos)> level =
        [&](const std::vector<JsonTableCol>& cols, const std::string& path, Pos ppos) -> Expected<std::shared_ptr<const JsonTablePlan>> {
        auto scan = std::make_shared<JsonTablePlan>();
        LOGOS_TRY(scan->path, path_of(path, ppos));
        bool ordinality = false;
        for (const auto& c: cols) {
            if (c.kind == JsonTableCol::K::nested) continue;
            scan->cols.push_back(spec->cols.size());
            names.push_back(c.name);
            if (c.kind == JsonTableCol::K::ordinality) {
                if (ordinality) return sql_error_at("42601", "only one FOR ORDINALITY column is allowed", c.pos);
                ordinality = true;
                spec->cols.push_back(nullptr);
                types.push_back(SqlType{TypeId::int4});
                continue;
            }
            // B2c4d: an L2 range's call, or the parse's (an AST query's: a data-modifying WITH
            // query's statement, B4's) written into a document of its own.
            const ExprH call = c.call ? c.call : L2Writer().finish_column_call(*c.fn);
            LOGOS_TRY(auto x, json_func(call, fs, &cctx));
            types.push_back(x->get_type());
            spec->cols.push_back(std::move(x));
        }
        std::shared_ptr<const JsonTablePlan> child;
        for (const auto& c: cols) {
            if (c.kind != JsonTableCol::K::nested) continue;
            LOGOS_TRY(auto n, level(c.cols, c.path, c.path_pos));
            if (!child) child = n;
            else {
                auto j = std::make_shared<JsonTablePlan>();
                j->scan = false;
                j->left = child;
                j->right = n;
                child = j;
            }
        }
        scan->child = child;
        return std::shared_ptr<const JsonTablePlan>(scan);
    };
    LOGOS_TRY(spec->root, level(jt.cols, jt.path->text(), jt.path->pos()));
    std::vector<SSrf> srfs;
    for (size_t i = 0; i < spec->cols.size(); i++) {
        SSrf c;
        c.kind = SSrf::Kind::json;
        c.col = int(i);
        c.type = types[i];
        c.args = args;
        c.jtable = spec;
        srfs.push_back(std::move(c));
    }
    return make::project_set(make::one(), std::move(srfs), std::move(names));
}

Expected<SExpr> Binder::json_func(ExprRef e, Scope& s, const JsonColumnCtx* col)
{
    using B = JsonExprSpec::B;
    const auto jp = e.json();
    const auto& j = *jp;
    const std::string& form = j.form;
    auto op = form == "json_exists" ? JsonExprSpec::Op::exists
              : form == "json_value" ? JsonExprSpec::Op::value
                                     : JsonExprSpec::Op::query;
    if (col && op == JsonExprSpec::Op::value) {
        // transformJsonTableColumns: a column of a composite type, a wrapper's or
        // quotes' JSON_QUERY's.
        bool composite = j.wrapper >= 0 || j.quotes >= 0;
        if (!composite) {
            LOGOS_TRY(auto t, type_named(j.ret, &st_.catalog()));
            composite = t.id == TypeId::json || t.id == TypeId::jsonb || t.id == TypeId::record || t.id == TypeId::array;
        }
        if (composite) op = JsonExprSpec::Op::query;
    }
    const bool column = !j.column.empty();
    const std::string fname = form == "json_exists" ? "JSON_EXISTS" : form == "json_value" ? "JSON_VALUE" : "JSON_QUERY";
    // The behaviors each function allows (transformJsonFuncExpr's checks).
    auto check = [&](const JsonClause::Behavior& b, std::string_view clause) -> Expected<void> {
        if (b.kind.empty()) return {};
        std::string_view allowed;
        bool ok = true;
        if (op == JsonExprSpec::Op::exists) {
            ok = b.kind == "error" || b.kind == "true" || b.kind == "false" || b.kind == "unknown";
            allowed = "Only ERROR, TRUE, FALSE, or UNKNOWN is allowed in {} for {}.";
        }
        else if (op == JsonExprSpec::Op::query) {
            ok = b.kind == "error" || b.kind == "null" || b.kind == "empty_array" || b.kind == "empty_object" || b.kind == "default";
            allowed = "Only ERROR, NULL, EMPTY ARRAY, EMPTY OBJECT, or DEFAULT expression is allowed in {} for {}.";
        }
        else {
            ok = b.kind == "error" || b.kind == "null" || b.kind == "default";
            allowed = "Only ERROR, NULL, or DEFAULT expression is allowed in {} for {}.";
        }
        if (ok) return {};
        const std::string fn = column ? (op == JsonExprSpec::Op::exists ? "EXISTS columns"
                                         : op == JsonExprSpec::Op::query ? "formatted columns"
                                                                         : "scalar columns")
                                      : fname + "()";
        return Unexpected(with_position(
            sql_error_detail_hint("42601",
                                  column ? std::format("invalid {} behavior for column \"{}\"", clause, j.column)
                                         : std::format("invalid {} behavior", clause),
                                  std::vformat(allowed, std::make_format_args(clause, fn)), "")
                .error(),
            b.pos));
    };
    if (op == JsonExprSpec::Op::exists && !j.on_empty.kind.empty()) {
        return sql_error_at("42601", "syntax error at or near \"ON\"", j.on_empty.pos);
    }
    LOGOS_TRY_VOID(check(j.on_empty, "ON EMPTY"));
    LOGOS_TRY_VOID(check(j.on_error, "ON ERROR"));
    if (j.returning && op != JsonExprSpec::Op::query && j.ret_format.json) {
        return sql_error_at("42601", std::format("cannot specify FORMAT JSON in RETURNING clause of {}()", fname), j.ret_format.pos);
    }
    if (op == JsonExprSpec::Op::query && j.quotes == 1 && j.wrapper >= 1) {
        return sql_error_at("42601", "SQL/JSON QUOTES behavior must not be specified when WITH WRAPPER is used", e.pos());
    }
    if (j.returning) {
        static constexpr std::string_view pseudo[] = {"record", "any", "anyelement", "anyarray", "anynonarray", "anyenum",
                                                      "anyrange", "anymultirange", "anycompatible", "anycompatiblearray",
                                                      "void", "trigger", "cstring", "internal", "unknown"};
        for (auto p: pseudo) {
            if (j.ret.name == p) return sql_error("0A000", "returning pseudo-types is not supported in SQL/JSON functions");
        }
    }
    // RETURNING: exists bool, value text, query jsonb by default.
    SqlType ret{op == JsonExprSpec::Op::exists ? TypeId::boolean : op == JsonExprSpec::Op::value ? TypeId::text : TypeId::jsonb};
    if (j.returning) {
        LOGOS_TRY(ret, type_named(j.ret, &st_.catalog()));
        if (op == JsonExprSpec::Op::query && j.ret_format.json) {
            LOGOS_TRY_VOID(json_encoding_check(j.ret_format));
            if (!j.ret_format.encoding.empty() && ret.id != TypeId::bytea) {
                return sql_error_at("0A000", "cannot set JSON encoding for non-bytea output types", j.ret_format.pos);
            }
            // JSON_QUERY's too (Q-R24: utf16 output was utf8).
            if (!j.ret_format.encoding.empty() && strcasecmp(j.ret_format.encoding.c_str(), "utf8") != 0) {
                return Unexpected(with_position(
                    sql_error_detail_hint("0A000", "unsupported JSON encoding", "", "Only UTF8 JSON encoding is supported.").error(),
                    j.ret_format.pos));
            }
            if (ret.id != TypeId::bytea && ret.id != TypeId::json && ret.id != TypeId::jsonb && !is_string(ret.id)) {
                return sql_error_at("0A000", "cannot use JSON format with non-string output types", j.ret_format.pos);
            }
        }
    }
    // The context item: jsonb (a string's text parsed; json's cast).
    std::vector<SExpr> args;
    if (col) args.push_back(col->item);
    else {
        LOGOS_TRY(auto v, json_context(e.args()[0], j.formats[0], s));
        args.push_back(v);
    }
    // The path: jsonpath (an explicit cast's).
    {
        LOGOS_TRY(auto p, expr(e.args()[1], s));
        if (is_unknown(p)) {
            LOGOS_TRY(p, coerce(p, SqlType{TypeId::jsonpath}));
        }
        else if (p->get_type().id != TypeId::jsonpath) {
            if (!is_string(p->get_type().id)) {
                return sql_error_at("42804", std::format("JSON path expression must be of type jsonpath, not of type {}", tname(p->get_type())),
                                    e.args()[1].pos());
            }
            auto c = mk(BK::cast, SqlType{TypeId::jsonpath});
            c->set_args({p});
            set_key(*c);
            p = c;
        }
        args.push_back(p);
    }
    // PASSING: values as they are (JsonItemFromDatum makes them items); FORMAT JSON's
    // strings parsed.
    if (col) args.insert(args.end(), col->passing.begin(), col->passing.end());
    else for (size_t i = 0; i < j.names.size(); i++) {
        LOGOS_TRY(auto v, expr(e.args()[2 + i], s));
        if (is_unknown(v)) {
            LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        }
        if (j.formats[2 + i].json) {
            LOGOS_TRY(v, json_formatted(v, j.formats[2 + i], false, e.args()[2 + i].pos()));
        }
        args.push_back(v);
    }
    auto spec = std::make_shared<JsonExprSpec>();
    spec->op = op;
    spec->wrapper = uint8_t(j.wrapper < 0 ? 0 : j.wrapper);
    spec->omit_quotes = op == JsonExprSpec::Op::value || j.quotes == 1;
    spec->names = j.names;
    spec->column = j.column;
    auto kind_of_b = [](const std::string& k, B dflt) {
        if (k.empty()) return dflt;
        if (k == "error") return B::error;
        if (k == "null") return B::null_;
        if (k == "true") return B::true_;
        if (k == "false") return B::false_;
        if (k == "unknown") return B::unknown;
        if (k == "empty_array") return B::empty_array;
        if (k == "empty_object") return B::empty_object;
        return B::default_;
    };
    spec->on_empty = kind_of_b(j.on_empty.kind, B::null_);
    spec->on_error = kind_of_b(j.on_error.kind, op == JsonExprSpec::Op::exists ? B::false_ : B::null_);
    // A DEFAULT: of no column, coerced to RETURNING's type (jsonb's when taken).
    auto deflt = [&](const JsonClause::Behavior& b, bool& as_json) -> Expected<SExpr> {
        if (b.def < 0) return SExpr{};
        const auto& ae = e.args()[size_t(b.def)];
        const auto leftmost = [](ExprRef x) { return leftmost_pos(x); };
        if (ae.kind() == EK::subquery || ae.kind() == EK::exists || (ae.kind() == EK::array && ae.query()) || ae.over()) {
            return sql_error_at("42804", "can only specify a constant, non-aggregate function, or operator expression for DEFAULT",
                                leftmost(ae));
        }
        LOGOS_TRY(auto d, expr(ae, s));
        if (d->get_kind() == BK::srf) return sql_error_at("42804", "DEFAULT expression must not return a set", leftmost(ae));
        if (has_subplan_or_agg(*d)) {
            return sql_error_at("42804", "can only specify a constant, non-aggregate function, or operator expression for DEFAULT",
                                leftmost(ae));
        }
        // PostgreSQL's: a Const, a FuncExpr or an OpExpr; a column, a parameter
        // or an ARRAY[...] alone is none (Q-R24).
        // (a cast of a non-constant is PostgreSQL's CoerceViaIO or RelabelType: neither)
        if (d->get_kind() == BK::column || d->get_kind() == BK::outer || d->get_kind() == BK::param || ae.kind() == EK::array
            || (d->get_kind() == BK::cast && has_column_ref(*d))) {
            return sql_error_at("42804", "can only specify a constant, non-aggregate function, or operator expression for DEFAULT",
                                leftmost(ae));
        }
        if (has_column_ref(*d)) return sql_error_at("42804", "DEFAULT expression must not contain column references", leftmost(ae));
        if (d->get_type().id == TypeId::jsonb && ret.id != TypeId::jsonb) {
            as_json = true;
            return d;
        }
        if (is_unknown(d)) return coerce_assign(d, ret, "");
        if (d->get_type().id == ret.id && (ret.mod < 0 || d->get_type().mod == ret.mod)) return d;
        const bool castable = is_string(ret.id) || is_string(d->get_type().id) || (is_numeric_category(d->get_type().id) && is_numeric_category(ret.id))
                              || datetime_castable(d->get_type().id, ret.id)
                              // json, jsonb: from each other and from strings (no cast from a number; Q-R24)
                              || ((ret.id == TypeId::json || ret.id == TypeId::jsonb) && (d->get_type().id == TypeId::json || d->get_type().id == TypeId::jsonb))
                              // int4 and boolean: explicit casts, as the behavior's (Q-R24)
                              || (d->get_type().id == TypeId::int4 && ret.id == TypeId::boolean)
                              || (d->get_type().id == TypeId::boolean && ret.id == TypeId::int4);
        if (!castable) {
            return Unexpected(with_position(
                sql_error_detail_hint("42846", std::format("cannot cast behavior expression of type {} to {}", tname(d->get_type()), type_name(SqlType{ret.id})),
                                      "", std::format("You will need to explicitly cast the expression to type {}.", type_name(SqlType{ret.id})))
                    .error(),
                ae.pos()));
        }
        if (d->get_kind() == BK::constant) {
            auto v = cast(d->get_val(), ret, pool_, is_string(ret.id));
            if (!v) return Unexpected(unplaced(std::move(v.error())));
            return constant(*v, ret);
        }
        auto c = mk(BK::cast, ret);
        c->set_flag(is_string(ret.id));
        c->set_args({d});
        set_key(*c);
        return c;
    };
    LOGOS_TRY(auto on_empty_def, deflt(j.on_empty, spec->empty_json));
    LOGOS_TRY(auto on_error_def, deflt(j.on_error, spec->error_json));
    spec->key = std::format("{}:{}:{}:{}:{}:{}:{}", int(spec->op), spec->wrapper, spec->omit_quotes, int(spec->on_empty), int(spec->on_error),
                            spec->empty_json, spec->error_json);
    for (const auto& n: spec->names) spec->key += ":" + n;
    spec->key += ":" + spec->column;
    auto r = mk(BK::json_expr, ret);
    r->set_args(std::move(args));
    r->set_lhs(on_empty_def);
    r->set_else(on_error_def);
    r->set_jspec(spec);
    set_key(*r);
    return r;
}

Expected<SExpr> Binder::is_json(ExprRef e, Scope& s)
{
    // transformJsonIsPredicate: text (a string's, bytea's as UTF8), json, jsonb.
    LOGOS_TRY(auto v, expr(e.args()[0], s));
    if (is_unknown(v) || (is_string(v->get_type().id) && v->get_type().id != TypeId::text)) {
        LOGOS_TRY(v, coerce(v, SqlType{TypeId::text}));
        if (v->get_type().id != TypeId::text) {
            auto c = mk(BK::cast, SqlType{TypeId::text});
            c->set_args({v});
            set_key(*c);
            v = c;
        }
    }
    else if (v->get_type().id == TypeId::bytea) {
        v = json_call_expr(JsonFn::from_bytes, SqlType{TypeId::text}, {v});
    }
    const TypeId t = v->get_type().id;
    if (t != TypeId::text && t != TypeId::json && t != TypeId::jsonb) {
        return sql_error_at("42804", std::format("cannot use type {} in IS JSON predicate", tname(v->get_type())), e.args()[0].pos());
    }
    const std::string k = e.json()->form;
    const int64_t kind = k == "scalar" ? 1 : k == "array" ? 2 : k == "object" ? 3 : 0;
    auto r = json_call_expr(JsonFn::is_json, SqlType{TypeId::boolean},
                            {v, constant(Value::of_int(TypeId::int4, kind), SqlType{TypeId::int4}), bool_const(e.json()->unique == 1)});
    if (e.negated()) return call(Fn::not_, SqlType{TypeId::boolean}, {r});
    return r;
}

Expected<std::vector<SExpr>> Binder::json_path_args(const std::string& name, std::vector<SExpr> args)
{
    auto nofn = [&](bool count) {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->get_type());
        if (count) {
            return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                         "No function of that name accepts the given number of arguments.", "");
        }
        return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                     "No function of that name accepts the given argument types.",
                                     "You might need to add explicit type casts.");
    };
    if (args.size() < 2 || args.size() > 4) return nofn(true);
    const TypeId want[] = {TypeId::jsonb, TypeId::jsonpath, TypeId::jsonb, TypeId::boolean};
    for (size_t i = 0; i < args.size(); i++) {
        if (!is_unknown(args[i]) && args[i]->get_type().id != want[i]) return nofn(false);
    }
    for (size_t i = 0; i < args.size(); i++) {
        LOGOS_TRY(args[i], coerce(args[i], SqlType{want[i]}));
    }
    if (args.size() < 3) {
        LOGOS_TRY(auto vars, coerce(constant(Value::of_text(TypeId::unknown, "{}"), SqlType{TypeId::unknown}), SqlType{TypeId::jsonb}));
        args.push_back(std::move(vars));
    }
    if (args.size() < 4) args.push_back(constant(Value::of_bool(false), SqlType{TypeId::boolean}));
    // The _tz functions' time zone usage (J3.3), not an argument of PostgreSQL's.
    args.push_back(constant(Value::of_bool(name.ends_with("_tz")), SqlType{TypeId::boolean}));
    return args;
}

Expected<SExpr> Binder::json_func(const std::string& name, std::vector<SExpr>& args, bool& found)
{
    // J2.3's constructors: any types.
    {
        const bool b = name.starts_with("jsonb") || name == "to_jsonb";
        const SqlType rt{b ? TypeId::jsonb : TypeId::json};
        const bool json_name = name.starts_with("json");
        const std::string_view base = json_name ? std::string_view(name).substr(b ? 5 : 4) : std::string_view();
        auto none = [&](bool count) {
            std::string r = name + "(";
            for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->get_type());
            if (count) {
                return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                             "No function of that name accepts the given number of arguments.", "");
            }
            return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                         "No function of that name accepts the given argument types.",
                                         "You might need to add explicit type casts.");
        };
        auto mod_of = [&](const SExpr& e) { return constant(Value::of_int(TypeId::int4, e->get_type().mod), SqlType{TypeId::int4}); };
        if (name == "to_json" || name == "to_jsonb") {
            found = true;
            if (args.size() != 1) return none(true);
            LOGOS_TRY(auto v, json_value_arg(args[0]));
            return json_call_expr(JsonFn::to_json, rt, {v->get_args()[1], v->get_args()[2]});
        }
        if (name == "json_populate_record" || name == "jsonb_populate_record") {
            // PB1: a record of the base's type (its fields' keys).
            found = true;
            if (args.size() != 2) return none(true);
            if (is_unknown(args[0])) return sql_error("42804", "could not determine polymorphic type because input has type unknown");
            if (args[0]->get_type().id != TypeId::record) return sql_error("22023", std::format("first argument of {} must be a row type", name));
            if (record_shape_fields(args[0]->get_type().mod).empty()) return no_row_type(name);
            const SqlType jt{b ? TypeId::jsonb : TypeId::json};
            if (!(is_unknown(args[1]) || args[1]->get_type().id == jt.id)) return none(false);
            LOGOS_TRY(args[1], coerce(args[1], jt));
            return json_call_expr(JsonFn::populate_record, args[0]->get_type(), {args[0], args[1]});
        }
        if (name == "json_to_record" || name == "jsonb_to_record" || name == "json_to_recordset" || name == "jsonb_to_recordset") {
            // PB1: a record of no known shape (a FROM's column definition list says it).
            found = true;
            return sql_error("0A000", "function returning record called in context that cannot accept type record");
        }
        if (name == "row_to_json" || name == "array_to_json") {
            found = true;
            if (args.empty() || args.size() > 2) return none(true);
            const TypeId want = name == "row_to_json" ? TypeId::record : TypeId::array;
            if (args[0]->get_type().id != want) return none(false);
            SExpr pretty = constant(Value::of_bool(false), SqlType{TypeId::boolean});
            if (args.size() == 2) {
                if (!(is_unknown(args[1]) || args[1]->get_type().id == TypeId::boolean)) return none(false);
                LOGOS_TRY(pretty, coerce(args[1], SqlType{TypeId::boolean}));
            }
            return json_call_expr(JsonFn::row_to_json, SqlType{TypeId::json}, {args[0], mod_of(args[0]), pretty});
        }
        if (json_name && (base == "_build_object" || base == "_build_array")) {
            found = true;
            const bool obj = base == "_build_object";
            if (obj && args.size() % 2) {
                return sql_error_detail_hint("22023", "argument list must have even number of elements", "",
                                             std::format("The arguments of {}() must consist of alternating keys and values.", name));
            }
            std::vector<SExpr> xs;
            for (size_t i = 0; i < args.size(); i++) {
                if (obj && i % 2 == 0) {
                    LOGOS_TRY(auto k, json_key_arg(args[i]));
                    xs.push_back(std::move(k));
                }
                else {
                    LOGOS_TRY(auto v, json_value_arg(args[i]));
                    xs.push_back(std::move(v));
                }
            }
            return json_call_expr(obj ? JsonFn::build_object : JsonFn::build_array, rt, std::move(xs));
        }
        if (json_name && base == "_object") {
            found = true;
            if (args.empty() || args.size() > 2) return none(true);
            for (auto& a: args) {
                if (!(is_unknown(a) || (a->get_type().id == TypeId::array && is_string(a->get_type().elem)))) return none(false);
                LOGOS_TRY(a, coerce(a, SqlType::array_of(SqlType{TypeId::text})));
            }
            return json_call_expr(JsonFn::object, rt, args);
        }
    }
    // The arguments after the first: `req` then `opt` (defaults: def()); a letter
    // each: 't' text, 'i' int4, 'a' text[], 'j' jsonb, 'b' boolean, 'v' VARIADIC
    // text (a text[] of the rest).
    struct F {
        std::string_view name;
        JsonFn fn;
        std::string_view req, opt;
        bool jsonb;
    };
    static const F fs[] = {
        {"json_typeof", JsonFn::typeof_, "", "", false}, {"jsonb_typeof", JsonFn::typeof_, "", "", true},
        {"json_array_length", JsonFn::array_length, "", "", false}, {"jsonb_array_length", JsonFn::array_length, "", "", true},
        {"json_extract_path", JsonFn::path, "v", "", false}, {"jsonb_extract_path", JsonFn::path, "v", "", true},
        {"json_extract_path_text", JsonFn::path_text, "v", "", false}, {"jsonb_extract_path_text", JsonFn::path_text, "v", "", true},
        {"json_object_field", JsonFn::field, "t", "", false}, {"jsonb_object_field", JsonFn::field, "t", "", true},
        {"json_object_field_text", JsonFn::field_text, "t", "", false}, {"jsonb_object_field_text", JsonFn::field_text, "t", "", true},
        {"json_array_element", JsonFn::element, "i", "", false}, {"jsonb_array_element", JsonFn::element, "i", "", true},
        {"json_array_element_text", JsonFn::element_text, "i", "", false},
        {"jsonb_array_element_text", JsonFn::element_text, "i", "", true},
        {"jsonb_contains", JsonFn::contains, "j", "", true}, {"jsonb_contained", JsonFn::contained, "j", "", true},
        {"jsonb_exists", JsonFn::exists, "t", "", true}, {"jsonb_exists_any", JsonFn::exists_any, "a", "", true},
        {"jsonb_exists_all", JsonFn::exists_all, "a", "", true}, {"jsonb_concat", JsonFn::concat, "j", "", true},
        {"jsonb_delete_path", JsonFn::delete_path, "a", "", true},
        {"jsonb_set", JsonFn::set, "aj", "b", true}, {"jsonb_set_lax", JsonFn::set_lax, "aj", "bt", true},
        {"jsonb_insert", JsonFn::insert, "aj", "b", true},
        {"json_strip_nulls", JsonFn::strip_nulls, "", "b", false}, {"jsonb_strip_nulls", JsonFn::strip_nulls, "", "b", true},
        {"jsonb_pretty", JsonFn::pretty, "", "", true},
        // jsonb_delete(jsonb, text | int | VARIADIC text[]): resolved below
        {"jsonb_delete", JsonFn::delete_key, "t", "", true},
    };
    {
        // jsonb_path_exists, _match, _query_array, _query_first and their _tz (no
        // datetime methods yet: the same).
        std::string_view base = name;
        if (base.ends_with("_tz")) base.remove_suffix(3);
        const std::pair<std::string_view, JsonFn> paths[] = {{"jsonb_path_exists", JsonFn::path_exists},
                                                             {"jsonb_path_match", JsonFn::path_match},
                                                             {"jsonb_path_query_array", JsonFn::path_query_array},
                                                             {"jsonb_path_query_first", JsonFn::path_query_first}};
        for (const auto& [n, pf]: paths) {
            if (n != base) continue;
            found = true;
            LOGOS_TRY(auto xs, json_path_args(name, args));
            const SqlType rt{pf == JsonFn::path_exists || pf == JsonFn::path_match ? TypeId::boolean : TypeId::jsonb};
            return json_call_expr(pf, rt, std::move(xs));
        }
    }
    const F* f = nullptr;
    for (const auto& x: fs) {
        if (x.name == name) f = &x;
    }
    found = f != nullptr;
    if (!f) return SExpr{};
    // PostgreSQL 19's: DETAIL tells a wrong count from wrong types.
    auto nofn_of = [&](bool count) {
        std::string r = name + "(";
        for (size_t i = 0; i < args.size(); i++) r += (i ? ", " : "") + tname(args[i]->get_type());
        if (count) {
            return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                         "No function of that name accepts the given number of arguments.", "");
        }
        return sql_error_detail_hint("42883", std::format("function {}) does not exist", r),
                                     "No function of that name accepts the given argument types.",
                                     "You might need to add explicit type casts.");
    };
    auto nofn = [&] { return nofn_of(false); };
    const SqlType jt{f->jsonb ? TypeId::jsonb : TypeId::json};
    const SqlType text{TypeId::text};
    if (args.empty()) return nofn_of(true);
    JsonFn fn = f->fn;
    std::string_view req = f->req;
    if (fn == JsonFn::delete_key) {
        // PostgreSQL's overloads: an integer an index, a text[] keys, texts VARIADIC.
        if (args.size() == 2 && (args[1]->get_type().id == TypeId::int2 || args[1]->get_type().id == TypeId::int4)) {
            fn = JsonFn::delete_index;
            req = "i";
        }
        else if (args.size() > 2) {
            fn = JsonFn::delete_keys;
            req = "v";
        }
    }
    const bool variadic = req == "v";
    if (variadic ? args.size() < 2 : (args.size() < 1 + req.size() || args.size() > 1 + req.size() + f->opt.size())) {
        return nofn_of(true);
    }
    if (!is_unknown(args[0]) && args[0]->get_type().id != jt.id) return nofn();
    LOGOS_TRY(args[0], coerce(args[0], jt));
    std::vector<SExpr> xs{args[0]};
    auto arg = [&](char k, SExpr e) -> Expected<SExpr> {
        const TypeId t = e->get_type().id;
        const bool u = is_unknown(e);
        switch (k) {
            case 't':
                if (!(is_string(t) || u)) return nofn();
                return coerce(e, text);
            case 'i':
                if (!(t == TypeId::int2 || t == TypeId::int4 || u)) return nofn();
                return coerce(e, SqlType{TypeId::int4});
            case 'a':
                if (!(u || (t == TypeId::array && is_string(e->get_type().elem)))) return nofn();
                return coerce(e, SqlType::array_of(text));
            case 'j':
                if (!(u || t == TypeId::jsonb)) return nofn();
                return coerce(e, SqlType{TypeId::jsonb});
            case 'b':
                if (!(u || t == TypeId::boolean)) return nofn();
                return coerce(e, SqlType{TypeId::boolean});
        }
        return nofn();
    };
    if (variadic) {
        std::vector<SExpr> rest;
        for (size_t i = 1; i < args.size(); i++) {
            LOGOS_TRY(auto e, arg('t', args[i]));
            rest.push_back(std::move(e));
        }
        xs.push_back(call(Fn::array_ctor, SqlType::array_of(text), std::move(rest)));
    }
    else {
        for (size_t i = 1; i < args.size(); i++) {
            const char k = i - 1 < req.size() ? req[i - 1] : f->opt[i - 1 - req.size()];
            LOGOS_TRY(auto e, arg(k, args[i]));
            xs.push_back(std::move(e));
        }
        // The optional arguments' defaults, PostgreSQL's.
        for (size_t i = args.size() - 1 - req.size(); i < f->opt.size(); i++) {
            if (f->opt[i] == 'b') {
                const bool d = fn == JsonFn::set || fn == JsonFn::set_lax;   // create_if_missing
                xs.push_back(constant(Value::of_bool(d), SqlType{TypeId::boolean}));
            }
            else {
                xs.push_back(constant(Value::of_text(TypeId::text, "use_json_null"), text));
            }
        }
    }
    return json_call_expr(fn, json_result(fn, jt), std::move(xs));
}
}   // namespace memoria::sql

