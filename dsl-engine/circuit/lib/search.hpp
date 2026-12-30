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

#pragma once

// The matches of a rule with some of its values known (docs/datalog-why-design.md, 2). It reads the
// relations by the orders that they have, the condition with the fewest rows next, and changes nothing.

#include "functions.hpp"
#include "pattern.hpp"
#include "rows.hpp"

#include <compare>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace memoria::circuit {

using Row = std::vector<Word>;
using Cells = std::vector<std::optional<Word>>;

// A relation's rows, in one or more orders of its columns: a table's column i is the relation's `columns[i]`.
struct Table {
    struct Order {
        std::span<const uint32_t> columns;
        const flow::Arrangement* rows;
    };
    std::vector<Order> orders;
};

// The sum of the row's weights.
int64_t weight_of(const flow::Arrangement& a, std::span<const Word> row);
// The rows that begin with `key` and have a weight, in their order, while `fn` says to go on.
void rows_with(const flow::Arrangement& a, std::span<const Word> key, const std::function<bool(std::span<const Word>, int64_t)>& fn);

// Rows by columns that no order of their relation begins with, for as long as a question lasts. One is made when
// as many rows were looked at for the want of it as making it looks at.
struct Indexes {
    struct Index {
        uint64_t wanted{};
        bool made{};
        std::map<Row, std::vector<Row>> rows{};
    };
    std::map<std::pair<size_t, std::vector<uint32_t>>, Index> of{};     // by relation and columns
    uint64_t few{};                                 // rows that are looked through without a thought of one
};

class Search {
public:
    // `steps`: a rule's, plain, the head's last; its relations as `table` knows them. At most `limit` rows
    // are looked at. `kinds`: of a relation's columns.
    Search(std::span<const PlanStep> steps, std::function<Table(size_t relation)> table, std::function<ee::Kind(size_t relation, size_t column)> kinds,
           Indexes& indexes, World& world, uint64_t limit):
        steps_(steps), table_(std::move(table)), kinds_(std::move(kinds)), indexes_(indexes), world_(world), limit_(limit)
    {}

    // A row for each step that matches one; empty for the others.
    using Met = std::vector<Row>;

    // The matches that give a head with these cells. `takes`: whether a condition may be met by a row.
    // `found`: whether to go on.
    Expected<void> run(std::span<const std::optional<Word>> head, std::function<bool(size_t step, std::span<const Word> row)> takes,
                       std::function<bool(const Met& met, const Row& head)> found);

    // From here on run() goes by the rows alone, and not by how the tables have them: which condition is next, which match is the first
    // (docs/deem-traces-design.md, 5). `order`: of two values of a relation's column.
    using Order = std::function<std::strong_ordering(size_t relation, size_t column, Word a, Word b)>;
    void set_order(Order order) { order_ = std::move(order); }

    // Why there is no match (docs/datalog-why-design.md, 4): what is met, and the condition that is not.
    struct Miss {
        Met met{};
        std::vector<uint8_t> holds{};               // the steps whose conditions hold
        size_t step{};
        bool computes{};                            // what the step computes, or a test, or the head's own values; else its relation
        bool only{};                                // all the others hold, and the head is the one asked for
        Cells wanted{};                             // of the relation's columns, or the test's values
        std::string what{};                         // the test, or the function that has no value for them
        std::vector<ee::Kind> kinds{};
        size_t conditions{};                        // how many hold
    };
    // First for a condition that alone is not met, then for the longest beginning of a match, by the steps' order.
    // Nothing if the head does not fit, or there is a match.
    Expected<std::optional<Miss>> miss(std::span<const std::optional<Word>> head);

    uint64_t looked() const noexcept { return looked_; }
    // It stopped at the limit: there may be more.
    bool cut() const noexcept { return cut_; }

private:
    std::span<const PlanStep> steps_;
    std::function<Table(size_t)> table_;
    std::function<ee::Kind(size_t, size_t)> kinds_;
    Indexes& indexes_;
    World& world_;
    uint64_t limit_, looked_{};
    bool cut_{}, over_{};

    // A step's part that is met by itself: the rows of a match or an absence, or what is computed.
    struct Part {
        size_t step;
        bool computes;
        Table table{};
    };
    std::vector<Part> parts_;
    std::vector<uint8_t> done_;
    Cells values_, head_;
    Met met_;
    std::function<bool(size_t, std::span<const Word>)> takes_;
    std::function<bool(const Met&, const Row&)> found_;
    std::optional<size_t> without_;                 // a part that is not asked
    bool in_order_{};                               // the first match next, not the smallest
    std::optional<Miss> miss_;
    Order order_;

    bool begin(std::span<const std::optional<Word>> head);
    void missed(size_t part, bool only);
    // The head computed from what is met is not the one asked for.
    Expected<bool> other_head(Row& row);
    void keep(size_t step, bool computes, size_t part, bool only);
    bool fails(const PlanStep& s, Miss& m);
    ee::Kind kind_of(size_t place) const;
    std::optional<Word> known(const PlanStep& s, size_t column) const;
    bool ready(const Part& p) const;
    Expected<void> next();
    Expected<void> compute(size_t part);
    // Where a match's rows are taken from.
    struct Way {
        size_t part{};
        const Table::Order* order{};
        const std::vector<Row>* rows{};             // of an index
        size_t key{};
        uint64_t count{};
    };
    std::optional<Way> way(size_t part);
    void want(uint64_t rows);
    Expected<void> match(const Way& way);
    // With an order: at most `most` of the rows that the condition may be met by.
    std::vector<Row> gather(size_t part, size_t most);
    Expected<void> next_in_order();
    // The part is not met by it: one with other values, or none.
    bool take(const PlanStep& s, const Row& row, std::vector<size_t>& trail);
    Row registers(const PlanStep& s) const;
    Expected<Rows> evaluate(const PlanStep& s);
    // The value at the place is this one; false if it is another. A new one is put down in `trail`.
    bool set(size_t place, Word w, std::vector<size_t>& trail);
};

}
