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

// M4 B2b: the binder's expressions, ast::Exprs until B2c (expr_builder.hpp).

#include "expr_builder.hpp"

#include <memory>

namespace memoria::sql {

using EK = ast::EK;

ExprH ExprBuilder::held(ExprRef e)
{
    if (!e) return nullptr;
    if (e.is_l2()) return ExprH::l2(nullptr, e);   // the statement's document keeps it
    return ast::ExprP(ast::ExprP{}, const_cast<ast::Expr*>(&e.ast()));   // aliasing, owning nothing
}

// A copy of e's node (an L2 node's made as an AST), its operands to be set.
static ast::ExprP node_of(ExprRef e) { return e.is_l2() ? make_ast(e) : std::make_shared<ast::Expr>(e.ast()); }

ExprRef ExprBuilder::keep(ast::ExprP e)
{
    const ast::Expr& r = *e;
    made_.push_back(std::move(e));
    return ExprRef(r);
}

std::vector<ExprH> ExprBuilder::operands(std::span<const ExprRef> args)
{
    std::vector<ExprH> r;
    r.reserve(args.size());
    for (ExprRef a: args) r.push_back(held(a));
    return r;
}

ExprRef ExprBuilder::literal(ast::Lit k, std::string_view text, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::literal;
    e->lit = k;
    e->text = std::string(text);
    e->pos = pos;
    return keep(std::move(e));
}

ExprRef ExprBuilder::column(std::string_view qual, std::string_view name, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::column;
    e->qual = std::string(qual);
    e->text = std::string(name);
    e->pos = pos;
    return keep(std::move(e));
}

ExprRef ExprBuilder::unary(std::string_view op, ExprRef x, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::unary;
    e->op = std::string(op);
    e->pos = pos;
    e->args = {held(x)};
    return keep(std::move(e));
}

ExprRef ExprBuilder::binary(std::string_view op, ExprRef l, ExprRef r, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::binary;
    e->op = std::string(op);
    e->pos = pos;
    e->args = {held(l), held(r)};
    return keep(std::move(e));
}

ExprRef ExprBuilder::cast(ExprRef x, const ast::TypeName& t, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::cast;
    e->pos = pos;
    e->type = t;
    e->args = {held(x)};
    return keep(std::move(e));
}

ExprRef ExprBuilder::field(ExprRef x, std::string_view name, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::field;
    e->text = std::string(name);
    e->pos = pos;
    e->args = {held(x)};
    return keep(std::move(e));
}

ExprRef ExprBuilder::call(std::string_view name, std::span<const ExprRef> args, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::func;
    e->op = std::string(name);
    e->pos = pos;
    e->args = operands(args);
    return keep(std::move(e));
}

ExprRef ExprBuilder::call(std::string_view name, std::span<const ExprRef> args, ast::Pos pos, std::span<const std::string> names,
                          std::span<const ast::Pos> name_pos, int variadic)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::func;
    e->op = std::string(name);
    e->pos = pos;
    e->args = operands(args);
    e->arg_names.assign(names.begin(), names.end());
    e->arg_name_pos.assign(name_pos.begin(), name_pos.end());
    e->variadic = variadic;
    return keep(std::move(e));
}

ExprRef ExprBuilder::json(std::span<const ExprRef> args, const ast::JsonClause& j, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::json_ctor;
    e->pos = pos;
    e->args = operands(args);
    e->json = std::make_shared<ast::JsonClause>(j);
    return keep(std::move(e));
}

ExprRef ExprBuilder::subquery(const ast::QueryP& q, ast::Pos pos)
{
    auto e = std::make_shared<ast::Expr>();
    e->kind = EK::subquery;
    e->pos = pos;
    e->query = q;
    return keep(std::move(e));
}

ExprRef ExprBuilder::with_args(ExprRef e, std::span<const ExprRef> args)
{
    auto c = node_of(e);
    c->args = operands(args);
    return keep(std::move(c));
}

ExprRef ExprBuilder::with_type(ExprRef e, const ast::TypeName& t)
{
    auto c = node_of(e);
    c->type = t;
    return keep(std::move(c));
}

ExprRef ExprBuilder::with_call(ExprRef e, std::string_view name, std::span<const ExprRef> args, std::string_view text)
{
    auto c = node_of(e);
    c->op = std::string(name);
    c->args = operands(args);
    c->arg_names.clear();
    c->variadic = -1;
    if (!text.empty()) c->text = std::string(text);
    return keep(std::move(c));
}

ExprRef ExprBuilder::call_with_clauses(ExprRef e, std::string_view name, std::span<const ExprRef> args, ast::Pos pos)
{
    auto c = std::make_shared<ast::Expr>();
    c->kind = EK::func;
    c->op = std::string(name);
    c->pos = pos;
    c->args = operands(args);
    c->agg_order = e.agg_order();
    c->filter = held(e.filter());
    c->over = e.over();
    return keep(std::move(c));
}

ExprRef ExprBuilder::copy(ExprRef e)
{
    return keep(node_of(e));
}

}   // namespace memoria::sql
