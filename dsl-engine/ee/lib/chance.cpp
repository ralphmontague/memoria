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

#include <memoria/ee/chance.hpp>

#include <algorithm>
#include <bit>
#include <limits>

namespace memoria::ee {

namespace {

using Wide = unsigned __int128;

constexpr int ONE = 62;         // a mantissa's 1

// The first `n` bits of log2(m / 2^62), m from 2^62 to 2^63; and m is what is left.
uint64_t fraction(uint64_t& m, int n) noexcept
{
    uint64_t bits = 0;
    for (int i = 0; i < n; i++) {
        m = uint64_t(Wide(m) * m >> ONE);
        const uint64_t two = m >> (ONE + 1);
        bits = bits << 1 | two;
        m >>= two;
    }
    return bits;
}

}

std::optional<int64_t> code_length(int64_t w, int64_t s) noexcept
{
    if (w < 1 || w > s) {
        return {};
    }
    int whole = std::bit_width(uint64_t(s)) - std::bit_width(uint64_t(w));
    if (uint64_t(w) << whole > uint64_t(s)) {
        whole--;
    }
    const uint64_t below = uint64_t(w) << whole;            // s / below is from 1 to 2
    uint64_t m = uint64_t(((Wide(uint64_t(s)) << ONE) + below - 1) / below);   // what is not certain is no 1
    const uint64_t part = fraction(m, 16);
    return (int64_t(whole) << 16) + int64_t(part) + (m > uint64_t(1) << ONE);
}

void Lot::put(uint64_t v) noexcept
{
    // The finisher of SplitMix64 (Steele, Lea, Flood).
    uint64_t z = state_ + 0x9e3779b97f4a7c15ull + v;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    state_ = z ^ (z >> 31);
}

void Lot::real(double v) noexcept
{
    put(3, v != v ? 0x7ff8000000000000ull : std::bit_cast<uint64_t>(v == 0 ? 0.0 : v));
}

void Lot::text(std::string_view s) noexcept
{
    put(4, s.size());
    for (size_t i = 0; i < s.size(); i += 8) {
        uint64_t v = 0;
        for (size_t k = i; k < std::min(i + 8, s.size()); k++) {
            v |= uint64_t(uint8_t(s[k])) << (8 * (k - i));
        }
        put(v);
    }
}

std::optional<int64_t> Lot::of(int64_t w) const noexcept
{
    if (w < 1 || w > MAX_WEIGHT) {
        return {};
    }
    // -log2(u) in units of 2^-57, u = (state + 1) / 2^64.
    constexpr int PART = 57;
    const uint64_t u = state_ + 1;
    uint64_t length = 0;                                    // of u = 1
    if (u != 0) {
        const int whole = std::bit_width(u) - 1;
        uint64_t m = uint64_t((Wide(u) << ONE) >> whole);
        const uint64_t part = fraction(m, PART);
        length = (uint64_t(64 - whole) << PART) - part;
    }
    return int64_t(std::min<uint64_t>(length / uint64_t(w), uint64_t(std::numeric_limits<int64_t>::max())));
}

uint64_t pick_below(int64_t by, uint64_t sum) noexcept
{
    Lot l;
    l.number(by);
    return uint64_t((Wide(l.hash()) * sum) >> 64);
}

}
