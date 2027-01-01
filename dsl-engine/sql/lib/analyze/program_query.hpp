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

// QC2 (docs/query-core-design.md, 8): a program without recursion as a query. Its relations are what an SQL query of
// the same meaning has, a SELECT for each rule and a UNION of them, so that the planner sees the whole of it: a condition
// from outside goes down to the tables, and a join reads them by their indexes.

#pragma once

#include "internal.hpp"
#include "relation.hpp"

#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::sql {

class ProgramQuery {
public:
    // A table of the program's.
    struct Input {
        int rel{};
        RExpr rows;
        std::vector<std::vector<size_t>> key;       // columns that tell its rows apart, any of these sets
    };
    // What the binder does.
    struct Ops {
        std::function<Expected<SExpr>(SExpr, SqlType)> coerce;
        std::function<SExpr(std::string_view)> text;
        std::function<int()> work;              // a number for a relation that is read twice
    };

    // How many atoms read each relation that `output` rests on, if the program can be a query: one that is not too deep.
    static std::optional<std::vector<int>> reads(const ee::Analysed& a, int output, const std::set<int>& inputs);

    ProgramQuery(StoreAccess& st, const ee::Analysed& a, std::vector<int> reads, std::vector<Input> inputs, Ops ops);

    // The program's rows, those of the relation `output`.
    Expected<RExpr> rows(int output);

private:
    struct Written;
    struct Body;
    struct Known;

    StoreAccess& st_;
    const ee::Analysed& a_;
    std::vector<int> reads_;
    std::vector<Input> inputs_;
    Ops ops_;
    std::vector<std::vector<const ee::Rule*>> rules_;     // of each relation
    std::vector<make::Let> lets_;                         // the relations that are read twice, each after those that it reads
    std::map<int, int> works_;                            // their numbers
    int within_{};                                        // so many aggregates
    std::optional<int> counter_;                          // autoinc's, this program's own

    static SqlType type_of(ee::Kind k) noexcept;
    static SqlType column_type(const ee::Attr& a);
    static SExpr dl(DlFn f, SqlType t, std::vector<SExpr> args);
    static SExpr has_value(SExpr e);
    static SExpr column(const Body& b, int at);
    static int beside(Body& b, RExpr plan, std::vector<SExpr> corr, const std::optional<make::Groups>& groups = {});
    static std::vector<SExpr> from_outside(const std::set<int>& vars, const Body& out, Body& in);

    const Input* input(int rel) const;
    Expected<SExpr> word(SExpr e);
    Expected<SExpr> typed(SExpr e, SqlType to);
    Expected<SExpr> compared(Fn f, SExpr a, SExpr b);
    Expected<Written> literal(const ee::Expr& e);
    Expected<Written> value(const ee::ExprPtr& e, Body& b);
    Expected<int> aggregate(const ee::Expr& e, Body& b);
    Expected<SAgg> aggregation(const ee::Expr& e, Body& in, std::vector<int>& shown);
    Expected<std::optional<make::Groups>> groups(const ee::Expr& e, const std::set<int>& vars, const Body& b);
    Expected<SExpr> range(const ee::Expr& e, Body& b);
    static void computed(Written& x, Body& b);
    static void asked(Written& x, Body& b);
    Expected<void> assign(int var, const ee::ExprPtr& e, Body& b);
    Expected<void> body(const std::vector<ee::Literal>& ls, Body& b);
    Expected<void> absent(const ee::Atom& a, Body& b);
    Expected<std::vector<SExpr>> atom(const ee::Atom& a, Body& b, bool distinct);
    RExpr rows(Body b);

    bool follows(const std::vector<ee::Literal>& ls, Known k, size_t skip) const;
    bool once(const std::vector<ee::Literal>& ls, size_t at) const;
    bool unique(const ee::Rule& r) const;

    std::vector<std::string> names_of(int rel) const;
    std::vector<SqlType> types_of(int rel) const;
    bool recursive(int rel) const;
    bool whole(int rel) const;
    bool by_itself(int rel) const { return recursive(rel) || whole(rel); }
    bool read_as_binding(int rel) const { return reads_[size_t(rel)] > 1 || by_itself(rel); }
    RExpr binding(int rel) const;
    struct Parts;
    Expected<void> rules(const std::vector<const ee::Rule*>& rs, int rel, Parts& p);
    Expected<void> recursion(const ee::Stratum& s);
    Expected<void> let(int rel);
    Expected<Parts> parts(int rel, const std::vector<const ee::Rule*>& rs);
    Expected<RExpr> relation(int rel);
    Expected<RExpr> rule(const ee::Rule& r, const std::vector<SqlType>& types, const std::vector<std::string>& names);
    Expected<RExpr> given(RExpr r, const ee::RelDecl& d);
};

}   // namespace memoria::sql
