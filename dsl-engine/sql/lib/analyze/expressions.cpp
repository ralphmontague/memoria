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

// The binder (docs/sql-architecture-design.md, M1): expressions.

#include "internal.hpp"

namespace memoria::sql {

Expected<BExprP> Binder::expr(ExprRef e, Scope& s)
{
    if (stack_too_deep()) [[unlikely]] return stack_depth_error();
    auto r = expr_body(e, s);
    if (r && *r) {
        // G15: its collation from its inputs'; explicit ones that differ fail.
        if (derive_coll(**r)) set_key(**r);
        if (!(*r)->coll_pos && (*r)->coll_how != CollConflict) (*r)->coll_pos = e.pos();   // where it comes from
        if ((*r)->coll_how == CollClash) [[unlikely]] {
            return Unexpected(with_position(sql_error("42P21", std::format("collation mismatch between explicit collations \"{}\" and \"{}\"",
                                                                            collation_desc((*r)->coll_a).name,
                                                                            collation_desc((*r)->coll_b).name)).error(),
                                            (*r)->coll_pos2 ? (*r)->coll_pos2 : e.pos()));
        }
    }
    if (origin_pos && r && *r && e.pos()) [[unlikely]] origin_pos->try_emplace(r->get(), uint32_t(e.pos()));   // S6
    if (resolutions && r && *r) [[unlikely]] {   // M3 Q7: its type, and its node for coerce
        resolutions->types[&e.ast()] = (*r)->type;
        rec_src_[r->get()] = {&e.ast(), *r};
    }
    if (r && e.kind() == EK::literal && e.lit() == Lit::string && e.pos()) {
        literal_pos_[r->get()] = {*r, e.pos()};   // an untyped literal's input error points at it
    }
    if (!r && e.pos() && !view_depth_) [[unlikely]] {
        return Unexpected(with_position(std::move(r.error()), e.pos()));
    }
    return r;
}

Expected<BExprP> Binder::expr_body(ExprRef e, Scope& s)
{
    switch (e.kind()) {
        case EK::default_: return sql_error("42601", "DEFAULT is not allowed in this context");
        case EK::json_ctor: return json_ctor(e, s);
        case EK::is_json: return is_json(e, s);
        case EK::literal: {
            switch (e.lit()) {
                case Lit::null: return constant(Value::null_of(TypeId::unknown), SqlType{});
                case Lit::boolean: return constant(Value::of_bool(e.text() == "true"), SqlType{TypeId::boolean});
                case Lit::string: {
                    Value v = Value::of_text(TypeId::unknown, pool_.keep(std::string(e.text())));
                    return constant(v, SqlType{});
                }
                case Lit::integer: {
                    // process_integer_literal's: int4, int8, else numeric
                    // (0x, 0o, 0b and underscores as numeric_in reads them).
                    std::string digits;
                    int base = 10;
                    std::string_view t = e.text();
                    if (!t.empty() && t[0] == '-') {
                        digits.push_back('-');
                        t.remove_prefix(1);
                    }
                    if (t.size() > 2 && t[0] == '0' && std::strchr("xXoObB", t[1])) {
                        base = (t[1] == 'x' || t[1] == 'X') ? 16 : (t[1] == 'o' || t[1] == 'O') ? 8 : 2;
                        t.remove_prefix(2);
                    }
                    for (char c: t) {
                        if (c != '_') digits.push_back(c);
                    }
                    errno = 0;
                    char* end{};
                    const long long x = std::strtoll(digits.c_str(), &end, base);
                    if (errno == 0 && *end == 0) {
                        if (x >= std::numeric_limits<int32_t>::min() && x <= std::numeric_limits<int32_t>::max()) {
                            return constant(Value::of_int(TypeId::int4, x), SqlType{TypeId::int4});
                        }
                        return constant(Value::of_int(TypeId::int8, x), SqlType{TypeId::int8});
                    }
                    [[fallthrough]];
                }
                case Lit::decimal: {
                    // PostgreSQL's: a numeric of its digits, however many
                    // (docs/sql-numeric-design.md).
                    LOGOS_TRY(auto n, Numeric::parse(e.text(), pool_));
                    return constant(Value::of_numeric(n), SqlType{TypeId::numeric});
                }
                case Lit::bitstr: {
                    // PB3: a bit string constant: bit of its length (typmod -1).
                    auto v = parse_value(e.text(), SqlType{TypeId::bit}, pool_);
                    if (!v) return Unexpected(with_position(std::move(v.error()), uint32_t(e.pos())));
                    return constant(*v, SqlType{TypeId::bit});
                }
            }
            break;
        }
        case EK::column: return column(e, s);
        case EK::param: {
            const size_t i = size_t(e.param() - 1);
            // A function body's: its parameters only (docs/sql-functions-design.md).
            if (st_.catalog().param_scope && i >= st_.catalog().param_scope->names.size()) {
                return sql_error_at("42P02", std::format("there is no parameter ${}", e.param()), uint32_t(e.pos()));
            }
            if (params_.size() <= i) {
                params_.resize(i + 1);
            }
            auto p = mk(BK::param, params_[i]);
            p->index = int(i);
            set_key(*p);
            return p;
        }
        case EK::unary: {
            LOGOS_TRY(auto a, expr(e.args()[0], s));
            if (e.op() == "not") {
                LOGOS_TRY(a, boolean(a, "NOT"));
                return call(Fn::not_, SqlType{TypeId::boolean}, {a});
            }
            if (e.op() == "~") {
                if (is_bitstring(a->type.id)) return bit_call_expr(varbit::Op::not_, {a});   // PB3: bitnot
                if (is_unknown(a)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::int4}));
                }
                if (!is_integer(a->type.id)) {
                    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op(), tname(a->type)), NoOperatorDetail, NoOperatorHint);
                }
                const SqlType ta = a->type;
                return call(Fn::bit_not, ta, {a});
            }
            if (e.op() == "!!") {
                // FTS1: tsquery_not
                if (is_unknown(a)) {
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::tsquery}));
                }
                const int sig = tsearch::operator_signature("!!", a->type.id, TypeId::unknown);
                if (sig < 0) {
                    return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op(), tname(a->type)), NoOperatorDetail, NoOperatorHint);
                }
                return ts_call_expr(sig, {a});
            }
            if (e.op() != "-" && e.op() != "+") {
                return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op(), tname(a->type)), NoOperatorDetail, NoOperatorHint);
            }
            if (is_unknown(a)) {
                LOGOS_TRY(a, coerce(a, SqlType{TypeId::numeric}));
            }
            if (a->type.id == TypeId::interval) {
                if (e.op() == "+") return a;
                return call(Fn::iv_neg, a->type, {a});
            }
            if (!is_numeric_category(a->type.id)) {
                return sql_error_detail_hint("42883", std::format("operator does not exist: {} {}", e.op(), tname(a->type)), NoOperatorDetail, NoOperatorHint);
            }
            if (e.op() == "+") {
                return a;
            }
            return call(Fn::neg, unmodified(a->type), {a});   // an operator's result has no typmod
        }
        case EK::binary: {
            if (e.args()[0].kind() == EK::row && e.args()[1].kind() == EK::row) {
                LOGOS_TRY(auto l, row_stars(e.args()[0].ast(), s));
                LOGOS_TRY(auto r, row_stars(e.args()[1].ast(), s));
                LOGOS_TRY(auto x, row_compare(e.op(), *l, *r));
                return expr(*x, s);
            }
            if (e.args()[0].kind() == EK::row || e.args()[1].kind() == EK::row) {
                // A row constructor against a subquery: the row's items with its
                // columns (PostgreSQL's ROWCOMPARE_SUBLINK); against another
                // value (a record column, NULL, ...): records compared, as
                // record_eq and its kin (Q-R28: both were refused).
                // (A subquery on the left is a scalar one, as in gram.y.)
                if (e.args()[0].kind() == EK::row && e.args()[1].kind() == EK::subquery) return row_subquery(e, true, s);
            }
            LOGOS_TRY(auto a, expr(e.args()[0], s));
            LOGOS_TRY(auto b, expr(e.args()[1], s));
            return binop(e.op(), a, b);
        }
        case EK::row: {
            // A record (P2): its fields f1, f2, ... as PostgreSQL names them.
            std::vector<BExprP> xs;
            std::vector<RecordField> fs;
            for (const auto& a: e.args()) {
                LOGOS_TRY(auto x, expr(a, s));
                if (is_unknown(x)) {
                    LOGOS_TRY(x, coerce(x, SqlType{TypeId::text}));
                }
                if (a.kind() == EK::column && a.star() && x->type.id == TypeId::record && x->type.mod >= 0) {
                    // ROW(x.*): x's fields (PostgreSQL's expansion of the star).
                    const auto fields = record_shape_fields(x->type.mod);
                    for (size_t i = 0; i < fields.size(); i++) {
                        fs.push_back({std::format("f{}", fs.size() + 1), fields[i].type});
                        if (x->kind == BK::call && x->fn == Fn::record_ctor && x->args.size() == fields.size()) {
                            xs.push_back(x->args[i]);
                        }
                        else {
                            xs.push_back(call(Fn::record_field, fields[i].type,
                                              {x, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})}));
                        }
                    }
                    continue;
                }
                fs.push_back({std::format("f{}", fs.size() + 1), x->type});
                xs.push_back(std::move(x));
            }
            return call(Fn::record_ctor, SqlType{TypeId::record, record_shape(fs)}, std::move(xs));
        }
        case EK::field: {
            LOGOS_TRY(auto a, expr(e.args()[0], s));
            if (a->type.id != TypeId::record) {
                return sql_error("42809", std::format("column notation .{} applied to type {}, which is not a composite type",
                                                      e.text(), tname(a->type)));
            }
            const auto fields = record_shape_fields(a->type.mod);
            for (size_t i = 0; i < fields.size(); i++) {
                if (fields[i].name == e.text()) {
                    auto r = call(Fn::record_field, fields[i].type,
                                  {a, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})});
                    r->name = e.text();
                    return r;
                }
            }
            if (const auto* n = record_shape_name(a->type.mod)) {
                return sql_error("42703", std::format("column \"{}\" not found in data type {}", e.text(), n->name));
            }
            return sql_error("42703", std::format("could not identify column \"{}\" in record data type", e.text()));
        }
        case EK::func: return func(e, s);
        case EK::case_: {
            std::vector<BExprP> conds, results;
            BExprP operand;
            if (e.args()[0]) {
                LOGOS_TRY(operand, expr(e.args()[0], s));
            }
            for (size_t i = 1; i + 1 < e.args().size(); i += 2) {
                LOGOS_TRY(auto w, expr(e.args()[i], s));
                if (operand) {
                    // H-R10: the operand as a CaseTestExpr, its collation implicit
                    // (CASE x COLLATE "C" WHEN y COLLATE "POSIX": POSIX's, no clash).
                    BExprP test = operand;
                    if (operand->coll_how == CollExplicit) {
                        auto t = std::make_shared<BExpr>(*operand);
                        t->coll_how = 0;
                        test = std::move(t);
                    }
                    LOGOS_TRY(w, binop("=", test, w));
                }
                else {
                    LOGOS_TRY(w, boolean(w, "CASE/WHEN"));
                }
                conds.push_back(w);
                LOGOS_TRY(auto t, expr(e.args()[i + 1], s));
                results.push_back(t);
            }
            if (e.else_()) {
                LOGOS_TRY(auto el, expr(e.else_(), s));
                results.push_back(el);
            }
            // PostgreSQL's transformCaseExpr puts the ELSE first: its type is
            // select_common_type's first (Q-R23: the messages' order).
            std::vector<uint32_t> rpos;
            if (e.else_()) rpos.push_back(uint32_t(e.else_().pos()));
            for (size_t i = 1; i + 1 < e.args().size(); i += 2) rpos.push_back(uint32_t(e.args()[i + 1].pos()));
            if (e.else_()) std::rotate(results.begin(), results.end() - 1, results.end());
            LOGOS_TRY(results, unify(std::move(results), "CASE", rpos));
            if (e.else_()) std::rotate(results.begin(), results.begin() + 1, results.end());
            auto c = mk(BK::case_, results[0]->type);
            for (size_t i = 0; i < conds.size(); i++) {
                c->args.push_back(conds[i]);
                c->args.push_back(results[i]);
            }
            if (e.else_()) {
                c->else_ = results.back();
            }
            set_key(*c);
            return c;
        }
        case EK::cast: {
            if (e.type().name.ends_with("[]") && !domain_named(e.type(), &st_.catalog())) {
                // H-R3: a cast to an array of a domain: to its base's array,
                // then each element checked.
                TypeName et = e.type();
                std::string dims;
                while (et.name.ends_with("[]")) {
                    et.name.resize(et.name.size() - 2);
                    dims += "[]";
                }
                if (auto d = domain_named(et, &st_.catalog())) {
                    auto base = d;
                    while (base->parent) {
                        auto p = st_.catalog().user_type_by_rid(base->parent);
                        if (!p) break;
                        base = p;
                    }
                    Expr inner = e.ast();
                    inner.type = base->base_name;
                    inner.type.name += dims;
                    inner.type.pos = e.type().pos;
                    LOGOS_TRY(auto v, expr(inner, s));
                    if (e.args()[0].kind() == EK::literal && e.args()[0].lit() == Lit::string) {
                        LOGOS_TRY_VOID(literal_domain_check(v, d->oid, true, e.args()[0].pos()));
                    }
                    return domain_checked(std::move(v), *d, 1);
                }
            }
            if (auto d = domain_named(e.type(), &st_.catalog())) {
                // G3b: a cast to a domain: to its base type, then its
                // constraints and its base domains' checked (the messages name it).
                auto base = d;
                while (base->parent) {
                    auto p = st_.catalog().user_type_by_rid(base->parent);
                    if (!p) break;
                    base = p;
                }
                Expr inner = e.ast();
                inner.type = base->base_name;
                inner.type.pos = e.type().pos;
                LOGOS_TRY(auto v, expr(inner, s));
                return domain_checked(std::move(v), *d);
            }
            if (e.args()[0].kind() == EK::array && !e.args()[0].query() && e.type().name.ends_with("[]")) {
                // ARRAY[...]::t[]: its string literals of t (transformArrayExpr
                // with the cast's element type: ARRAY[1, 'NaN']::float8[]).
                TypeName et = e.type();
                et.name.resize(et.name.size() - 2);
                bool any = false;
                std::function<ast::ExprP(const ast::ExprP&)> typed = [&](const ast::ExprP& x) -> ast::ExprP {
                    if (x->kind == EK::array && !x->query) {
                        auto c = std::make_shared<Expr>(*x);
                        for (auto& a: c->args) a = typed(a);
                        return c;
                    }
                    if (x->kind != EK::literal || x->lit != ast::Lit::string) return x;
                    any = true;
                    auto c = std::make_shared<Expr>();
                    c->kind = EK::cast;
                    c->pos = x->pos;
                    c->type = et;
                    c->args = {x};
                    return c;
                };
                auto arr = typed(e.ast().args[0]);
                if (any) {
                    Expr outer = e.ast();
                    outer.args = {arr};
                    return expr(outer, s);
                }
            }
            if (e.args()[0].kind() == EK::row
                && std::ranges::none_of(e.args()[0].args(), [](ExprRef x) { return x.kind() == EK::column && x.star(); })) {
                // G3c: ROW(...)::t, a composite type: its fields cast to the
                // type's (a literal's input error at the literal).
                auto to = cast_type_named(e.type());
                if (to && to->id == TypeId::record && record_shape_name(to->mod)) {
                    const auto fields = record_shape_fields(to->mod);
                    const auto args = e.args()[0].args();
                    if (args.size() != fields.size()) {
                        auto err = sql_error_detail("42846", std::format("cannot cast type record to {}", type_name(*to)),
                                                    std::format("Input has too {} columns.", args.size() < fields.size() ? "few" : "many"));
                        if (e.op_pos() && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos())));
                        return err;
                    }
                    std::vector<BExprP> xs;
                    for (size_t i = 0; i < args.size(); i++) {
                        LOGOS_TRY(auto x, expr(args[i], s));
                        const SqlType ft = fields[i].type;
                        if (x->kind == BK::constant && is_unknown(x) && !x->val.null) {
                            auto v = parse_value(x->val.s, ft, pool_);
                            if (!v && args[i].pos()) [[unlikely]] return Unexpected(with_position(std::move(v.error()), uint32_t(args[i].pos())));
                            if (!v) [[unlikely]] return Unexpected(std::move(v.error()));
                            x = constant(*v, ft);
                        }
                        else if (!(x->type == ft)) {
                            LOGOS_TRY(x, coerce(x, ft));
                        }
                        xs.push_back(std::move(x));
                    }
                    return call(Fn::record_ctor, *to, std::move(xs));
                }
            }
            // The type first (transformTypeCast: an unknown type's error before its operand's).
            auto named_or = cast_type_named(e.type());
            if (!named_or && e.type().pos && !view_depth_) {
                // PostgreSQL's position: the type's name.
                return Unexpected(with_position(std::move(named_or.error()), e.type().pos));
            }
            LOGOS_TRY(auto named, std::move(named_or));
            LOGOS_TRY(auto a, expr(e.args()[0], s));
            std::optional<SqlType> t = named;
            if (is_reg(t->id) && a->type.id != t->id) {
                // A name or a number to a reg type: looked up where it runs.
                if (!(is_unknown(a) || is_string(a->type.id) || is_integer(a->type.id) || a->type.id == TypeId::oid
                      || is_reg(a->type.id))) {
                    return sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(*t)));
                }
                if (is_unknown(a)) {
                    if (t->id == TypeId::regclass && a->kind == BK::constant) need_literal_schema(*a);   // H-R5
                    // H-R7: a name of nothing refused now, at the literal (coerce's).
                    if ((t->id == TypeId::regclass || t->id == TypeId::regconfig || t->id == TypeId::regdictionary) && a->kind == BK::constant
                        && !a->val.null && !view_depth_) {
                        if (auto it = literal_pos_.find(a.get()); it != literal_pos_.end()) {
                            std::vector<Value> none;
                            Ctx c{&st_, pool_, none, {}, {}, {}};
                            auto v = reg_in(Value::of_text(TypeId::text, a->val.s), t->id, c);
                            if (!v) return Unexpected(with_position(std::move(v.error()), it->second.second));
                        }
                    }
                    LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
                }
                return call(Fn::reg_in, *t, {a});
            }
            // An array to int2vector or oidvector: no cast (pg_cast has only the
            // other way, docs/sql-pg-dump-design.md).
            if (t->is_vector() && a->type.id == TypeId::array && !a->type.is_vector()) {
                auto err = sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(*t)));
                if (e.op_pos() && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos())));
                return err;
            }
            // H-R9: one range (multirange) type to another: no cast (pg_cast has none).
            if ((a->type.id == TypeId::range || a->type.id == TypeId::multirange) && a->type.id == t->id && a->type.mod != t->mod) {
                auto err = sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(*t)));
                if (e.op_pos() && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos())));
                return err;
            }
            if (a->type.id != TypeId::unknown && a->type.id != t->id) {
                // The types' names without modifiers (format_type_be's).
                const bool ok = (is_numeric_category(a->type.id) && is_numeric_category(t->id)) || is_string(t->id)
                                || is_string(a->type.id)
                                || (a->type.id == TypeId::boolean && is_integer(t->id))
                                || (a->type.id == TypeId::char_ && (is_integer(t->id) || is_string(t->id)))   // G9
                                || (t->id == TypeId::char_ && (is_integer(a->type.id) || is_string(a->type.id)))
                                || (is_integer(a->type.id) && t->id == TypeId::boolean)
                                || (is_integer(a->type.id) && t->id == TypeId::oid)
                                || (a->type.id == TypeId::oid && is_integer(t->id))
                                || (is_reg(a->type.id) && (t->id == TypeId::oid || is_integer(t->id)))
                                || datetime_castable(a->type.id, t->id)
                                // json and jsonb both ways; jsonb's scalars (jsonb_numeric, jsonb_bool, ...)
                                || ((a->type.id == TypeId::json || a->type.id == TypeId::jsonb) &&
                                    (t->id == TypeId::json || t->id == TypeId::jsonb))
                                || (a->type.id == TypeId::jsonb && (is_numeric_category(t->id) || t->id == TypeId::boolean))
                                // G14: a range to its multirange
                                || (a->type.id == TypeId::range && t->id == TypeId::multirange && a->type.mod == t->mod)
                                // H-R4: PostgreSQL 19's uuid and bytea both ways
                                || (a->type.id == TypeId::uuid && t->id == TypeId::bytea) || (a->type.id == TypeId::bytea && t->id == TypeId::uuid)
                                // PB3: bit strings, int4 and int8 to bit and back
                                || (is_bitstring(a->type.id) && is_bitstring(t->id))
                                || ((a->type.id == TypeId::int4 || a->type.id == TypeId::int8) && t->id == TypeId::bit)
                                || (a->type.id == TypeId::bit && (t->id == TypeId::int4 || t->id == TypeId::int8));
                if (!ok) {
                    auto err = sql_error("42846", std::format("cannot cast type {} to {}", tname(a->type), type_name(unmodified(*t))));
                    if (e.op_pos() && !view_depth_) return Unexpected(with_position(std::move(err.error()), uint32_t(e.op_pos())));
                    return err;
                }
            }
            if (a->kind == BK::constant) {
                if (a->type.id == TypeId::unknown && !a->val.null) {
                    // A literal's input error at the literal: `type 'text'`'s
                    // and CAST's too (Q-R23: at the type's name). PB3: a bit
                    // string's input of any length, then the cast's (coerce_type's
                    // typmod -1: '0'::bit(3) is 000).
                    const TypeId tb = t->id == TypeId::array ? t->elem : t->id;
                    if (is_bitstring(tb) && t->mod >= 0) [[unlikely]] {
                        SqlType any = *t;
                        any.mod = -1;
                        auto v = parse_value(a->val.s, any, pool_);
                        if (!v && e.args()[0].pos()) return Unexpected(with_position(std::move(v.error()), uint32_t(e.args()[0].pos())));
                        if (!v) return Unexpected(std::move(v.error()));
                        auto c = cast(*v, *t, pool_);
                        if (!c) return Unexpected(unplaced(std::move(c.error())));
                        return constant(*c, *t);
                    }
                    auto v = parse_value(a->val.s, *t, pool_);
                    if (!v && e.args()[0].pos()) [[unlikely]] return Unexpected(with_position(std::move(v.error()), uint32_t(e.args()[0].pos())));
                    if (!v) [[unlikely]] return Unexpected(std::move(v.error()));
                    if (t->id == TypeId::tsquery) [[unlikely]] empty_tsquery_notice(*v, a->val.s, uint32_t(e.args()[0].pos()));
                    return constant(*v, *t);
                }
                auto v = cast(a->val.null ? Value::null_of(a->type.id) : a->val, *t, pool_);
                if (!v) [[unlikely]] return Unexpected(unplaced(std::move(v.error())));
                return constant(*v, *t);
            }
            if (a->kind == BK::param && is_unknown(a)) {
                return coerce(a, *t);
            }
            if (a->type == *t) {
                return a;
            }
            auto c = mk(BK::cast, *t);
            c->args.push_back(a);
            set_key(*c);
            return c;
        }
        case EK::is: {
            LOGOS_TRY(auto a, expr(e.args()[0], s));
            if (e.op() == "null") {
                auto c = mk(BK::is_null, SqlType{TypeId::boolean});
                c->negated = e.negated();
                c->args.push_back(a);
                set_key(*c);
                return c;
            }
            if (e.op() == "distinct") {
                LOGOS_TRY(auto b, expr(e.args()[1], s));
                // The comparison's types.
                LOGOS_TRY(auto eq, binop("=", a, b));
                auto c = mk(BK::is_distinct, SqlType{TypeId::boolean});
                c->negated = e.negated();
                c->args = eq->args;
                set_key(*c);
                return c;
            }
            if (e.op() == "unknown") {
                // IS UNKNOWN: IS NULL of a boolean (PostgreSQL's BooleanTest).
                LOGOS_TRY(a, boolean(a, "IS UNKNOWN"));
                auto c = mk(BK::is_null, SqlType{TypeId::boolean});
                c->negated = e.negated();
                c->args.push_back(a);
                set_key(*c);
                return c;
            }
            LOGOS_TRY(a, boolean(a, std::format("IS {}", e.op() == "true" ? "TRUE" : "FALSE")));
            auto c = mk(BK::is_bool, SqlType{TypeId::boolean});
            c->flag = e.op() == "true";
            c->negated = e.negated();
            c->args.push_back(a);
            set_key(*c);
            return c;
        }
        case EK::between: {
            LOGOS_TRY(auto x, expr(e.args()[0], s));
            LOGOS_TRY(auto lo, expr(e.args()[1], s));
            LOGOS_TRY(auto hi, expr(e.args()[2], s));
            LOGOS_TRY(auto ge, binop(">=", x, lo));
            LOGOS_TRY(auto le, binop("<=", x, hi));
            LOGOS_TRY(auto r, binop("and", ge, le));
            if (e.symmetric()) {
                LOGOS_TRY(auto ge2, binop(">=", x, hi));
                LOGOS_TRY(auto le2, binop("<=", x, lo));
                LOGOS_TRY(auto r2, binop("and", ge2, le2));
                LOGOS_TRY(r, binop("or", r, r2));
            }
            if (e.negated()) {
                return call(Fn::not_, SqlType{TypeId::boolean}, {r});
            }
            return r;
        }
        case EK::in_list: {
            if (e.args()[0].kind() == EK::row) {
                // (a, b) IN ((1, 2), ...): the rows' equalities ORed.
                ast::ExprP any;
                for (size_t i = 1; i < e.args().size(); i++) {
                    LOGOS_TRY(auto eq, row_compare("=", e.args()[0].ast(), e.args()[i].ast()));
                    if (!any) {
                        any = eq;
                        continue;
                    }
                    auto o = std::make_shared<Expr>();
                    o->kind = EK::binary;
                    o->op = "or";
                    o->pos = e.pos();
                    o->args = {any, eq};
                    any = o;
                }
                if (e.negated()) {
                    auto n = std::make_shared<Expr>();
                    n->kind = EK::unary;
                    n->op = "not";
                    n->pos = e.pos();
                    n->args = {any};
                    any = n;
                }
                return expr(*any, s);
            }
            std::vector<BExprP> all;
            for (const auto& a: e.args()) {
                LOGOS_TRY(auto b, expr(a, s));
                all.push_back(b);
            }
            // The comparison's type of the operand and each item.
            SqlType t = all[0]->type;
            for (size_t i = 1; i < all.size(); i++) {
                if (is_unknown(all[i])) continue;
                if (t.id == TypeId::unknown) { t = all[i]->type; continue; }
                if (t.id == TypeId::enum_ || all[i]->type.id == TypeId::enum_) {
                    // G3a: an enum's own type's values only.
                    if (!result_common_type(t, all[i]->type)) return no_operator("=", all[0]->type, all[i]->type);
                    continue;
                }
                auto c = compare_type(t.id, all[i]->type.id);
                if (!c) {
                    return no_operator("=", all[0]->type, all[i]->type);
                }
                t = SqlType{*c};
            }
            if (t.id == TypeId::unknown) t = SqlType{TypeId::text};
            // Numbers of two items or more: PostgreSQL's select_common_type of
            // the operand and the items, the highest of int2 < int4 < int8 <
            // numeric < real < double (Q-R40: pairwise, real and numeric made
            // double: `real_col in (0.1, 2)` missed 0.1). One item is `=`'s.
            if (all.size() > 2) {
                static constexpr TypeId order[] = {TypeId::int2, TypeId::int4, TypeId::int8, TypeId::numeric, TypeId::float4, TypeId::float8};
                auto rank = [](TypeId x) {
                    const auto* f = std::ranges::find(order, x);
                    return f == std::end(order) ? -1 : int(f - std::begin(order));
                };
                int best = -1;
                bool numbers = true;
                for (const auto& a: all) {
                    if (is_unknown(a)) continue;
                    const int r = rank(a->type.id);
                    if (r < 0) numbers = false;
                    best = std::max(best, r);
                }
                if (numbers && best >= 0) t = SqlType{order[best]};
            }
            for (auto& a: all) {
                LOGOS_TRY(a, coerce(a, t.id == TypeId::enum_ ? t : SqlType{t.id}));
            }
            auto c = mk(BK::in_list, SqlType{TypeId::boolean});
            c->negated = e.negated();
            c->args = std::move(all);
            set_key(*c);
            return c;
        }
        case EK::like: {
            LOGOS_TRY(auto a, expr(e.args()[0], s));
            LOGOS_TRY(auto p, expr(e.args()[1], s));
            if (!is_string(a->type.id) && !is_unknown(a)) {
                return no_operator(std::string(e.negated() ? "!" : "") + (e.op() == "ilike" ? "~~*" : "~~"), a->type, p->type);
            }
            const auto width = a->type.id == TypeId::bpchar ? a->type.mod : -1;
            LOGOS_TRY(a, coerce(a, SqlType{TypeId::text}));
            LOGOS_TRY(p, coerce(p, SqlType{TypeId::text}));
            // bpcharlike's: a char(n) with its padding, the pattern as text
            // (Q-R22: the padding was dropped, `'abc'::char(5) like 'abc'` t).
            if (width >= 0) a = call(Fn::rpad, SqlType{TypeId::text}, {a, constant(Value::of_int(TypeId::int4, width), SqlType{TypeId::int4})});
            auto c = mk(BK::like, SqlType{TypeId::boolean});
            c->negated = e.negated();
            c->flag = e.op() == "ilike";
            c->args = {a, p};
            if (e.args().size() > 2) {
                LOGOS_TRY(auto esc, expr(e.args()[2], s));
                LOGOS_TRY(esc, coerce(esc, SqlType{TypeId::text}));
                c->args.push_back(esc);
            }
            set_key(*c);
            return c;
        }
        case EK::exists:
        case EK::subquery:
        case EK::in_query:
            return subquery(e, s);
        case EK::array:
            if (e.query()) return subquery(e, s);
            return array_expr(e, s);
        case EK::subscript:
        case EK::any_array:
            return array_expr(e, s);
        case EK::collate: {
            // G15: an explicit collation (PostgreSQL's CollateExpr).
            LOGOS_TRY(auto coll, collation_named(e.text(), &st_.catalog()));
            LOGOS_TRY(auto a, expr(e.args()[0], s));
            if (is_unknown(a)) { LOGOS_TRY(a, coerce(a, SqlType{TypeId::text})); }
            if (!collatable(a->type)) {
                return sql_error("42804", std::format("collations are not supported by type {}", tname(a->type)));
            }
            auto c = std::make_shared<BExpr>(*a);
            c->type.coll = coll;
            c->coll_how = CollExplicit;
            c->coll_set = true;
            c->coll_pos = e.pos();
            set_key(*c);
            return c;
        }
    }
    return sql_error("0A000", "the expression is not supported");
}

