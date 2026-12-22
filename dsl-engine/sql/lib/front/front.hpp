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

namespace memoria::sql {

// Edits of the parser's trees (lib/front/ast_edit.cpp): a deep copy, whether an
// expression reads a column, a column renamed in it.
ast::ExprP clone_expr(const ast::ExprP& e);

bool reads_column(const ast::Expr& e, std::string_view col);

void rename_column(ast::Expr& e, std::string_view from, const std::string& to);

}   // namespace memoria::sql
