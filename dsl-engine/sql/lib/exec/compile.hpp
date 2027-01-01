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

// The boundary of the binder and the row engine (docs/sql-l4-design.md, S4): L4 compiled to
// the row engine's nodes, and what evaluates a stored expression the catalog holds.

#pragma once

#include "../analyze/analyze.hpp"
#include "exec.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace memoria::sql {

// The row engine's nodes of what a binder bound (a node is compiled once); null of null.
Expected<BExprP> compile(const SExpr& e);
Expected<PlanP> compile(const RExpr& p);
Expected<std::vector<BExprP>> compile(const std::vector<SExpr>& es);

// Named expressions of a table's row (Binder::Checks), compiled.
using RowChecks = std::vector<std::pair<std::string, BExprP>>;
Expected<RowChecks> compile(const std::vector<std::pair<std::string, SExpr>>& cs);

// What a binder gave, or its error.
template <class H> auto compile(Expected<H> bound) -> decltype(compile(*bound))
{
    if (!bound) return Unexpected(std::move(bound.error()));
    return compile(*bound);
}

// `more` compiled at the end of `out`.
Expected<void> add_checks(RowChecks& out, Expected<std::vector<std::pair<std::string, SExpr>>> more);

// immutable_expr of a compiled one.
bool immutable_expr(const BExprP& e);
// Whether a statement may compute it more than once (V-f).
bool steady_expr(const BExprP& e);
// `e` with each of its columns the expression of that number.
BExprP over_columns(const BExprP& e, const std::vector<BExprP>& is);

// The node (Binder::origin_pos's) each expression compiled of `b`'s document was made of.
std::unordered_map<const BExpr*, const void*> origins(const Binder& b);

// An index's keys of a row of its table (an expression's evaluated); false: its predicate
// leaves the row out.
Expected<bool> index_keys(StoreAccess& st, const Table& t, const Index& ix, const Row& row, Row& vals, TextPool& pool);
// The key and the type of the expression an index's first column is.
Expected<std::pair<std::string, SqlType>> index_key_expr(StoreAccess& st, const Table& t, const Index& ix);

// S6 (docs/sql-stored-expressions-design.md, D7): `err`, an error of evaluating a stored
// expression (`stored`, its AST) over `row`, placed in its source: the source is the
// expression's text (expr_sql_text), parsed and bound again by `bind` with the nodes'
// positions recorded; the node that fails while its arguments do not gives `p`, the
// source `q`, and `context` (the object, "check constraint ...") CONTEXT. Run on the
// error's path only: nothing on the expression's own path changes. An error already
// placed, or one the source does not raise again, keeps its place and gains the context.
Error placed_in_source(Error err, StoreAccess& st, const ExprH& stored, RowRef row, Ctx& ctx, std::string_view context,
                       const std::function<Expected<BExprP> (Binder&, ExprRef)>& bind);
// S6b2: a domain CHECK's error placed (the constraint of the domain or of one it is over;
// `type` the value's), CONTEXT naming the domain holding it; Fn::domain_check's and a
// partition key's.
Error placed_domain_check(Error err, StoreAccess& st, uint64_t domain, std::string_view constraint, const SqlType& type, const Value& v,
                          Ctx& ctx);
Error domain_check_error(Error err, const BExpr& call, size_t i, const Value& v, Ctx& ctx);
Error partition_key_error(Error err, const PartTree& tree, const PartNode& node, size_t k, const Row& row, Ctx& ctx);

}   // namespace memoria::sql