// A comparison of row values as the comparisons of their items: = an AND, <> an
// OR, an order lexicographic (PostgreSQL's: the first unequal pair decides, a NULL
// there makes it NULL).
Expected<ast::ExprP> row_compare(std::string_view op, const Expr& a, const Expr& b)
{
    if (a.kind != EK::row || b.kind != EK::row) {
        return sql_error("42601", "a row value is compared with a row value of as many items");
    }
    if (a.args.size() != b.args.size()) {
        return sql_error("42601", "unequal number of entries in row expressions");
    }
    if (a.args.empty()) {
        return sql_error("0A000", "cannot compare rows of zero length");
    }
    auto bin = [&](std::string_view o, ast::ExprP x, ast::ExprP y) {
        auto e = std::make_shared<Expr>();
        e->kind = EK::binary;
        e->op = std::string(o);
        e->pos = a.pos;
        e->args = {std::move(x), std::move(y)};
        return e;
    };
    const size_t n = a.args.size();
    if (op == "=" || op == "<>") {
        ast::ExprP r = bin(op, a.args[0], b.args[0]);
        for (size_t i = 1; i < n; i++) r = bin(op == "=" ? "and" : "or", r, bin(op, a.args[i], b.args[i]));
        return r;
    }
    if (op != "<" && op != "<=" && op != ">" && op != ">=") {
        return sql_error("42883", std::format("operator {} is not defined for row values", op));
    }
    // From the last pair: r_i = a_i <s b_i OR (a_i = b_i AND r_{i+1}); the last
    // pair takes the operator itself (<= and >= include equality).
    const std::string strict(op.substr(0, 1));
    ast::ExprP r = bin(op, a.args[n - 1], b.args[n - 1]);
    for (size_t i = n - 1; i-- > 0;) {
        r = bin("or", bin(strict, a.args[i], b.args[i]), bin("and", bin("=", a.args[i], b.args[i]), r));
    }
    return r;
}

