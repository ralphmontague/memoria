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

// Sums of floats without an error (docs/datalog-circuit-design.md, 5): a value is digits of base 2^32 at places from 2^-1088 on,
// a sum the digits' sums, which come and go as rows do. It is rounded once, when it is asked for.

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace memoria::circuit::exact {

inline constexpr size_t DIGITS = 68;

// The digits of a finite value, with its sign, and the first one's place.
size_t split(double value, int64_t (&digits)[3]) noexcept;

// What digits come to; a long double has a bit that says whether something was left out, so rounding it to a double rounds the sum.
long double sum(std::span<const int64_t, DIGITS> digits) noexcept;

}
