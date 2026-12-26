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

// A view's SQL query as what rules can say (docs/sql-datalog-views-design.md, 13): relations, each a union of filtered and
// computed joins.

#pragma once

#include "../analyze/internal.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace memoria::sql::views {

// What a branch reads: a table or an incremental view by its RID, or another part of the query.
struct Source {
    uint64_t rid{};                              // 0: a part
    size_t part{};
    std::vector<SqlType> types;
};

// SELECT outs FROM from .. WHERE conds, over the columns of what it reads side by side.
struct Branch {
    std::vector<Source> from;
    std::vector<SExpr> conds, outs;
};

struct Part {
    std::vector<Branch> branches;                // UNION ALL
    std::vector<SqlType> types;
    bool set{};                                  // its rows are asked for once each, and have no NULLs: a program's table
    // Or a Datalog program over parts, its .tables in their order.
    bool is_program{};
    std::string program;
    std::vector<size_t> tables;
};

// What a query may have that rules do not say.
enum class Not: uint8_t { grouping, distinct, set, outer, subquery, lateral, limit, window, many, recursive, system };

class Query {
public:
    // Whose query it is.
    struct Of {
        std::string view;
        uint64_t owner{};                        // by whose rights it is bound
    };
    // An error for what an incremental view does not have yet (0A000), with its place where the query is a statement's (no `of`).
    static Expected<std::unique_ptr<Query>> read(StoreAccess& st, QueryRef q, std::optional<Of> of);

    std::vector<Part> parts;                     // each after those it reads; the last one is the query
    std::shared_ptr<TextPool> pool;              // what its expressions' constants are in

    SExpr slot(int i, const SqlType& t) { return binder_.row_slot(i, t); }

private:
    Query(StoreAccess& st, QueryRef q): pool(std::make_shared<TextPool>()), query_(q), binder_(st, *pool, params_) {}

    QueryRef query_;
    std::optional<Of> of_;
    std::vector<SqlType> params_;
    std::unordered_map<const void*, uint32_t> places_;       // of the scalars bound
    Binder binder_;

    Expected<std::vector<Branch>> branches(const RExpr& r);
    Expected<std::vector<Branch>> joined(const RExpr& r);
    size_t part(std::vector<Branch> of, std::vector<SqlType> types);
    Branch of_part(size_t p);
    Expected<SExpr> placed(const SExpr& e, Branch& over);
    Expected<void> check(const SExpr& e) const;
    Unexpected refused(Not what) const;
    Unexpected refused(std::string message, std::string_view detail, std::string_view hint, uint32_t at) const;
};

// `e` with these in place of its columns.
SExpr over(const SExpr& e, const std::vector<SExpr>& columns);

}
