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

#ifndef MEMORIA_SQL_BIND_L4

#include "relation.hpp"

#include "internal.hpp"

namespace memoria::sql::make {

namespace {

std::shared_ptr<Plan> node(PK kind)
{
    auto p = std::make_shared<Plan>();
    p->kind = kind;
    return p;
}

// Over `in`, its columns the node's.
std::shared_ptr<Plan> over(PK kind, RExpr in)
{
    auto p = node(kind);
    p->types = in->types;
    p->names = in->names;
    p->in = std::move(in);
    return p;
}

}   // namespace

RExpr one()
{
    return node(PK::one);
}

RExpr values(std::vector<std::vector<SExpr>> rows, std::vector<SqlType> types, std::vector<std::string> names,
             std::vector<bool> coll_explicit)
{
    auto p = node(PK::values);
    p->rows = std::move(rows);
    p->types = std::move(types);
    p->names = std::move(names);
    p->coll_explicit = std::move(coll_explicit);
    return p;
}

RExpr scan(std::shared_ptr<Table> table)
{
    auto p = node(PK::scan);
    p->types.reserve(table->cols.size());
    p->names.reserve(table->cols.size());
    for (const auto& c: table->cols) {
        p->types.push_back(c.type);
        p->names.push_back(c.name);
    }
    p->cols_used = std::make_shared<std::vector<uint8_t>>(table->cols.size(), uint8_t(0));
    p->table = std::move(table);
    return p;
}

RExpr external(std::shared_ptr<const External> ext)
{
    auto p = node(PK::external);
    p->pattern = scan_pattern_of(*ext);
    p->types = ext->types;
    p->names = ext->cols;
    p->ext = std::move(ext);
    return p;
}

RExpr worktable(int cte, std::vector<SqlType> types, std::vector<std::string> names, std::shared_ptr<std::vector<uint8_t>> cols_used)
{
    auto p = node(PK::worktable);
    p->cte = cte;
    p->types = std::move(types);
    p->names = std::move(names);
    p->cols_used = std::move(cols_used);
    return p;
}

RExpr series(std::vector<SExpr> args, SqlType type, std::string name, bool unnest)
{
    auto p = node(PK::range);
    p->series = true;
    p->unnest = unnest;
    p->in = one();
    p->exprs = std::move(args);
    p->types = {type};
    p->names.push_back(std::move(name));
    return p;
}

RExpr project_set(RExpr in, std::vector<SSrf> srfs, std::vector<std::string> names)
{
    auto p = over(PK::project_set, std::move(in));
    for (const auto& c: srfs) p->types.push_back(c.type);
    for (auto& n: names) p->names.push_back(std::move(n));
    p->srfs = std::move(srfs);
    return p;
}

RExpr project(RExpr in, std::vector<SExpr> exprs, std::vector<std::string> names)
{
    std::vector<SqlType> types;
    types.reserve(exprs.size());
    for (const auto& e: exprs) types.push_back(e->type);
    return project(std::move(in), std::move(exprs), std::move(names), std::move(types));
}

RExpr project(RExpr in, std::vector<SExpr> exprs, std::vector<std::string> names, std::vector<SqlType> types)
{
    auto p = node(PK::project);
    p->in = std::move(in);
    p->exprs = std::move(exprs);
    p->names = std::move(names);
    p->types = std::move(types);
    return p;
}

RExpr filter(RExpr in, SExpr pred)
{
    auto p = over(PK::filter, std::move(in));
    p->pred = std::move(pred);
    return p;
}

RExpr aggregate(RExpr in, std::vector<SExpr> keys, std::vector<SAgg> aggs)
{
    auto p = node(PK::aggregate);
    for (const auto& k: keys) {
        p->types.push_back(k->type);
        p->names.push_back("?group?");
    }
    for (const auto& a: aggs) {
        p->types.push_back(a.type);
        p->names.push_back("?agg?");
    }
    p->in = std::move(in);
    p->exprs = std::move(keys);
    p->aggs = std::move(aggs);
    p->count_rows = counts_rows(*p);
    return p;
}

RExpr window(RExpr in, std::vector<SWin> wins, const char* name)
{
    auto p = over(PK::window, std::move(in));
    for (const auto& w: wins) {
        p->types.push_back(w.type);
        p->names.push_back(name);
    }
    p->wins = std::move(wins);
    return p;
}

RExpr setop(SetOp op, bool all, RExpr l, RExpr r, std::vector<SqlType> types, std::vector<bool> coll_explicit)
{
    auto p = node(PK::setop);
    p->setop = op;
    p->all = all;
    p->types = std::move(types);
    p->names = l->names;
    p->coll_explicit = std::move(coll_explicit);
    p->in = std::move(l);
    p->in2 = std::move(r);
    return p;
}

RExpr recursive(RExpr anchor, RExpr term, bool all, int cte, std::vector<std::string> names)
{
    auto p = node(PK::recursive);
    p->types = anchor->types;
    p->names = std::move(names);
    p->all = all;
    p->cte = cte;
    p->in = std::move(anchor);
    p->in2 = std::move(term);
    return p;
}

RExpr sort(RExpr in, const std::vector<SortKey>& keys)
{
    auto p = over(PK::sort, std::move(in));
    for (const auto& k: keys) {
        p->exprs.push_back(colref(k.col, p->types[size_t(k.col)]));
        p->desc.push_back(k.desc);
        p->nulls_first.push_back(k.nulls_first);
    }
    return p;
}

RExpr distinct(RExpr in, const std::vector<int>& cols)
{
    auto p = over(PK::distinct, std::move(in));
    for (int c: cols) p->exprs.push_back(colref(c, p->types[size_t(c)]));
    return p;
}

RExpr limit(RExpr in, SExpr limit, SExpr offset, bool with_ties, std::vector<SExpr> ties)
{
    auto p = over(PK::limit, std::move(in));
    p->limit = std::move(limit);
    p->offset = std::move(offset);
    p->with_ties = with_ties;
    p->exprs = std::move(ties);
    return p;
}

RExpr lateral(RExpr body, std::vector<SExpr> corr)
{
    auto p = node(PK::lateral);
    p->types = body->types;
    p->names = body->names;
    p->in2 = std::move(body);
    p->exprs = std::move(corr);
    p->join = JoinKind::inner;
    return p;
}

RExpr lateral_join(const RExpr& unit, RExpr in, const std::vector<int>& map, JoinKind join)
{
    return sql::lateral_join(unit, std::move(in), map, join);
}

Expected<RExpr> block(StoreAccess& st, std::vector<SUnit> units, std::vector<SExpr> conjuncts, int width)
{
    return plan_block(st, std::move(units), std::move(conjuncts), width);
}

RExpr outer_join(StoreAccess& st, JoinKind kind, RExpr lp, RExpr rp, SExpr cond, int lo, int mid, int width)
{
    return plan_outer_join(st, kind, std::move(lp), std::move(rp), std::move(cond), lo, mid, width);
}

}   // namespace memoria::sql::make

#endif
