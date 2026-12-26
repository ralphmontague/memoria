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
// What a sort works in: as large as the largest it did, so a thread has it and not each sorter.

#pragma once

#include <memoria/flow/spare.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace memoria::flow {

struct detail::SortRoom {
    struct Wide {        // a key with the place it had
        Word key;
        uint32_t at;
    };

    std::vector<Word> joined;             // several batches' columns, one after another
    std::vector<int64_t> joined_weights;
    std::vector<Word> packed;
    std::vector<Word> narrow, narrow_tmp;
    std::vector<Wide> wide, wide_tmp;
    std::vector<uint32_t> perm, perm_tmp;
    std::vector<uint32_t> counts;         // of the digits, pass after pass
    std::vector<uint32_t> sel;
    std::vector<int64_t> sums;

    size_t bytes() const noexcept
    {
        const auto of = [](const auto&... v) { return (0 + ... + (v.capacity() * sizeof(v[0]))); };
        return of(joined, joined_weights, packed, narrow, narrow_tmp, wide, wide_tmp, perm, perm_tmp, counts, sel, sums);
    }
};

std::unique_ptr<detail::SortRoom> take_sort_room();
void give_sort_room(std::unique_ptr<detail::SortRoom> r) noexcept;

}
