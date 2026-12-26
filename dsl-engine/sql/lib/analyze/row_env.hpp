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

// The environment of an L4 document (docs/sql-l4-design.md): what its nodes name by index.

#pragma once

#include "../catalog/functions.hpp"
#include "../core/core.hpp"
#include "../core/vocab.hpp"

#include <logos/writ/document.hpp>

#include <memory>
#include <string>
#include <vector>

namespace memoria::sql {

struct GinRead;
struct PartRead;
class Relation;
class SExpr;

// What an L4 document names outside itself, by index (lib/ir/l4.logos): its literals'
// values and the resolved objects the row engine runs.
struct RowEnv {
    std::vector<Value> values;
    std::vector<std::shared_ptr<Table>> tables;
    std::vector<FunctionP> functions;
    std::vector<std::shared_ptr<const External>> externals;
    std::vector<std::shared_ptr<const JsonExprSpec>> jspecs;
    std::vector<std::shared_ptr<const JsonTableSpecT<SExpr>>> jtables;
    std::vector<std::shared_ptr<const GinRead>> gins;
    std::vector<std::shared_ptr<const PartRead>> parts;
    // The store the planner reads (tables' sizes, indexes): lowering an unplanned join.
    StoreAccess* st{};
    // Datalog's relations (a Get's `dl`), and the literal of a rule that a lowering reads from
    // the delta, first (-1: none).
    std::vector<Relation*> relations;
    int delta_lit{-1};

    // The printer's names of them (l4::Names).
    std::string value_text(uint32_t v) const;
    std::string table_name(uint32_t t) const;
};

// The document verified (l4::verify).
Expected<void> verify_l4(const logos::writ::WritCtr& doc);

// The document's text (l4::print), its environment's names.
// The environment's names of what a document names (it outlives them).
l4::Names l4_names(const RowEnv& env);
std::string l4_text(const logos::writ::WritCtr& doc, const RowEnv& env);

}   // namespace memoria::sql
