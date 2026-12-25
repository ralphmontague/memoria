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

#include <memoria/ee/ir.hpp>
#include <memoria/flow/node.hpp>
#include <memoria/flow/symbols.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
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
    enum Kind: uint8_t { match, test, head };
    Kind kind{};
    size_t width{};                       // the values of the token that comes
    size_t consts{};                      // the constants of an edge
    size_t relation{};                    // of a match, of a head
    std::vector<Column> columns;          // a match's, for each of the relation's; a head's: key or constant
    std::vector<flow::SelectOp> code;     // a test's: registers b', the token's values, the constants, then its own
    size_t fresh{};                       // the values a match adds

    size_t key_columns() const noexcept;
    // Equal for equal patterns.
    std::string text() const;
};

struct PlanStep {
    Pattern pattern;
    std::vector<Word> consts;
};

// The rule's steps, the head's last. `file`: the text's name in errors.
Expected<std::vector<PlanStep>> plan(const ee::Rule& rule, flow::Symbols& symbols);

}
