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

// Running sums of the weights in an arrangement's runs (docs/deem-pick-design.md, 3): the row of a group where the sum passes a number is found by
// searches in the runs, all together, and not by a look at the group.

#pragma once

#include <memoria/flow/arrangement.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace memoria::circuit {

class Sums {
public:
    // Of the table as it is; a run that was there at the last call has its sums. Till the table changes the group and the row may be asked.
    void take(const flow::Arrangement& table);

    // The group is the rows whose first columns are these. Its sum of weights.
    uint64_t group(std::span<const flow::Word> key);
    // The row where the group's running sum passes `at`, which is less than the sum: its cells after the group, and its weight.
    struct Found {
        std::vector<flow::Word> cells;
        int64_t weight{};
    };
    Found at(uint64_t at);

    size_t bytes() const noexcept;

private:
    // sums[i]: of the rows before i. It wraps, and so do the differences, back again.
    struct Run {
        uint64_t number{};
        flow::BatchView rows;
        std::shared_ptr<const std::vector<uint64_t>> sums;
        size_t from{}, to{};            // the group's rows
    };
    std::vector<Run> runs_;
    size_t key_{};

    // How many of the rows from..to of a run are before the cells in the columns from `first` on; `with`: or equal to them.
    static size_t before(const Run& r, size_t from, size_t to, size_t first, std::span<const flow::Word> cells, bool with) noexcept;
};

}
