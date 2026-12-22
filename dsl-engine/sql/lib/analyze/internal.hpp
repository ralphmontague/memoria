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

// The binder (docs/sql-engine-design.md, 6.1): names to slots, PostgreSQL's
// types and their coercions, grouping, and the plan of relational operators.
//
// A query's scope is its FROM's relations, a row of slots. A name that the
// scope does not have is looked up in the enclosing scope: it becomes a
// correlation, an expression of the enclosing scope that the subquery reads
// from its frame (BK::outer). The frame is the subquery expression's args,
// so grouping and remapping of the enclosing query reach them as any other
// subexpression.
//
// The FROM's inner joins and the WHERE are one pool of conjuncts over units
// (a table, a subquery, an outer join): units are joined in a greedy order,
// each join on the equalities between it and what is joined so far (hash
// keys), each conjunct applied as soon as its slots are there.
//
// The internals of the binder (docs/sql-architecture-design.md, M1): the types and
// declarations the files of lib/analyze share. Not a public header.

#pragma once

#include "analyze.hpp"
#include <memoria/sql/functions.hpp>
#include "../exec/gin.hpp"
#include "../exec/pg_tsearch.hpp"
#include "../exec/pg_varbit.hpp"
#include <charconv>
#include <memoria/sql/parser.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/enum.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/collation.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/tables/relation.hpp>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <set>

namespace memoria::sql {

// ---- common.cpp

// The file's helpers live in a named namespace, not an anonymous one, so that the
// files of lib/analyze share them (M1); lookup is as an anonymous namespace's.
namespace binder_impl {}
using namespace binder_impl;
Expected<uint16_t> collation_named(std::string_view name, const TypeScope* scope);
Expected<SqlType> type_named(const ast::TypeName& t, const TypeScope* scope);
std::shared_ptr<const UserType> domain_named(const ast::TypeName& t, const TypeScope* scope);

using namespace ast;

struct Rel {
    std::string alias;
    std::string schema;   // a relation's not aliased: its schema's name (schema.table.column)
    std::vector<std::string> cols;
    std::vector<SqlType> types;
    int offset{};
    std::vector<bool> hidden;   // a USING column of the right side
    std::vector<ColumnOrigin> origins;   // its columns' sources (empty: none)
    // Of a table: its primary key's columns (F67: the others depend on them in GROUP BY).
    std::vector<int> pk;
    // Of a table: the columns read, shared with its scan's plan (Plan::cols_used).
    std::shared_ptr<std::vector<uint8_t>> used;
    // Of a table, a view or an external relation: its system column tableoid's
    // value (0: none, a subquery's or a function's).
    uint32_t table_oid{};
    std::string ext_key;   // an external relation's key: its OID looked up when asked
    // A function's of one column of a base type: its whole-row reference is
    // the column's value (PostgreSQL's makeWholeRowVar).
    bool scalar{};
    // On an outer join's nullable side: its whole-row reference is NULL for a
    // row the join null-extended.
    bool nullable{};
    // Of a table: its NOT NULL columns (a null one marks a null-extended row).
    std::vector<int> not_null;
    // P1a: a target view's: its columns' expressions over its table's row.
    std::vector<BExprP> exprs;
    const ast::TableRef* ref{};   // its FROM item (M3 Q1)

