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

// Functions and groupings that whoever holds the circuit gives it (docs/sql-datalog-views-design.md, 13 and 14).

#pragma once

#include <memoria/ee/values.hpp>
#include <memoria/flow/batch.hpp>

#include <memoria/core/error.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::circuit {

// Equal arguments give an equal value, or none, each time: a step finds the rows made with it again by that.
struct OutsideFunction {
    std::string name;                  // as `why_not` tells it
    // false: no value, and the match gives nothing. A condition is one that has the value 1 or none: the calls after it
    // are not made then. An error is the step's.
    std::function<Expected<bool>(std::span<const flow::Word> args, flow::Word& value)> call;
    std::string key{};                 // what it computes: two of one key are the same function, in whichever circuit
};

// The text of a symbol that is a value of a type of its holder's (a decimal's bytes), for the functor `@text(value, "type")`;
// none: it is no such value, and the match gives nothing. One for the process, set before rules run.
using ValueText = std::optional<std::string> (*)(std::string_view type, std::string_view value);
void set_value_text(ValueText fn) noexcept;

// A relation made of another's rows by groups. A group is asked what rows it has when one of its own came or went.
struct Grouping {
    // What a row adds to its group.
    class Parts {
    public:
        virtual ~Parts() = default;
        // `times` more of the pair of words.
        virtual void add(flow::Word which, flow::Word part, int64_t times = 1) = 0;
        // A value of the extreme of this number.
        virtual void extreme(size_t number, flow::Word value) = 0;
    };
    // The pairs of a group and how many there are of each, sorted; those that there are none of are left out. A number of times
    // may be below 0, if parts were added so.
    struct Part {
        flow::Word which, part;
        int64_t times;
    };
    class Rows {
    public:
        virtual ~Rows() = default;
        // A row of the group, its cells after the group's own.
        virtual void row(std::span<const flow::Word> values) = 0;
    };

    std::string name;                      // as `why` tells it
    size_t group{};                        // the first columns of a row are its group's
    std::vector<ee::Kind> values;          // the cells of a group's row after them
    std::vector<uint8_t> extremes;         // 1: the greatest word is asked for, 0: the least
    // Equal rows give equal parts each time; a row that goes is asked once more. An error of either is the step's.
    std::function<Expected<void>(std::span<const flow::Word> row, Parts& parts)> parts;
    // `extremes`: none where the group has no value. Called as long as something is left of the group; one with nothing left has no row.
    // It may say another thing at another time, if the group is touched then (Circuit::touch).
    std::function<Expected<void>(std::span<const flow::Word> group, std::span<const Part> parts,
                                 std::span<const std::optional<flow::Word>> extremes, Rows& rows)> rows;
};

}
