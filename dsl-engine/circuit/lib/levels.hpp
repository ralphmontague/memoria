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

// The two forms of a rule (docs/datalog-recursion-design.md, section 4): plain, and with levels,
// as a rule of a group has it. Each is made from the other's steps.

#include "pattern.hpp"

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <vector>

namespace memoria::circuit {

// ---- Levels of a group in which a relation keeps the least or the greatest (docs/deem-circles-design.md, 3): the number that a row has, or that it
// can be had with, and the steps since that number.

constexpr int STEP_BITS = 16;
constexpr int64_t MOST_STEPS = (int64_t{1} << STEP_BITS) - 1, BOUND = (int64_t{1} << 46) - 1;     // of a number, either way

// Levels of what is left out, above all others: better than what it rests on, a number out of bounds, too many steps.
constexpr int64_t TOO_MANY = std::numeric_limits<int64_t>::max(), TOO_FAR = TOO_MANY - 1, BETTER = TOO_MANY - 2;

constexpr int64_t number_part(int64_t level) noexcept { return level >> STEP_BITS; }
// The first level of a number, which is within the bounds, and the number of one.
constexpr int64_t first_level(int best, int64_t number) noexcept { return (best < 0 ? BOUND + number : BOUND - number) << STEP_BITS; }
constexpr int64_t number_of(int best, int64_t level) noexcept { return best < 0 ? number_part(level) - BOUND : BOUND - number_part(level); }

// The next after `high`.
constexpr int64_t level_onward(int64_t high) noexcept { return (high & MOST_STEPS) == MOST_STEPS ? TOO_MANY : high + 1; }
// That of a row with this number that rests on `high`.
constexpr int64_t level_of_best(int best, int64_t high, int64_t number) noexcept
{
    if (number < -BOUND || number > BOUND) {
        return TOO_FAR;
    }
    const int64_t first = first_level(best, number);
    return number_part(first) < number_part(high) ? BETTER : number_part(first) > number_part(high) ? first : level_onward(high);
}
static_assert(level_onward(first_level(-1, BOUND) + MOST_STEPS - 1) < BETTER);

// The steps, their relations known, with levels: a match of a relation that `level_of` gives
// another for reads that one, which has a level as its last column, and the head puts out one more
// than the highest level read, 1 without any. `with_best`: in the group there is one that keeps the least or the greatest, and `best` is what the head does.
std::vector<PlanStep> with_levels(std::vector<PlanStep> steps, const std::function<std::optional<size_t>(size_t)>& level_of, bool with_best = false, int best = 0);

// The way back; `without` gives the relation of one with levels, `best` whether the head keeps the least or the greatest.
std::vector<PlanStep> without_levels(std::vector<PlanStep> steps, const std::function<std::optional<size_t>(size_t)>& without, bool best = false);

}
