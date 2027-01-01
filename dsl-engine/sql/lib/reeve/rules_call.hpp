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

// A module's rules in a machine (docs/deem-reeve-design.md, 7).

#include "rules.hpp"

#include <memoria/circuit/machine.hpp>
#include <memoria/sql/datalog.hpp>

#include <memory>
#include <string>
#include <vector>

namespace memoria::sql::reeve {

// A set of rules, given relations of some types, as a machine that has no rows yet.
struct RulesType {
    std::string text;                 // the program: the relations given and derived, then the rules as the module has them
    size_t before{};                  // where these begin
    DatalogView view;
    std::vector<std::vector<TypeId>> types;       // of the columns of view.tables
    std::vector<std::string> reads;               // the queries of the last of them: tables of the database, which the rules name themselves
    std::shared_ptr<const circuit::MachineType> type;

    size_t relation(size_t table) const { return size_t(type->machine().declared().find_rel(view.tables[table].rel)); }
    size_t output() const { return size_t(type->machine().declared().find_rel(view.program.rels[size_t(view.output)].name)); }
    const ee::RelDecl& decl(size_t relation) const { return type->machine().declared().rels[relation]; }
};

flow::Word rules_word(circuit::Machine& m, const ee::Attr& a, const Value& datalog);
// `pool` keeps its text.
Expected<Value> rules_value(const circuit::Machine& m, ee::Kind kind, TypeId t, flow::Word w, TextPool& pool);

}
