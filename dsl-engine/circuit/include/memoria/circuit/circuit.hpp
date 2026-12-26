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

// Rules over relations, kept up to date step by step (docs/datalog-circuit-design.md). The
// network of the rules is rows: a step costs what it changes, whatever the number of rules
// and of their shapes.

#pragma once

#include <memoria/circuit/records.hpp>
#include <memoria/ee/ir.hpp>
#include <memoria/flow/batch.hpp>
#include <memoria/flow/symbols.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace memoria::circuit {

using flow::Word;

struct Relation {
    std::string name;
    std::vector<ee::Kind> kinds;
};

// What the last step did.
struct StepStats {
    uint64_t relations{};     // relations that had changes, or tokens waiting for them
    uint64_t readings{};      // the tables of waiting tokens that a change of facts met
    uint64_t tokens{};        // changes of partial matches
    uint64_t rounds{};        // levels of recursions
    uint64_t rows{};          // rows that the nodes put out, those not kept included
};

// The sizes of the tables of section 3 of the design.
struct TableSizes {
    uint64_t patterns{}, edges{}, kids{}, tokens{}, waiting{}, facts{}, groups{};
    bool operator==(const TableSizes&) const = default;
};

// What a rule's change came to.
struct RuleChange {
    uint64_t rule{};        // the rule's number: that of all rules with the same edges, while there is one
    uint64_t times{};       // how many times it is there now
};

struct Options {
    // Rows of one key that are met without asking whether the edges' constants give fewer
    // (section 4 of the design, "The other way round").
    size_t many{64};
    // The levels a recursion may have in a step; one that goes on longer is an error.
    size_t rounds{1'000'000};
};

class Circuit {
public:
    explicit Circuit(std::vector<Relation> relations, const Options& options = {});
    Circuit(Circuit&&) noexcept;
    Circuit& operator=(Circuit&&) noexcept;
    ~Circuit() noexcept;

    // The symbols of the facts and of the rules' constants. A cell: flow's word of the value,
    // a symbol's its number here, an unsigned's the number itself.
    // A symbol that no table holds is good until the end of the next step.
    flow::Symbols& symbols() noexcept;
    // The records, likewise.
    Records& records() noexcept;

    // A relation more, at any time; its id. (Those of the constructor have their places as ids.)
    size_t add_relation(Relation relation);

    // A rule for the next step: +1 adds it, -1 takes it away. `rule` is analysed (ee), its
    // relations' ids those of this circuit. One rule may be added more than once, and
    // is there until it was taken away as often. A recursion through a negation or an aggregate
    // is refused (INVALID_ARGUMENT, circle()). UNSUPPORTED, with the place, for what the
    // circuit does not have yet; NOT_FOUND for a rule to take away that is not there. After an
    // error all is as it was before the call.
    Expected<RuleChange> change_rule(const ee::Rule& rule, int weight);

    // The relations on the circles of the last rule given, if it was refused for one through a
    // negation or an aggregate; otherwise none.
    std::span<const size_t> circle() const noexcept;
    // Relations looked at to keep their order, in all (docs/datalog-program-design.md, 2).
    uint64_t ordered() const noexcept;

    // A fact for the next step: `weight` more of it (it is there while the sum is above 0).
    Expected<void> change(size_t relation, std::span<const Word> row, int64_t weight);

    // The changes given since the last step, and all that follows from them. After an error
    // the circuit is of no use, and says so.
    Expected<void> step();

    // The rows that the last step added (+1) to a relation and removed from it (-1).
    void changes(size_t relation, const std::function<void(std::span<const Word>, int64_t)>& fn) const;
    // The relation's rows, in no order.
    void rows(size_t relation, const std::function<void(std::span<const Word>)>& fn) const;
    size_t size(size_t relation) const;
    bool contains(size_t relation, std::span<const Word> row) const;

    const StepStats& stats() const noexcept;
    TableSizes sizes() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The word of a value the analysis has parsed.
Word word_of(ee::Kind kind, ee::Word value) noexcept;

}
