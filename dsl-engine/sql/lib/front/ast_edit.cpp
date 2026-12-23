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

// Edits of the parser's trees (ast::): a copy, a column's reads and renames.

#include "front.hpp"

namespace memoria::sql {



ast::ExprP clone_expr(const ast::ExprP& e)
{
    if (!e) return e;
    auto c = std::make_shared<ast::Expr>(*e);
    for (auto& a: c->args) a = clone_expr(a.ast());
    c->else_ = clone_expr(c->else_.ast());
    return c;
}

bool reads_column(ExprRef e, std::string_view col)
{
    if (e.kind() == ast::EK::column && e.text() == col) return true;
    for (const auto& a: e.args()) {
        if (a && reads_column(a, col)) return true;
    }
    return e.else_() && reads_column(e.else_(), col);
}

void rename_column(ast::Expr& e, std::string_view from, const std::string& to)
{
    if (e.kind == ast::EK::column && e.text == from) e.text = to;
    for (auto& a: e.args) {
        if (a) rename_column(*a.ast(), from, to);
    }
    if (e.else_) rename_column(*e.else_.ast(), from, to);
}


}   // namespace memoria::sql
