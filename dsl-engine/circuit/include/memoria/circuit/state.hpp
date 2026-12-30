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

// A circuit's state, for who keeps it somewhere and puts it back into a circuit of the same rules
// (docs/sql-datalog-views-design.md, 17).

#pragma once

#include <memoria/flow/arrangement.hpp>

#include <memoria/core/error.hpp>
#include <memoria/core/tools/block_hash.hpp>

#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace memoria::circuit {

// What something is, without a number: the same in each circuit where it is there.
using Name = Hash128;

// The numbers that cells of the tables have: of the patterns, and of the edges that rules are made of.
struct Numbers {
    std::vector<std::pair<Name, uint64_t>> patterns{}, edges{};         // by the numbers
    uint64_t patterns_end{}, edges_end{};       // none is as great
    uint64_t widths{};                          // of tokens
    bool operator==(const Numbers&) const = default;
};

// A table of the state. `at`: its place in this circuit, for the calls that say which.
struct StateTable {
    Name name;
    uint64_t at;
    const flow::Arrangement* rows;
};

// Rows of a table: the columns one after another, the weights after them; sorted, each once.
// What waits for the next step though nothing was given: of recursions that were cut (docs/datalog-events-design.md, 6). The tables do not say it.
struct StateWaiting {
    // A cut recursion's relation; changes that wait for one; rows to look at, by level; a recursion's relation that a derivation went from.
    enum Kind: uint8_t { tail, put_off, agenda, lost };
    Name relation;
    Kind is;
    int64_t level{};
    size_t rows{}, columns{};
    std::vector<flow::Word> cells{};                    // column by column, then the weights
};

using TakeRows = std::function<Expected<void>(uint64_t at, size_t rows, size_t columns, const flow::Word* cells, const flow::Word* weights)>;

}
