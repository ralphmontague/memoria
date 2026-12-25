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

// A session's plans by statement text (docs/sql-plan-cache-design.md, C2).

#pragma once

#include "session.hpp"

#include <memoria/sql/plan_budget.hpp>
#include <memoria/sql/statement.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace memoria::sql {

struct Prepared;

// The texts of single statements seen before: each one's parse and, for a SELECT, its bound
// Prepareds, each lent to one holder at a time. Used by its session's thread.
class PlanCache: public std::enable_shared_from_this<PlanCache> {
public:
    using Settings = std::map<std::string, std::string>;

    static constexpr size_t Texts = 32;
    static constexpr size_t MaxText = 8192;
    // A text's plans: two, as a protocol's unnamed portal holds its statement in a transaction
    // while the next Parse of the same text prepares another.
    static constexpr size_t Plans = 2;

    PlanCache() = default;
    ~PlanCache();
    PlanCache(const PlanCache&) = delete;

    // parse_sql, the parse kept for a text seen twice.
    Expected<std::vector<StmtP>> parse(std::string_view text);

    // A plan kept for `s` (a statement parse() gave), lent, when it is the one a bind now
    // would make: the catalog's version, the settings, the parameters' types are its own;
    // null: bind one.
    std::shared_ptr<Prepared> take(const StmtP& s, std::span<const SqlType> declared, uint64_t version, const Settings& settings);

    // `p`, just bound, kept and lent when its statement's text is kept and it may be
    // repeated; else `p` as it is.
    std::shared_ptr<Prepared> keep(std::shared_ptr<Prepared> p, const Settings& settings);

    // At most `texts` kept, 0: none.
    void limit(size_t texts);

    // M: what is kept from now on is taken of `b`, shared with other sessions; null: no
    // bound but the texts'. What was kept goes.
    void budget(std::shared_ptr<PlanBudget> b);
    const std::shared_ptr<PlanBudget>& budget() const noexcept { return budget_; }
    // The texts not used for PlanBudget::Unused seconds given up while the budget is
    // pressed, the oldest first (a server's tick, on the session's thread).
    void drop_unused();

    size_t texts() const noexcept { return by_text_.size(); }
    uint64_t held() const noexcept { return held_; }   // the bytes taken, 0 with no budget
    uint64_t lent() const noexcept { return lent_; }   // the plans take() gave

    // PC1's law (the tests'): a plan take() is about to give and one bound afresh.
    static inline std::function<void(const Prepared& kept, const Prepared& fresh)> on_lend;

private:
    struct Plan {
        std::shared_ptr<Prepared> p;   // null: none, or given up (its holder ends it)
        uint64_t version{};            // the catalog's it was bound at
        bool lent{};
        uint64_t bytes{};              // taken of the budget
    };
    struct Entry {
        std::string text;
        StmtP stmt;
        std::array<std::shared_ptr<Plan>, Plans> plans;
        uint64_t used{};
        uint64_t bytes{};   // taken of the budget, its plans' apart
        uint32_t at{};      // the budget's time of its last use
    };
    using EntryP = std::shared_ptr<Entry>;

    std::shared_ptr<Prepared> lend(std::shared_ptr<Plan> x);
    bool enabled() const noexcept { return limit_ != 0 && (!budget_ || budget_->limit() != 0); }
    void touch(Entry& e);
    // `n` bytes of the budget, for which texts other than `keep` are dropped when needed.
    bool charge(uint64_t n, const Entry* keep);
    void refund(uint64_t& bytes);
    void give_up(std::shared_ptr<Plan>& x);
    void give_up(Entry& e);
    EntryP oldest(const Entry* keep) const;
    void drop(EntryP e);
    void same_settings(const Settings& settings);
    void make_room();

    size_t limit_{Texts};
    uint64_t clock_{}, lent_{};
    std::shared_ptr<PlanBudget> budget_;
    uint64_t held_{};
    std::unordered_map<std::string_view, EntryP> by_text_;   // the keys are the entries' texts
    std::unordered_map<const Stmt*, EntryP> by_stmt_;
    Settings settings_;   // those every kept plan was bound under
    std::array<uint64_t, 256> seen_{};   // the hashes of texts seen once
    size_t seen_at_{};
};

}   // namespace memoria::sql
