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

// Lengths of codes and lots (docs/deem-values-design.md, 1 and 2). By whole numbers alone: the same on every machine.

#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace memoria::ee {

// log2(s / w) in units of 1/65536 bit: not less than that, but for the 2^-40th part of a unit, and less than two units more. Nothing if w < 1 or w > s.
std::optional<int64_t> code_length(int64_t w, int64_t s) noexcept;

// A number from some values, for a row with the weight w: of several rows each has the least with the probability w / S. The values are
// told by what they say and not by a table's numbers.
class Lot {
public:
    void number(int64_t v) noexcept { put(1, uint64_t(v)); }
    void unsigned_(uint64_t v) noexcept { put(2, v); }
    void real(double v) noexcept;
    void text(std::string_view s) noexcept;

    static constexpr int64_t MAX_WEIGHT = int64_t(1) << 32;
    // Nothing if w < 1 or w > MAX_WEIGHT.
    std::optional<int64_t> of(int64_t w) const noexcept;

private:
    uint64_t state_{0x6c6f7420'64656d6dull};

    void put(uint64_t v) noexcept;
    void put(uint64_t kind, uint64_t v) noexcept { put(kind); put(v); }
};

}
