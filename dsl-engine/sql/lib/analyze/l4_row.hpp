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

// The row engine and L4 (docs/sql-l4-design.md, P2, P3, S4): a document's environment as the
// row engine holds it, and L4 lowered to the row engine's Plan (an unplanned join planned by
// row_planner.hpp). In sql-analyze with the planner until P7, then the row engine's.

#pragma once

#include "../exec/exec.hpp"
#include "row_planner.hpp"
#include "../ir/l4_ir.hpp"

#include <logos/writ/document.hpp>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>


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
    // Datalog's relations (a Get's `dl`), and which plan of a rule a lowering makes (P6).
    std::vector<Relation*> relations;
    DlMode dl;

    // The printer's names of them (l4::Names).
    std::string value_text(uint32_t v) const;
    std::string table_name(uint32_t t) const;
};

// Nodes of a document lowered to the row engine's, each once: a node lowered again is the same
// plan or expression (what refers to it shares it). The document and `env` outlive it.
class Lowering {
public:
    explicit Lowering(const RowEnv& env);
    ~Lowering();
    Expected<BExprP> scalar(ir::l4::Scalar::Ref s);
    Expected<PlanP> rel(ir::l4::Rel::Ref r);
    // Whether a node (its id) is lowered: changed after, it would not be seen.
    bool lowered(const void* node) const;
    // The scalars lowered: each node's id and its expression.
    void each_scalar(const std::function<void(const void*, const BExprP&)>& f) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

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
