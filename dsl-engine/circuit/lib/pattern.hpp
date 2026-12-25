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

// A rule as the patterns it is matched by (docs/datalog-circuit-design.md, 2 and 6).

#pragma once

#include "aggregate.hpp"
#include "functions.hpp"

#include <memoria/ee/ir.hpp>
#include <memoria/flow/node.hpp>
#include <memoria/flow/symbols.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::circuit {

using flow::Word;

struct Column {
    enum Kind: uint8_t {
        key,          // at: the value's place in the token
        constant,     // at: among the edge's constants
        fresh,        // at: the value's place in the token that comes out
        same,         // at: an earlier column of this literal
        any,
    };
    Kind kind;
    uint32_t at{};
};

struct Pattern {
    enum Kind: uint8_t { match, absent, test, let, head };
    Kind kind{};
    size_t width{};                       // the values of the token that comes
    size_t consts{};                      // the constants of an edge
    size_t relation{};                    // of a match, an absence, a head
    std::vector<Column> columns;          // a match's, for each of the relation's; the others': key or constant
    std::vector<Call> code;               // a test's, a let's: registers b', the token's values, the constants, then its own
    uint32_t result{};                    // the register of what it tests, of the value it adds
    size_t fresh{};                       // the values a match, a let adds

    bool reads() const noexcept { return kind == match || kind == absent; }
    size_t key_columns() const noexcept;
    // Equal for equal patterns.
    std::string text() const;
};

// What an absence asks a relation: some of its columns, with those that must be equal. The
// rows cut to them are a relation of their own (unless all are asked and none is equal),
// which a rule keeps: cut(x, y) :- r(x, _, y, x).
struct Cut {
    size_t relation;
    std::vector<Column> columns;          // of the rule's literal: fresh, same or any
    size_t width;                         // the cut's columns
    bool whole() const noexcept { return width == columns.size(); }
    std::string text() const;
};

struct PlanStep {
    Pattern pattern;                      // an absence's relation is its cut's, once it is known
    std::vector<Word> consts;
    std::optional<Cut> cut;               // an absence's
    // An aggregate is two steps, whose relations are the aggregate's, once they are known: a head
    // that asks for the token's group, and a match of the group's value.
    std::shared_ptr<const Aggregate> aggregate;
    bool aside{};                         // the steps after go on from the token before this one
};

// The rule's steps, the head's last. `file`: the text's name in errors.
Expected<std::vector<PlanStep>> plan(const ee::Rule& rule, flow::Symbols& symbols);

}
