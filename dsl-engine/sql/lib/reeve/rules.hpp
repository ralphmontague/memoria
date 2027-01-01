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

// A set of rules as a program of our Datalog (docs/reeve-design.md, 4.6, 6): its captures the
// columns of a table of one row, its relations declared with the types that the rules give.

#include "ast.hpp"

#include <memoria/ee/ir.hpp>
#include <memoria/sql/value.hpp>

#include <expected>
#include <functional>
#include <span>

namespace memoria::sql::reeve {

// The rules' text for the parser: captures are names (reeve_c0, ..) that a rule gets from the
// relation reeve_args.
struct RulesText {
    std::string text;
    std::vector<SqlText::Run> runs;
    Pos place(size_t at) const noexcept;
};
// `literals`: an actor's, whose captures are constants: their values, as Datalog writes them.
RulesText rules_text(const Rules& r, const std::vector<std::string>* literals = nullptr);

// A relation given to the rules: a query's columns.
struct RulesTable {
    std::string name;
    std::vector<std::string> columns;
    std::vector<SqlType> types;
};

struct RulesError {
    Pos at{};
    std::string what, hint;
};

// The rules read once: what they derive, with the columns' names (of the first head).
struct RulesRead {
    RulesText text;
    ee::Program program;
    struct Derived {
        std::string name;                    // as the module writes it
        std::string rel;                     // as the program does (contains -> contains_)
        std::vector<std::string> columns;
        Pos at{};
        bool declared{};
    };
    std::vector<Derived> derived;
    bool named{};                            // an argument names a column of a relation that is given: its place is known with that
    bool reads{};                            // tables of the database, by their names there
    bool machine{};                          // a module's: no engine but a machine has all that is in them
    int find(std::string_view name) const noexcept;
};
std::expected<RulesRead, RulesError> read_rules(const Rules& r, const DatalogLibrary* library);

// A column of an actor's relation as rules have it: a value that they can only pass on and compare is of a domain "=type".
ee::Attr rule_attr(const std::string& name, const Type& t);
// What the actor has and what its actions come to, for a machine. Its open states are as they are here, without `not_x`.
ee::Program actor_relations(const Module& m, const Actor& a);
constexpr std::string_view Failed = ".failed", Unknown = ".unknown";     // after an action's name: the events of its end
constexpr const char* Over = "sys_over";
// `known`: an actor's, with the relations that a machine has for it.
std::expected<RulesRead, RulesError> read_rules(RulesText text, Pos where, const ee::Program* known = nullptr, const DatalogLibrary* library = nullptr,
                                               const std::string& file = "rules");
// `tables`: where a module's rules put the names that only the database can have.
// Whether all that they name is there: for an actor what a machine has `declared`, and what no one else may name, for others `params`.
void check_relations(const RulesRead& read, std::span<const Param> params, Pos otherwise, const ee::Program& declared, const Module& m, const Actor* a, std::vector<Diag>& errors,
                     std::vector<Module::RuleTable>* tables = nullptr);
// What was kept, as a library.
DatalogLibrary library_of(const LibraryTexts& texts);

// A place in the rules' text; of something in a text of the library's the place that brings it in, and in words where it is.
struct Found {
    Pos at{};
    std::string in;
};
Found found(const RulesText& t, std::string_view file, ee::Loc l, Pos otherwise);
// "line 5: reach(a, b) :- road(a, b).", of the module's text.
std::string line_told(std::string_view program, Pos at);

// The relations that the rules derive and do not declare, with the types that follow from the
// rules and from `known`, the relations there are.
std::expected<std::vector<ee::RelDecl>, RulesError> derived_relations(const RulesRead& r, std::span<const ee::RelDecl> known);

// The whole program that gives one derived relation, `.table`s of the CTEs reeve_in_1, .. (the
// tables) and reeve_in_args (columns c0, ..): its text and the columns' names.
std::expected<std::string, RulesError> rules_program(const RulesRead& r, std::span<const RulesTable> tables,
                                                     std::span<const SqlType> args, size_t want);

}
