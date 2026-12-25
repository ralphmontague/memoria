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

// The binder (docs/sql-architecture-design.md, M1): row security (docs/sql-pg-gaps-design.md, G16).

#include "internal.hpp"

namespace memoria::sql {

namespace binder_impl {

SExpr int8_const(int64_t v)
{
    return constant(Value::of_int(TypeId::int8, v), SqlType{TypeId::int8});
}

SExpr fact_call(SessionFact f, std::vector<SExpr> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::session_fact, SqlType{TypeId::boolean}, std::move(args));
}

SExpr bool_call(Fn f, std::vector<SExpr> args)
{
    return call(f, SqlType{TypeId::boolean}, std::move(args));
}
}   // namespace binder_impl

SExpr bool_and(SExpr a, SExpr b)
{
    const auto in = scope_of(a);
    return bool_call(Fn::and_, {std::move(a), std::move(b)});
}

SExpr Binder::rls_applies_expr(const Table& t)
{
    const int64_t as = perm_as() ? int64_t(*perm_as()) : -1;
    // check_perms asks first (row_security off: the statement's error, whatever its rows).
    if (st_.catalog().has_roles()) {
        const bool seen = std::ranges::any_of(perms, [&](const PermNeed& n) {
            return n.kind == 'R' && n.rid == t.oid && n.as == (as < 0 ? std::nullopt : std::optional<uint64_t>(uint64_t(as)));
        });
        if (!seen) {
            PermNeed n;
            n.rid = t.oid;
            n.kind = 'R';
            n.name = t.name;
            if (as >= 0) n.as = uint64_t(as);
            perms.push_back(std::move(n));
        }
    }
    return fact_call(SessionFact::rls_applies, {int8_const(int64_t(t.oid)), int8_const(as)});
}

SExpr Binder::rls_member_expr(const Policy& pol)
{
    if (pol.roles.empty() || std::ranges::find(pol.roles, uint64_t(0)) != pol.roles.end()) return nullptr;   // PUBLIC
    std::vector<SExpr> args{int8_const(perm_as() ? int64_t(*perm_as()) : -1)};
    for (uint64_t r: pol.roles) args.push_back(int8_const(int64_t(r)));
    return fact_call(SessionFact::rls_member, std::move(args));
}

Expected<SExpr> Binder::rls_qual(const Table& t, const Policy& pol, bool check, const std::string& alias)
{
    const auto& e = check && pol.check_expr ? pol.check_expr : pol.using_expr;
    if (!e) return SExpr{};
    if (std::ranges::find(rls_tables_, t.oid) != rls_tables_.end()) {
        return Unexpected(unplaced(sql_error("42P17", std::format("infinite recursion detected in policy for relation \"{}\"", t.name)).error()));
    }
    rls_tables_.push_back(t.oid);
    auto r = bind_over_base(*e, t, alias, std::make_shared<std::vector<uint8_t>>(t.cols.size(), uint8_t(0)), "policy expressions");
    rls_tables_.pop_back();
    if (!r) return Unexpected(unplaced(std::move(r).error()));
    return policy_boolean(*r);
}

Expected<BExprP> Binder::bind_policy_expr(ExprRef e, const Table& t)
{
    const auto in = doc_.scope(st_);
    LOGOS_TRY(auto b, bind_over_base(e, t, "", std::make_shared<std::vector<uint8_t>>(t.cols.size(), uint8_t(0)), "policy expressions"));
    LOGOS_TRY(b, policy_boolean(b));
    return compile(std::move(b));
}

Expected<SExpr> Binder::policy_boolean(SExpr b)
{
    if (is_unknown(b)) { LOGOS_TRY(b, coerce(b, SqlType{TypeId::boolean})); }
    if (b->get_type().id != TypeId::boolean) {
        return sql_error("42804", std::format("argument of POLICY must be type boolean, not type {}", type_name(b->get_type())));
    }
    return b;
}

Expected<SExpr> Binder::rls_filter(const Table& t, std::string_view cmds, const std::string& alias)
{
    const auto in = doc_.scope(st_);
    if (!t.rls) return SExpr{};
    SExpr all;
    for (char c: cmds) {
        SExpr perm;
        std::vector<SExpr> parts;
        for (const auto& pol: t.policies) {
            if (!pol.applies_to(c)) continue;
            LOGOS_TRY(auto q, rls_qual(t, pol, false, alias));
            if (!q) continue;
            auto m = rls_member_expr(pol);
            if (pol.permissive) {
                auto x = m ? bool_call(Fn::and_, {m, q}) : q;
                perm = perm ? bool_call(Fn::or_, {perm, x}) : x;
            }
            else {
                parts.push_back(m ? bool_call(Fn::or_, {bool_call(Fn::not_, {m}), q}) : q);
            }
        }
        if (!perm) parts = {constant(Value::of_bool(false), SqlType{TypeId::boolean})};
        else parts.insert(parts.begin(), perm);
        auto cp = and_all(parts);
        all = all ? bool_call(Fn::and_, {all, cp}) : cp;
    }
    if (!all) return SExpr{};
    return bool_call(Fn::or_, {bool_call(Fn::not_, {rls_applies_expr(t)}), all});
}

Expected<void> Binder::rls_checks(const Table& t, char cmd, bool select, Checks& out, char using_mark)
{
    const auto in = doc_.scope(st_);
    if (!t.rls) return {};
    auto gate = [&](SExpr x) { return bool_call(Fn::or_, {bool_call(Fn::not_, {rls_applies_expr(t)}), x}); };
    auto put = [&](std::string name, SExpr x) -> Expected<void> {
        LOGOS_TRY(auto e, compile(gate(std::move(x))));
        out.emplace_back(std::move(name), std::move(e));
        return {};
    };
    auto add = [&](char c, bool force_using) -> Expected<void> {
        SExpr perm;
        std::vector<std::pair<std::string, SExpr>> restr;
        for (const auto& pol: t.policies) {
            if (!pol.applies_to(c)) continue;
            LOGOS_TRY(auto q, rls_qual(t, pol, !force_using, ""));
            if (!q) continue;
            auto m = rls_member_expr(pol);
            if (pol.permissive) {
                auto x = m ? bool_call(Fn::and_, {m, q}) : q;
                perm = perm ? bool_call(Fn::or_, {perm, x}) : x;
            }
            else {
                restr.emplace_back(pol.name, m ? bool_call(Fn::or_, {bool_call(Fn::not_, {m}), q}) : q);
            }
        }
        const std::string mark = using_mark ? std::string{'\x03', using_mark} : std::string("\x03");
        LOGOS_TRY_VOID(put(mark, perm ? perm : constant(Value::of_bool(false), SqlType{TypeId::boolean})));
        if (!perm) return {};
        for (auto& [n, x]: restr) { LOGOS_TRY_VOID(put(mark + n, x)); }
        return {};
    };
    LOGOS_TRY_VOID(add(cmd, using_mark != 0));
    if (select) { LOGOS_TRY_VOID(add('r', true)); }
    return {};
}
}   // namespace memoria::sql