    void mark(size_t c) const {
        if (used && c < used->size()) (*used)[c] = 1;
    }
};
bool qual_matches(const Rel& rel, std::string_view qual);

struct Binder::CteDef {
    std::string name;
    std::vector<std::string> cols;
    const Query* q{};
    bool recursive{};
    Scope* parent{};
    std::vector<BExprP>* corr{};
    std::vector<CteDef*> env;   // the CTEs visible to its body
    // While its recursive term is bound: the work table.
    int work_id{};
    bool work_used{};   // the recursive term read it
    // A WITH RECURSIVE query bound as not recursive: a reference to itself is
    // an error (PostgreSQL's), not a binding of it again.
    bool binding{};
    bool in_anchor{};   // its non-recursive term is bound
    std::vector<SqlType> work_types;
    std::vector<std::string> work_names;
    bool dml{};         // G6: a data-modifying statement's rows (work_id's)
    bool returning{};   // it has RETURNING
};

struct Binder::Scope {
    Scope* parent{};
    const ast::Query* query{};   // the query whose level it is (M3 Q1: the record's levels)
    std::vector<BExprP>* corr{};
    std::vector<Rel> rels;
    std::vector<std::pair<int, int>> star;   // (rel, col), the order of '*'
    int width{};
    std::vector<AggSpec>* aggs{};
    bool* has_grouping{};   // GROUPING() bound in the query's select list, HAVING, ORDER BY
    std::optional<uint32_t> grouping_pos;   // the first one's first argument
    const char* no_aggs{"WHERE"};
    bool in_agg{};
    std::vector<WinSpec>* wins{};   // the select list's, ORDER BY's, DISTINCT ON's
    // G8: the query's WINDOW clause (its window functions' OVER names).
    const std::vector<std::pair<std::string, std::shared_ptr<ast::WindowDef>>>* named_windows{};
    std::vector<uint8_t>* windows_used{};   // M3 Q1: which of them an OVER names (directly or by another's base)
    bool in_win{};
    bool in_win_def{};   // H-R6: in an OVER's PARTITION BY / ORDER BY
    std::vector<SrfCall>* srfs{};   // the select list's set-returning functions (P3)
};

struct Unit {
    PlanP plan;
    int lo{}, hi{};   // its slots in the FROM's row
};
namespace binder_impl {

// A set of a FROM's units, any number of them (Q-R31: a uint64_t, a 65th unit
// was undefined behaviour: wrong rows, a crash). Bits past the words are 0.
class UnitSet {
public:
    static UnitSet bit(size_t u)
    {
        UnitSet r;
        r.w_.assign(u / 64 + 1, 0);
        r.w_[u / 64] = uint64_t(1) << (u % 64);
        return r;
    }
    bool test(size_t u) const noexcept { return u / 64 < w_.size() && (w_[u / 64] >> (u % 64) & 1); }
    UnitSet& operator|=(const UnitSet& o)
    {
        if (o.w_.size() > w_.size()) w_.resize(o.w_.size(), 0);
        for (size_t i = 0; i < o.w_.size(); i++) w_[i] |= o.w_[i];
        return *this;
    }
    friend UnitSet operator|(UnitSet a, const UnitSet& b) { return a |= b; }
    friend UnitSet operator&(const UnitSet& a, const UnitSet& b)
    {
        UnitSet r;
        r.w_.resize(std::min(a.w_.size(), b.w_.size()));
        for (size_t i = 0; i < r.w_.size(); i++) r.w_[i] = a.w_[i] & b.w_[i];
        return r;
    }
    // ~b: only as `a & ~b`, a's units not in b.
    struct Not {
        std::vector<uint64_t> w;
    };
    friend Not operator~(UnitSet a) { return Not{std::move(a.w_)}; }
    friend UnitSet operator&(const UnitSet& a, const Not& b)
    {
        UnitSet r = a;
        for (size_t i = 0; i < r.w_.size() && i < b.w.size(); i++) r.w_[i] &= ~b.w[i];
        return r;
    }
    bool empty() const noexcept
    {
        return std::ranges::all_of(w_, [](uint64_t x) { return x == 0; });
    }
    explicit operator bool() const noexcept { return !empty(); }
    friend bool operator==(const UnitSet& a, const UnitSet& b) noexcept
    {
        const size_t n = std::max(a.w_.size(), b.w_.size());
        for (size_t i = 0; i < n; i++) {
            if ((i < a.w_.size() ? a.w_[i] : 0) != (i < b.w_.size() ? b.w_[i] : 0)) return false;
        }
        return true;
    }
    friend bool operator==(const UnitSet& a, int zero) noexcept { return zero == 0 && a.empty(); }

private:
    std::vector<uint64_t> w_;
};
BExprP mk(BK k, SqlType t);
BExprP constant(Value v, SqlType t);
BExprP colref(int slot, SqlType t, std::string name = {});

// G15: PostgreSQL's assign_collations_walker and merge_collation_state
// (parse_collate.c): an expression's collation and its strength from its
// inputs'. A collation a conflict of explicit ones (CollClash) rides up to the
// expression Binder::expr bound, which fails.
struct CollState {
    uint16_t coll{};
    uint8_t how{};   // CollHow; 0: none
    uint16_t coll2{};
    uint32_t pos{}, pos2{};
};
CollState coll_state(const BExpr& e);
void coll_merge(CollState& ctx, CollState st);
bool derive_coll(BExpr& e);
Expected<void> key_collation_ok(const BExpr& e, ast::Pos at);
BExprP call(Fn fn, SqlType t, std::vector<BExprP> args);
BExprP range_call_expr(int32_t f, SqlType t, std::vector<BExprP> args);
bool ranged(SqlType t) noexcept;
Unexpected no_row_type(std::string_view fname);
BExprP json_call_expr(JsonFn f, SqlType t, std::vector<BExprP> args);
BExprP bit_call_expr(varbit::Op op, std::vector<BExprP> args);
BExprP ts_call_expr(int sig, std::vector<BExprP> args);
bool is_ts(TypeId t) noexcept;
std::string tname(SqlType t);

// PostgreSQL's op_error.
constexpr std::string_view NoOperatorDetail = "No operator of that name accepts the given argument types.";
constexpr std::string_view NoOperatorHint = "You might need to add explicit type casts.";
Unexpected no_operator(std::string_view op, SqlType a, SqlType b);
Unexpected no_function_for(std::string_view n, const std::vector<BExprP>& as);
std::optional<SqlType> range_type_named(const StoreAccess& st, std::string_view name);
bool unordered(SqlType t) noexcept;
Expected<void> needs_equality(SqlType t);
Expected<void> needs_order(SqlType t);
bool is_unknown(const BExprP& e);
std::optional<TypeId> arith_type(TypeId a, TypeId b);
bool datetime_castable(TypeId from, TypeId to);
std::optional<TypeId> compare_type(TypeId a, TypeId b);
std::optional<TypeId> timestamp_series(const std::vector<BExprP>& args);
std::string col_name(const BExpr& e, const Expr& a);
bool contains_agg(const BExpr& e);
}   // namespace binder_impl

// ---- coercion.cpp

void set_key(BExpr& e);
BExprP remap(const BExprP& e, const std::vector<int>& map);
void slots_of(const BExpr& e, std::vector<int>& out);
// ---- expressions.cpp

// ---- expressions

Expected<ast::ExprP> row_compare(const std::string& op, const Expr& a, const Expr& b);
Expected<ast::ExprP> row_compare(const std::string& op, const Expr& a, const Expr& b);
std::optional<AggFn> sql_agg_of(std::string_view name);

// G8: a window's definition with its named window's (PostgreSQL's
// transformWindowDefinitions): OVER w is w; OVER (w ...) and a WINDOW entry's
// (w ...) take w's PARTITION BY, its ORDER BY when they have none, and no frame
// of it. `upto`: the names visible (a WINDOW entry: the ones before it).
using NamedWindows = std::vector<std::pair<std::string, std::shared_ptr<ast::WindowDef>>>;
namespace binder_impl {

Expected<ast::WindowDef> resolved_window(const ast::WindowDef& d, const NamedWindows* named, size_t upto, bool in_clause);
bool has_column_ref(const BExpr& e);
// ---- from.cpp

// The work table's reads in a plan: its tree's and its expressions' subqueries'.
int work_reads(const Plan& p, int cte);
int work_reads(const BExpr& e, int cte);
int work_reads(const Plan& p, int cte);
PlanP filter(PlanP in, BExprP pred);
BExprP and_all(const std::vector<BExprP>& cs);
// ---- queries.cpp

PlanP project(PlanP in, std::vector<BExprP> exprs, std::vector<std::string> names);
}   // namespace binder_impl

Unexpected missing_function(std::string_view signature, std::string_view name, size_t nargs);
namespace binder_impl {

bool immutable_in(const BExpr& e, StoreAccess* inline_st, int depth);
bool immutable_in(const BExpr& e, StoreAccess* inline_st, int depth);
}   // namespace binder_impl

// ---- row_security.cpp

BExprP bool_and(BExprP a, BExprP b);
// ---- json.cpp

ast::Pos leftmost_pos(const Expr& x);
namespace binder_impl {

bool has_column_ref(const BExpr& e);
}   // namespace binder_impl

}   // namespace memoria::sql