Expected<BExprP> Binder::subquery(ExprRef e, Scope& s)
{
    std::vector<BExprP> corr;
    LOGOS_TRY(auto plan, query(*e.query(), &s, &corr));
    // A sublink's unknown columns are text (PostgreSQL's resolveTargetListUnknowns):
    // `x IN (SELECT 'a')` compares with text.
    LOGOS_TRY(plan, unknowns_as_text(plan));
    BExprP r;
    if (e.kind() == EK::exists) {
        r = mk(BK::exists, SqlType{TypeId::boolean});
    }
    else if (e.kind() == EK::in_query && e.args()[0].kind() == EK::row) {
        // (a, b) IN (SELECT x, y ...): the subquery's rows in a set,
        // the operand's items coerced to the columns' comparison types.
        const auto items = e.args()[0].args();
        if (!e.op().empty() && !(e.op() == "=" && e.text() != "all") && !(e.op() == "<>" && e.text() == "all")) {
            return sql_error("0A000", "a row value is compared with ANY or ALL only by = ANY and <> ALL");
        }
        if (items.size() != plan->types.size()) {
            return sql_error("42601", items.size() < plan->types.size() ? "subquery has too many columns"
                                                                       : "subquery has too few columns");
        }
        auto p = std::make_shared<Plan>();
        p->kind = PK::project;
        p->in = plan;
        p->names = plan->names;
        r = mk(BK::in_sub, SqlType{TypeId::boolean});
        for (size_t i = 0; i < items.size(); i++) {
            LOGOS_TRY(auto x, expr(items[i], s));
            const SqlType t = plan->types[i];
            if (is_unknown(x)) {
                LOGOS_TRY(x, coerce(x, t));
            }
            auto ct = compare_type(x->type.id, t.id);
            if (!ct) return no_operator("=", x->type, t);
            LOGOS_TRY(x, coerce(x, SqlType{*ct}));
            r->items.push_back(x);
            p->types.push_back(SqlType{*ct});
            BExprP c = colref(int(i), t);
            if (t.id != *ct) {
                auto k = mk(BK::cast, SqlType{*ct});
                k->args.push_back(c);
                set_key(*k);
                c = k;
            }
            p->exprs.push_back(c);
        }
        r->negated = e.op().empty() ? e.negated() : e.op() == "<>";
        r->sub = p;
        r->args = std::move(corr);
        set_key(*r);
        return r;
    }
    else {
        if (plan->types.size() != 1) {
            // A scalar or ARRAY() subquery's, PostgreSQL's words (Q-R28); IN's and ANY's below.
            if (plan->types.size() > 1 && e.kind() != EK::in_query) return sql_error("42601", "subquery must return only one column");
            return sql_error("42601", plan->types.size() > 1 ? "subquery has too many columns" : "subquery must return a column");
        }
        if (e.kind() == EK::subquery) {
            r = mk(BK::scalar_sub, plan->types[0]);
        }
        else if (e.kind() == EK::array) {
            // G12: ARRAY(SELECT array): one dimension more, of the same type.
            if (plan->types[0].id == TypeId::array) r = mk(BK::array_sub, plan->types[0]);
            else r = mk(BK::array_sub, SqlType::array_of(plan->types[0].id == TypeId::unknown ? SqlType{TypeId::text} : plan->types[0]));
        }
        else {
            LOGOS_TRY(auto lhs, expr(e.args()[0], s));
            SqlType t = plan->types[0];
            if (is_unknown(lhs)) {
                LOGOS_TRY(lhs, coerce(lhs, t));
            }
            auto ct = compare_type(lhs->type.id, t.id);
            if (!ct) {
                return no_operator(e.op().empty() ? "=" : e.op(), lhs->type, t);
            }
            LOGOS_TRY(lhs, coerce(lhs, SqlType{*ct}));
            if (t.id != *ct) {
                auto p = std::make_shared<Plan>();
                p->kind = PK::project;
                p->in = plan;
                p->types = {SqlType{*ct}};
                p->names = plan->names;
                auto c = mk(BK::cast, SqlType{*ct});
                c->args.push_back(colref(0, t));
                set_key(*c);
                p->exprs.push_back(c);
                plan = p;
            }
            r = mk(BK::in_sub, SqlType{TypeId::boolean});
            r->lhs = lhs;
            r->negated = e.negated();
            if (!e.op().empty()) {
                // x = ANY is IN, x <> ALL NOT IN; the others compare with each value.
                const bool all = e.text() == "all";
                if (e.op() == "=" && !all) {
                    r->negated = false;
                }
                else if (e.op() == "<>" && all) {
                    r->negated = true;
                }
                else {
                    static const std::pair<std::string_view, Fn> ops[] = {
                        {"=", Fn::eq}, {"<>", Fn::ne}, {"<", Fn::lt}, {"<=", Fn::le}, {">", Fn::gt}, {">=", Fn::ge}};
                    for (auto [o, f]: ops) {
                        if (o == e.op()) r->fn = f;
                    }
                    r->flag = true;
                    r->negated = all;
                }
            }
        }
    }
    r->sub = plan;
    r->args = std::move(corr);
    set_key(*r);
    return r;
}

