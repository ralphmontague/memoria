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

// What a version of a module makes of an `actor` (docs/reeve-actors-design.md, 1, 4): the
// machine's type, the columns' types, its handlers and actions, and the tables of the bench.

#include "program.hpp"
#include "rules.hpp"

#include <memoria/circuit/machine.hpp>
#include <memoria/sql/text_pool.hpp>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::sql::reeve {

class Run;

struct ActorKind {
    struct Column {
        std::string name;
        SqlType type;
        bool null{};                  // it may be one: `T?`
        ee::Kind kind{};
        std::string domain;           // "=..": bytes that rules only compare
        bool fact{};                  // of an action's: the machine has a fact there, and this is its text
        bool opaque() const noexcept { return domain.starts_with('='); }
    };
    struct Relation {
        Rel::Kind is{};
        const Rel* rel{};
        std::vector<Column> columns;
        size_t at{};                  // in the machine
        int handler{-1};              // in Program::codes
        bool by_rules{};              // rules change it
        int other{-1};                // of an open state the rows known not to be so, and the reverse: a row is in one of them at most
        const std::string& name() const noexcept { return rel->name; }
    };
    struct Action {
        int fn{};                     // in Module::fns and Program::codes
        const Fn* def{};
        std::vector<Column> columns;
        size_t at{};
        size_t failed{}, unknown{};   // the events' places
        int on_failed{-1}, on_unknown{-1};
        int64_t within{};             // microseconds; 0: no end
    };

    std::shared_ptr<const Program> program;
    int number{};                     // in Module::actors
    std::vector<Relation> relations;  // as in Actor::rels
    std::vector<Action> actions;
    int on_new{-1}, on_upgrade{-1};
    const Fn* upgrade{};              // that handler
    std::shared_ptr<const circuit::MachineType> type;
    size_t memo{}, ledger{};          // the states of the body's own
    bool texts{};                     // its rules may bring in others as texts, `+sys_program(name, text)`
    RulesText text;                   // of its sets of rules, as the machine's places have it
    std::string setup;                // the bench's tables, SQL
    std::map<std::string, std::shared_ptr<const Program>, std::less<>> modules;   // it and those it uses, theirs too

    const Actor& actor() const noexcept { return program->module->actors[size_t(number)]; }
    const std::string& module() const noexcept { return program->module->name; }
    bool upgrades(std::string_view name) const noexcept;      // `on upgrade` names this former state or timer
    int relation(std::string_view name) const noexcept;
    int action(std::string_view name) const noexcept;
    int action_of(int fn) const noexcept;

    // `-x(a, _)` in a rule: a relation of the machine's of the arguments given.
    struct Cancel {
        size_t action{};
        std::vector<bool> given;
    };
    std::optional<Cancel> cancel(std::string_view relation) const;
    // A text that the rules bring in, read with what the machine has by then and refused as the module's own rules are (Machine::set_reader).
    Expected<ee::Program> read(std::string_view text, const std::string& file, const ee::Program& declared) const;
};

// Its errors are the module's, with their places in its text.
Expected<std::shared_ptr<const ActorKind>> make_kind(Run& run, std::shared_ptr<const Program> p, int actor);

// Where the rows of a state or a timer of a former version go in `to` (docs/reeve-actors-design.md, 9); none: it does not fit.
struct Fit {
    size_t relation{};
    std::vector<int> columns;         // by those of `to`: the former one, or -1: null
};
std::optional<Fit> fit(const ActorKind& from, size_t relation, const ActorKind& to);
// The action of that name with the same arguments; none: a try of it is the last one.
std::optional<size_t> fit_action(const ActorKind& from, size_t action, const ActorKind& to);

// A fact of the rules' as they write one, `hot("kitchen")`.
std::string fact_text(const ActorKind& kind, const circuit::Machine& m, flow::Word fact);
// A relation's name in a fact: of what is known not to be so, `not hot` of the machine's, as rules write it, `!hot`.
std::string name_in_fact(const ee::RelDecl& d);
std::string row_text(const ActorKind& kind, const circuit::Machine& m, size_t relation, std::span<const flow::Word> row);
// A value of such a one: of the relation's column, or of none, by its kind.
std::string cell_text(const ActorKind& kind, const circuit::Machine& m, std::optional<size_t> relation, size_t column, ee::Kind is, flow::Word w);
// `hot("kitchen")`, or several, as rules write facts, against what the actor has. An error is SQL's.
Expected<std::vector<ee::Rule>> facts_of(const circuit::Machine& m, const std::string& text);

// A value of the column as a word of the machine, and back; a numeric without its trailing
// zeros. The strings are `pool`'s.
Expected<flow::Word> word_of(const ActorKind::Column& c, const Value& v, flow::Symbols& symbols);
Expected<Value> value_of(const ActorKind::Column& c, flow::Word w, const flow::Symbols& symbols, TextPool& pool);
// The program's, as the column has it: an actor is a uuid there.
Expected<Value> column_value(const ActorKind::Column& c, const Val& v, TextPool& pool);
Expected<Val> program_value(const ActorKind::Column& c, const Type& t, const Value& v);

}
