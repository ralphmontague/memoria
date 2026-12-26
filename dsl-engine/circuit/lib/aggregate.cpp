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

#include "aggregate.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace memoria::circuit {

namespace {
constexpr int POINT = 1088;        // the digits' first bit is 2^-POINT: below the least double, 2^-1074
}

size_t exact::split(double v, int64_t (&digits)[3]) noexcept
{
    digits[0] = digits[1] = digits[2] = 0;
    if (v == 0) {
        return 0;
    }
    // |v| = m * 2^e, m of 53 bits; a denormal's e is the least there is.
    int e;
    std::frexp(v, &e);
    e = std::max(e - 53, -1074);
    const int at = e + POINT;
    const auto whole = static_cast<unsigned __int128>(uint64_t(std::ldexp(std::fabs(v), -e))) << at % 32;
    for (size_t i = 0; i < 3; i++) {
        const auto d = int64_t(uint64_t(whole >> 32 * i) & 0xffffffff);
        digits[i] = v < 0 ? -d : d;
    }
    return size_t(at / 32);
}

size_t Total::split(const Aggregate& a, Word value, int64_t (&digits)[3]) noexcept
{
    digits[0] = digits[1] = digits[2] = 0;
    const ee::Kind kind = *a.target;
    if (a.fn == AggFn::sum && kind != ee::Kind::float_) {
        const uint64_t v = kind == ee::Kind::number ? uint64_t(flow::int_of_word(value)) : value;
        digits[0] = int64_t(v & 0xffffffff);
        digits[1] = int64_t(v >> 32);
        return 0;
    }
    const double v = kind == ee::Kind::float_ ? flow::real_of_word(value)
                   : kind == ee::Kind::number ? double(flow::int_of_word(value)) : double(value);
    if (!std::isfinite(v)) {
        digits[0] = 1;
        return std::isnan(v) ? NONE : v > 0 ? PLUS : MINUS;
    }
    return exact::split(v, digits);
}

long double exact::sum(std::span<const int64_t, DIGITS> digits) noexcept
{
    // The digits with carries, then the sign, then the 64 highest bits, the last of them 1 if
    // any bit below is: rounding that to a double is rounding the sum.
    constexpr size_t N = DIGITS + 2;
    std::array<uint32_t, N> d{};
    __int128 carry = 0;
    for (size_t i = 0; i < N; i++) {
        carry += i < DIGITS ? digits[i] : 0;
        d[i] = uint32_t(uint64_t(carry));
        carry >>= 32;
    }
    const bool negative = carry < 0;
    if (negative) {
        uint64_t one = 1;
        for (auto& x: d) {
            one += uint32_t(~x);
            x = uint32_t(one);
            one >>= 32;
        }
    }
    size_t top = N;
    while (top > 0 && d[top - 1] == 0) {
        top--;
    }
    if (top == 0) {
        return 0;
    }
    unsigned __int128 high = 0;
    for (size_t i = 0; i < 4; i++) {
        high = high << 32 | (top > i ? d[top - 1 - i] : 0);
    }
    bool rest = false;
    for (size_t i = 0; i + 4 < top; i++) {
        rest = rest || d[i];
    }
    const int zeros = std::countl_zero(uint64_t(high >> 64));       // below 32: the top digit is not 0
    high <<= zeros;
    rest = rest || uint64_t(high) != 0;
    const uint64_t bits = uint64_t(high >> 64) | uint64_t(rest);
    const long double v = std::ldexp(static_cast<long double>(bits), int(32 * top) - 64 - zeros - POINT);
    return negative ? -v : v;
}

std::optional<Word> Total::value(const Aggregate& a) const noexcept
{
    if (a.fn == AggFn::count) {
        return flow::word_of_int(part_[COUNT]);
    }
    if (a.fn == AggFn::sum && a.target != ee::Kind::float_) {
        const uint64_t v = uint64_t(part_[0]) + (uint64_t(part_[1]) << 32);
        return a.target == ee::Kind::number ? flow::word_of_int(int64_t(v)) : v;
    }
    if (a.fn == AggFn::mean && part_[COUNT] == 0) {
        return std::nullopt;
    }
    constexpr double INF = std::numeric_limits<double>::infinity();
    const long double sum = part_[NONE] || (part_[PLUS] && part_[MINUS]) ? std::numeric_limits<long double>::quiet_NaN()
                          : part_[PLUS] ? INF : part_[MINUS] ? -INF : exact::sum(std::span(part_).first<DIGITS>());
    if (a.fn == AggFn::sum) {
        return flow::word_of_real(double(sum));
    }
    // A sum that no double has may have a mean.
    const double s = double(sum);
    return flow::word_of_real(std::isfinite(s) ? s / double(part_[COUNT]) : double(sum / static_cast<long double>(part_[COUNT])));
}

}