// `(a, b) op (SELECT x, y ...)` (PostgreSQL's ROWCOMPARE_SUBLINK): the
// subquery's row (at most one; none: NULLs) as a record, its fields compared
// with the row's items as row_compare compares two rows.
Expected<BExprP> Binder::row_subquery(ExprRef e, bool row_left, Scope& s)
{
    ExprRef row = e.args()[row_left ? 0 : 1];
    ExprRef sq = e.args()[row_left ? 1 : 0];
    const std::string_view op = e.op();
    const bool comparison = op == "=" || op == "<>" || op == "<" || op == "<=" || op == ">" || op == ">=";
    std::vector<BExprP> corr;
    LOGOS_TRY(auto plan, query(*sq.query(), &s, &corr));
    LOGOS_TRY(plan, unknowns_as_text(plan));
    const size_t n = row.args().size();
    if (n != plan->types.size()) {
        return sql_error_at("42601", n < plan->types.size() ? "subquery has too many columns" : "subquery has too few columns", e.pos());
    }
    std::vector<RecordField> fs;
    std::vector<BExprP> cols;
    for (size_t i = 0; i < n; i++) {
        fs.push_back({std::format("f{}", i + 1), plan->types[i]});
        cols.push_back(colref(int(i), plan->types[i]));
    }
    const SqlType rt{TypeId::record, record_shape(fs)};
    auto p = std::make_shared<Plan>();
    p->kind = PK::project;
    p->in = plan;
    p->types = {rt};
    p->names = {"row"};
    p->exprs.push_back(call(Fn::record_ctor, rt, std::move(cols)));
    auto sub = mk(BK::scalar_sub, rt);
    sub->sub = p;
    sub->args = std::move(corr);
    set_key(*sub);
    std::vector<BExprP> l, r;
    for (size_t i = 0; i < n; i++) {
        LOGOS_TRY(auto x, expr(row.args()[i], s));
        auto f = call(Fn::record_field, plan->types[i], {sub, constant(Value::of_int(TypeId::int4, int64_t(i)), SqlType{TypeId::int4})});
        (row_left ? l : r).push_back(std::move(x));
        (row_left ? r : l).push_back(std::move(f));
    }
    if (!comparison) {
        // PostgreSQL's make_row_comparison_op: the operator of the first pair,
        // which must be a boolean comparison.
        LOGOS_TRY(auto c, binop(op, l[0], r[0]));
        (void)c;
        return sql_error_at("42883", std::format("could not determine interpretation of row comparison operator {}", op), e.pos());
    }
    if (op == "=" || op == "<>") {
        LOGOS_TRY(auto c, binop(op, l[0], r[0]));
        for (size_t i = 1; i < n; i++) {
            LOGOS_TRY(auto ci, binop(op, l[i], r[i]));
            LOGOS_TRY(c, binop(op == "=" ? "and" : "or", c, ci));
        }
        return c;
    }
    const std::string strict(op.substr(0, 1));
    LOGOS_TRY(auto c, binop(op, l[n - 1], r[n - 1]));
    for (size_t i = n - 1; i-- > 0;) {
        LOGOS_TRY(auto lt, binop(strict, l[i], r[i]));
        LOGOS_TRY(auto eq, binop("=", l[i], r[i]));
        LOGOS_TRY(auto both, binop("and", eq, c));
        LOGOS_TRY(c, binop("or", lt, both));
    }
    return c;
}

