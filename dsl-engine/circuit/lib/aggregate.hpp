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

// Aggregates (docs/datalog-circuit-design.md, 5): what is asked, and the totals of counts, sums
// and means as rows whose weights add up.

#pragma once

#include <memoria/circuit/exact.hpp>
#include <memoria/ee/ir.hpp>
#include <memoria/ee/values.hpp>
#include <memoria/flow/batch.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace memoria::circuit {

using flow::Word;

enum class AggFn: uint8_t { count, sum, mean, min, max, pick };

// An aggregate apart from the rule it stands in. Its group: the rule's variables that it reads
// and its own constants, in their order in it. Equal texts are one aggregate, whatever the rules.
struct Aggregate {
    std::string text;
    AggFn fn{};
    std::vector<ee::Kind> group;
    std::optional<ee::Kind> target;
    std::vector<ee::Kind> witnesses;     // of min, max and pick: values taken from the row that has it
    // found(group.., target, witnesses..) :- asked(group..), the body. Both relations' ids are
    // the circuit's to give: asked is body[0]. Of a pick the group is here without its last column, the number that it is drawn by: the
    // rows are the same for all of these, and body[0] is the relation of `bare`.
    ee::Rule rule;
    ee::Rule bare;                       // of a pick: groups(group..) :- asked(group.., by)

    // Whether a change of rows is a change of totals; else the rows themselves are kept.
    bool adds() const noexcept { return fn == AggFn::count || fn == AggFn::sum || fn == AggFn::mean; }
    bool draws() const noexcept { return fn == AggFn::pick; }
    // The columns of the group that the rows found have.
    size_t shared() const noexcept { return group.size() - draws(); }
    // Whether a group without rows has a value.
    bool of_none() const noexcept { return fn == AggFn::count || fn == AggFn::sum; }
    ee::Kind result() const noexcept
    {
        return fn == AggFn::count ? ee::Kind::number : fn == AggFn::mean ? ee::Kind::float_ : *target;
    }
};

// A total as numbers that are added apart, each the weight of a row (group, part): 32-bit digits
// of a sum in a fixed point that has every double's place, so a sum of floats is exact and does not
// depend on the order; the number of rows; the infinities and NaNs.
class Total {
public:
    static constexpr size_t DIGITS = exact::DIGITS, PARTS = DIGITS + 4;

    // `each(part, weight)` for a value that comes `weight` times.
    template <typename Fn>
    static void parts(const Aggregate& a, Word value, int64_t weight, Fn&& each)
    {
        if (a.fn != AggFn::sum) {
            each(COUNT, weight);
        }
        if (a.fn == AggFn::count) {
            return;
        }
        int64_t digits[3];
        const size_t first = split(a, value, digits);
        for (size_t i = 0; i < 3; i++) {
            if (digits[i]) {
                each(first + i, digits[i] * weight);
            }
        }
    }

    void clear() noexcept { part_.fill(0); }
    void add(Word part, int64_t weight) noexcept { part_[size_t(part)] += weight; }
    // Nothing for a mean of no rows.
    std::optional<Word> value(const Aggregate& a) const noexcept;

private:
    enum: size_t { COUNT = DIGITS, PLUS, MINUS, NONE };     // the rows; +inf, -inf, NaN

    std::array<int64_t, PARTS> part_{};

    // A value's digits, and the first's place.
    static size_t split(const Aggregate& a, Word value, int64_t (&digits)[3]) noexcept;
};

}
