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
#include <memoria/sql/value.hpp>

#include <memoria/core/error.hpp>

#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

// Texts of components that a program brings in by `.use` (docs/deem-components-design.md, 5).
struct DatalogLibrary {
    std::function<std::optional<std::string>(std::string_view name)> text;
    std::vector<std::string> names;

    std::string lacks(std::string_view name) const;     // the message
};

// `known`: what was declared before, for a text that goes on with a program: its types can be named, and a record is of the type that its place has. What is returned
// has the text's own declarations only. Its rules may be of other texts, `Program::file_of(rule.loc)`. Without a library there is no `.use`.
// `sql_types`: declarations may name SQL's types, and whoever has the program looks at them (set_table_types).
Expected<ee::Program> parse_datalog(std::string_view source, std::string file = "<program>", const ee::Program* known = nullptr,
                                    const DatalogLibrary* library = nullptr, bool sql_types = false);

// What is wrong with a program, for a caller that has places and codes of its own.
struct DatalogError {
    ee::Loc loc;         // in the source as written; line 0: none
    std::string what;
    std::string code;    // an SQLSTATE
    std::string hint;
    std::string file{};  // of another text, whose place it is
};

// `.table crm.orders as orders(id, customer as who, amount or 0, "Closed At" not null)`: an SQL
// table's columns that a view's program reads (docs/sql-datalog-views-design.md, 2). Names are as
// SQL has them: folded to lower case unless quoted.
struct DatalogTable {
    struct Column {
        std::string name;
        std::string as;            // the program's name for it; empty: the column's
        // `or x`; `not null`: such rows are left out; `null`: the others are, and the column is `true`; `is null`: whether it is.
        enum class Null: uint8_t { unsaid, value, out, only, asked } null{};
        bool tells() const noexcept { return null == Null::only || null == Null::asked; }   // a boolean, and not the value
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
    bool open{};                   // it names relations that it does not declare: who has the catalog completes it (datalog_names.hpp)
};

// Reads the program of a view and checks what a view may not have: a machine's parts, files, no
// output or several, an output of kinds that SQL has no type for. `library`: a program for a machine may use it; `sides`: and
// ask what is possible, `may r(..)` and `gap r(..)`.
// `open`: it may lack declarations and an output, and what it lacks is told.
struct OpenProgram;
std::expected<DatalogView, DatalogError> parse_datalog_view(std::string_view source, const DatalogLibrary* library = nullptr, bool sides = false,
                                                            OpenProgram* open = nullptr);

// SQL's types in a program (docs/sql-datalog-views-design.md, 15). Integers, floats and strings are its number, float and symbol.
// boolean, date, time, timestamp, timestamptz, numeric and uuid it has by these names, each a domain (Attr::domain): of the first
// five a value is a number, of the others a symbol, one for all equal values.

// None: a program cannot read such a column.
std::optional<ee::Kind> datalog_kind(TypeId t) noexcept;
// The name of its domain; empty: it has none.
std::string_view datalog_domain(TypeId t) noexcept;
std::optional<ee::Kind> datalog_domain_kind(std::string_view domain) noexcept;
// The type of the column that shows an attribute; a stored view has a letter for it (L3's ProgramQuery.kinds).
TypeId datalog_column(const ee::Attr& a) noexcept;
char datalog_letter(TypeId t) noexcept;
TypeId datalog_type(char letter) noexcept;

// A column's value as the program's, an int8, a float8 or a text, and back. Not for a NULL.
Expected<Value> to_datalog(TypeId t, const Value& v, TextPool& pool);
Expected<Value> from_datalog(TypeId t, const Value& v);

// What the binder says of the .tables' columns. With that the program's use of SQL's types is looked at, and its constants of them
// are made the words that the values have.
// `texts`: `to_string` of a numeric or a uuid becomes `@text` (circuit/outside.hpp), whose function is datalog_text.
std::optional<DatalogError> set_table_types(DatalogView& view, std::span<const std::vector<TypeId>> tables, bool texts = false);
std::optional<std::string> datalog_text(std::string_view domain, std::string_view value);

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
// A name in a `.table`: an identifier, or quoted.
std::string table_word_text(std::string_view name);
std::expected<std::string, DatalogError> rename_tables(std::string_view source, std::span<const DatalogTableNames> now);

// The place in a statement of a byte of a program that the statement has as a string constant:
// `at` is where the program begins there, `quote` how it is written (0 as it is, 1 each ' doubled,
// 2 with escapes: the place is the constant's).
size_t place_in_statement(std::string_view source, size_t off, size_t at, uint8_t quote) noexcept;

// The place in the source of a line and a column.
size_t datalog_offset(std::string_view source, ee::Loc loc) noexcept;

}
