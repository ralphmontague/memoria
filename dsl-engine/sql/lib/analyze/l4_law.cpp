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

// M5's laws L3a and L3b (docs/sql-l4-design.md): a plan the binder makes, lifted to L4 (as
// planned, then unplanned), verified and lowered back (planned again), is the same plan.

#include "internal.hpp"
#include "l4_row.hpp"
#include "row_planner.hpp"

#include <memoria/sql/errors.hpp>

#include <format>

namespace memoria::sql {

namespace {

// L3a (`log` null) or L3b.
Expected<void> law(const Plan& p, StoreAccess& st, const BlockLog* log, const char* name)
{
    RowEnv env;
    env.st = &st;
    auto doc = lift(p, env, log);
    if (!doc) return sql_error("XX000", std::format("M5 {}: {}", name, sql_message(doc.error())));
    if (auto v = verify_l4(*doc); !v) {
        return sql_error("XX000", std::format("M5 {}: the lifted plan does not verify: {}\n{}", name, sql_message(v.error()), l4_text(*doc, env)));
    }
    auto back = lower(*doc, env);
    if (!back) return sql_error("XX000", std::format("M5 {}: {}", name, sql_message(back.error())));
    if (auto d = plan_diff(p, **back); !d.empty()) {
        // The two plans as L4 (planned), and what was lowered.
        RowEnv e2;
        std::string was = "?", got = "?";
        if (auto a = lift(p, e2)) was = l4_text(*a, e2);
        if (auto b = lift(**back, e2)) got = l4_text(*b, e2);
        return sql_error("XX000", std::format("M5 {}: lowered back, the plan differs at {}\n{}\nplanned:\n{}\nlowered:\n{}", name, d,
                                              l4_text(*doc, env), was, got));
    }
    return {};
}

}   // namespace

Expected<PlanP> Binder::bind_query_l4(QueryRef q)
{
    // The planner's blocks and joins kept while the query binds (an outer bind's log, when
    // this one is inside it).
    BlockLog own;
    BlockLog* const outer = block_log;
    if (!outer) block_log = &own;
    auto bound = [&]() -> Expected<PlanP> {
        if (check_resolutions.load(std::memory_order_relaxed)) return bind_query_checked(q);
        const auto in = doc_.scope(st_);
        LOGOS_TRY(auto r, query(q, nullptr, nullptr));
        return compile(std::move(r));
    };
    auto p = bound();
    BlockLog* const log = block_log;
    auto r = [&]() -> Expected<void> {
        if (!p) return {};
        LOGOS_TRY_VOID(law(**p, st_, nullptr, "L3a"));
        l4_checked.fetch_add(1, std::memory_order_relaxed);
        if (plan_seen) plan_seen(**p);
        if (!log->blocks.empty() || !log->pairs.empty()) {
            LOGOS_TRY_VOID(law(**p, st_, log, "L3b"));
            l4_replanned.fetch_add(1, std::memory_order_relaxed);
        }
        return {};
    }();
    if (!outer) block_log = nullptr;
    if (!r) return Unexpected(std::move(r.error()));
    return p;
}

}   // namespace memoria::sql
