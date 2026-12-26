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

// Rules over relations whose rows are derived when they are asked for (docs/datalog-why-design.md, 6): each such rule
// again for what is asked, and beside each rule that reads such a relation one that asks.

#include <memoria/ee/ir.hpp>

#include <memoria/core/error.hpp>

#include <compare>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace memoria::circuit {

// What is asked of a relation, and in which stage of the step.
struct Form {
    size_t relation;
    uint64_t known;                         // the columns, a bit each; those past the 64th are never among them
    size_t stage;
    auto operator<=>(const Form&) const = default;
};

// Its relations, by the names that the rewritten rules have for them. Nothing `asked`: the atom stays as it is.
struct FormNames {
    std::string rows, asked;
};

struct Demand {
    std::function<std::optional<size_t>(const ee::Atom&)> relation;     // of an atom, if it is on demand
    std::function<bool(const ee::Atom&)> binds;                         // whether it may bind what others ask with
    std::function<Expected<FormNames>(const Form&)> form;
    // Whether its rows are only looked up: such an atom is taken where a kept one is. Not given: none is.
    std::function<bool(const ee::Atom&)> looked_up;
    // Whether it may be asked with a value that the rule computes. Not given: each may. Asked within a recursion, such values
    // could go on without end: `p(x) :- p(x + 1), r(x)`.
    std::function<bool(const ee::Atom&)> computed;
};

struct OnDemand {
    ee::Rule rule;
    std::vector<ee::Rule> asks;
};

// The rule in a stage, for a form of its head's relation if that is on demand: the literals in their places, after what is
// asked, if anything is.
Expected<OnDemand> on_demand(const ee::Rule& rule, size_t stage, const std::optional<Form>& head, const Demand& demand);

ee::ExprPtr copy_of(const ee::ExprPtr& e);
std::vector<ee::Literal> copy_of(std::vector<ee::Literal> body);
ee::Rule copy_of(ee::Rule rule);

}