std::optional<AggFn> sql_agg_of(std::string_view name)
{
    static const std::pair<std::string_view, AggFn> aggs[] = {
        {"count", AggFn::count}, {"sum", AggFn::sum}, {"avg", AggFn::avg}, {"min", AggFn::min}, {"max", AggFn::max},
        {"string_agg", AggFn::string_agg}, {"bool_and", AggFn::bool_and}, {"every", AggFn::bool_and},
        {"bool_or", AggFn::bool_or}, {"variance", AggFn::var_samp}, {"var_samp", AggFn::var_samp},
        {"var_pop", AggFn::var_pop}, {"stddev", AggFn::stddev_samp}, {"stddev_samp", AggFn::stddev_samp},
        {"stddev_pop", AggFn::stddev_pop}, {"array_agg", AggFn::array_agg},
        {"json_agg", AggFn::json_agg}, {"jsonb_agg", AggFn::json_agg},
        {"json_agg_strict", AggFn::json_agg}, {"jsonb_agg_strict", AggFn::json_agg},
        {"json_object_agg", AggFn::json_object_agg}, {"jsonb_object_agg", AggFn::json_object_agg},
        {"json_object_agg_strict", AggFn::json_object_agg}, {"jsonb_object_agg_strict", AggFn::json_object_agg},
        {"json_object_agg_unique", AggFn::json_object_agg}, {"jsonb_object_agg_unique", AggFn::json_object_agg},
        {"json_object_agg_unique_strict", AggFn::json_object_agg},
        {"jsonb_object_agg_unique_strict", AggFn::json_object_agg},
        {"range_agg", AggFn::range_agg}, {"range_intersect_agg", AggFn::range_intersect_agg},
        {"bit_and", AggFn::bit_and}, {"bit_or", AggFn::bit_or}, {"bit_xor", AggFn::bit_xor}};
    for (auto [an, fn]: aggs) {
        if (an == name) return fn;
    }
    return std::nullopt;
}

