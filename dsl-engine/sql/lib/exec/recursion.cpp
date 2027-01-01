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

// Who asks, and gives on each row of the relation that it asks, as it comes: those of other questions too, which the reader refuses.
struct Asking {
    size_t rel;
    const Sink& sink;
};

// False: nobody wants more rows.
Expected<bool> run_rule(const Plan& p, size_t i, Recursion& r, Ctx& ctx, const Asking* to_whom = nullptr)
{
    const size_t at = p.recursion->rules[i].to;
    const auto& choice = p.recursion->rels[at].choice;
    Relation& to = *r.rels[at];
    return run(*p.inputs[i], ctx, [&](RowRef t) -> Expected<bool> {
        if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
        if (!choice.empty()) {
            LOGOS_TRY(const bool free, r.take(choice, at, t));
            if (!free) return true;
        }
        LOGOS_TRY(const bool fresh, to.insert(t));
        return fresh && to_whom && to_whom->rel == at ? give(to_whom->sink, t, ctx) : Expected<bool>(true);
    });
}

// Round after round, until one has nothing new. False: nobody wants more rows, in the middle of a round.
Expected<bool> go_on(const Plan& p, Recursion& r, Ctx& ctx, const Asking* to_whom = nullptr)
{
    const RecursionSpec& s = *p.recursion;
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
        if (!more) return true;
        if (round == CompileAt && jit == JitMode::auto_ && rows >= CompileRows) {
            std::vector<Plan*> rules;
            for (size_t i = 0; i < s.rules.size(); i++) {
                if (s.rules[i].fresh >= 0) rules.push_back(p.inputs[i].get());
            }
            jit_compile(rules);
        }
        for (size_t i = 0; i < s.rules.size(); i++) {
            const int of = s.rules[i].fresh;
            if (of < 0 || r.rels[size_t(of)]->hi == r.rels[size_t(of)]->mark) continue;
            LOGOS_TRY(const bool all, run_rule(p, i, r, ctx, to_whom));
            if (!all) return false;
        }
    }
}

}

Recursion::Recursion(const RecursionSpec& s)
{
    for (const auto& rel: s.rels) {
        rels.push_back(std::make_unique<Relation>(rel.types));
        auto& sets = taken.emplace_back();
        for (const auto& key: rel.choice) {
            std::vector<SqlType> types;
            for (const int c: key) types.push_back(rel.types[size_t(c)]);
            sets.emplace_back(types);
        }
    }
}

Expected<bool> Recursion::take(const std::vector<std::vector<int>>& choice, size_t rel, RowRef row)
{
    keys.resize(std::max(keys.size(), choice.size()));
    for (size_t k = 0; k < choice.size(); k++) {
        keys[k].clear();
        for (const int c: choice[k]) keys[k].push_back(row[size_t(c)]);
        if (taken[rel][k].find(keys[k]) >= 0) return false;
    }
    for (size_t k = 0; k < choice.size(); k++) { LOGOS_TRY_VOID(taken[rel][k].insert(keys[k])); }
    return true;
}

Expected<Relation*> relation_of(const Plan& p, Ctx& ctx)
{
    if (p.rel) return p.rel;
    auto at = ctx.recursions.find(p.recursion.get());
    if (at == ctx.recursions.end()) {
        if (p.inputs.empty()) return sql_error("XX000", "a rule of a recursion is run outside it");
        auto r = std::make_shared<Recursion>(*p.recursion);
        ctx.recursions.emplace(p.recursion.get(), r);
        const Plan& rules = *p.inputs[0];
        for (size_t i = 0; i < rules.inputs.size(); i++) {
            if (p.recursion->rules[i].fresh < 0) { LOGOS_TRY_VOID(run_rule(rules, i, *r, ctx)); }
        }
        LOGOS_TRY_VOID(go_on(rules, *r, ctx));
        return r->rels[size_t(p.cte)].get();
    }
    return at->second->rels[size_t(p.cte)].get();
}

// The rows that answer are there then: those of a question that was asked before are there already. (Each rule reads a question or what
// one has brought, so a round begins with the new one.) Or, where they stream, they have been given: null, and whether more are wanted.
static Expected<std::optional<bool>> ask(const Plan& p, RowRef question, Ctx& ctx, const Sink& sink)
{
    const auto r = ctx.recursions.at(p.recursion.get());
    LOGOS_TRY(const bool fresh, r->rels[size_t(p.asked)]->insert(question));
    if (!fresh) return std::nullopt;
    const Asking to{size_t(p.cte), sink};
    LOGOS_TRY(const bool all, go_on(*p.inputs[0], *r, ctx, p.recursion->streams ? &to : nullptr));
    if (!all) ctx.recursions.erase(p.recursion.get());        // it stands in the middle of a round
    return p.recursion->streams ? std::optional(all) : std::nullopt;
}

Expected<bool> run_relation(const Plan& p, Ctx& ctx, const Sink& sink)
{
    Row key(p.exprs.size());
    for (size_t i = 0; i < key.size(); i++) {
        LOGOS_TRY(key[i], eval(*p.exprs[i], RowRef{}, ctx));
        if (key[i].null) return true;
    }
    LOGOS_TRY(Relation* const rel, relation_of(p, ctx));
    if (p.asked >= 0) {
        LOGOS_TRY(const auto given, ask(p, key, ctx, sink));
        if (given) return *given;
    }
    const auto [from, to] = rows_of_round(*rel, p.round);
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
