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

#include "recursion.hpp"

#include <algorithm>

namespace memoria::sql {

namespace {

// A long recursion over many rows is worth compiling, as a long query is.
constexpr int CompileAt = 3;
constexpr size_t CompileRows = 4096;

Expected<void> run_rules(const Plan& p, Recursion& r, Ctx& ctx)
{
    const RecursionSpec& s = *p.recursion;
    const auto rule = [&](size_t i) -> Expected<void> {
        Relation& to = *r.rels[s.rules[i].to];
        LOGOS_TRY(const bool all, run(*p.inputs[i], ctx, [&](RowRef t) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            LOGOS_TRY(const bool fresh, to.insert(t));
            (void)fresh;
            return true;
        }));
        (void)all;
        return {};
    };
    for (size_t i = 0; i < s.rules.size(); i++) {
        if (s.rules[i].fresh < 0) { LOGOS_TRY_VOID(rule(i)); }
    }
    static const JitMode jit = jit_mode_from_env();
    for (int round = 1;; round++) {
        LOGOS_TRY_VOID(ctx.poll_interrupt());
        size_t rows = 0;
        bool more = false;
        for (auto& rel: r.rels) {
            rel->mark = rel->hi;
            rel->hi = rel->size();
            rows += rel->hi;
            more = more || rel->hi > rel->mark;
        }
        if (!more) return {};
        if (round == CompileAt && jit == JitMode::auto_ && rows >= CompileRows) {
            std::vector<Plan*> rules;
            for (size_t i = 0; i < s.rules.size(); i++) {
                if (s.rules[i].fresh >= 0) rules.push_back(p.inputs[i].get());
            }
            jit_compile(rules);
        }
        for (size_t i = 0; i < s.rules.size(); i++) {
            const int of = s.rules[i].fresh;
            if (of >= 0 && r.rels[size_t(of)]->hi > r.rels[size_t(of)]->mark) { LOGOS_TRY_VOID(rule(i)); }
        }
    }
}

}

Expected<Relation*> relation_of(const Plan& p, Ctx& ctx)
{
    if (p.rel) return p.rel;
    auto at = ctx.recursions.find(p.recursion.get());
    if (at == ctx.recursions.end()) {
        if (p.inputs.empty()) return sql_error("XX000", "a rule of a recursion is run outside it");
        auto r = std::make_shared<Recursion>();
        for (const auto& rel: p.recursion->rels) r->rels.push_back(std::make_unique<Relation>(rel.types));
        ctx.recursions.emplace(p.recursion.get(), r);
        LOGOS_TRY_VOID(run_rules(*p.inputs[0], *r, ctx));
        return r->rels[size_t(p.cte)].get();
    }
    return at->second->rels[size_t(p.cte)].get();
}

Expected<bool> run_relation(const Plan& p, Ctx& ctx, const Sink& sink)
{
    LOGOS_TRY(Relation* const rel, relation_of(p, ctx));
    const auto [from, to] = rows_of_round(*rel, p.round);
    Row key(p.exprs.size());
    for (size_t i = 0; i < key.size(); i++) {
        LOGOS_TRY(key[i], eval(*p.exprs[i], RowRef{}, ctx));
        if (key[i].null) return true;
    }
    Row out(p.types.size());
    Expected<bool> more = true;
    Expected<void> polled{};
    rel->lookup(p.bind_cols, key, from, to, [&](uint32_t row) {
        if (ctx.due()) [[unlikely]] {
            polled = ctx.poll_interrupt();
            if (!polled) return false;
        }
        rel->rows().decode(row, out);
        more = give(sink, out, ctx);
        return more && *more;
    });
    LOGOS_TRY_VOID(std::move(polled));
    return more;
}

}
