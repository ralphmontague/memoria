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

// The row engine's planner (docs/sql-l4-design.md, P3): an inner join block's access paths
// and join order, an outer join's method, a DML target's read. No binder: its inputs are
// plans and predicates. In sql-analyze until the binder makes L4 (P4); then the row engine's
// (P7), with partition_tree, which it reads.

#pragma once

#include "../analyze/analyze.hpp"
#include "exec.hpp"
#include "relation.hpp"

#include <functional>
#include <map>
#include <memory>
#include <vector>

namespace memoria::sql {

// V-f (docs/sql-datalog-views-design.md, 16): `column = value` as a plan's reader asks it: the
// column's number in its rows, the conjunct over them, the value (over no row). Or a range of the
// column's values, `column < value` or `column IN (values)` (docs/query-core-design.md, QC2c).
struct Want {
    uint32_t col{};
    BExprP cond;
    BExprP val;                 // null: a range
    size_t side{};              // the column's, in `cond`

    bool equal() const noexcept { return bool(val); }
};

// A LATERAL unit for all frames at once (L4's Apply.groups): a row at most with the values that `vals`, over the block's row,
// have in it: these, then the unit's columns; `none`: the unit's row where there is no such.
struct Groups {
    PlanP rows;
    std::vector<BExprP> vals, none;
};

struct Unit: UnitT<PlanP> {
    // A view's or a subquery's: its rows by the values of some of its columns (the column, the
    // value's type), the plan's frame; null when it cannot be read so for less than all of it.
    std::function<Expected<PlanP>(const std::vector<std::pair<uint32_t, SqlType>>&)> by_values;
    // A LATERAL's second way, planned when it is the one to take: the plan of the first is not read then.
    std::function<Expected<Groups>()> groups;
};

BExprP column_at(int slot, SqlType t);

// The column that `e` is, or whose integers `e` has in a wider type, or whose varchars as texts; null: another expression.
const BExpr* plain_column(const BExprP& e) noexcept;

// The conjuncts of `pred` that ask for values of one of the columns [lo, hi): numbered from lo. Of the ranges those alone that
// read no frame: rows that are kept over its runs must be the same in each.
void wants_of(const BExprP& pred, int lo, int hi, std::vector<Want>& out);
// `w` as asked of another column, that has the same values.
Want want_at(const Want& w, uint32_t col, SqlType type);
// `column = the frame's value i`.
Want want_of_frame(uint32_t col, SqlType type, uint32_t i, SqlType value);

// Whether the plan, or the expression, reads a value of the frame that it is run in.
bool reads_frame(const Plan& p);
bool reads_frame(const BExprP& e);
// Whether its rows are found by a value of its frame, all the way down to the tables.
bool found_by_frame(const Plan& p);
// Or by the values of `wants`.
bool found_by(const Plan& p, const std::vector<Want>& wants);
// Whether each run of `p` in one statement gives the same rows. `of`: as far as it is a rule of this recursion, of the same rows of it.
bool same_each_run(const Plan& p, const RecursionSpec* of = nullptr);
// The rows of the tables that it reads, estimated as if it read them whole.
int64_t plan_rows(StoreAccess& st, const Plan& p);

// ---- where conditions are computed (docs/sql-plan-conditions-design.md)

// Whether a row whose slots [lo, hi) are all NULL is one that `cond` is not true of. False: nobody can say.
bool refuses_nulls(const BExprP& cond, int lo, int hi);
// Whether `cond` may be computed below a join, on the rows of its side with the slots [lo, hi): it reads some of them and
// no others, and is the same however often it is computed.
bool moves_to(const BExprP& cond, int lo, int hi);
PlanP filtered(PlanP in, const std::vector<BExprP>& conds);

// A LATERAL unit of a block (a lateral node without its input; its frame's values over the
// block's row), and that unit joined to `in` (null: alone), its frame's values remapped to
// in's row.
bool is_lateral_unit(const PlanP& p);
PlanP lateral_join(const PlanP& unit, PlanP in, const std::vector<int>& map, JoinKind join);

// Whether an aggregation is its table's row count (Plan::count_rows): count(*)s alone over a
// table read whole.
bool counts_rows(const Plan& aggregation);

// Whether `e` is an equality that is the keys' (the bytes'): a nondeterministic collation's is not (G15b).
bool by_key(const BExpr& e);

// Whether a value of `val`'s type keys an index of a `col` column alike: the
// same type, or integers.
bool key_compatible(SqlType col, SqlType val);

// The index of `t` whose leading columns the (column, value) equalities bind
// with the fewest rows estimated (a unique key bound whole: 1); with
// `need_from` < eqs.size(), one of eqs[need_from..] must be among them.
IndexRead choose_index(StoreAccess& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs, size_t need_from,
                       const std::vector<ColumnBound>& ranges = {});

// The conjuncts `column < value` (<=, >, >=) and `column IN (values)` of a
// predicate over a table's row, the values over no column, as ColumnBounds.
// `values_ok(slots)`: whether a bound over those slots is taken (by default,
// one over none: a constant or a parameter).
std::vector<ColumnBound> column_ranges(const BExprP& pred,
                                       const std::function<bool (const std::vector<int>&)>& values_ok = {});

// The conjuncts `column = value` of a predicate over a table's row, the value
// over no column.
std::vector<std::pair<uint32_t, BExprP>> column_equalities(const BExprP& pred);

// The read of the partitioned `t` by conjuncts (choose_index's arguments);
// none when no leaf has an index they serve and none prunes.
std::shared_ptr<const PartRead> choose_part_read(StoreAccess& st, const Table& t, const std::vector<std::pair<uint32_t, BExprP>>& eqs,
                                                 size_t need_from, const std::vector<ColumnBound>& ranges);

// A table's rows, estimated: a partitioned table's its leaves'.
int64_t table_rows(StoreAccess& st, const Table& t);

// An inner join block: its units (the FROM's items, flattened; their slots [lo, hi) of the
// canonical row, which they tile), its conjuncts over the canonical row of `width` columns.
// Each unit's access path (an index, GIN, a partitioned table's leaves, an external
// relation's pattern), the join order (greedy; a bind join or a hash join a step), each
// conjunct placed where its units are joined; the result's columns in the canonical order.
Expected<PlanP> plan_block(StoreAccess& st, std::vector<Unit> units, std::vector<BExprP> conjuncts, int width);

// `p` for a reader that takes its rows as a set: a row may come fewer times, not less than once. Of a join's side whose columns nobody
// above reads one match is enough.
PlanP as_a_set(const PlanP& p);

// A join of two inputs in their order (an outer join, or an inner join inside one): `cond`
// over the canonical row, its sides' slots [lo, mid) and [mid, width). Its hash keys (the
// equalities between the sides), the rest its predicate; a LEFT join of a table read by an
// index or by its partitions per left row when that is cheaper.
Expected<PlanP> plan_outer_join(StoreAccess& st, JoinKind kind, PlanP lp, PlanP rp, BExprP cond, int lo, int mid, int width);

// An UPDATE's or a DELETE's target read by WHERE (C5): the index its equalities and ranges
// bind, or a partitioned table's leaves.
struct TargetRead {
    IndexRead by_index;
    std::shared_ptr<const PartRead> by_part;
};
TargetRead plan_target_read(StoreAccess& st, const Table& t, const BExprP& where);
// The target's rows found by the values of its columns `key`, slots 0.. of the row that the read is given; an empty one: no
// index has all of them.
TargetRead plan_key_read(StoreAccess& st, const Table& t, const std::vector<int>& key);

// The index in whose order the sort's rows can be read, a table's rows filtered and projected; null: none, or its rows
// are found by an index that leaves few of them.
std::shared_ptr<const OrderRead> order_read(StoreAccess& st, const Plan& sort);

// ---- Datalog's rules (P6)

// A literal of a rule's body, lowered from L4: its columns [lo, hi) of the block's row.
struct DlUnit {
    enum class Kind: uint8_t { atom, negation, extend, range, apply };
    Kind kind{};
    int lit{-1};                    // its literal's index in the body
    int lo{}, hi{};
    std::vector<SqlType> types;     // its columns'
    Relation* rel{};                // atom, negation
    // atom, negation: a column's value (a constant, an expression of other literals'
    // columns, a frame's value: BK::outer), over the block's row
    std::vector<std::pair<uint32_t, BExprP>> fixed;
    std::vector<BExprP> exprs;      // extend: its value; range: from, to[, step]; over the block's row
    std::vector<BExprP> corr;       // apply: its frame's values, over the block's row
    // apply: its plan, its frame's k-th value the input row's column frame[k]
    std::function<Expected<PlanP>(const std::vector<int>& frame)> sub;
};

struct DlBlock {
    std::vector<DlUnit> units;
    std::vector<BExprP> preds;      // over the block's row; `Col = Col` (Datalog's =): one variable's
    int width{};
};

struct DlPlanned {
    PlanP plan;
    std::vector<int> col;           // a column of the block's row: the plan's (-1: not bound)
};

// A rule's body planned as Datalog's evaluation orders it (5.5, Q2): the delta literal
// first, then the atom with the most bound columns; constraints, negations, assignments,
// ranges and aggregates as soon as their values are bound. An atom no column of which is
// read after it (`after`, the expressions over the row read above the block) is a
// semi-join (not in an aggregate's body). Errors as Datalog's ("a rule's body has literals
// no order can ground").
Expected<DlPlanned> plan_dl_block(const DlBlock& b, int delta_lit, bool in_aggregate, const std::vector<BExprP>& after);

}   // namespace memoria::sql
