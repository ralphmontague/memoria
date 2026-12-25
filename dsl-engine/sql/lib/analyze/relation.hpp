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
// a node, taking all the node holds. The binder names no field of a Plan: it reads one
// through its functions and makes it here, so that an L4 node can stand behind them (S3).
// The nodes a planner chooses (joins, index reads) are the row planner's.

#pragma once

#include "../exec/exec.hpp"

#include <memory>
#include <string>
#include <vector>

namespace memoria::sql::make {

// One row of no columns.
PlanP one();

// VALUES. `coll_explicit`: the columns whose collation is explicit (G15; empty: none).
PlanP values(std::vector<std::vector<BExprP>> rows, std::vector<SqlType> types, std::vector<std::string> names,
             std::vector<bool> coll_explicit = {});

// A table, no column marked as read; an external relation, nothing of it bound.
PlanP scan(std::shared_ptr<Table> table);
PlanP external(std::shared_ptr<const External> ext);

// The rows of the work table `cte`.
PlanP worktable(int cte, std::vector<SqlType> types, std::vector<std::string> names,
                std::shared_ptr<std::vector<uint8_t>> cols_used = nullptr);

// generate_series(args) as FROM's; `unnest`: the elements of the array args[0].
PlanP series(std::vector<BExprP> args, SqlType type, std::string name, bool unnest = false);

// `in`'s columns, then a column a set-returning function (`names` theirs).
PlanP project_set(PlanP in, std::vector<SrfCall> srfs, std::vector<std::string> names);

// Their expressions the columns, of the expressions' types (or `types`).
PlanP project(PlanP in, std::vector<BExprP> exprs, std::vector<std::string> names);
PlanP project(PlanP in, std::vector<BExprP> exprs, std::vector<std::string> names, std::vector<SqlType> types);

PlanP filter(PlanP in, BExprP pred);

// GROUP BY `keys`: the keys, then the aggregates. count(*)s alone of a whole table are its
// row count (Plan::count_rows).
PlanP aggregate(PlanP in, std::vector<BExprP> keys, std::vector<AggSpec> aggs);

// `in`'s columns, then a column a window function (`name` theirs).
PlanP window(PlanP in, std::vector<WinSpec> wins, const char* name);

PlanP setop(SetOp op, bool all, PlanP l, PlanP r, std::vector<SqlType> types, std::vector<bool> coll_explicit = {});

// WITH RECURSIVE: the anchor, and the term over the work table `cte`.
PlanP recursive(PlanP anchor, PlanP term, bool all, int cte, std::vector<std::string> names);

struct SortKey {
    int col{};
    bool desc{};
    bool nulls_first{};
};
PlanP sort(PlanP in, const std::vector<SortKey>& keys);

// DISTINCT; `cols`: DISTINCT ON them.
PlanP distinct(PlanP in, const std::vector<int>& cols = {});

// `ties`: WITH TIES on these (`with_ties`).
PlanP limit(PlanP in, BExprP limit, BExprP offset, bool with_ties = false, std::vector<BExprP> ties = {});

// The unit of a LATERAL subquery: joined per row of what `corr`, its frame, reads.
PlanP lateral(PlanP body, std::vector<BExprP> corr);

}   // namespace memoria::sql::make
