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

// What the groups of an SQL query come to (docs/sql-datalog-views-design.md, 14): a grouping of the circuit, whose rows are cells of
// SQL's values.

#pragma once

#include "parts.hpp"
#include "scalars.hpp"

#include <memoria/circuit/outside.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql::views {

// The cells of a grouping's rows, those that go in and those that come out.
struct GroupCells {
    // A key that cells do not tell by themselves: a value of the group's stands for it.
    struct Shown {
        Layout::Column from, to;
    };
    size_t group{};                              // the first cells, of both
    std::vector<Shown> shown;
    std::vector<Layout::Column> columns;         // of the rows that go in, those that the totals are of
    std::vector<Layout::Column> totals;          // of the rows that come out
    std::optional<size_t> always;                // going in: 1 for a row that only says that the group is there
    std::optional<size_t> copy;                  // coming out: which one of the group's equal rows it is
    std::vector<ee::Kind> out;                   // all cells that come out
};

// `view`: whose error it is if a total cannot be computed.
Expected<circuit::Grouping> grouping(std::string name, const Part& p, GroupCells cells, Query& q, Scalars& scalars, uint64_t view);

}
