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

#include <memoria/sql/dense_key.hpp>
#include <memoria/sql/range.hpp>
#include <memoria/sql/array.hpp>
#include <memoria/sql/record.hpp>
#include <memoria/sql/datetime.hpp>
#include <memoria/sql/json.hpp>
#include "image_walk.hpp"
#include "tsearch_types.hpp"
#include "varbit_types.hpp"

#include <bit>
#include <cmath>

namespace memoria::sql::dense {

namespace {

using u128 = unsigned __int128;

constexpr uint8_t IntZero = 0x80;
constexpr uint8_t FloatCode = 0x30;
constexpr uint8_t NumericCode = 0x40;
constexpr uint8_t StringCode = 0x20;
constexpr uint8_t ArrayCode = 0x50;   // docs/sql-gin-design.md, G1
// What ends an array's elements, less than any element's first byte. An array of one dimension from 1 is between those of one
// dimension from less and all others, which have their shape behind it.
constexpr uint8_t ArrayEndFromLess = 0x01;   // its lower bound
constexpr uint8_t ArrayEnd = 0x02;
constexpr uint8_t ArrayEndShaped = 0x03;     // its dimensions' count, their lengths, their lower bounds
constexpr uint8_t RecordCode = 0x58;         // its fields' keys, then 0x00
constexpr uint8_t JsonbCode = 0x60;
// FTS1: a tsvector's or tsquery's key (tsearch::vector_key, query_key: their
// order), its bytes as a string's (not 0x70: the integers' codes are
// IntZero +- 16).
constexpr uint8_t TsCode = 0x68;
// PB3: a bit string's key (varbit::key: bitcmp's order), its bytes as a string's.
constexpr uint8_t BitCode = 0x64;
// G14: a range: 0x01 empty, else 0x02, its lower bound (0x01 -inf, 0x02 the
// value's key and 0x01 inclusive / 0x02 exclusive), its upper bound (0x02 the
// value's key and 0x01 exclusive / 0x02 inclusive, 0x03 +inf): compare_ranges'
// order. A multirange: its ranges so (each from its 0x02), then 0x01.
constexpr uint8_t RangeCode = 0xA0;
constexpr uint8_t MultirangeCode = 0xA8;

// A numeric's classes, in order.
constexpr uint8_t NumNInf = 0x10;
constexpr uint8_t NumNeg = 0x20;
constexpr uint8_t NumZero = 0x30;
constexpr uint8_t NumPos = 0x40;
constexpr uint8_t NumPInf = 0x50;
constexpr uint8_t NumNaN = 0x60;

void put_be(u128 x, size_t n, std::string& out)
{
    for (size_t i = n; i-- > 0;) out.push_back(char(uint8_t(x >> (8 * i))));
}

size_t bytes_of(u128 x) noexcept
{
    size_t n = 0;
    while (x) {
        n++;
        x >>= 8;
    }
    return n;
}

}

void key_append_int(__int128 x, std::string& out)
{
    if (x >= 0) {
        const auto mag = u128(x);
        const size_t n = bytes_of(mag);
        out.push_back(char(IntZero + n));
        put_be(mag, n, out);
    }
    else {
        const u128 mag = -u128(x);   // INT128_MIN's too
        const size_t n = bytes_of(mag);
        out.push_back(char(IntZero - n));
        put_be(~mag, n, out);
    }
}

// A numeric's key (docs/sql-numeric-design.md, N4): a class byte (-Infinity,
// negative, zero, positive, Infinity, NaN), then for a non-zero value its
// decimal exponent E (the value is 0.d1d2… × 10^E, d1 > 0) as a key integer and
// its significant digits in pairs, each pair + 1, ended by 0; a negative
// value's exponent negated and its bytes complemented (its end 0xFF). Equal
// values have equal keys whatever their scales.
void key_append_numeric(const Numeric& n, std::string& out)
{
    switch (n.kind) {
        case Numeric::Kind::ninf: out.push_back(char(NumNInf)); return;
        case Numeric::Kind::pinf: out.push_back(char(NumPInf)); return;
        case Numeric::Kind::nan: out.push_back(char(NumNaN)); return;
        case Numeric::Kind::finite: break;
    }
    const int sign = n.sign();
    if (sign == 0) {
        out.push_back(char(NumZero));
        return;
    }
    // The digits and the point's place, from the value's text.
    std::string t = n.text();
    if (t[0] == '-') t.erase(0, 1);
    const size_t point = t.find('.');
    std::string digits = point == std::string::npos ? t : t.substr(0, point) + t.substr(point + 1);
    long exp10 = long(point == std::string::npos ? t.size() : point);
    size_t lead = 0;
    while (lead < digits.size() && digits[lead] == '0') lead++;
    exp10 -= long(lead);
    digits.erase(0, lead);
    while (!digits.empty() && digits.back() == '0') digits.pop_back();
    if (digits.size() % 2) digits.push_back('0');
    const bool neg = sign < 0;
    out.push_back(char(neg ? NumNeg : NumPos));
    key_append_int(neg ? -exp10 : exp10, out);
    for (size_t i = 0; i < digits.size(); i += 2) {
        const auto b = uint8_t((digits[i] - '0') * 10 + (digits[i + 1] - '0') + 1);
        out.push_back(char(neg ? 0xFF - b : b));
    }
    out.push_back(char(neg ? 0xFF : 0x00));
}

void key_append(const Value& v, std::string& out)
{
    if (v.null) {
        out.push_back(char(NullCode));
        return;
    }
    if (is_integer(v.type) || is_datetime(v.type) || v.type == TypeId::oid || v.type == TypeId::xid) {
        key_append_int(v.i, out);
        return;
    }
    if (is_reg(v.type)) {
        key_append_int(reg_oid(v.s), out);
        return;
    }
    if (v.type == TypeId::ubigint || v.type == TypeId::pg_lsn) {
        key_append_int(__int128(uint64_t(v.i)), out);
        return;
    }
    if (v.type == TypeId::boolean) {
        key_append_int(v.b ? 1 : 0, out);
        return;
    }
    if (v.type == TypeId::interval) {
        key_append_int(interval_span(v.iv), out);
        return;
    }
    if (is_float(v.type)) {
        double d = v.f;
        uint64_t bits = std::isnan(d) ? 0x7ff8000000000000ull : std::bit_cast<uint64_t>(d == 0 ? 0.0 : d);
        bits = (bits >> 63) ? ~bits : bits | (uint64_t{1} << 63);
        out.push_back(char(FloatCode));
        put_be(bits, 8, out);
        return;
    }
    if (v.type == TypeId::numeric) {
        out.push_back(char(NumericCode));
        key_append_numeric(v.n, out);
        return;
    }
    if (v.type == TypeId::jsonb) {
        out.push_back(char(JsonbCode));
        jsonb_key_append(v.s, out);
        return;
    }
    if (is_tsearch(v.type) || is_bitstring(v.type)) [[unlikely]] {
        std::string k;
        if (v.type == TypeId::tsvector) tsearch::vector_key(v.s, k);
        else if (v.type == TypeId::tsquery) tsearch::query_key(v.s, k);
        else varbit::key(v.s, k);
        out.push_back(char(is_bitstring(v.type) ? BitCode : TsCode));
        for (char c: k) {
            out.push_back(c);
            if (c == 0) out.push_back(char(0xFF));
        }
        out.push_back(0);
        out.push_back(0);
        return;
    }
    if (v.type == TypeId::range || v.type == TypeId::multirange) {
        auto one = [&](std::string_view bytes) {
            const Range r = range_of(bytes);
            if (r.empty) {
                out.push_back(0x01);
                return;
            }
            out.push_back(0x02);
            if (r.lo.inf) out.push_back(0x01);
            else {
                out.push_back(0x02);
                key_append(r.lo.v, out);
                out.push_back(r.lo.inc ? 0x01 : 0x02);
            }
            if (r.hi.inf) out.push_back(0x03);
            else {
                out.push_back(0x02);
                key_append(r.hi.v, out);
                out.push_back(r.hi.inc ? 0x02 : 0x01);
            }
        };
        if (v.type == TypeId::range) {
            out.push_back(char(RangeCode));
            one(v.s);
            return;
        }
        out.push_back(char(MultirangeCode));
        for (auto r: multirange_ranges(v.s)) one(r);
        out.push_back(0x01);
        return;
    }
    if (v.type == TypeId::array) {
        // The elements' keys (NULL after every value), then 0x00: a prefix first.
        out.push_back(char(ArrayCode));
        if (auto a = ArrayView::of(v.s)) {
            for (const Value& e: *a) key_append(e, out);
            if (a->shaped()) {
                const ArrayShape s = a->shape();
                if (s.ndim > 1 || (s.ndim == 1 && s.lbs[0] != 1)) {
                    const bool less = s.ndim == 1 && s.lbs[0] < 1;
                    out.push_back(char(less ? ArrayEndFromLess : ArrayEndShaped));
                    if (!less) {
                        out.push_back(char(s.ndim));
                        for (int d = 0; d < s.ndim; d++) key_append_int(s.dims[d], out);
                    }
                    for (int d = 0; d < s.ndim; d++) key_append_int(s.lbs[d], out);
                    return;
                }
            }
        }
        out.push_back(char(ArrayEnd));
        return;
    }
    if (v.type == TypeId::record) {
        out.push_back(char(RecordCode));
        for (const Value& f: record_fields(v.s)) key_append(f, out);
        out.push_back(0);
        return;
    }
    // Strings and bytes.
    std::string_view s = v.s;
    if (v.type == TypeId::bpchar) {
        while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    }
    out.push_back(char(StringCode));
    for (char c: s) {
        out.push_back(c);
        if (c == 0) out.push_back(char(0xFF));
    }
    out.push_back(0);
    out.push_back(0);
}

namespace {

size_t int_size(std::string_view key, size_t at) noexcept
{
    const auto c = uint8_t(key[at]);
    const size_t n = c >= IntZero ? c - IntZero : IntZero - c;
    if (n > 16 || at + 1 + n > key.size()) return 0;
    return 1 + n;
}

}

namespace {

// A jsonb key's value at `at` (G1's tokens): its size, 0 when it is not one.
size_t jsonb_value_size(std::string_view key, size_t at) noexcept
{
    struct Part {
        int64_t left;
        bool object;
    };
    [[indeterminate]] ImageFrames<Part> in;
    size_t p = at;
    // A text or a number, which stands behind its code.
    const auto leaf = [&] {
        const size_t n = p + 1 < key.size() && uint8_t(key[p + 1]) != JsonbCode ? key_column_size(key, p + 1) : 0;
        p += 1 + n;
        return n != 0;
    };
    while (true) {
        if (p >= key.size()) return 0;
        const auto c = uint8_t(key[p]);
        switch (c) {
            case 0x80: p++; break;
            case 0x82: case 0x83:
                if (!leaf()) return 0;
                break;
            case 0x84:
                p += 2;
                if (p > key.size()) return 0;
                break;
            case 0x90: case 0x91: {
                const size_t n = int_size(key, p + 1);
                const auto count = key_int(key, p + 1);
                if (!n || !count || *count < 0) return 0;
                p += 1 + n;
                if (c == 0x90 && p++ >= key.size()) return 0;
                in.enter(int64_t(*count), c == 0x91);
                break;
            }
            default: return 0;
        }
        while (!in.empty() && in.top().left == 0) in.pop();
        if (in.empty()) return p - at;
        in.top().left--;
        if (in.top().object && (p >= key.size() || uint8_t(key[p]) != 0x82 || !leaf())) return 0;
    }
}

}

size_t key_column_size(std::string_view key, size_t at) noexcept
{
    if (at >= key.size()) return 0;
    const auto c = uint8_t(key[at]);
    if (c == JsonbCode) {
        const size_t n = jsonb_value_size(key, at + 1);
        return n ? 1 + n : 0;
    }
    if (c == RangeCode || c == MultirangeCode) {
        size_t p = at + 1;
        // One range's key from p (its 0x01 or 0x02): its end, 0 when it is not one.
        auto one = [&](size_t q) -> size_t {
            if (q >= key.size()) return 0;
            if (key[q] == 0x01) return q + 1;
            if (key[q] != 0x02) return 0;
            q++;
            for (int side = 0; side < 2; side++) {
                if (q >= key.size()) return 0;
                const auto t = uint8_t(key[q]);
                if (t == (side ? 0x03 : 0x01)) {
                    q++;
                    continue;
                }
                if (t != 0x02) return 0;
                const size_t n = key_column_size(key, q + 1);
                if (!n || q + 1 + n >= key.size()) return 0;
                q += 2 + n;
            }
            return q;
        };
        if (c == RangeCode) {
            const size_t e = one(p);
            return e ? e - at : 0;
        }
        while (p < key.size() && key[p] == 0x02) {
            p = one(p);
            if (!p) return 0;
        }
        return p < key.size() && key[p] == 0x01 ? p + 1 - at : 0;
    }
    if (c == ArrayCode) {
        size_t p = at + 1;
        while (p < key.size() && uint8_t(key[p]) > ArrayEndShaped) {
            const size_t n = key_column_size(key, p);
            if (!n) return 0;
            p += n;
        }
        if (p >= key.size() || !key[p]) return 0;
        const auto end = uint8_t(key[p++]);
        if (end == ArrayEnd) return p - at;
        int ints = 1;
        if (end == ArrayEndShaped) {
            if (p >= key.size() || !key[p] || uint8_t(key[p]) > MaxArrayDims) return 0;
            ints = 2 * uint8_t(key[p++]);
        }
        for (; ints; ints--) {
            const size_t n = p < key.size() ? int_size(key, p) : 0;
            if (!n) return 0;
            p += n;
        }
        return p - at;
    }
    if (c == RecordCode) {
        size_t p = at + 1;
        while (p < key.size() && key[p] != 0) {
            const size_t n = key_column_size(key, p);
            if (!n) return 0;
            p += n;
        }
        return p < key.size() ? p + 1 - at : 0;
    }
    if (c >= IntZero - 16 && c <= IntZero + 16) return int_size(key, at);
    if (c == NullCode) return 1;
    if (c == FloatCode) return at + 9 <= key.size() ? 9 : 0;
    if (c == NumericCode) {
        if (at + 1 >= key.size()) return 0;
        const auto cls = uint8_t(key[at + 1]);
        if (cls != NumPos && cls != NumNeg) {
            return cls == NumNInf || cls == NumZero || cls == NumPInf || cls == NumNaN ? 2 : 0;
        }
        const size_t n = int_size(key, at + 2);
        if (!n) return 0;
        const char end = cls == NumPos ? char(0x00) : char(0xFF);
        for (size_t i = at + 2 + n; i < key.size(); i++) {
            if (key[i] == end) return i + 1 - at;
        }
        return 0;
    }
    if (c == StringCode || c == TsCode || c == BitCode) {
        for (size_t i = at + 1; i + 1 < key.size(); i++) {
            if (key[i] == 0) {
                if (key[i + 1] == 0) return i + 2 - at;
                i++;   // 0x00 0xFF: a zero byte
            }
        }
        return 0;
    }
    return 0;
}

std::optional<int64_t> key_int(std::string_view key, size_t at) noexcept
{
    if (at >= key.size()) return std::nullopt;
    const size_t sz = int_size(key, at);
    const auto c = uint8_t(key[at]);
    if (!sz || c < IntZero - 8 || c > IntZero + 8) return std::nullopt;
    uint64_t x = 0;
    for (size_t i = 1; i < sz; i++) x = (x << 8) | uint8_t(key[at + i]);
    if (c >= IntZero) {
        return int64_t(x);
    }
    const size_t n = sz - 1;
    const uint64_t mask = n == 8 ? ~uint64_t{0} : (uint64_t{1} << (8 * n)) - 1;
    return int64_t(uint64_t{0} - ((~x) & mask));
}

std::optional<int64_t> key_rid(std::string_view key, size_t at) noexcept
{
    size_t last = at;
    while (at < key.size()) {
        const size_t sz = key_column_size(key, at);
        if (!sz) return std::nullopt;
        last = at;
        at += sz;
    }
    return key_int(key, last);
}

}