Expected<void> Binder::agg_type(AggSpec& spec, std::string_view name)
{
    auto& arg = spec.arg;
    auto sig = [&] {
        std::string r = std::string(name) + "(" + tname(arg->type);
        if (spec.arg2) r += ", " + tname(spec.arg2->type);
        return r + ")";
    };
    switch (spec.fn) {
        case AggFn::json_agg:
        case AggFn::json_object_agg: {
            const bool b = name.starts_with("jsonb");
            if (name.ends_with("_strict")) spec.json_flags |= JsonAggStrict;
            if (name.find("_unique") != std::string::npos) spec.json_flags |= JsonAggUnique;
            if (spec.fn == AggFn::json_object_agg) {
                LOGOS_TRY(arg, json_key_arg(arg));
                LOGOS_TRY(spec.arg2, json_value_arg(spec.arg2));
            }
            else {
                // json_agg(anyelement): an unknown resolves to no type.
                if (is_unknown(arg)) {
                    return Unexpected(unplaced(std::move(sql_error("42804", "could not determine polymorphic type because input has type unknown").error())));
                }
                LOGOS_TRY(arg, json_value_arg(arg));
            }
            spec.type = SqlType{b ? TypeId::jsonb : TypeId::json};
            return {};
        }
        case AggFn::array_agg: {
            if (arg->type.id == TypeId::array) {   // G12: one dimension more
                spec.type = arg->type;
                return {};
            }
            if (is_unknown(arg)) {
                // array_agg(anynonarray) and (anyarray): an unknown resolves to neither.
                return sql_error_detail_hint("42725", "function array_agg(unknown) is not unique", "Could not choose a best candidate function.",
                                             "You might need to add explicit type casts.");
            }
            spec.type = SqlType::array_of(SqlType{arg->type.id, arg->type.mod});
            return {};
        }
        case AggFn::range_agg:
        case AggFn::range_intersect_agg: {
            // G14: range_agg(anyrange | anymultirange) a multirange; range_intersect_agg the argument's type.
            if (!ranged(arg->type)) return missing_function(sig(), name, 1);
            spec.type = spec.fn == AggFn::range_agg ? SqlType{TypeId::multirange, arg->type.mod} : arg->type;
            return {};
        }
        case AggFn::string_agg: {
            if (!(is_unknown(arg) || is_string(arg->type.id)) || !(is_unknown(spec.arg2) || is_string(spec.arg2->type.id))) {
                return missing_function(sig(), name, spec.arg2 ? 2 : 1);
            }
            LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::text}));
            LOGOS_TRY(spec.arg2, coerce(spec.arg2, SqlType{TypeId::text}));
            spec.type = SqlType{TypeId::text};
            return {};
        }
        case AggFn::bit_and:
        case AggFn::bit_or:
        case AggFn::bit_xor: {
            // PB3: PostgreSQL's of int2, int4, int8 and bit (varbit's by the implicit cast).
            if (is_unknown(arg)) return sql_error("42725", std::format("function {}(unknown) is not unique", name));
            const TypeId t = arg->type.id;
            if (t == TypeId::varbit) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::bit}));
            }
            else if (!(t == TypeId::int2 || t == TypeId::int4 || t == TypeId::int8 || t == TypeId::bit)) {
                return missing_function(sig(), name, 1);
            }
            spec.type = SqlType{arg->type.id};
            return {};
        }
        case AggFn::bool_and:
        case AggFn::bool_or: {
            if (is_unknown(arg)) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::boolean}));
            }
            if (arg->type.id != TypeId::boolean) return missing_function(sig(), name, 1);
            spec.type = SqlType{TypeId::boolean};
            return {};
        }
        case AggFn::var_samp:
        case AggFn::var_pop:
        case AggFn::stddev_samp:
        case AggFn::stddev_pop: {
            if (is_unknown(arg)) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::float8}));
            }
            if (!is_numeric_category(arg->type.id)) return missing_function(sig(), name, 1);
            if (arg->type.id == TypeId::float4) {
                LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::float8}));
            }
            spec.type = SqlType{is_float(arg->type.id) ? TypeId::float8 : TypeId::numeric};
            return {};
        }
        default: break;
    }
    if (is_unknown(arg)) {
        if (spec.fn == AggFn::count || spec.fn == AggFn::min || spec.fn == AggFn::max) {
            LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::text}));
        }
        else {
            return sql_error("42725", std::format("function {}(unknown) is not unique", name));
        }
    }
    if ((spec.fn == AggFn::min || spec.fn == AggFn::max) && arg->type.id == TypeId::char_) {
        // H-R6: PostgreSQL has no min("char"), max("char"): text's, by the
        // implicit cast ('\377' is the text \377, before 'z').
        LOGOS_TRY(arg, coerce(arg, SqlType{TypeId::text}));
    }
    const TypeId t = spec.arg->type.id;
    switch (spec.fn) {
        case AggFn::count: spec.type = SqlType{TypeId::int8}; break;
        case AggFn::sum:
            if (t == TypeId::interval) {   // G9
                spec.type = SqlType{TypeId::interval};
                break;
            }
            if (!is_numeric_category(t)) {
                return missing_function(std::format("sum({})", tname(spec.arg->type)), "sum", 1);
            }
            spec.type = SqlType{t == TypeId::int2 || t == TypeId::int4 ? TypeId::int8
                                : t == TypeId::int8 ? TypeId::numeric : t};
            break;
        case AggFn::avg:
            if (t == TypeId::interval) {   // G9
                spec.type = SqlType{TypeId::interval};
                break;
            }
            if (!is_numeric_category(t)) {
                return missing_function(std::format("avg({})", tname(spec.arg->type)), "avg", 1);
            }
            spec.type = SqlType{is_float(t) ? TypeId::float8 : TypeId::numeric};
            break;
        default:
            // PostgreSQL's min and max are of the types with a btree order but boolean
            // (bool_and, bool_or are its) and json's (V6).
            if ((spec.fn == AggFn::min || spec.fn == AggFn::max)
                && (t == TypeId::boolean || t == TypeId::json || t == TypeId::jsonb || t == TypeId::jsonpath || t == TypeId::uuid
                    || t == TypeId::aclitem || t == TypeId::range || t == TypeId::multirange   // H-R9: no min(anyrange)
                    || t == TypeId::tsvector || t == TypeId::tsquery || is_bitstring(t))) {   // PB3: no min(bit)
                return sql_error_detail_hint("42883", std::format("function {}({}) does not exist", name, tname(spec.arg->type)),
                                             "No function of that name accepts the given argument types.",
                                             "You might need to add explicit type casts.");
            }
            spec.type = spec.arg->type;   // an array's element type kept (Q-R33: anyarray)
            spec.type.id = t;
            break;
    }
    return {};
}
namespace binder_impl {

Expected<ast::WindowDef> resolved_window(const ast::WindowDef& d, const NamedWindows* named, size_t upto, bool in_clause)
{
    if (d.ref.empty()) return d;
    const ast::WindowDef* base = nullptr;
    size_t at = 0;
    if (named) {
        for (size_t i = 0; i < std::min(upto, named->size()); i++) {
            if ((*named)[i].first == d.ref) {
                base = (*named)[i].second.get();
                at = i;
                break;
            }
        }
    }
    if (!base) return sql_error_at("42704", std::format("window \"{}\" does not exist", d.ref), d.pos);
    LOGOS_TRY(auto b, resolved_window(*base, named, at, true));
    if (d.bare) return b;
    if (!d.partition.empty()) {
        return sql_error_at("42P20", std::format("cannot override PARTITION BY clause of window \"{}\"", d.ref), d.pos);
    }
    if (!d.order.empty() && !b.order.empty()) {
        return sql_error_at("42P20", std::format("cannot override ORDER BY clause of window \"{}\"", d.ref), d.pos);
    }
    if (b.mode != ast::FrameMode::none) {
        auto m = std::format("cannot copy window \"{}\" because it has a frame clause", d.ref);
        if (in_clause || !d.order.empty() || d.mode != ast::FrameMode::none) return sql_error_at("42P20", std::move(m), d.pos);
        return Unexpected(with_position(std::move(sql_error_detail_hint("42P20", std::move(m), "", "Omit the parentheses in this OVER clause.").error()), d.pos));
    }
    ast::WindowDef r = d;
    r.ref.clear();
    r.partition = b.partition;
    if (r.order.empty()) r.order = b.order;
    return r;
}

// H-R6: the first column reference's position (parse_clause.c's
// locate_var_of_level).
ast::Pos first_column_pos(ExprRef x)
{
    if (x.kind() == EK::column) return x.pos();
    for (const auto& a: x.args()) {
        if (!a) continue;
        if (const ast::Pos p = first_column_pos(a)) return p;
    }
    return 0;
}
}   // namespace binder_impl

