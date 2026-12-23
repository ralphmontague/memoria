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

#include "../ir/l2_write.hpp"

namespace memoria::sql {



bool reads_column(ExprRef e, std::string_view col)
{
    if (e.kind() == ast::EK::column && e.text() == col) return true;
    for (const auto& a: e.args()) {
        if (a && reads_column(a, col)) return true;
    }
    return e.else_() && reads_column(e.else_(), col);
}

ExprH rewrite(const ExprH& e, std::function_ref<std::optional<ExprH>(const ExprH&)> f)
{
    if (!e) return e;
    if (auto r = f(e)) return std::move(*r);
    // Its operands', a new node only if one is replaced.
    const ExprRef n = *e;
    const auto args = n.args();
    std::vector<ExprH> xs;
    bool changed = false;
    xs.reserve(args.size());
    for (ExprRef a: args) {
        const ExprH h = e.operand(a);
        xs.push_back(rewrite(h, f));
        changed = changed || xs.back()->id() != h->id();
    }
    const ExprH el = e.operand(n.else_()), fl = e.operand(n.filter());
    ExprH el2 = rewrite(el, f), fl2 = rewrite(fl, f);
    changed = changed || el2->id() != el->id() || fl2->id() != fl->id();
    if (!changed) return e;
    ast::Expr v = node_value(n, e.doc());
    v.args = std::move(xs);
    v.else_ = std::move(el2);
    v.filter = std::move(fl2);
    return std::make_shared<ast::Expr>(std::move(v));
}

ExprH renamed_column(const ExprH& e, std::string_view from, std::string_view to)
{
    return rewrite(e, [&](const ExprH& x) -> std::optional<ExprH> {
        if (x->kind() != ast::EK::column || x->text() != from) return std::nullopt;
        ast::Expr v = node_value(*x, x.doc());
        v.text = std::string(to);
        return ExprH(std::make_shared<ast::Expr>(std::move(v)));
    });
}

ExprH unqualified(const ExprH& e)
{
    return rewrite(e, [](const ExprH& x) -> std::optional<ExprH> {
        if (x->kind() != ast::EK::column || x->qual().empty()) return std::nullopt;
        ast::Expr v = node_value(*x, x.doc());
        v.qual.clear();
        return ExprH(std::make_shared<ast::Expr>(std::move(v)));
    });
}

ExprH fresh_node(const ExprH& e)
{
    if (!e) return e;
    return std::make_shared<ast::Expr>(node_value(*e, e.doc()));
}


}   // namespace memoria::sql
