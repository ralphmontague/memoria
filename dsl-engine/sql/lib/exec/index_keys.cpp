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

// An index's keys of a row: its expressions and its predicate, bound once a table's shape.

#include "compile.hpp"

#include <memoria/sql/errors.hpp>

#include <format>
#include <memory>
#include <unordered_map>

namespace memoria::sql {

namespace {

struct BoundIndex {
    uint64_t oid{};
    std::string sql;
    std::vector<std::pair<std::string, SqlType>> shape;
    TextPool pool;
    std::vector<SqlType> params;
    std::vector<BExprP> keys;   // none: the column's value
    BExprP pred;
    std::string first;          // keys[0] as text (key_text)
};

bool same_shape(const BoundIndex& b, const Table& t)
{
    if (b.shape.size() != t.cols.size()) return false;
    for (size_t i = 0; i < t.cols.size(); i++) {
        if (b.shape[i].first != t.cols[i].name || b.shape[i].second != t.cols[i].type) return false;
    }
    return true;
}

Expected<const BoundIndex*> bound_index(StoreAccess& st, const Table& t, const Index& ix)
{
    thread_local std::unordered_map<const Index*, std::unique_ptr<BoundIndex>> cache;
    auto it = cache.find(&ix);
    if (it == cache.end() || it->second->oid != ix.oid || it->second->sql != ix.sql || !same_shape(*it->second, t)) {
        auto b = std::make_unique<BoundIndex>();
        b->oid = ix.oid;
        b->sql = ix.sql;
        for (const auto& c: t.cols) b->shape.emplace_back(c.name, c.type);
        Binder binder(st, b->pool, b->params);
        for (size_t i = 0; i < ix.cols.size(); i++) {
            BExprP k;
            if (i < ix.exprs.size() && ix.exprs[i]) {
                LOGOS_TRY(k, compile(binder.bind_index_part(*ix.exprs[i], t, false, false)));
            }
            b->keys.push_back(std::move(k));
        }
        if (!b->keys.empty() && b->keys[0]) b->first = key_text(*b->keys[0]);
        if (ix.where) {
            LOGOS_TRY(b->pred, compile(binder.bind_index_part(*ix.where, t, true, false)));
        }
        if (cache.size() >= 256) cache.clear();
        it = cache.insert_or_assign(&ix, std::move(b)).first;
    }
    return it->second.get();
}

}   // namespace

Expected<bool> index_keys(StoreAccess& st, const Table& t, const Index& ix, const Row& row, Row& vals, TextPool& pool)
{
    LOGOS_TRY(const BoundIndex* bp, bound_index(st, t, ix));
    const BoundIndex& b = *bp;
    static const std::vector<Value> no_params;
    Ctx ctx{&st, pool, no_params, {}, {}, {}};
    ctx.session = st.calls_session;   // its user functions' calls (none: 0A000 at one)
    // S6a: an expression's error placed in its source, the index in CONTEXT.
    auto placed = [&](Error e, const ExprH& x, bool pred) -> Unexpected {
        if (!x) return Unexpected(std::move(e));
        return Unexpected(placed_in_source(std::move(e), st, x, row, ctx,
                                           std::format("{} of index \"{}\"", pred ? "predicate" : "expression", ix.name),
                                           [&](Binder& bb, ExprRef y) { return compile(bb.bind_index_part(y, t, pred, false)); }));
    };
    if (b.pred) {
        auto v = eval(*b.pred, row, ctx);
        if (!v) [[unlikely]] return placed(std::move(v.error()), ix.where, true);
        if (v->null || !v->b) return false;
    }
    vals.resize(ix.cols.size());
    for (size_t i = 0; i < ix.cols.size(); i++) {
        if (b.keys[i]) {
            auto v = eval(*b.keys[i], row, ctx);
            if (!v) [[unlikely]] return placed(std::move(v.error()), i < ix.exprs.size() ? ix.exprs[i] : ExprH(), false);
            vals[i] = std::move(*v);
        }
        else {
            vals[i] = row[size_t(ix.cols[i])];
        }
    }
    return true;
}

Expected<std::pair<std::string, SqlType>> index_key_expr(StoreAccess& st, const Table& t, const Index& ix)
{
    LOGOS_TRY(const BoundIndex* b, bound_index(st, t, ix));
    if (b->keys.empty() || !b->keys[0]) return make_error(ErrorCode::INVALID_ARGUMENT, "index {}: no expression", ix.name);
    return std::pair<std::string, SqlType>{b->first, b->keys[0]->get_type()};
}

}   // namespace memoria::sql
