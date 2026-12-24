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

// M4 B2b (docs/sql-binder-writ-design.md): the expressions the binder makes (a cast to a
// domain's base type, named arguments reordered, a row comparison's pairs, a SQL/JSON
// aggregate's call, ...). The builder owns them until it goes (the binder's lifetime). An
// operand is an ExprRef of the statement's or of the builder's. Until B2c the nodes are
// ast::Exprs; in B2c they are L2 nodes of the binder's document, an operand of the
// statement's copied into it.

#pragma once

#include "../ir/ast.hpp"   // B6e3b: the AST, the writer's input (memoria/sql/ast.hpp with it)

#include "../ir/l2_write.hpp"

#include <span>
#include <string_view>
#include <vector>

namespace memoria::sql {

class ExprBuilder {
public:
    ExprRef literal(ast::Lit k, std::string_view text, ast::Pos pos);
    ExprRef column(std::string_view qual, std::string_view name, ast::Pos pos);
    ExprRef unary(std::string_view op, ExprRef x, ast::Pos pos);
    ExprRef binary(std::string_view op, ExprRef l, ExprRef r, ast::Pos pos);
    ExprRef cast(ExprRef x, const ast::TypeName& t, ast::Pos pos);
    ExprRef field(ExprRef x, std::string_view name, ast::Pos pos);
    ExprRef call(std::string_view name, std::span<const ExprRef> args, ast::Pos pos);
    // A call with named arguments (a FROM function's; "" a positional one) and its
    // VARIADIC argument's index (-1 none).
    ExprRef call(std::string_view name, std::span<const ExprRef> args, ast::Pos pos, std::span<const std::string> names,
                 std::span<const ast::Pos> name_pos, int variadic);
    // A SQL/JSON constructor of its clauses (form, formats, ...).
    ExprRef json(std::span<const ExprRef> args, const ast::JsonClause& j, ast::Pos pos);
    // A scalar subquery (its query the AST's until B3).
    ExprRef subquery(const ast::QueryP& q, ast::Pos pos);

    // e again with other operands: its kind, position, flags and clauses kept.
    ExprRef with_args(ExprRef e, std::span<const ExprRef> args);
    // A cast e again, to another type.
    ExprRef with_type(ExprRef e, const ast::TypeName& t);
    // A call e again under another name, of other arguments, none named, none VARIADIC;
    // its DISTINCT, clauses and position kept. `text`, given: an internal call's operand.
    ExprRef with_call(ExprRef e, std::string_view name, std::span<const ExprRef> args, std::string_view text = {});
    // A call of e's OVER, FILTER and ORDER BY (e a SQL/JSON aggregate).
    ExprRef call_with_clauses(ExprRef e, std::string_view name, std::span<const ExprRef> args, ast::Pos pos);
    // e again, a node of its own.
    ExprRef copy(ExprRef e);

    // B2b's: an ExprRef as the AST's containers (a query's items) hold it; not owning
    // (the builder or the statement does). Gone in B2c, with those containers.
    static ExprH held(ExprRef e);

private:
    ExprRef keep(ast::Expr&& e);
    static std::vector<ExprH> operands(std::span<const ExprRef> args);

    L2Writer w_{true};   // B2c3a: the builder's document, its operands the statement's borrowed
    std::vector<ExprH> made_;
};

}   // namespace memoria::sql
