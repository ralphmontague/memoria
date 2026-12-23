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

// The parser's side (sql-front): the edits of a parsed tree.

#pragma once

#include "../types/sql_types.hpp"

#include <functional>
#include <optional>

namespace memoria::sql {

// Edits of the parser's trees (lib/front/ast_edit.cpp). M4 B2c3b: a tree is not changed
// (an L2 node is read only; a catalog's tree is every session's): an edit makes a new
// tree, sharing its unchanged subtrees.

bool reads_column(ExprRef e, std::string_view col);

// e with f's replacements: f(n) gives n's replacement, or none to read on into n's
// operands (its arguments, ELSE, FILTER). A node with a replaced operand is a new node
// (an AST node), the others the ones e has: e itself when nothing is replaced.
ExprH rewrite(const ExprH& e, std::function_ref<std::optional<ExprH>(const ExprH&)> f);

// e with its columns named `from` named `to`.
ExprH renamed_column(const ExprH& e, std::string_view from, std::string_view to);

// e with its columns' qualifiers dropped (what a stored tree keeps of a table's columns).
ExprH unqualified(const ExprH& e);

// A node of e's form with its own identity (a copy of the node alone; its operands
// shared): what the binder's record keys by.
ExprH fresh_node(const ExprH& e);

}   // namespace memoria::sql
