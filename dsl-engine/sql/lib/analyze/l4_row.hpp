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

// The row engine and L4 (docs/sql-l4-design.md, P2, P3): a document's environment as the
// row engine holds it, L4 lowered to the row engine's Plan (an unplanned join planned by
// row_planner.hpp), and (a bridge for the laws, P2-P4) a Plan lifted to L4. In sql-analyze
// with the planner until P7, then the row engine's.
//
// Laws: for every plan p the binder makes, lower(lift(p)) is p, field by field (plan_diff
// empty), and lift(p) verifies (l4::verify) (L3a); so is lower(lift(p, logical)), the
// planner choosing again (L3b, P3).

#pragma once

#include "../exec/exec.hpp"

#include <logos/writ/document.hpp>

#include <map>
#include <string>
#include <vector>

namespace memoria::sql::ir::l4 {
struct Result;
}

namespace memoria::sql {

// What an L4 document names outside itself, by index (lib/ir/l4.logos): its literals'
// values and the resolved objects the row engine runs.
struct RowEnv {
    std::vector<Value> values;
    std::vector<std::shared_ptr<Table>> tables;
    std::vector<FunctionP> functions;
    std::vector<std::shared_ptr<const External>> externals;
    std::vector<std::shared_ptr<const JsonExprSpec>> jspecs;
    std::vector<std::shared_ptr<const JsonTableSpec>> jtables;
    std::vector<std::shared_ptr<const GinRead>> gins;
    std::vector<std::shared_ptr<const PartRead>> parts;
    // The store the planner reads (tables' sizes, indexes): lowering an unplanned join.
    StoreAccess* st{};

    // The printer's names of them (l4::Names).
    std::string value_text(uint32_t v) const;
    std::string table_name(uint32_t t) const;
};

struct BlockLog;

// A plan lifted to an L4 document (its root a Result), the binder's decisions kept (P2). A
// node of a kind L4 does not hold (Datalog's lookup, extend, apply) or a field its L4 node
// does not keep is XX000 "L4 lift: ...". With `logical` (L3b, P3): a node the planner made
// of a block or a join of `logical`'s is lifted as that block or join, unplanned (its
// decisions forgotten).
Expected<logos::writ::WritCtr> lift(const Plan& p, RowEnv& env, const BlockLog* logical = nullptr);

// The document's Result lowered to the row engine's plan (from P3: planned).
Expected<PlanP> lower(const logos::writ::WritCtr& doc, const RowEnv& env);

// The first field two plans differ in, with its path ("" when none): every field of every
// node and expression, an object by its identity, a value by its bytes.
std::string plan_diff(const Plan& a, const Plan& b);

// The document verified (l4::verify).
Expected<void> verify_l4(const logos::writ::WritCtr& doc);

// The document's text (l4::print), its environment's names.
std::string l4_text(const logos::writ::WritCtr& doc, const RowEnv& env);

}   // namespace memoria::sql
