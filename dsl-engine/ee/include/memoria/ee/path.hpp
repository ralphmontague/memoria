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

// Places in a tree of two branches a node (docs/deem-values-design.md, 3): the steps from the top, a 1, zeros. 0 is no path.

#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace memoria::ee {

constexpr int PATH_STEPS = 63;

// Of 0 it is -1.
constexpr int path_len(uint64_t p) noexcept { return PATH_STEPS - std::countr_zero(p); }

// Its first n steps, n from 0 to its length.
constexpr uint64_t path_cut(uint64_t p, int n) noexcept
{
    const uint64_t one = uint64_t(1) << (PATH_STEPS - n);
    return (p & (0 - one)) | one;
}

constexpr std::optional<uint64_t> path_up(uint64_t p, int64_t n) noexcept
{
    return n < 0 || n > path_len(p) ? std::nullopt : std::optional(path_cut(p, int(n)));
}

// The first n steps of a number of 63 bits, from the highest.
constexpr std::optional<uint64_t> path_of(int64_t v, int64_t n) noexcept
{
    return v < 0 || n < 0 || n > PATH_STEPS ? std::nullopt : std::optional(path_cut(uint64_t(v) << 1, int(n)));
}

constexpr std::optional<uint64_t> path_common(uint64_t p, uint64_t q) noexcept
{
    if (p == 0 || q == 0) {
        return {};
    }
    return path_cut(p, std::min({std::countl_zero(p ^ q), path_len(p), path_len(q)}));
}

constexpr std::optional<uint64_t> path_of(std::string_view steps) noexcept
{
    if (steps.size() > size_t(PATH_STEPS)) {
        return {};
    }
    uint64_t p = 1;
    for (const char c: steps) {
        if (c != '0' && c != '1') {
            return {};
        }
        p = p << 1 | uint64_t(c == '1');
    }
    // The 1 in front goes to the end.
    return p << (PATH_STEPS - steps.size()) << 1 | uint64_t(1) << (PATH_STEPS - steps.size());
}

inline std::optional<std::string> path_steps(uint64_t p)
{
    if (p == 0) {
        return {};
    }
    std::string s(size_t(path_len(p)), '0');
    for (size_t i = 0; i < s.size(); i++) {
        s[i] = char('0' + (p >> (PATH_STEPS - i) & 1));
    }
    return s;
}

}
