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

// Rules by their shapes (docs/datalog-reasoning-design.md, D2): the rules that
// differ only in constants become one rule, its constants variables bound by one
// more literal, and the constants of each a row of that literal's relation (the
// shape's parameter relation).
//
//   out(x, "r1") :- f(x, "a"), g(x, "b").      out(x, p0) :- $shape0(p0, p1, p2), f(x, p1), g(x, p2).
//   out(x, "r2") :- f(x, "c"), g(x, "d").  ->  $shape0: ("r1", "a", "b"), ("r2", "c", "d")

#include <memoria/ee/analysis.hpp>

#include <string>
#include <unordered_map>
#include <vector>

namespace memoria::ee {

// An analysed rule's shape as text: equal for two rules when they differ only in
// their variables' names and in the constants `params` gets, in one order. Some
// constants are the shape's own: an aggregate's (its frame would grow), a pattern
// of `match`, a range's bounds, a record's field numbers, a float zero or NaN
// (a relation does not keep them apart as an expression does).
std::string shape_key(const Rule& r, std::vector<ExprPtr>& params);

struct ParamRow {
    int rel{};
    std::vector<ExprPtr> values;   // constants, typed
    Loc loc;                       // the rule's
};

struct Shapes {
    std::unordered_map<std::string, int> rel_of;   // a folded shape's parameter relation
    int first_rel{};                               // the parameter relations' ids: from here on
    size_t rules{};                                // the rules folded
};

// Folds the shapes that at least `from` rules have (0: none). The parameter
// relations are the program's last, `$shape<n>`, and `rows` gets their rows. The
// program derives the same for its own relations. A rule that calls autoinc() is
// left, and one without constants or without a body.
Shapes fold_shapes(Analysed& a, size_t from, std::vector<ParamRow>& rows);

}
