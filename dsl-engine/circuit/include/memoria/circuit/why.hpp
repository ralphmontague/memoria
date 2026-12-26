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

// Why a row is there (docs/datalog-why-design.md, 3).

#include <memoria/ee/values.hpp>
#include <memoria/flow/batch.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace memoria::circuit {

// A node of the tree. Its children come after it, in the order of the rule's conditions.
struct Reason {
    enum Kind: uint8_t {
        given,          // a row, from outside
        derived,        // a row, by `rule`; its children are what the rule's body met
        again,          // a row whose node is `same`
        absent,         // no row of the relation has these cells
        aggregate,      // a value; its children, `member`s, are some of the rows it is of
        member,         // a row of an aggregate's body; its children are what the body met
        deeper,         // a row that was not looked at further: a limit
    };
    Kind kind{};
    size_t parent{};
    std::optional<size_t> relation;                 // none: of an aggregate, or a member
    std::vector<std::optional<flow::Word>> cells;   // a row; of an absence what is asked; of an aggregate its group, its value,
                                                    // its witnesses; of a member the target and the witnesses
    uint64_t rule{};                                // the circuit's number
    size_t same{};
    std::string what;                               // an aggregate's name
    size_t witnesses{};                             // the last cells of an aggregate
    std::vector<ee::Kind> kinds;                    // of the cells that are of no relation
    // Of a machine: `+` or `-`, what a rule wishes, or what came or went. The rule's number is the machine's then, and a row
    // given is one that the step began with: from outside, or left by an earlier one.
    char change{};
    bool more{};                                    // an aggregate has members that are not shown
};

// `nodes[0]` is the row asked for. No row rests on itself.
struct Explanation {
    std::vector<Reason> nodes;
    uint64_t looked{};                              // rows looked at
    bool whole{true};                               // no `deeper` in it
};

struct WhyLimits {
    size_t nodes{1000};                             // no row is looked at further when there are so many
    size_t members{3};                              // of an aggregate
    uint64_t rows{1'000'000};                       // looked at in all
    uint64_t few{16};                               // for so many no index is made for the question's time
};

}
