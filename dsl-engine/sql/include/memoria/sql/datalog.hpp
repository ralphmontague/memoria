// Copyright 2026 Victor Smirnov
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

// The Datalog front end (docs/sql-engine-design.md, 5.1): Soufflé's syntax, the
// subset of stage Q2, to the core IR. Errors are "file:line:column: what".

#include <memoria/ee/ir.hpp>

#include <memoria/core/error.hpp>

#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

Expected<ee::Program> parse_datalog(std::string_view source, std::string file = "<program>");

// What is wrong with a program, for a caller that has places and codes of its own.
struct DatalogError {
    ee::Loc loc;         // in the source as written; line 0: none
    std::string what;
    std::string code;    // an SQLSTATE
    std::string hint;
};

// `.table crm.orders as orders(id, customer as who, amount or 0, "Closed At" not null)`: an SQL
// table's columns that a view's program reads (docs/sql-datalog-views-design.md, 2). Names are as
// SQL has them: folded to lower case unless quoted.
struct DatalogTable {
    struct Column {
        std::string name;
        std::string as;            // the program's name for it; empty: the column's
        enum class Null: uint8_t { unsaid, value, out } null{};   // `or x`; `not null`: such rows are left out
        ee::ExprPtr value;         // or's: a constant
        size_t at{};               // its name's place in the source
        size_t end{};
        size_t value_at{};
    };
    std::string schema;            // empty: by the search path
    std::string name;
    std::string rel;               // the relation's name in the program
    std::vector<Column> columns;
    size_t at{};                   // from `.table` to its `)`, in the source
    size_t end{};
    size_t name_at{};              // the name's, its schema included
    size_t name_end{};
    bool renamed{};                // `as` is written
};

// A program that is a view. Its tables' relations are declared, `input`, each attribute a number
// until who binds the tables says what it is (declare_tables).
struct DatalogView {
    ee::Program program;
    std::vector<DatalogTable> tables;
    int output{-1};                // the relation that is the view's rows
};

// Reads the program of a view and checks what a view may not have: a machine's parts, files, no
// output or several, an output of kinds that SQL has no type for.
std::expected<DatalogView, DatalogError> parse_datalog_view(std::string_view source);

// What the binder says of a .table's columns: each attribute's kind (number, float or symbol).
void set_table_kinds(DatalogView& view, size_t table, std::span<const ee::Kind> kinds);

// What analyse() refuses, as parse_datalog_view says it: its place, its SQLSTATE.
DatalogError datalog_error(const Error& analysis);

// The program with its .tables' names as they are now, one entry a .table in their order: a name
// that is another is written in place, `as` with the program's own name for it after it. The rest
// is as written. An empty schema: none before the name.
struct DatalogTableNames {
    std::string schema;
    std::string name;
    std::vector<std::string> columns;
};
std::expected<std::string, DatalogError> rename_tables(std::string_view source, std::span<const DatalogTableNames> now);

// The place in a statement of a byte of a program that the statement has as a string constant:
// `at` is where the program begins there, `quote` how it is written (0 as it is, 1 each ' doubled,
// 2 with escapes: the place is the constant's).
size_t place_in_statement(std::string_view source, size_t off, size_t at, uint8_t quote) noexcept;

// The place in the source of a line and a column.
size_t datalog_offset(std::string_view source, ee::Loc loc) noexcept;

}
