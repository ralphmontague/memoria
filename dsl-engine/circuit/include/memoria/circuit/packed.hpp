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

// Numbers, texts and columns of words as bytes, for what is kept on a shelf.

#pragma once

#include <memoria/circuit/state.hpp>
#include <memoria/flow/batch.hpp>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace memoria::circuit {

class PackWriter {
public:
    std::vector<uint8_t> out;

    void byte(uint8_t b) { out.push_back(b); }
    void number(uint64_t v)
    {
        for (; v >= 0x80; v >>= 7) {
            out.push_back(uint8_t(v) | 0x80);
        }
        out.push_back(uint8_t(v));
    }
    void fixed(uint64_t v)
    {
        const size_t n = out.size();
        out.resize(n + sizeof(v));
        std::memcpy(out.data() + n, &v, sizeof(v));
    }
    void name(const Name& n)
    {
        fixed(n.lo);
        fixed(n.hi);
    }
    void text(std::string_view s)
    {
        number(s.size());
        out.insert(out.end(), s.begin(), s.end());
    }
    // Words by their difference from the least, in as few bits as they need. A word near those of small integers has its least as one.
    void words(size_t n, auto&& word)
    {
        flow::Word least = ~flow::Word{0}, most = 0;
        for (size_t i = 0; i < n; i++) {
            least = std::min<flow::Word>(least, word(i));
            most = std::max<flow::Word>(most, word(i));
        }
        size_t width = n ? size_t(std::bit_width(most - least)) : 0;
        width = width > 56 ? 64 : width;
        const int64_t as_int = flow::int_of_word(least);
        const bool is_int = std::abs(as_int / 2) < int64_t(1) << 47;
        byte(uint8_t(width | (is_int ? 0x80 : 0)));
        number(!n ? 0 : is_int ? uint64_t(as_int) << 1 ^ uint64_t(as_int >> 63) : least);
        if (width == 0) {
            return;
        }
        const size_t from = out.size();
        out.resize(from + (n * width + 7) / 8 + 8);
        uint8_t* const to = out.data() + from;
        for (size_t i = 0, bit = 0; i < n; i++, bit += width) {
            uint64_t v;
            std::memcpy(&v, to + bit / 8, 8);
            v |= (word(i) - least) << bit % 8;
            std::memcpy(to + bit / 8, &v, 8);
        }
        out.resize(out.size() - 8);
    }
    void rows(size_t n, size_t columns, auto&& column, const int64_t* weights)
    {
        number(n);
        for (size_t c = 0; c < columns; c++) {
            const flow::Word* const from = column(c);
            words(n, [from](size_t i) { return from[i]; });
        }
        words(n, [weights](size_t i) { return flow::word_of_int(weights[i]); });
    }
};

// After a read past the end, or of what is not there, `ok` is false and what comes is zeros.
class PackReader {
public:
    explicit PackReader(std::span<const uint8_t> from): from_(from) {}

    bool ok{true};
    bool more() const noexcept { return ok && !from_.empty(); }
    size_t left() const noexcept { return from_.size(); }   // bytes

    uint8_t byte()
    {
        const auto b = take(1);
        return b.empty() ? 0 : b[0];
    }
    uint64_t number()
    {
        uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const uint8_t b = byte();
            v |= uint64_t(b & 0x7f) << shift;
            if (!(b & 0x80)) {
                return v;
            }
        }
        ok = false;
        return 0;
    }
    // How many there are of what takes a byte at least.
    size_t count()
    {
        const uint64_t n = number();
        ok = ok && n <= from_.size();
        return ok ? size_t(n) : 0;
    }
    uint64_t fixed()
    {
        uint64_t v = 0;
        if (const auto b = take(sizeof(v)); !b.empty()) {
            std::memcpy(&v, b.data(), sizeof(v));
        }
        return v;
    }
    Name name()
    {
        const uint64_t lo = fixed();
        return {lo, fixed()};
    }
    std::string_view text()
    {
        const auto b = take(count());
        return {reinterpret_cast<const char*>(b.data()), b.size()};
    }
    std::string_view bytes(uint64_t n)
    {
        ok = ok && n <= from_.size();
        const auto b = take(ok ? size_t(n) : 0);
        return {reinterpret_cast<const char*>(b.data()), b.size()};
    }
    void skip_words(size_t n)
    {
        const size_t width = byte() & 0x7f;
        number();
        ok = ok && (width == 0 || n <= from_.size() * 8 / width);
        take(ok ? (n * width + 7) / 8 : 0);
    }
    void words(size_t n, auto&& put)
    {
        const uint8_t head = byte();
        const size_t width = head & 0x7f;
        const uint64_t v = number();
        const flow::Word least = head & 0x80 ? flow::word_of_int(int64_t(v >> 1 ^ (0 - (v & 1)))) : v;
        ok = ok && (width <= 56 || width == 64) && (width == 0 || n <= from_.size() * 8 / width);
        const auto bytes = take(ok ? (n * width + 7) / 8 : 0);
        if (!ok) {
            return;
        }
        if (width == 0) {
            for (size_t i = 0; i < n; i++) {
                put(i, least);
            }
            return;
        }
        const flow::Word mask = ~flow::Word{0} >> (64 - width);
        size_t i = 0;
        // Eight bytes at a time while there are.
        for (size_t bit = 0; i < n && bit / 8 + 8 <= bytes.size(); i++, bit += width) {
            uint64_t w;
            std::memcpy(&w, bytes.data() + bit / 8, 8);
            put(i, least + (w >> bit % 8 & mask));
        }
        for (; i < n; i++) {
            const size_t bit = i * width;
            uint64_t w = 0;
            std::memcpy(&w, bytes.data() + bit / 8, std::min<size_t>(8, bytes.size() - bit / 8));
            put(i, least + (w >> bit % 8 & mask));
        }
    }

private:
    std::span<const uint8_t> take(size_t n)
    {
        ok = ok && n <= from_.size();
        const auto r = from_.first(ok ? n : 0);
        from_ = from_.subspan(r.size());
        return r;
    }

    std::span<const uint8_t> from_;
};

}
