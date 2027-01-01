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

#include "dl_state.hpp"

#include <charconv>
#include <limits>

namespace memoria::sql {

namespace {

template <typename T>
std::optional<T> parse_int(std::string_view t)
{
    int base = 10;
    bool neg = false;
    if (!t.empty() && (t[0] == '-' || t[0] == '+')) {
        neg = t[0] == '-';
        t.remove_prefix(1);
    }
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        base = 16;
        t.remove_prefix(2);
    }
    else if (t.size() > 2 && t[0] == '0' && (t[1] == 'b' || t[1] == 'B')) {
        base = 2;
        t.remove_prefix(2);
    }
    uint64_t v = 0;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), v, base);
    if (ec != std::errc{} || p != t.data() + t.size() || t.empty()) {
        return std::nullopt;
    }
    // Out of T's range is no value (M-R13: 9223372036854775808 was read as
    // INT64_MIN, 18446744073709551615 as -1).
    // (A hexadecimal or binary literal is a bit pattern: all 64 bits.)
    if constexpr (std::is_signed_v<T>) {
        const uint64_t limit = uint64_t(std::numeric_limits<T>::max()) + (neg ? 1 : 0);
        if (v > limit && !(base != 10 && !neg)) {
            return std::nullopt;
        }
    }
    else {
        if (neg && v != 0) {
            return std::nullopt;
        }
    }
    return neg ? T(0 - v) : T(v);
}

}

std::optional<Value> dl_parse(TypeId t, std::string_view text)
{
    switch (t) {
        case TypeId::int8:
            if (auto v = parse_int<int64_t>(text)) return Value::of_int(t, *v);
            return std::nullopt;
        case TypeId::ubigint:
            if (auto v = parse_int<uint64_t>(text)) return Value::of_int(t, int64_t(*v));
            return std::nullopt;
        case TypeId::float8: {
            double v{};
            auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
            if (ec != std::errc{} || p != text.data() + text.size()) return std::nullopt;
            return Value::of_float(t, v == 0 ? 0.0 : v);
        }
        case TypeId::text: return Value::of_text(t, text);
        default: return std::nullopt;
    }
}

}
