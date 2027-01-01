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

#pragma once

// A recursion of several relations (docs/query-core-design.md, 9): rules that read what they and the others have made, in rounds,
// each over what is new since the last one. It runs when something outside reads one of its relations for the first time in a statement.

#include "exec.hpp"
#include "relation.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace memoria::sql {

// What a plan says of it; the rules' plans are the PK::recursion's inputs.
struct RecursionSpec {
    struct Rel {
        std::string name;
        std::vector<SqlType> types;
        std::vector<std::vector<int>> choice;       // keys: a row goes in when no row has its values of one
    };
    struct Rule {
        size_t to{};
        int fresh{-1};          // the relation of which it reads the new rows; -1: it reads none, and runs once
    };
    std::vector<Rel> rels;
    std::vector<Rule> rules;
    bool streams{};             // it is asked by one reader, which gives each row on as it comes and may want no more
};

// What a statement has of it. Of one that is made for questions (Plan::asked) each new question is a new row, and the rounds go on.
struct Recursion {
    std::vector<std::unique_ptr<Relation>> rels;
    std::vector<std::vector<RowSet>> taken;         // the values of each key of a choice that rows have
    std::vector<Row> keys;                          // `take`'s: a row's values of each

    explicit Recursion(const RecursionSpec& s);
    // Whether no row has the row's values of a key: they are its own then.
    Expected<bool> take(const std::vector<std::vector<int>>& choice, size_t rel, RowRef row);
};

// The relation that a PK::relation or a PK::lookup reads; a reader outside has the recursion run first.
Expected<Relation*> relation_of(const Plan& p, Ctx& ctx);

inline std::pair<size_t, size_t> rows_of_round(const Relation& r, Round round) noexcept
{
    return {round == Round::fresh ? r.mark : 0, round == Round::before ? r.mark : r.hi};
}

Expected<bool> run_relation(const Plan& p, Ctx& ctx, const Sink& sink);

}
