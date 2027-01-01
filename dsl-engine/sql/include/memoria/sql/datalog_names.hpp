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

// A program without declarations (docs/query-core-design.md, 2): the tables it reads are found in the catalog, its relations' columns and types
// follow from its rules. What it lacks is written into it, `.table`, `.decl` and `.output`, so all else reads one kind of program.

#pragma once

#include <memoria/sql/datalog_state.hpp>

#include <map>

namespace memoria::sql {

// What is known of a column's type.
struct ColumnKind {
    ee::Kind kind{};
    std::string domain;
    bool known{};
    std::string record{};
};
using RelationKinds = std::map<std::string, std::vector<ColumnKind>, std::less<>>;

// Fills in what follows from the rules; the relations that are not in the map are left out.
void infer_kinds(const std::vector<ee::Rule>& rules, RelationKinds& relations);
// A type's name in a `.decl`.
std::string kind_word(const ColumnKind& k);

// The columns of a relation that is not declared, by a head: as it names them, or else by its variables, those that do not begin with `no_name`.
std::vector<std::string> head_columns(const ee::Atom& head, std::string_view no_name = {});
// The line and the column of a byte.
ee::Loc place_of(std::string_view source, size_t at) noexcept;

// A name in a program as the catalog has it, in small letters: the schema, if it has one, and the relation.
std::pair<std::string, std::string> catalog_name(std::string_view name);

// A relation as the catalog has it.
struct FoundRelation {
    struct Column {
        std::string name;
        TypeId type{};
        std::string type_name;
        bool not_null{};
    };
    std::vector<Column> columns;
    std::vector<size_t> key;       // columns that tell its rows apart, none of them NULL; empty: nothing is known
};
// An empty schema: by the search path. None: there is no such relation.
using CatalogLookup = std::function<Expected<std::optional<FoundRelation>>(const std::string& schema, const std::string& name)>;

struct CompleteProgram {
    struct Edit {
        size_t at{};
        size_t length{};
        std::string text;
    };
    std::string text;
    std::vector<Edit> edits;       // of the program as it was, by their places
    size_t body{};                 // what comes after is added
    std::vector<std::vector<TypeId>> types;    // of the columns of the .tables that are added, in their order
    std::string source;
    ProgramText read;

    // An error of the text at its place in the source; without one if the place is in what was added.
    DatalogError in_source(DatalogError e) const;
};

// `view`: the name of what is defined by it, if it has one: a relation of that name is the output. The error of a program is inside, that of the catalog
// outside.
Expected<std::expected<CompleteProgram, DatalogError>> complete_program(std::string_view source, std::string_view view, const CatalogLookup& catalog,
                                                                        const DatalogLibrary* library = nullptr, bool sides = false);

// Of each relation that is derived and not declared the head that its columns are called by: the first that names them, or else the one with the most
// variables.
std::vector<const ee::Atom*> naming_heads(const ee::Program& p);

// The first `null` that is no argument of a table's atom: it would be a variable of that name.
std::optional<DatalogError> stray_null(const std::vector<ee::Rule>& rules, const std::function<bool(const ee::Atom&)>& table);

}
