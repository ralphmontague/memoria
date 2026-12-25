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

#include "internal.hpp"

namespace memoria::sql {

using namespace session_impl;

namespace {

// A setting no bind can read: the client's name, a transaction's modes, a client's own.
bool apart(std::string_view name)
{
    return name == "application_name" || name.starts_with("transaction_") || clients_own_param(name);
}

bool same(const PlanCache::Settings& a, const PlanCache::Settings& b)
{
    auto x = a.begin();
    auto y = b.begin();
    while (true) {
        while (x != a.end() && apart(x->first)) ++x;
        while (y != b.end() && apart(y->first)) ++y;
        if (x == a.end() || y == b.end()) return x == a.end() && y == b.end();
        if (*x != *y) return false;
        ++x;
        ++y;
    }
}

// Whether `p`'s plan may be run for a later statement of its text: a SELECT without
// statements in its WITH (they hold runs of their own) or notices (each parse gives its own).
bool repeatable(const Prepared& p)
{
    return p.stmt->kind == SK::select && p.plan && !p.ctes && p.cte_stmts.empty() && p.parse_notices.empty() && !p.resolutions;
}

// What a run and its holder left in `p`: gone, the plan as bound.
void end_run(Prepared& p)
{
    if (p.producer) {
        StackAnchor anchor;
        stop_producer(p);
    }
    p.executed = false;
    p.stop_rows = false;
    p.sink = nullptr;
    p.cursor = nullptr;
    p.streamed = 0;
    p.next = 0;
    p.changes = 0;
    p.rows = Rows();
    p.rows_plan.reset();
    p.current = Row();
    p.run_pool.clear();
    p.params.clear();
    p.param_pool.clear();
    p.notices.clear();
    p.parse_notices.clear();
    p.tag.clear();
    p.tag_override.clear();
    p.snapshot_rows.clear();
    p.stmt_rows.reset();
    p.copy_io = {};
    p.fixed_shape = false;
    p.shape.clear();
    p.shape_names.clear();
}

}   // namespace

Expected<std::vector<StmtP>> PlanCache::parse(std::string_view text)
{
    if (limit_ == 0 || text.size() > MaxText) return parse_sql(text);
    if (auto it = by_text_.find(text); it != by_text_.end()) {
        it->second->used = ++clock_;
        return std::vector<StmtP>{it->second->stmt};
    }
    LOGOS_TRY(auto stmts, parse_sql(text));
    if (stmts.size() != 1 || stmt_handler(stmts[0]->kind).ddl) return stmts;
    const uint64_t h = std::hash<std::string_view>{}(text) | 1;   // 0: an empty slot
    if (!std::ranges::contains(seen_, h)) {
        seen_[seen_at_++ % seen_.size()] = h;
        return stmts;
    }
    make_room();
    auto e = std::make_shared<Entry>();
    e->text = text;
    e->stmt = stmts[0];
    e->used = ++clock_;
    by_stmt_.emplace(e->stmt.get(), e);
    by_text_.emplace(e->text, e);
    return stmts;
}

std::shared_ptr<Prepared> PlanCache::take(const StmtP& s, std::span<const SqlType> declared, uint64_t version, const Settings& settings)
{
    const auto it = by_stmt_.find(s.get());
    if (it == by_stmt_.end()) return nullptr;
    same_settings(settings);
    for (auto& x: it->second->plans) {
        if (!x || x->lent) continue;
        if (x->version == version && std::ranges::equal(x->p->declared, declared)) {
            lent_++;
            return lend(x);
        }
    }
    return nullptr;
}

std::shared_ptr<Prepared> PlanCache::keep(std::shared_ptr<Prepared> p, const Settings& settings)
{
    const auto it = by_stmt_.find(p->stmt.get());
    if (it == by_stmt_.end() || !repeatable(*p)) return p;
    same_settings(settings);
    // The place of none, else of one nobody holds: take() would have given it, were it good.
    auto& plans = it->second->plans;
    auto at = std::ranges::find(plans, nullptr);
    if (at == plans.end()) at = std::ranges::find_if(plans, [](const auto& x) { return !x->lent; });
    if (at == plans.end()) return p;
    const uint64_t version = p->version;
    *at = std::make_shared<Plan>(std::move(p), version);
    return lend(*at);
}

// The plan for one holder: back when the last of its pointers goes.
std::shared_ptr<Prepared> PlanCache::lend(std::shared_ptr<Plan> x)
{
    x->lent = true;
    Prepared* p = x->p.get();
    return {p, [x, own = x->p, cache = weak_from_this()](Prepared*) {
        if (cache.expired() || !x->p) return;   // the session ended, or the plan was given up: it ends here
        end_run(*own);
        x->lent = false;
        // Bound again meanwhile (the catalog changed under its holder), or another session's
        // now (Statement::move_to): never the plan of a version to come.
        if (own->version != x->version) x->version = ~uint64_t(0);
    }};
}

void PlanCache::give_up(Entry& e)
{
    for (auto& x: e.plans) {
        if (x) x->p.reset();
        x.reset();
    }
}

// Every kept plan is one of `settings`: those of others go.
void PlanCache::same_settings(const Settings& settings)
{
    if (same(settings_, settings)) [[likely]] return;
    settings_ = settings;
    for (auto& [s, e]: by_stmt_) give_up(*e);
}

void PlanCache::make_room()
{
    while (!by_text_.empty() && by_text_.size() >= limit_) {
        const auto it = std::ranges::min_element(by_text_, {}, [](const auto& x) { return x.second->used; });
        const EntryP e = it->second;   // its text is the key
        by_text_.erase(it);
        by_stmt_.erase(e->stmt.get());
        give_up(*e);
    }
}

void PlanCache::limit(size_t texts)
{
    limit_ = texts + 1;
    make_room();
    limit_ = texts;
}

}   // namespace memoria::sql
