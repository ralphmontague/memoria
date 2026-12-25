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

#include "compile.hpp"
#include "l4_row.hpp"

#include <memoria/sql/errors.hpp>

#include <format>
#include <iterator>

namespace memoria::sql {

namespace {

// What is compiled of a document.
struct RowCompiled final: BindDoc::Compiled {
    Lowering lowering;
    explicit RowCompiled(const RowEnv& env): lowering(env) {}
    bool has(const void* node) const override { return lowering.lowered(node); }
};

Lowering& lowering_of(BindDoc& d)
{
    if (!d.compiled_by) d.compiled_by = std::make_unique<RowCompiled>(d.env());
    return static_cast<RowCompiled&>(*d.compiled_by).lowering;
}

// The law of a query's L4 (tests: Binder::check_l4): it verifies, and its deep copy in
// another document lowers to the same plan.
Expected<void> check_law(const RExpr& r, const Plan& p)
{
    const RowEnv& env = r.doc()->env();
    LOGOS_TRY(auto copy, BindDoc::copy_of(r));
    if (auto v = verify_l4(copy); !v) {
        return sql_error("XX000", std::format("M5 L3: the query's L4 does not verify: {}\n{}", sql_message(v.error()), l4_text(copy, env)));
    }
    auto again = lower(copy, env);
    if (!again) return sql_error("XX000", std::format("M5 L3: {}\n{}", sql_message(again.error()), l4_text(copy, env)));
    if (auto d = plan_diff(p, **again); !d.empty()) {
        return sql_error("XX000", std::format("M5 L3: a copy's plan differs at {}\n{}", d, l4_text(copy, env)));
    }
    return {};
}

}   // namespace

Expected<BExprP> compile(const SExpr& e)
{
    if (!e) return BExprP{};
    BindDoc& d = *e.doc();
    Lowering& l = lowering_of(d);
    d.write_marks();
    auto r = l.scalar(e.ref());
    d.forget_marks();
    return r;
}

Expected<PlanP> compile(const RExpr& p)
{
    if (!p) return PlanP{};
    BindDoc& d = *p.doc();
    Lowering& l = lowering_of(d);
    d.write_marks();
    auto r = l.rel(p.ref());
    d.forget_marks();
    LOGOS_TRY(auto plan, std::move(r));
    if (Binder::check_l4.load(std::memory_order_relaxed)) [[unlikely]] {
        LOGOS_TRY_VOID(check_law(p, *plan));
        Binder::l4_checked.fetch_add(1, std::memory_order_relaxed);
        if (Binder::plan_seen) Binder::plan_seen(*plan);
    }
    return plan;
}

Expected<RowChecks> compile(const std::vector<std::pair<std::string, SExpr>>& cs)
{
    RowChecks r;
    r.reserve(cs.size());
    for (const auto& [name, e]: cs) {
        LOGOS_TRY(auto x, compile(e));
        r.emplace_back(name, std::move(x));
    }
    return r;
}

Expected<void> add_checks(RowChecks& out, Expected<std::vector<std::pair<std::string, SExpr>>> more)
{
    LOGOS_TRY(auto cs, compile(std::move(more)));
    out.insert(out.end(), std::make_move_iterator(cs.begin()), std::make_move_iterator(cs.end()));
    return {};
}

Expected<std::vector<BExprP>> compile(const std::vector<SExpr>& es)
{
    std::vector<BExprP> r;
    r.reserve(es.size());
    for (const auto& e: es) {
        LOGOS_TRY(auto x, compile(e));
        r.push_back(std::move(x));
    }
    return r;
}

std::unordered_map<const BExpr*, const void*> origins(const Binder& b)
{
    std::unordered_map<const BExpr*, const void*> r;
    if (BindDoc* d = b.document(); d && d->compiled_by) {
        lowering_of(*d).each_scalar([&](const void* id, const BExprP& e) { r.emplace(e.get(), id); });
    }
    return r;
}

// The binder's calls of the row engine (analyze/bound.hpp).
namespace {
const bool row_engine_set = (row_engine = RowEngineOps{
    .reg_in = [](StoreAccess& st, TextPool& pool, std::string_view s, TypeId t) -> Expected<Value> {
        const std::vector<Value> none;
        Ctx ctx{&st, pool, none, {}, {}, {}};
        return reg_in(Value::of_text(TypeId::text, s), t, ctx);
    },
    .value = [](StoreAccess& st, TextPool& pool, const SExpr& e) -> Expected<Value> {
        const std::vector<Value> none;
        Ctx ctx{&st, pool, none, {}, {}, {}};
        LOGOS_TRY(auto x, compile(e));
        return eval(*x, RowRef{}, ctx);
    },
    .compile = [](const SExpr& e) { return compile(e); },
}, true);
}

}   // namespace memoria::sql