// A window function (Q6, 6.5): its arguments, partition and order bound in the
// query's scope (aggregates allowed: they are the grouping's); the call is a
// BK::window replaced by the window node's column.
Expected<BExprP> Binder::window(ExprRef e, Scope& s)
{
    const std::string_view name = e.op();
    if (!e.agg_order().empty()) {
        return sql_error("0A000", "aggregate ORDER BY is not implemented for window functions");
    }
    if (!s.wins) {
        return sql_error("42P20", std::format("window functions are not allowed in {}", s.no_aggs));
    }
    if (s.in_win_def) {
        return sql_error("42P20", "window functions are not allowed in window definitions");
    }
    if (s.in_win) {
        return sql_error("42P20", "window function calls cannot be nested");
    }
    if (s.in_agg) {
        return sql_error("42803", "aggregate function calls cannot contain window function calls");
    }
    static const std::pair<std::string_view, WinFn> fns[] = {
        {"row_number", WinFn::row_number}, {"rank", WinFn::rank}, {"dense_rank", WinFn::dense_rank},
        {"percent_rank", WinFn::percent_rank}, {"cume_dist", WinFn::cume_dist}, {"ntile", WinFn::ntile},
        {"lag", WinFn::lag}, {"lead", WinFn::lead}, {"first_value", WinFn::first_value},
        {"last_value", WinFn::last_value}, {"nth_value", WinFn::nth_value}};
    WinSpec w;
    bool known = false;
    if (auto afn = sql_agg_of(name)) {
        w.fn = WinFn::aggregate;
        w.agg.fn = *afn;
        known = true;
    }
    for (auto [n, fn]: fns) {
        if (n == name) {
            w.fn = fn;
            known = true;
        }
    }
    if (!known) {
        return sql_error("42809", std::format("OVER specified, but {} is not a window function nor an aggregate function", name));
    }
    if (e.distinct()) {
        return sql_error("0A000", "DISTINCT is not implemented for window functions");
    }
    if (e.filter()) {
        return sql_error("0A000", "FILTER is not implemented for non-aggregate window functions");
    }

    LOGOS_TRY(const ast::WindowDef over_def, resolved_window(*e.over(), s.named_windows, SIZE_MAX, false));
    if (s.windows_used) {   // the named windows it reads: its own, their bases
        for (std::string_view ref = e.over()->ref; !ref.empty();) {
            const auto& nw = *s.named_windows;
            const auto it = std::ranges::find_if(nw, [&](const auto& x) { return x.first == ref; });
            if (it == nw.end() || (*s.windows_used)[size_t(it - nw.begin())]) break;
            (*s.windows_used)[size_t(it - nw.begin())] = 1;
            ref = it->second->ref;
        }
    }
    const ast::WindowDef* over = &over_def;
    struct InWin {
        bool& f;
        explicit InWin(bool& x): f(x) { f = true; }
        ~InWin() { f = false; }
    };
    std::vector<BExprP> args;
    {
        InWin guard(s.in_win);
        for (const auto& a: e.args()) {
            LOGOS_TRY(auto b, expr(a, s));
            args.push_back(b);
        }
        InWin def_guard(s.in_win_def);
        for (const auto& pexpr: over->partition) {
            LOGOS_TRY(auto b, expr(*pexpr, s));
            w.partition.push_back(b);
        }
        for (const auto& o: over->order) {
            LOGOS_TRY(auto k, expr(*o.expr, s));
            if (is_unknown(k)) {
                LOGOS_TRY(k, coerce(k, SqlType{TypeId::text}));
            }
            w.order.push_back(k);
            w.desc.push_back(o.desc);
            w.nulls_first.push_back(o.nulls == 0 ? o.desc : o.nulls == 1);
        }
    }
    w.mode = over->mode;
    w.exclude = over->exclude;
    using ast::BoundKind;
    // H-R6: gram.y's checks of the frame's bounds (at the bound's position: a
    // single bound's, BETWEEN's end's), before the clause's transformation.
    if (w.mode != ast::FrameMode::none) {
        const bool between = over->between;
        if (over->start.kind == BoundKind::unbounded_following) {
            return sql_error_at("42P20", "frame start cannot be UNBOUNDED FOLLOWING", over->start.pos);
        }
        if (!between && over->start.kind == BoundKind::following) {
            return sql_error_at("42P20", "frame starting from following row cannot end with current row", over->start.pos);
        }
        if (between) {
            if (over->end.kind == BoundKind::unbounded_preceding) {
                return sql_error_at("42P20", "frame end cannot be UNBOUNDED PRECEDING", over->end.pos);
            }
            if (over->start.kind == BoundKind::current && over->end.kind == BoundKind::preceding) {
                return sql_error_at("42P20", "frame starting from current row cannot have preceding rows", over->end.pos);
            }
            if (over->start.kind == BoundKind::following
                && (over->end.kind == BoundKind::preceding || over->end.kind == BoundKind::current)) {
                return sql_error_at("42P20", "frame starting from following row cannot have preceding rows", over->end.pos);
            }
        }
    }
    if (w.mode == ast::FrameMode::groups && w.order.empty()) {
        return sql_error_at("42P20", "GROUPS mode requires an ORDER BY clause", over->pos);
    }
    const char* construct = w.mode == ast::FrameMode::rows ? "ROWS" : w.mode == ast::FrameMode::range ? "RANGE" : "GROUPS";
    auto offset = [&](const ast::FrameBound& fb, WinBound& wb) -> Expected<void> {
        wb.kind = fb.kind;
        if (fb.n) {
            if (w.mode == ast::FrameMode::range && w.order.size() != 1) {
                return sql_error_at("42P20", "RANGE with offset PRECEDING/FOLLOWING requires exactly one ORDER BY column", over->pos);
            }
            Scope none;
            auto b = expr(*fb.n, none);
            if (!b) {
                // H-R6: a column of the query: parse_clause.c's checkExprIsVarFree
                // (42P10 at the column), not an unknown column.
                if (sqlstate(b.error()) == "42703" || sqlstate(b.error()) == "42P01") {
                    InWin guard(s.in_win);
                    if (auto again = expr(*fb.n, s); again && has_column_ref(**again)) {
                        return sql_error_at("42P10", std::format("argument of {} must not contain variables", construct),
                                            first_column_pos(*fb.n));
                    }
                }
                return Unexpected(std::move(b.error()));
            }
            wb.n = *b;
        }
        return {};
    };
    if (w.mode != ast::FrameMode::none) {
        LOGOS_TRY_VOID(offset(over->start, w.start));
        LOGOS_TRY_VOID(offset(over->end, w.end));
    }
    for (size_t bi = 0; bi < 2; bi++) {
        WinBound* wb = bi ? &w.end : &w.start;
        if (!wb->n) continue;
        const ExprRef ax = bi ? over->end.n : over->start.n;
        if (w.mode == ast::FrameMode::range) {
            const TypeId ot = w.order[0]->type.id;
            const bool temporal = ot == TypeId::date || ot == TypeId::time || ot == TypeId::timestamp
                                  || ot == TypeId::timestamptz || ot == TypeId::interval;
            if (!is_integer(ot) && !is_float(ot) && ot != TypeId::numeric && !temporal) {
                return sql_error_at("0A000", std::format("RANGE with offset PRECEDING/FOLLOWING is not supported for column type {}",
                                                         tname(w.order[0]->type)), leftmost_pos(ax));
            }
            // The in_range functions' offset types (int2/4/8 for an integer,
            // float8 for a float, numeric, interval) the offset must take
            // implicitly.
            const TypeId xt = is_unknown(wb->n) ? TypeId::unknown : wb->n->type.id;
            const bool fits = xt == TypeId::unknown || (temporal ? xt == TypeId::interval
                                                       : is_integer(ot) ? is_integer(xt)
                                                       : is_float(ot)   ? is_integer(xt) || is_float(xt) || xt == TypeId::numeric
                                                                        : is_integer(xt) || xt == TypeId::numeric);
            if (!fits) {
                return Unexpected(with_position(
                    std::move(sql_error_detail_hint("0A000", std::format("RANGE with offset PRECEDING/FOLLOWING is not supported for column type {} and offset type {}",
                                                                  tname(w.order[0]->type), tname(wb->n->type)),
                                             "", "Cast the offset value to an appropriate type.").error()),
                    leftmost_pos(ax)));
            }
            LOGOS_TRY(wb->n, coerce(wb->n, SqlType{temporal ? TypeId::interval : is_integer(ot) ? TypeId::int8 : is_float(ot) ? TypeId::float8 : ot}));
        }
        else {
            LOGOS_TRY(wb->n, coerce(wb->n, SqlType{TypeId::int8}));
        }
    }

    auto nofn = [&] {
        std::string sig = std::string(name) + "(";
        for (size_t i = 0; i < args.size(); i++) sig += (i ? ", " : "") + tname(args[i]->type);
        return missing_function(sig + ")", name, args.size());
    };
    auto int_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i]) || is_integer(args[i]->type.id)) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::int4}));
            return {};
        }
        return nofn();
    };
    auto any_arg = [&](size_t i) -> Expected<void> {
        if (is_unknown(args[i])) {
            LOGOS_TRY(args[i], coerce(args[i], SqlType{TypeId::text}));
        }
        return {};
    };
    switch (w.fn) {
        case WinFn::row_number:
        case WinFn::rank:
        case WinFn::dense_rank: {
            if (!args.empty() || e.star()) return nofn();
            w.type = SqlType{TypeId::int8};
            break;
        }
        case WinFn::percent_rank:
        case WinFn::cume_dist: {
            if (!args.empty() || e.star()) return nofn();
            w.type = SqlType{TypeId::float8};
            break;
        }
        case WinFn::ntile: {
            if (args.size() != 1) return nofn();
            LOGOS_TRY_VOID(int_arg(0));
            w.type = SqlType{TypeId::int4};
            break;
        }
        case WinFn::lag:
        case WinFn::lead: {
            if (args.empty() || args.size() > 3) return nofn();
            LOGOS_TRY_VOID(any_arg(0));
            if (args.size() > 1) {
                LOGOS_TRY_VOID(int_arg(1));
            }
            if (args.size() > 2) {
                LOGOS_TRY(auto u, unify({args[0], args[2]}, name));
                args[0] = u[0];
                args[2] = u[1];
            }
            w.type = args[0]->type;
            break;
        }
        case WinFn::first_value:
        case WinFn::last_value: {
            if (args.size() != 1) return nofn();
            LOGOS_TRY_VOID(any_arg(0));
            w.type = args[0]->type;
            break;
        }
        case WinFn::nth_value: {
            if (args.size() != 2) return nofn();
            LOGOS_TRY_VOID(any_arg(0));
            LOGOS_TRY_VOID(int_arg(1));
            w.type = args[0]->type;
            break;
        }
        case WinFn::aggregate: {
            if (e.star()) {
                if (w.agg.fn != AggFn::count) return nofn();
                w.agg.fn = AggFn::count_star;
                w.agg.type = SqlType{TypeId::int8};
            }
            else {
                // H-R6: string_agg's and json_object_agg's second argument too.
                const bool two = w.agg.fn == AggFn::string_agg || w.agg.fn == AggFn::json_object_agg;
                if (args.size() != (two ? 2u : 1u)) return nofn();
                w.agg.arg = args[0];
                if (two) w.agg.arg2 = args[1];
                LOGOS_TRY_VOID(agg_type(w.agg, name));
                args[0] = w.agg.arg;
                if (two) args[1] = w.agg.arg2;
            }
            w.type = w.agg.type;
            break;
        }
    }
    w.args = std::move(args);
    auto r = mk(BK::window, w.type);
    r->index = int(s.wins->size());
    r->name = name;
    s.wins->push_back(std::move(w));
    set_key(*r);
    return r;
}
namespace binder_impl {

// PostgreSQL's parameters of the functions that take arguments by name: the
// name, and the default as a literal ("" required; "s:" a string, "b:" a
// boolean, "i:" an integer, "d:" a decimal).
struct NamedParams {
    std::string_view fn;
    std::vector<std::pair<std::string_view, std::string_view>> params;
};

const std::vector<NamedParams>& named_params()
{
    static const std::vector<NamedParams> table = [] {
        std::vector<NamedParams> t;
        const std::vector<std::pair<std::string_view, std::string_view>> path = {
            {"target", ""}, {"path", ""}, {"vars", "s:{}"}, {"silent", "b:false"}};
        for (std::string_view f: {"jsonb_path_exists", "jsonb_path_match", "jsonb_path_query", "jsonb_path_query_array",
                                  "jsonb_path_query_first", "jsonb_path_exists_tz", "jsonb_path_match_tz", "jsonb_path_query_tz",
                                  "jsonb_path_query_array_tz", "jsonb_path_query_first_tz"}) {
            t.push_back({f, path});
        }
        t.push_back({"jsonb_set", {{"jsonb_in", ""}, {"path", ""}, {"replacement", ""}, {"create_if_missing", "b:true"}}});
        t.push_back({"jsonb_set_lax", {{"jsonb_in", ""}, {"path", ""}, {"replacement", ""}, {"create_if_missing", "b:true"},
                                       {"null_value_treatment", "s:use_json_null"}}});
        t.push_back({"jsonb_insert", {{"jsonb_in", ""}, {"path", ""}, {"replacement", ""}, {"insert_after", "b:false"}}});
        t.push_back({"jsonb_strip_nulls", {{"target", ""}, {"strip_in_arrays", "b:false"}}});
        t.push_back({"json_strip_nulls", {{"target", ""}, {"strip_in_arrays", "b:false"}}});
        t.push_back({"make_interval", {{"years", "i:0"}, {"months", "i:0"}, {"weeks", "i:0"}, {"days", "i:0"}, {"hours", "i:0"},
                                       {"mins", "i:0"}, {"secs", "d:0.0"}}});
        return t;
    }();
    return table;
}
}   // namespace binder_impl

