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

// The rules that compute a view's SQL query (docs/sql-datalog-views-design.md, 13 and 14): one for each branch of each of its parts.

#pragma once

#include "parts.hpp"
#include "scalars.hpp"

#include <memoria/circuit/outside.hpp>

#include <memoria/ee/ir.hpp>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql::views {

// Rows that rules read: a relation of the circuit, and what its cells are.
struct RowsAt {
    size_t relation{};
    Layout layout;
};

// Who has the circuit.
struct Host {
    // A new relation.
    std::function<Expected<size_t>(std::string name, const std::vector<ee::Kind>& kinds)> relation;
    // A grouping: a new relation of cells of these kinds that rules fill, and the one of its groups' rows.
    std::function<Expected<std::pair<size_t, size_t>>(const std::vector<ee::Kind>& from, circuit::Grouping grouping)> grouping;
    // The rows of a table or of another view, with these of its columns.
    std::function<Expected<RowsAt>(uint64_t rid, std::span<const int> columns)> rows;
    // A Datalog program's output over these relations.
    std::function<Expected<RowsAt>(const std::string& text, std::span<const RowsAt> tables, std::span<const SqlType> types)> program;
    std::function<Expected<void>(ee::Rule rule)> rule;
    // The view's time, and that this grouping's rows are other ones as it goes on.
    const int64_t& time;
    std::function<void(size_t relation, Due due)> due;
    Scalars& scalars;
    uint64_t view{};
    std::string name;
};

// The rows of the query. All that is new for it is asked of the host.
Expected<RowsAt> rules_of(Query& q, Host& host);

// The rule that gives a Datalog program columns of `from`. A row with a NULL is left out, unless there is a word instead of it, or
// NULLs are what is asked for: then the others are left out, and the column says true. Such a column can have NULLs.
struct Taken {
    size_t column{};
    std::function<Word()> instead;
    std::string key;                             // of the word
    bool null{};                                // only the rows without a value, and `true` for it
    bool asked{};                               // whether there is none
};
ee::Rule taking(const RowsAt& from, std::span<const Taken> columns, size_t to, Scalars& scalars);

}
