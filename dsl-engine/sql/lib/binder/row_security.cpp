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

BExprP int8_const(int64_t v)
{
    return constant(Value::of_int(TypeId::int8, v), SqlType{TypeId::int8});
}

BExprP fact_call(SessionFact f, std::vector<BExprP> args)
{
    args.insert(args.begin(), constant(Value::of_int(TypeId::int4, int64_t(f)), SqlType{TypeId::int4}));
    return call(Fn::session_fact, SqlType{TypeId::boolean}, std::move(args));
}

BExprP bool_call(Fn f, std::vector<BExprP> args)
{
    return call(f, SqlType{TypeId::boolean}, std::move(args));
}
}   // namespace binder_impl
   // namespace binder_impl

BExprP bool_and(BExprP a, BExprP b)
{
    return bool_call(Fn::and_, {std::move(a), std::move(b)});
}

BExprP Binder::rls_applies_expr(const Table& t)
{
    const int64_t as = perm_as() ? int64_t(*perm_as()) : -1;
    // check_perms asks first (row_security off: the statement's error, whatever its rows).
    if (st_.has_roles()) {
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

BExprP Binder::rls_member_expr(const Policy& pol)
{
    if (pol.roles.empty() || std::ranges::find(pol.roles, uint64_t(0)) != pol.roles.end()) return nullptr;   // PUBLIC
    std::vector<BExprP> args{int8_const(perm_as() ? int64_t(*perm_as()) : -1)};
    for (uint64_t r: pol.roles) args.push_back(int8_const(int64_t(r)));
    return fact_call(SessionFact::rls_member, std::move(args));
}

Expected<BExprP> Binder::rls_qual(const Table& t, const Policy& pol, bool check, const std::string& alias)
{
    const auto& e = check && pol.check_expr ? pol.check_expr : pol.using_expr;
    if (!e) return BExprP{};
    if (std::ranges::find(rls_tables_, t.oid) != rls_tables_.end()) {
        return Unexpected(unplaced(sql_error("42P17", std::format("infinite recursion detected in policy for relation \"{}\"", t.name)).error()));
    }
    rls_tables_.push_back(t.oid);
    auto r = bind_over_base(*e, t, alias, std::make_shared<std::vector<uint8_t>>(t.cols.size(), uint8_t(0)), "policy expressions");
    rls_tables_.pop_back();
    if (!r) return Unexpected(unplaced(std::move(r).error()));
    return policy_boolean(*r);
}

Expected<BExprP> Binder::bind_policy_expr(const Expr& e, const Table& t)
{
    LOGOS_TRY(auto b, bind_over_base(e, t, "", std::make_shared<std::vector<uint8_t>>(t.cols.size(), uint8_t(0)), "policy expressions"));
    return policy_boolean(b);
}

Expected<BExprP> Binder::policy_boolean(BExprP b)
{
    if (is_unknown(b)) { LOGOS_TRY(b, coerce(b, SqlType{TypeId::boolean})); }
    if (b->type.id != TypeId::boolean) {
        return sql_error("42804", std::format("argument of POLICY must be type boolean, not type {}", type_name(b->type)));
    }
    return b;
}

Expected<BExprP> Binder::rls_filter(const Table& t, std::string_view cmds, const std::string& alias)
{
    if (!t.rls) return BExprP{};
    BExprP all;
    for (char c: cmds) {
        BExprP perm;
        std::vector<BExprP> parts;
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
    if (!all) return BExprP{};
    return bool_call(Fn::or_, {bool_call(Fn::not_, {rls_applies_expr(t)}), all});
}

Expected<void> Binder::rls_checks(const Table& t, char cmd, bool select, Checks& out, char using_mark)
{
    if (!t.rls) return {};
    auto gate = [&](BExprP x) { return bool_call(Fn::or_, {bool_call(Fn::not_, {rls_applies_expr(t)}), x}); };
    auto add = [&](char c, bool force_using) -> Expected<void> {
        BExprP perm;
        std::vector<std::pair<std::string, BExprP>> restr;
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
        out.emplace_back(mark, gate(perm ? perm : constant(Value::of_bool(false), SqlType{TypeId::boolean})));
        if (!perm) return {};
        for (auto& [n, x]: restr) out.emplace_back(mark + n, gate(x));
        return {};
    };
    LOGOS_TRY_VOID(add(cmd, using_mark != 0));
    if (select) { LOGOS_TRY_VOID(add('r', true)); }
    return {};
}
}   // namespace memoria::sql

