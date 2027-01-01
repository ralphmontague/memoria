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

// A view's SQL query as what rules can say (docs/sql-datalog-views-design.md, 13 and 14): relations, each a union of filtered and
// computed joins, or the groups of one.

#pragma once

#include "../analyze/internal.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql::views {

// What a branch reads: a table or an incremental view by its RID, or another part of the query.
struct Source {
    uint64_t rid{};                              // 0: a part
    size_t part{};
    std::vector<SqlType> types;
    std::vector<SExpr> given{};                  // its first columns have the cells of these, a NULL one too
    std::optional<size_t> group_of{};            // it is of the same group as this one of the branch's sources
};

// Sources of a branch, [first, first + count), whose rows' identities a relation of matches has, or has not.
struct Match {
    size_t part{};
    size_t first{}, count{};
    bool absent{};
    std::vector<SExpr> given{};                  // the part's first columns
};

// SELECT outs FROM from .. WHERE conds, over the columns of what it reads side by side.
struct Branch {
    std::vector<Source> from;
    std::vector<SExpr> conds, outs;
    std::vector<Match> matches{};

    size_t width() const noexcept
    {
        size_t n = 0;
        for (const Source& s: from) {
            n += s.types.size();
        }
        return n;
    }
};

// What a group's rows come to.
struct Total {
    enum Kind: uint8_t {
        aggregate,       // SQL's: `is`, over the columns after the keys
        single,          // the value of the group's only row, column `at`; NULL without a row, more than one are an error
    };
    Kind kind{};
    SAgg is;
    size_t at{};
    SqlType type;
    bool native{};       // by sums of its parts, else by the row engine from all the group's rows
    bool unread{};       // nobody asks for it
};

// When a moment is open: until the view's time and `shift` have come to it, or from then on (docs/sql-views-time-design.md, 3).
struct Due {
    int64_t shift{};                             // microseconds
    bool until{};
    bool operator==(const Due&) const = default;
};
// The last moment that has come at the time.
int64_t come_by(int64_t time, int64_t shift) noexcept;

struct Part {
    enum Kind: uint8_t {
        rows,            // UNION ALL of the branches
        set,             // a program's table: each row once, without NULLs
        different,       // the different rows of the branches, by their cells
        matches,         // the identities of the sources [first, first + count) of each branch
        groups,          // of the branches' rows, by their first columns
        program,         // a Datalog program over parts, its .tables in their order
        moments,         // the different values of the branch's only output, a time, that are open at the view's time (Due)
    };
    Kind kind{rows};
    std::vector<Branch> branches{};
    std::vector<uint8_t> unread{};               // the branches' columns that nobody reads: their expressions are NULLs
    std::vector<SqlType> types{};                // of its columns, for who reads it
    size_t asked{};                              // the first columns: the values that a subquery is computed for
    // Of matches:
    size_t first{}, count{};
    // Of groups: the branches' columns are those asked for, the keys, and what the totals are of.
    size_t keys{};
    std::vector<Total> totals{};
    std::vector<Branch> always{};                // these say that a group is there, though it has no rows: the columns asked for
    std::optional<std::pair<SetOp, bool>> sides{};           // INTERSECT, EXCEPT, whether ALL: the last column says of which side a row is
    // Of a program:
    std::string text{};
    std::vector<size_t> tables{};
    // Of moments:
    Due due{};
};

// What a query may have that rules do not say.
enum class Not: uint8_t { first, limit, window, many, recursive, system };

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
    BindDoc* document() const noexcept { return binder_.document(); }

private:
    // The subquery that is being read: the branch that its outer values are of, and these.
    struct Outer {
        const Branch* branch;
        const std::vector<SExpr>* values;
        std::optional<size_t> asked;             // a part: the different ones there are
        Outer* up;
    };
    // While it lives what is read is a subquery.
    struct Inside {
        Query& q;
        Outer is;
        Inside(Query& query, const Branch& b, const std::vector<SExpr>& values): q(query), is{&b, &values, {}, query.outer_} { q.outer_ = &is; }
        ~Inside() { q.outer_ = is.up; }
        Inside(const Inside&) = delete;
    };
    // While it lives branches keep their sources.
    struct Kept {
        Query& q;
        explicit Kept(Query& query): q(query) { q.kept_++; }
        ~Kept() { q.kept_--; }
        Kept(const Kept&) = delete;
    };
    // The tests whether a subquery has a row: branches over the outer one's columns with the subquery's sources after its own.
    struct Tests {
        std::vector<Branch> yes, unknown;
        bool negated{};
    };
    struct Case {
        Branch b;
        std::vector<SExpr> xs;
    };

    Query(StoreAccess& st, QueryRef q): pool(std::make_shared<TextPool>()), query_(q), binder_(st, *pool, params_) { binder_.programs_whole = true; }

    QueryRef query_;
    std::optional<Of> of_;
    std::vector<SqlType> params_;
    std::unordered_map<const void*, uint32_t> places_;       // of the scalars bound
    Binder binder_;
    Outer* outer_{};
    size_t kept_{};

    Expected<std::vector<Branch>> branches(const RExpr& r);
    Expected<std::vector<Branch>> joined(const RExpr& r);
    Expected<std::vector<Branch>> lateral(const RExpr& r);
    Expected<std::vector<Branch>> outer_joined(JoinKind kind, Branch l, std::vector<Branch> rs, const std::vector<SExpr>* values,
                                               const std::vector<SExpr>& conds, const std::vector<SqlType>& right);
    Expected<std::vector<Branch>> grouped(const RExpr& r);
    Expected<std::vector<Branch>> sides(const RExpr& r);
    Expected<Branch> one(std::vector<Branch> of, const std::vector<SqlType>& types);

    Expected<std::vector<Branch>> filtered(Branch b, const std::vector<SExpr>& conds);
    Expected<std::vector<Branch>> projected(Branch b, const std::vector<SExpr>& exprs);
    Expected<void> lifted(Branch b, std::vector<SExpr> xs, std::vector<Case>& out);
    Expected<SExpr> value_of(Branch& b, const SExpr& sub);
    Expected<Tests> tests_of(const Branch& b, const SExpr& sub);
    size_t matching(std::vector<Branch> of, size_t first, size_t count);
    Match match(size_t part, size_t first, size_t count, bool absent);

    void forget_unread();
    // `e OP now() + shift`: the moment and when it is open; none: the condition is no such one.
    struct Timed {
        SExpr moment;
        Due due;
    };
    Expected<std::optional<Timed>> timed(const SExpr& cond) const;
    Expected<void> check_conditions(const SExpr& pred) const;
    Expected<void> by_time();
    size_t moments_of(const Branch& b, const Timed& t);
    size_t close(Part p);
    size_t asked(Outer& o);
    void ask(Branch& b, size_t asked, bool shown);
    Branch of_part(size_t p);
    void beside(Branch& b, Branch& s, const std::vector<SExpr>* values);
    Expected<SExpr> placed(const SExpr& e, Branch& over);
    SExpr outer_value(size_t i, const SqlType& t);

    Expected<void> check(const SExpr& e) const;
    Unexpected refused(Not what) const;
    Unexpected refused(std::string message, std::string_view detail, std::string_view hint, uint32_t at) const;
};

// `e` with these in place of its columns.
SExpr over(const SExpr& e, const std::vector<SExpr>& columns);

}
