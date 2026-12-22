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

// S6a (docs/sql-stored-expressions-design.md, D7): the errors of a stored expression
// placed in its source, found on the error's path.

#include "internal.hpp"

#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

namespace memoria::sql {

namespace {

constexpr std::string_view Head = "SELECT ";

// The chain from `n` to the node whose evaluation fails while its operands' do not: the
// operands in the order the evaluator takes them (a CASE's by its branch taken).
// `n` fails (its caller saw it).
void failing_path(const BExpr& n, RowRef row, Ctx& ctx, std::vector<const BExpr*>& path)
{
    path.push_back(&n);
    if (path.size() > 256) return;
    auto fails = [&](const BExprP& x) { return x && !eval(*x, row, ctx); };
    if (n.kind == BK::case_) {
        if (n.flag) return;   // CASE x WHEN ...: the CASE itself
        for (size_t i = 0; i + 1 < n.args.size(); i += 2) {
            auto c = eval(*n.args[i], row, ctx);
            if (!c) return failing_path(*n.args[i], row, ctx, path);
            if (!c->null && c->b) {
                if (fails(n.args[i + 1])) failing_path(*n.args[i + 1], row, ctx, path);
                return;
            }
        }
        if (fails(n.else_)) failing_path(*n.else_, row, ctx, path);
        return;
    }
    if (n.kind == BK::exists || n.kind == BK::scalar_sub || n.kind == BK::in_sub || n.kind == BK::array_sub ||
        n.kind == BK::json_expr) {
        return;   // a subquery's, a JSON expression's ON ERROR: the node itself
    }
    for (const auto& a: n.args) {
        if (fails(a)) return failing_path(*a, row, ctx, path);
    }
}

}   // namespace

Error placed_in_source(Error err, StoreAccess& st, const ast::Expr& stored, RowRef row, Ctx& ctx, std::string_view context,
                       const std::function<Expected<BExprP> (Binder&, const ast::Expr&)>& bind)
{
    auto contexted = [&](Error e) { return context.empty() ? std::move(e) : with_context(std::move(e), context); };
    if (sql_position(err) > 0 || !sql_internal_query(err).empty() || sqlstate(err).empty()) return contexted(std::move(err));
    const std::string source = expr_sql_text(stored);
    auto stmts = parse_sql(std::string(Head) + source);
    if (!stmts || stmts->size() != 1 || !(*stmts)[0]->query || (*stmts)[0]->query->items.size() != 1) return contexted(std::move(err));
    const ast::Expr& x = *(*stmts)[0]->query->items[0].expr;
    TextPool pool;
    std::vector<SqlType> pts;
    Binder b(st, pool, pts);
    std::unordered_map<const BExpr*, uint32_t> at;
    b.origin_pos = &at;
    auto bound = bind(b, x);
    if (!bound || !*bound) return contexted(std::move(err));
    // The same error again, from the source's tree: else its place is not this one's.
    auto again = eval(**bound, row, ctx);
    if (again || sqlstate(again.error()) != sqlstate(err)) return contexted(std::move(err));
    std::vector<const BExpr*> path;
    failing_path(**bound, row, ctx, path);
    uint32_t pos = 0;
    for (auto it = path.rbegin(); it != path.rend() && !pos; ++it) {
        if (auto p = at.find(*it); p != at.end()) pos = p->second;
    }
    if (!pos) return contexted(std::move(err));
    return contexted(with_query(with_position(std::move(err), pos), source, int(Head.size())));
}

}   // namespace memoria::sql