Expected<std::optional<Expr>> Binder::named_args(const Expr& e, Scope& s)
{
    if (e.arg_names.empty() && e.variadic < 0) return std::optional<Expr>{};
    const std::string& name = e.op;
    // parse_func.c's checks of the names.
    bool named = false;
    for (size_t i = 0; i < e.arg_names.size(); i++) {
        if (e.arg_names[i].empty()) {
            if (named) return sql_error_at("42601", "positional argument cannot follow named argument", uint32_t(e.args[i]->pos));
            continue;
        }
        named = true;
        for (size_t j = 0; j < i; j++) {
            if (e.arg_names[j] == e.arg_names[i]) {
                return sql_error_at("42601", std::format("argument name \"{}\" used more than once", e.arg_names[i]),
                                    uint32_t(e.arg_name_pos[i]));
            }
        }
    }
    // The signature PostgreSQL's message shows: the types, the names.
    auto missing = [&](std::string_view detail) -> Unexpected {
        std::string sig = std::string(name) + "(";
        for (size_t i = 0; i < e.args.size(); i++) {
            auto b = expr(*e.args[i], s);
            if (i) sig += ", ";
            if (i < e.arg_names.size() && !e.arg_names[i].empty()) sig += e.arg_names[i] + " => ";
            if (int(i) == e.variadic) sig += "VARIADIC ";
            sig += b ? tname((*b)->type) : std::string("unknown");
        }
        return sql_error_detail_hint("42883", std::format("function {}) does not exist", sig), detail,
                                     detail.starts_with("No function of that name accepts the given argument types")
                                         ? "You might need to add explicit type casts." : "");
    };
    Expr r = e;
    r.arg_names.clear();
    r.variadic = -1;
    if (e.variadic >= 0) {
        if (e.variadic + 1 != int(e.args.size()) || named) {
            return missing("No function of that name accepts the given argument types.");
        }
        // A function whose last parameter is variadic, its array given whole: the
        // engine's form of the same call.
        // The operands cast to the function's parameters' types, as its call would.
        auto op = [&](std::string o, std::string_view t0) {
            Expr b;
            b.kind = EK::binary;
            b.pos = e.pos;
            b.op = std::move(o);
            for (auto [a, t]: {std::pair{e.args[0], std::string(t0)}, std::pair{e.args[1], std::string("text[]")}}) {
                auto c = std::make_shared<Expr>();
                c->kind = EK::cast;
                c->pos = a->pos;
                c->args = {a};
                c->type.name = t;
                b.args.push_back(std::move(c));
            }
            return b;
        };
        if (name == "jsonb_delete" && e.args.size() == 2) return std::optional<Expr>{op("-", "jsonb")};
        if ((name == "json_extract_path" || name == "jsonb_extract_path") && e.args.size() == 2) {
            return std::optional<Expr>{op("#>", name.starts_with("jsonb") ? "jsonb" : "json")};
        }
        if ((name == "json_extract_path_text" || name == "jsonb_extract_path_text") && e.args.size() == 2) {
            return std::optional<Expr>{op("#>>", name.starts_with("jsonb") ? "jsonb" : "json")};
        }
        if ((name == "concat" && e.args.size() == 1) || (name == "concat_ws" && e.args.size() == 2)) {
            // concat's NULLs skipped, as array_to_string's.
            r.op = "array_to_string";
            if (name == "concat") {
                auto sep = std::make_shared<Expr>();
                sep->kind = EK::literal;
                sep->lit = Lit::string;
                sep->pos = e.pos;
                r.args.push_back(std::move(sep));
            }
            else {
                std::swap(r.args[0], r.args[1]);
            }
            return std::optional<Expr>{std::move(r)};
        }
        if (auto rt = range_type_named(st_, name); rt && rt->id == TypeId::multirange && e.args.size() == 1) {
            // G14: a multirange's constructor given its ranges' array.
            r.op = "\x01multirange_array";
            r.text = name;
            return std::optional<Expr>{std::move(r)};
        }
        return sql_error("0A000", std::format("VARIADIC arguments of {} are not supported", name));
    }
    const auto& table = named_params();
    const auto it = std::ranges::find(table, std::string_view(name), &NamedParams::fn);
    if (it == table.end()) return missing("No function of that name accepts the given argument names.");
    const auto& ps = it->params;
    size_t positional = 0;
    while (positional < e.arg_names.size() && e.arg_names[positional].empty()) positional++;
    if (e.args.size() > ps.size()) return missing("No function of that name accepts the given number of arguments.");
    std::vector<ExprP> slots(ps.size());
    for (size_t i = 0; i < positional; i++) slots[i] = e.args[i];
    for (size_t i = positional; i < e.args.size(); i++) {
        const auto p = std::ranges::find(ps, std::string_view(e.arg_names[i]), &std::pair<std::string_view, std::string_view>::first);
        if (p == ps.end()) return missing("No function of that name accepts the given argument names.");
        const size_t k = size_t(p - ps.begin());
        if (k < positional) return missing("In the closest available match, an argument was specified both positionally and by name.");
        slots[k] = e.args[i];
    }
    size_t last = 0;
    for (size_t k = 0; k < slots.size(); k++) {
        if (slots[k]) last = k + 1;
    }
    r.args.clear();
    for (size_t k = 0; k < last; k++) {
        if (!slots[k]) {
            const auto d = ps[k].second;
            if (d.empty()) return missing("In the closest available match, not all required arguments were supplied.");
            auto lit = std::make_shared<Expr>();
            lit->kind = EK::literal;
            lit->pos = e.pos;
            lit->lit = d[0] == 's' ? Lit::string : d[0] == 'b' ? Lit::boolean : d[0] == 'i' ? Lit::integer : Lit::decimal;
            lit->text = std::string(d.substr(2));
            slots[k] = std::move(lit);
        }
        r.args.push_back(slots[k]);
    }
    for (size_t k = last; k < ps.size(); k++) {
        if (ps[k].second.empty()) return missing("In the closest available match, not all required arguments were supplied.");
    }
    return std::optional<Expr>{std::move(r)};
}
}   // namespace memoria::sql

