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

#include "../exec/recursion.hpp"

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

// The bytes of a plan, about (docs/sql-plan-cache-design.md, M: within a factor of two of
// malloc's): its nodes and their vectors, each once; strings of a few bytes and a node's
// seldom parts are not counted.
class PlanBytes {
public:
    size_t of(const PlanP& p)
    {
        add(p);
        return bytes_;
    }

private:
    static constexpr size_t Block = 32;   // an allocation's header, a shared_ptr's counts
    size_t bytes_{};
    std::unordered_set<const void*> seen_;

    template <class T> void vec(const std::vector<T>& v)
    {
        if (v.capacity()) bytes_ += v.capacity() * sizeof(T) + 16;
    }
    void vec(const std::vector<bool>& v) { bytes_ += v.capacity() ? v.capacity() / 8 + 16 : 0; }
    void add(const std::vector<BExprP>& v)
    {
        vec(v);
        for (const auto& e: v) add(e);
    }
    void add(const BExprP& e)
    {
        if (!e || !seen_.insert(e.get()).second) return;
        bytes_ += sizeof(BExpr) + Block;
        add(e->args);
        add(e->items);
        add(e->else_);
        add(e->lhs);
        add(e->sub);
    }
    void add(const PlanP& p)
    {
        if (!p || !seen_.insert(p.get()).second) return;
        bytes_ += sizeof(Plan) + Block;
        vec(p->types);
        vec(p->names);
        vec(p->origins);
        vec(p->rows);
        vec(p->aggs);
        vec(p->wins);
        vec(p->srfs);
        if (p->order) {
            bytes_ += sizeof(OrderRead) + Block + p->order->cols.capacity();
            vec(p->order->eq);
        }
        for (const auto* v: {&p->exprs, &p->exprs2, &p->in_items}) add(*v);
        for (const auto& r: p->rows) add(r);
        for (const auto* e: {&p->pred, &p->limit, &p->offset, &p->lo, &p->hi}) add(*e);
        for (const auto& a: p->aggs) {
            for (const auto* e: {&a.arg, &a.arg2, &a.filter, &a.raw, &a.raw2}) add(*e);
            for (const auto* v: {&a.order, &a.witnesses, &a.direct}) add(*v);
        }
        for (const auto& w: p->wins) {
            for (const auto* v: {&w.args, &w.partition, &w.order}) add(*v);
        }
        for (const auto& s: p->srfs) add(s.args);
        add(p->in);
        add(p->in2);
        for (const auto& in: p->inputs) add(in);
        if (p->kind == PK::recursion) bytes_ += 128 * (p->recursion->rels.size() + p->recursion->rules.size());
        bytes_ += p->program.size();
        if (p->question) {
            bytes_ += 16 * p->program.size();           // its rules, about
            for (const auto& r: p->question->reads) add(r.plan);
        }
    }
};

size_t bytes_of(const Prepared& p)
{
    return sizeof(Prepared) + 64 + p.text.size() + PlanBytes().of(p.plan);
}

// A text's: itself, its statement (the text again, its document's chunk), the maps' nodes.
size_t bytes_of(std::string_view text)
{
    return 512 + 3 * text.size();
}

}   // namespace

PlanCache::~PlanCache()
{
    for (auto& [s, e]: by_stmt_) give_up(*e);
    refund(held_);
}

void PlanCache::budget(std::shared_ptr<PlanBudget> b)
{
    while (auto e = oldest(nullptr)) drop(std::move(e));
    budget_ = std::move(b);
}

void PlanCache::touch(Entry& e)
{
    e.used = ++clock_;
    if (budget_) e.at = budget_->now();
}

bool PlanCache::charge(uint64_t n, const Entry* keep)
{
    if (!budget_) return true;
    if (n > budget_->limit()) return false;   // never: nothing is dropped for it
    while (!budget_->take(n)) {
        budget_->press();
        auto e = oldest(keep);
        if (!e) return false;
        drop(std::move(e));
    }
    held_ += n;
    return true;
}

// `bytes` back to the budget, once.
void PlanCache::refund(uint64_t& bytes)
{
    const uint64_t n = std::exchange(bytes, 0);
    if (n == 0 || !budget_) return;
    if (&bytes != &held_) held_ -= n;
    budget_->give(n);
}

PlanCache::EntryP PlanCache::oldest(const Entry* keep) const
{
    EntryP r;
    for (const auto& [t, e]: by_text_) {
        if (e.get() != keep && (!r || e->used < r->used)) r = e;
    }
    return r;
}

void PlanCache::drop(EntryP e)
{
    by_text_.erase(e->text);
    by_stmt_.erase(e->stmt.get());
    give_up(*e);
    refund(e->bytes);
}

void PlanCache::drop_unused()
{
    if (!budget_ || !budget_->pressed()) return;
    const uint32_t now = budget_->now();
    while (budget_->pressed()) {
        auto e = oldest(nullptr);
        if (!e || now - e->at < PlanBudget::Unused) return;
        // One in use for so long (a cursor's, an open portal's): it and what is newer stay.
        if (std::ranges::any_of(e->plans, [](const auto& x) { return x && x->lent; })) return;
        drop(std::move(e));
    }
}

Expected<std::vector<StmtP>> PlanCache::parse(std::string_view text)
{
    if (!enabled() || text.size() > MaxText) return parse_sql(text);
    if (auto it = by_text_.find(text); it != by_text_.end()) {
        touch(*it->second);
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
    const uint64_t bytes = budget_ ? bytes_of(text) : 0;
    if (!charge(bytes, nullptr)) return stmts;
    auto e = std::make_shared<Entry>();
    e->text = text;
    e->stmt = stmts[0];
    e->bytes = bytes;
    touch(*e);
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
    give_up(*at);
    const uint64_t bytes = budget_ ? bytes_of(*p) : 0;
    if (!charge(bytes, it->second.get())) return p;
    const uint64_t version = p->version;
    *at = std::make_shared<Plan>(std::move(p), version, false, bytes);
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

// A plan lent is its statement's from here on, and not the budget's.
void PlanCache::give_up(std::shared_ptr<Plan>& x)
{
    if (!x) return;
    refund(x->bytes);
    x->p.reset();
    x.reset();
}

void PlanCache::give_up(Entry& e)
{
    for (auto& x: e.plans) give_up(x);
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
    while (!by_text_.empty() && by_text_.size() >= limit_) drop(oldest(nullptr));
}

void PlanCache::limit(size_t texts)
{
    limit_ = texts + 1;
    make_room();
    limit_ = texts;
}

}   // namespace memoria::sql
