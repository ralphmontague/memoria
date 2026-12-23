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

// The binder (docs/sql-architecture-design.md, M1): keys, remapping and slots; coercion.

#include "internal.hpp"

namespace memoria::sql {

// ---- keys, remapping, slots

namespace {
// An integer's decimal digits appended (set_key's; std::format's cost several hundred
// instructions a field, and a prepare keys every node the binder makes).
void put_int(std::string& k, int64_t v)
{
    char buf[24];
    k.append(buf, std::to_chars(buf, buf + sizeof buf, v).ptr);
}
}   // namespace

// The node's key: its kind, type, payload, flags, collations and its operands' keys, as
// text (equal keys, equal nodes).
void set_key(BExpr& e)
{
    size_t n = 32;
    for (const auto& a: e.args) n += (a ? a->key.size() : 1) + 1;
    if (e.lhs) n += e.lhs->key.size() + 1;
    for (const auto& a: e.items) n += a->key.size() + 1;
    if (e.else_) n += e.else_->key.size() + 1;
    std::string k;
    k.reserve(n);
    put_int(k, int(e.kind));
    k += ':';
    put_int(k, int(e.type.id));
    k += ':';
    put_int(k, int(e.type.elem));
    k += ':';
    auto tagged = [&](char tag, int64_t v) {
        k += tag;
        put_int(k, v);
    };
    switch (e.kind) {
        case BK::constant: {
            auto t = format(e.val);
            if (t) {
                k += '\'';
                k += *t;
                k += '\'';
            }
            else {
                k += "null";
            }
            break;
        }
        case BK::column: tagged('$', e.index); break;
        case BK::outer: tagged('o', e.index); break;
        case BK::param: tagged('p', e.index); break;
        case BK::agg: tagged('a', e.index); break;
        case BK::window: tagged('w', e.index); break;
        case BK::srf: tagged('r', e.index); break;
        case BK::json_expr:
            k += 'j';
            k += e.jspec->key;
            break;
        case BK::call: tagged('f', int(e.fn)); break;
        case BK::any_array:
            tagged('f', int(e.fn));
            tagged('m', e.index);
            break;
        case BK::exists: case BK::scalar_sub: case BK::in_sub: case BK::array_sub:
            k += std::format("s{}", static_cast<const void*>(e.sub.get()));
            break;
        default: break;
    }
    if (e.negated) k += '!';
    if (e.flag) k += '#';
    put_int(k, e.type.mod);
    k += '(';
    if (e.coll || e.type.coll) {   // G15
        tagged('c', e.coll);
        tagged('.', e.type.coll);
    }
    for (const auto& a: e.args) {
        if (a) k += a->key;
        else k += '_';
        k += ',';
    }
    if (e.lhs) {
        k += 'l';
        k += e.lhs->key;
    }
    for (const auto& a: e.items) {
        k += 'i';
        k += a->key;
    }
    if (e.else_) {
        k += 'e';
        k += e.else_->key;
    }
    k += ')';
    e.key = std::move(k);
}

BExprP remap(const BExprP& e, const std::vector<int>& map)
{
    if (!e) {
        return e;
    }
    auto c = std::make_shared<BExpr>(*e);
    if (c->kind == BK::column) {
        c->index = map[size_t(c->index)];
    }
    for (size_t i = 0; i < row_args(*c); i++) c->args[i] = remap(c->args[i], map);
    c->lhs = remap(c->lhs, map);
    for (auto& a: c->items) a = remap(a, map);
    c->else_ = remap(c->else_, map);
    set_key(*c);
    return c;
}

void slots_of(const BExpr& e, std::vector<int>& out)
{
    if (e.kind == BK::column) {
        out.push_back(e.index);
    }
    for (size_t i = 0; i < row_args(e); i++) {
        if (e.args[i]) slots_of(*e.args[i], out);
    }
    if (e.lhs) slots_of(*e.lhs, out);
    for (const auto& a: e.items) slots_of(*a, out);
    if (e.else_) slots_of(*e.else_, out);
}

// ---- coercion

// H-R8: an array subscript as transformContainerSubscripts' (int4 by an
// assignment coercion: numeric rounded, an unknown literal read, a bigint
// narrowed at the run).
Expected<BExprP> Binder::subscript_int(BExprP i)
{
    if (is_unknown(i) || is_integer(i->type.id)) return coerce(i, SqlType{TypeId::int4});
    if (i->type.id == TypeId::numeric || i->type.id == TypeId::float4 || i->type.id == TypeId::float8) {
        return coerce_assign(i, SqlType{TypeId::int4}, std::string{});
    }
    return sql_error("42804", std::format("array subscript must have type integer, not type {}", tname(i->type)));
}

// N-R2: tsqueryin's NOTICE for a literal of no lexemes, at the literal (the
// statement's parse analysis: its next run gives it).
void Binder::empty_tsquery_notice(const Value& v, std::string_view text, uint32_t pos)
{
    if (!st_.catalog().bind_notices || view_depth_ || v.null) return;
    if (auto out = tsearch::query_out(v.s); !out || !out->empty()) return;
    st_.catalog().bind_notices->push_back(Notice{"NOTICE", "00000", std::format("text-search query doesn't contain lexemes: \"{}\"", text), {}, {}, {}, pos ? int(pos) + 1 : 0});   // 1-based, as an error's after its run
}

Expected<BExprP> Binder::coerce(BExprP e, SqlType to)
{
    if (!resolutions) [[likely]] return coerce_body(std::move(e), to);
    // M3 Q7: the node of what is coerced records the type it is coerced to.
    const BExpr* in = e.get();
    auto r = coerce_body(std::move(e), to);
    if (r && *r && r->get() != in) {
        if (auto it = rec_src_.find(in); it != rec_src_.end()) {
            const void* x = it->second.first;
            resolutions->coerced[x] = (*r)->type;
            rec_src_[r->get()] = {x, *r};
        }
    }
    return r;
}

Expected<BExprP> Binder::coerce_body(BExprP e, SqlType to)
{
    if (to.id == TypeId::unknown || (e->type.id == to.id && e->type.elem == to.elem && (to.mod < 0 || e->type.mod == to.mod) &&
                                     e->type.is_vector() == to.is_vector())) {
        return e;
    }
    if (e->kind == BK::constant && e->type.id == TypeId::unknown) {
        if (e->val.null) {
            return constant(Value::null_of(to.id), to);
        }
        if (is_reg(to.id)) {
            // A name: looked up where the statement runs (H-R5: its schema's
            // USAGE asked now, at the literal).
            if (to.id == TypeId::regclass) need_literal_schema(*e);
            // H-R7: a name of nothing refused now, at the literal (PostgreSQL's
            // regclassin at parse analysis), wherever the literal is (a call's
            // argument's had no position).
            // FTS2: regconfig's and regdictionary's too.
            if ((to.id == TypeId::regclass || to.id == TypeId::regconfig || to.id == TypeId::regdictionary) && !view_depth_) {
                if (auto it = literal_pos_.find(e.get()); it != literal_pos_.end()) {
                    std::vector<Value> none;
                    Ctx c{&st_, pool_, none, {}, {}, {}};
                    auto v = reg_in(Value::of_text(TypeId::text, e->val.s), to.id, c);
                    if (!v) return Unexpected(with_position(std::move(v.error()), it->second.second));
                }
            }
            if (to.id == TypeId::regconfig || to.id == TypeId::regdictionary) {
                // FTS4: a constant, as PostgreSQL's literal (its input function run at
                // parse analysis): to_tsvector('english', body) an index's expression
                // (immutable). The objects are built in.
                std::vector<Value> none;
                Ctx c{&st_, pool_, none, {}, {}, {}};
                if (auto v = reg_in(Value::of_text(TypeId::text, e->val.s), to.id, c)) return constant(*v, to);
            }
            return call(Fn::reg_in, to, {constant(Value::of_text(TypeId::text, e->val.s), SqlType{TypeId::text})});
        }
        auto v = parse_value(e->val.s, to, pool_);
        if (!v) [[unlikely]] {
            // PostgreSQL's position: the literal's (S1).
            if (auto it = literal_pos_.find(e.get()); it != literal_pos_.end() && !view_depth_) {
                return Unexpected(with_position(std::move(v.error()), it->second.second));
            }
            return Unexpected(std::move(v.error()));
        }
        if (to.id == TypeId::tsquery) [[unlikely]] {
            const auto it = literal_pos_.find(e.get());
            empty_tsquery_notice(*v, e->val.s, it != literal_pos_.end() ? uint32_t(it->second.second) : 0);
        }
        return constant(*v, to);
    }
    if (is_reg(to.id) && (e->type.id == TypeId::oid || is_integer(e->type.id) || is_reg(e->type.id))) {
        // oid, an integer or another reg type to a reg type: implicit in
        // pg_cast (UNION's regclass and oid); resolved where it runs, as a CAST.
        return call(Fn::reg_in, to, {e});
    }
    if (e->kind == BK::param && e->type.id == TypeId::unknown) {
        params_[size_t(e->index)] = to;
        auto c = std::make_shared<BExpr>(*e);
        c->type = to;
        set_key(*c);
        return c;
    }
    if (e->kind == BK::constant) {
        LOGOS_TRY(auto v, cast(e->val, to, pool_));
        auto k = constant(v, to);
        if (e->coll_set && collatable(to) && collatable(e->type)) {
            // G15: a COLLATE's constant cast: its collation kept, explicit.
            auto c = std::make_shared<BExpr>(*k);
            c->type.coll = e->type.coll;
            c->coll_how = e->coll_how;
            c->coll_set = true;
            c->coll_pos = e->coll_pos;
            set_key(*c);
            return c;
        }
        return k;
    }
    auto c = mk(BK::cast, to);
    c->args.push_back(std::move(e));
    // G15: a string's cast to a string keeps its collation and strength
    // (PostgreSQL's RelabelType, text(name), text(bpchar)).
    if (collatable(to) && collatable(c->args[0]->type)) derive_coll(*c);
    set_key(*c);
    return c;
}

Expected<BExprP> Binder::coerce_assign(BExprP e, SqlType to, const std::string& col, bool is_default)
{
    // PostgreSQL's assignment casts of dates and times (pg_cast, 'a' and 'i'):
    // a date to a timestamp, a timestamp of either kind to the other, to a
    // date or to a time.
    auto assignable = [](TypeId from, TypeId to) {
        const bool stamp_from = from == TypeId::timestamp || from == TypeId::timestamptz;
        const bool stamp_to = to == TypeId::timestamp || to == TypeId::timestamptz;
        const bool temporal = (from == TypeId::date && stamp_to) ||
                              (stamp_from && (stamp_to || to == TypeId::date || to == TypeId::time));
        return from == TypeId::unknown || from == to || (is_numeric_category(from) && is_numeric_category(to))
               || is_string(to) || (is_string(from) && is_string(to)) || temporal
               || (is_integer(from) && to == TypeId::oid) || (from == TypeId::oid && is_integer(to))
               || (is_bitstring(from) && is_bitstring(to));   // PB3
    };
    const TypeId from = e->type.id;
    // An array's: its elements' (array_coerce's; text[] to int[] none, as a
    // bytea[] parameter to tsvector[]).
    const bool ok = from == TypeId::array && to.id == TypeId::array ? assignable(e->type.elem, to.elem)
                                                                    : assignable(from, to.id);
    if (!ok) {
        // PostgreSQL's words and hint (Q-R30: a default's said "expression").
        return sql_error_detail_hint("42804", std::format("column \"{}\" is of type {} but {}expression is of type {}", col,
                                                          tname(unmodified(to)), is_default ? "default " : "", tname(e->type)),
                                     "", "You will need to rewrite or cast the expression.");
    }
    if (is_default && e->kind == BK::constant && e->type.id != TypeId::unknown && e->type.id != to.id) {
        auto c = mk(BK::cast, to);
        c->args.push_back(std::move(e));
        set_key(*c);
        return c;
    }
    if (e->kind == BK::constant && e->type.id != TypeId::unknown) {
        LOGOS_TRY(auto v, cast(e->val, to, pool_, true));
        return constant(v, to);
    }
    if (e->kind == BK::constant || (e->kind == BK::param && e->type.id == TypeId::unknown)) {
        // An untyped literal or parameter: the type's input, then the
        // assignment's length check. A parameter of a declared type (a
        // protocol's Parse) is converted by assignment as any expression.
        LOGOS_TRY(auto c, coerce(e, unmodified(to)));   // an array's elements' type kept
        if (c->kind == BK::constant && to.mod >= 0) {
            LOGOS_TRY(auto v, cast(c->val, to, pool_, true));
            return constant(v, to);
        }
        if (c->kind == BK::param && to.mod >= 0) {
            auto x = mk(BK::cast, to);
            x->flag = true;
            x->args.push_back(c);
            set_key(*x);
            return x;
        }
        return c;
    }
    if (e->type == to) {
        return e;
    }
    auto c = mk(BK::cast, to);
    c->flag = true;   // assignment
    c->args.push_back(std::move(e));
    set_key(*c);
    return c;
}

Expected<BExprP> Binder::boolean(BExprP e, std::string_view ctx, ast::Pos pos)
{
    if (e->type.id == TypeId::boolean) {
        return e;
    }
    if (is_unknown(e)) {
        return coerce(e, SqlType{TypeId::boolean});
    }
    auto msg = std::format("argument of {} must be type boolean, not type {}", ctx, tname(e->type));
    if (pos != ~ast::Pos{0}) return sql_error_at("42804", std::move(msg), pos);
    return sql_error("42804", std::move(msg));
}

// The common type of a list (CASE, COALESCE, IN, VALUES, UNION): PostgreSQL's
// select_common_type: unknowns become the others' type, or text.
Expected<std::vector<BExprP>> Binder::unify(std::vector<BExprP> es, std::string_view ctx, std::span<const uint32_t> pos)
{
    auto at = [&](size_t i, Unexpected u) -> Unexpected {
        if (i < pos.size() && pos[i]) return Unexpected(with_position(std::move(u.error()), pos[i]));
        return u;
    };
    SqlType t{TypeId::unknown};
    for (size_t ei = 0; ei < es.size(); ei++) {
        const auto& e = es[ei];
        if (is_unknown(e)) {
            continue;
        }
        if (t.id == TypeId::unknown) {
            t = e->type;
            continue;
        }
        auto c = result_common_type(t, e->type);
        if (!c && (t.id == TypeId::json || t.id == TypeId::jsonb) && (e->type.id == TypeId::json || e->type.id == TypeId::jsonb)) {
            // One category (PostgreSQL's U): the first type kept, the other's
            // coercion fails (Q-R23).
            return at(ei, sql_error("42846", std::format("{} could not convert type {} to {}", ctx == "CASE" ? std::string_view("CASE/WHEN") : ctx,
                                                         tname(e->type), tname(t))));
        }
        if (!c) {
            return at(ei, sql_error("42804", std::format("{} types {} and {} cannot be matched", ctx, tname(t), tname(e->type))));
        }
        if (c->id != t.id || t.mod != e->type.mod || c->elem != t.elem) {
            t = SqlType{c->id, c->id == t.id && t.mod == e->type.mod ? t.mod : -1, c->elem};
        }
    }
    if (t.id == TypeId::unknown) {
        t = SqlType{TypeId::text};
    }
    else if (t.mod >= 0 && unmodified(t).mod < 0 && std::ranges::any_of(es, [](const BExprP& e) { return is_unknown(e); })) {
        // PostgreSQL's select_common_typmod: a typmod only when every input
        // has it, an untyped literal has none (Q-R14: `coalesce(null::
        // varchar(1), 'abc')` was 'a').
        t.mod = -1;
    }
    for (auto& e: es) {
        LOGOS_TRY(e, coerce(e, t));
    }
    return es;
}

// R1 (docs/sql-fts-extensions-design.md): a pg_trgm function's name (bare or
// in the extension's schema) while the extension is on: its Fn and kind (0 no
// arguments, 1 one, 2 two giving float4, 3 two giving boolean); else Fn::none.
std::optional<std::pair<Fn, int>> Binder::trgm_function(std::string_view name) const
{
    static constexpr std::pair<std::string_view, std::pair<Fn, int>> Functions[] = {
        {"similarity", {Fn::trgm_similarity, 2}},
        {"word_similarity", {Fn::trgm_word_similarity, 2}},
        {"strict_word_similarity", {Fn::trgm_strict_word_similarity, 2}},
        {"similarity_dist", {Fn::trgm_similarity_dist, 2}},
        {"similarity_op", {Fn::trgm_similarity_op, 3}},
        {"word_similarity_op", {Fn::trgm_word_similarity_op, 3}},
        {"word_similarity_commutator_op", {Fn::trgm_word_similarity_commutator_op, 3}},
        {"word_similarity_dist_op", {Fn::trgm_word_similarity_dist_op, 2}},
        {"word_similarity_dist_commutator_op", {Fn::trgm_word_similarity_dist_commutator_op, 2}},
        {"strict_word_similarity_op", {Fn::trgm_strict_word_similarity_op, 3}},
        {"strict_word_similarity_commutator_op", {Fn::trgm_strict_word_similarity_commutator_op, 3}},
        {"strict_word_similarity_dist_op", {Fn::trgm_strict_word_similarity_dist_op, 2}},
        {"strict_word_similarity_dist_commutator_op", {Fn::trgm_strict_word_similarity_dist_commutator_op, 2}},
        {"show_limit", {Fn::trgm_show_limit, 0}},
        {"set_limit", {Fn::trgm_set_limit, 1}},
        {"show_trgm", {Fn::trgm_show, 1}},
    };
    std::string_view bare = name;
    std::string_view schema;
    if (const auto dot = name.find('.'); dot != std::string_view::npos) {
        schema = name.substr(0, dot);
        bare = name.substr(dot + 1);
    }
    for (const auto& [n, f]: Functions) {
        if (n != bare) continue;
        auto x = st_.catalog().extension("pg_trgm");
        if (!x) return std::nullopt;
        if (!schema.empty() ? st_.catalog().schema_name(x->schema) != schema : !trgm_on_path(x->schema)) return std::nullopt;
        if (used_exts) {
            const std::string_view args = f.second == 0 ? "" : f.first == Fn::trgm_set_limit ? "real" : f.second == 1 ? "text" : "text,text";
            used_exts->push_back(std::format("function {}({})", n, args));
        }
        return f;
    }
    return std::nullopt;
}

bool Binder::trgm_on_path(uint64_t schema) const
{
    return std::ranges::contains(st_.catalog().function_schema_oids(), schema);
}

// R1: pg_trgm's operators on text while the extension is on: their functions.
std::optional<Fn> Binder::trgm_operator(std::string_view op) const
{
    static constexpr std::pair<std::string_view, Fn> Operators[] = {
        {"%", Fn::trgm_similarity_op},
        {"<%", Fn::trgm_word_similarity_op},
        {"%>", Fn::trgm_word_similarity_commutator_op},
        {"<<%", Fn::trgm_strict_word_similarity_op},
        {"%>>", Fn::trgm_strict_word_similarity_commutator_op},
        {"<->", Fn::trgm_similarity_dist},
        {"<<->", Fn::trgm_word_similarity_dist_op},
        {"<->>", Fn::trgm_word_similarity_dist_commutator_op},
        {"<<<->", Fn::trgm_strict_word_similarity_dist_op},
        {"<->>>", Fn::trgm_strict_word_similarity_dist_commutator_op},
    };
    // OPERATOR(schema.op): the extension's schema; else by the search path.
    std::string_view bare = op, schema;
    if (const auto dot = op.rfind('.'); dot != std::string_view::npos) {
        schema = op.substr(0, dot);
        bare = op.substr(dot + 1);
    }
    for (const auto& [o, f]: Operators) {
        if (o != bare) continue;
        auto x = st_.catalog().extension("pg_trgm");
        if (!x) return std::nullopt;
        if (!schema.empty() ? st_.catalog().schema_name(x->schema) != schema : !trgm_on_path(x->schema)) return std::nullopt;
        if (used_exts) used_exts->push_back(std::format("operator {}(text,text)", o));
        return f;
    }
    return std::nullopt;
}
}   // namespace memoria::sql

