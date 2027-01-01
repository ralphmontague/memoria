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

// The relations the binder makes (docs/sql-l4-design.md, "P4 and P5: the way", S2): a maker
// a node, taking all the node holds. The binder names no field of a node: it reads one
// through its functions and makes it here (bound.cpp).
// The nodes a planner chooses (joins, index reads) are the row planner's.

#pragma once

#include "bound.hpp"

#include <memory>
#include <string>
#include <vector>

namespace memoria::sql::make {

// One row of no columns.
RExpr one();

// VALUES. `coll_explicit`: the columns whose collation is explicit (G15; empty: none).
RExpr values(std::vector<std::vector<SExpr>> rows, std::vector<SqlType> types, std::vector<std::string> names,
             std::vector<bool> coll_explicit = {});

// A table, no column marked as read; an external relation, nothing of it bound.
RExpr scan(std::shared_ptr<Table> table);
RExpr external(std::shared_ptr<const External> ext);

// The rows of the work table `cte`.
RExpr worktable(int cte, std::vector<SqlType> types, std::vector<std::string> names,
                std::shared_ptr<std::vector<uint8_t>> cols_used = nullptr);

// generate_series(args) as FROM's; `unnest`: the elements of the array args[0].
RExpr series(std::vector<SExpr> args, SqlType type, std::string name, bool unnest = false);

// `in`'s columns, then a column a set-returning function (`names` theirs).
// Datalog's: from the first to the second, which is not of it, by the third.
RExpr range(std::vector<SExpr> args, SqlType type, std::string name);

RExpr project_set(RExpr in, std::vector<SSrf> srfs, std::vector<std::string> names);

// Their expressions the columns, of the expressions' types (or `types`).
RExpr project(RExpr in, std::vector<SExpr> exprs, std::vector<std::string> names);
RExpr project(RExpr in, std::vector<SExpr> exprs, std::vector<std::string> names, std::vector<SqlType> types);

RExpr filter(RExpr in, SExpr pred);

// GROUP BY `keys`: the keys, then the aggregates. count(*)s alone of a whole table are its
// row count (Plan::count_rows).
RExpr aggregate(RExpr in, std::vector<SExpr> keys, std::vector<SAgg> aggs);

// `in`'s columns, then a column a window function (`name` theirs).
RExpr window(RExpr in, std::vector<SWin> wins, const char* name);

RExpr setop(SetOp op, bool all, RExpr l, RExpr r, std::vector<SqlType> types, std::vector<bool> coll_explicit = {});

// WITH RECURSIVE: the anchor, and the term over the work table `cte`.
RExpr recursive(RExpr anchor, RExpr term, bool all, int cte, const std::string& name, std::vector<std::string> names);

// Relations that several places read by `worktable(work)`: the ones after each, and `body`. Computed once for all that do not
// ask for some of the rows by an index.
struct Let {
    int work{};
    std::string name;
    RExpr rows;
    // One of a recursion of several, which follow one another with the same `group`: `rows` are its first ones, and the step, a
    // UNION ALL of rules, reads all of them by `worktable`.
    RExpr step;
    std::optional<int> group;
    bool whole{};                               // computed once, for all who read it
    std::vector<std::vector<int>> choice;       // keys: one row at most has the values of one
};
RExpr with(const std::vector<Let>& lets, RExpr body);

struct SortKey {
    int col{};
    bool desc{};
    bool nulls_first{};
};
RExpr sort(RExpr in, const std::vector<SortKey>& keys);

// DISTINCT; `cols`: DISTINCT ON them.
RExpr distinct(RExpr in, const std::vector<int>& cols = {});

// `ties`: WITH TIES on these (`with_ties`).
RExpr limit(RExpr in, SExpr limit, SExpr offset, bool with_ties = false, std::vector<SExpr> ties = {});

// V-a: a Datalog program's output over its .tables' rows.
RExpr program(std::string_view text, const std::vector<RExpr>& tables, std::vector<SqlType> types, const std::vector<std::string>& names);

// The unit of a LATERAL subquery: joined per row of what `corr`, its frame, reads.
// `groups`: the same for all values of the frame at once, a row at most for each of them (the columns that `vals`, over the
// block's row, are equal to, then the body's), and the body's row for values that have none.
struct Groups {
    RExpr rows;
    std::vector<SExpr> vals, none;
};
RExpr lateral(RExpr body, std::vector<SExpr> corr, const std::optional<Groups>& groups = {});

// Such a unit joined to `in` (null: alone), its frame's values remapped to in's row.
RExpr lateral_join(const RExpr& unit, RExpr in, const std::vector<int>& map, JoinKind join);

// An inner join block, and a join of two inputs in their order: the planner's to plan
// (row_planner.hpp's plan_block and plan_outer_join, by their arguments), now or when the
// query is compiled.
Expected<RExpr> block(StoreAccess& st, std::vector<SUnit> units, std::vector<SExpr> conjuncts, int width);
// Whether it is a block, all of its units relations of their own.
bool is_block(const RExpr& r);
// The table that it reads; null: it is another relation.
const Table* table_of(const RExpr& r);
RExpr outer_join(StoreAccess& st, JoinKind kind, RExpr lp, RExpr rp, SExpr cond, int lo, int mid, int width);

}   // namespace memoria::sql::make
