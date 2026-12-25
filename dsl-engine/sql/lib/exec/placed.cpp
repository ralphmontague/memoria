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

#include "compile.hpp"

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
    if (n.get_kind() == BK::case_) {
        if (n.get_flag()) return;   // CASE x WHEN ...: the CASE itself
        for (size_t i = 0; i + 1 < n.get_args().size(); i += 2) {
            auto c = eval(*n.get_args()[i], row, ctx);
            if (!c) return failing_path(*n.get_args()[i], row, ctx, path);
            if (!c->null && c->b) {
                if (fails(n.get_args()[i + 1])) failing_path(*n.get_args()[i + 1], row, ctx, path);
                return;
            }
        }
        if (fails(n.get_else())) failing_path(*n.get_else(), row, ctx, path);
        return;
    }
    if (n.get_kind() == BK::exists || n.get_kind() == BK::scalar_sub || n.get_kind() == BK::in_sub || n.get_kind() == BK::array_sub ||
        n.get_kind() == BK::json_expr) {
        return;   // a subquery's, a JSON expression's ON ERROR: the node itself
    }
    for (const auto& a: n.get_args()) {
        if (fails(a)) return failing_path(*a, row, ctx, path);
    }
}

}   // namespace

Error placed_in_source(Error err, StoreAccess& st, const ExprH& stored, RowRef row, Ctx& ctx, std::string_view context,
                       const std::function<Expected<BExprP> (Binder&, ExprRef)>& bind)
{
    auto contexted = [&](Error e) { return context.empty() ? std::move(e) : with_context(std::move(e), context); };
    if (sql_position(err) > 0 || !sql_internal_query(err).empty() || sqlstate(err).empty()) return contexted(std::move(err));
    // The error placed in `source` (its node's position), or nothing. S6c: the source as
    // written (`checked`) only when it binds to what the stored expression does.
    auto placed_in = [&](const std::string& source, bool checked) -> std::optional<uint32_t> {
        auto stmts = parse_sql(std::string(Head) + source);
        if (!stmts || stmts->size() != 1 || !statement_query(*(*stmts)[0]) || statement_query(*(*stmts)[0])->items().size() != 1) return std::nullopt;
        const ExprRef x = statement_query(*(*stmts)[0])->items()[0].expr();
        TextPool pool;
        std::vector<SqlType> pts;
        Binder b(st, pool, pts);
        std::unordered_map<const void*, uint32_t> at;
        b.origin_pos = &at;
        auto bound = bind(b, x);
        if (!bound || !*bound) return std::nullopt;
        if (checked) {
            Binder sb(st, pool, pts);
            auto same = bind(sb, stored);
            if (!same || !*same || (*same)->get_key().empty() || (*same)->get_key() != (**bound).get_key()) return std::nullopt;
        }
        // The same error again, from the source's tree: else its place is not this one's.
        auto again = eval(**bound, row, ctx);
        if (again || sqlstate(again.error()) != sqlstate(err)) return std::nullopt;
        std::vector<const BExpr*> path;
        failing_path(**bound, row, ctx, path);
        const auto nodes = origins(b);
        uint32_t pos = 0;
        for (auto it = path.rbegin(); it != path.rend() && !pos; ++it) {
            if (auto p = nodes.contains(*it) ? at.find(nodes.at(*it)) : at.end(); p != at.end()) pos = p->second;
        }
        if (!pos) return std::nullopt;
        return pos;
    };
    if (const auto src = stored.src()) {
        const std::string text(*src);
        if (auto pos = placed_in(text, true)) {
            return contexted(with_query(with_position(std::move(err), *pos), text, int(Head.size())));
        }
    }
    const std::string source = expr_sql_text(stored);
    if (auto pos = placed_in(source, false)) return contexted(with_query(with_position(std::move(err), *pos), source, int(Head.size())));
    return contexted(std::move(err));
}

// S6b2: a domain CHECK's: the constraint `constraint` of the domain `domain` or of a
// domain it is over, its source over VALUE, bound over a row of the value alone.
Error placed_domain_check(Error err, StoreAccess& st, uint64_t domain, std::string_view constraint, const SqlType& type, const Value& v,
                          Ctx& ctx)
{
    std::shared_ptr<const UserType> holder;
    const UserType::Check* k = nullptr;
    for (auto d = st.catalog().user_type_by_rid(domain); d && !k; d = d->parent ? st.catalog().user_type_by_rid(d->parent) : nullptr) {
        for (const auto& c: d->checks) {
            if (c.name == constraint && c.expr) {
                holder = d;
                k = &c;
                break;
            }
        }
    }
    if (!k) return err;
    Table pt;
    pt.name = holder->name;
    Column vc;
    vc.name = "value";
    vc.type = type;
    pt.cols.push_back(vc);
    const Value one[1] = {v};
    return placed_in_source(std::move(err), st, k->expr, RowRef(one), ctx,
                            std::format("check constraint \"{}\" of domain \"{}\"", k->name, holder->name),
                            [&](Binder& b, ExprRef x) -> Expected<BExprP> {
                                LOGOS_TRY(auto e, b.bind_check_over(x, pt));
                                return compile(std::move(e));
                            });
}

// S6b2: Fn::domain_check's check `i` (its domain's RID in its `val`) of the value `v`.
Error domain_check_error(Error err, const BExpr& call, size_t i, const Value& v, Ctx& ctx)
{
    if (!ctx.st || i == 0 || i > call.get_items().size() || call.get_args().empty() || call.get_val().type != TypeId::int8 || call.get_val().null) return err;
    const SqlType type = call.get_index() ? call.get_args()[0]->get_type().element() : call.get_args()[0]->get_type();
    return placed_domain_check(std::move(err), *ctx.st, uint64_t(call.get_val().i), call.get_items()[i - 1]->get_val().s, type, v, ctx);
}

// S6b2: a partition key's expression `k` of `node`, bound over the root table's row.
Error partition_key_error(Error err, const PartTree& tree, const PartNode& node, size_t k, const Row& row, Ctx& ctx)
{
    if (!ctx.st || !tree.root || k >= node.keys.size() || !node.keys[k].expr) return err;
    auto root = ctx.st->catalog().table_of_rid(tree.root->oid);
    if (!root) return err;
    auto rel = ctx.st->catalog().table_of_rid(node.oid);
    return placed_in_source(std::move(err), *ctx.st, node.keys[k].expr, row, ctx,
                            std::format("partition key expression of relation \"{}\"", rel ? rel->name : node.key),
                            [&](Binder& b, ExprRef x) -> Expected<BExprP> {
                                LOGOS_TRY(auto e, b.bind_over_table(x, *root, root->name, nullptr, "PARTITION BY"));
                                return compile(std::move(e));
                            });
}

}   // namespace memoria::sql
