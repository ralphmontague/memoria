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

// A Datalog rule as L4 (docs/sql-l4-design.md, L5, P6).
#pragma once

// A view's program made for a question (docs/sql-datalog-views-design.md, 16): its output's rows by the values of some of its
// columns, each rule deriving only what somebody asks (magic sets), a table's rows fetched by what is asked of it.

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace memoria::sql {

struct AskedProgram {
    // A relation of a table's rows that others asked for, by the values of `columns`: `rows(..) :- asked(..), table(..)` is a rule
    // of the program, for whoever has the whole table.
    struct Fetch {
        std::string rows, asked;
        size_t table;
        std::vector<uint32_t> columns;
    };

    ee::Analysed program;
    std::string question;           // a row a question: the columns' values, in their order
    std::string answer;             // the output's rows that the questions ask for
    std::vector<Fetch> fetches;
    std::vector<bool> whole;        // a table: whether it is to be read whole at the start
};

// Whether a table's rows can be had by the values of some columns for less than all of them.
using CanFetch = std::function<bool(size_t table, const std::vector<uint32_t>& columns)>;

// None if the program would not answer the same, or if it would derive all of its output anyway. `view` has its tables' types
// (set_table_types); `columns` are the output's, in ascending order.
std::optional<AskedProgram> ask_program(const DatalogView& view, const std::vector<uint32_t>& columns, const CanFetch& can_fetch);

}
