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

// The packed containers (docs/datalog-memory-design.md, 13): C1, each says what the std one does over any history, one on another too.

#include <memoria/ee/packed.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <unordered_map>
#include <vector>

using namespace memoria::ee;

namespace {

struct Rng {
    std::mt19937_64 is;
    size_t operator()(size_t below) { return std::uniform_int_distribution<size_t>(0, below - 1)(is); }
};

// Numbers of a few kinds: few, many in one chunk, sparse over many chunks, near the ends of chunks, the greatest.
uint64_t number(Rng& one, size_t kind)
{
    switch (kind) {
        case 0: return one(60);
        case 1: return 65'536 * 3 + one(20'000);
        case 2: return one(1000) * 40'961;
        case 3: return 65'536 * one(4) + (one(2) ? 65'535 - one(3) : one(3));
        default: return ~uint64_t(0) - 1 - one(100);
    }
}

template <typename Set>
void same_set(const Set& a, const std::set<uint64_t>& b, Rng& one, size_t kind)
{
    REQUIRE(a.size() == b.size());
    REQUIRE(a.empty() == b.empty());
    REQUIRE(std::ranges::equal(a, b));
    for (size_t i = 0; i < 20; i++) {
        const uint64_t n = number(one, one(4) ? kind : one(5));
        REQUIRE(a.contains(n) == b.contains(n));
        auto at = a.lower_bound(n);
        auto want = b.lower_bound(n);
        for (size_t k = 0; k < 5 && want != b.end(); k++, ++at, ++want) {
            REQUIRE(at != a.end());
            REQUIRE(*at == *want);
        }
        REQUIRE((want != b.end() || at == a.end()));
    }
}

template <typename Set>
void change_set(Set& a, std::set<uint64_t>& b, Rng& one, size_t kind, size_t n, size_t of_ten)
{
    for (size_t i = 0; i < n; i++) {
        const uint64_t k = number(one, kind);
        if (one(10) < of_ten) {
            REQUIRE(a.insert(k) == b.insert(k).second);
        }
        else if (b.empty() || one(2)) {
            REQUIRE(a.erase(k) == (b.erase(k) > 0));
        }
        else {
            const uint64_t is = one(2) || !b.contains(k) ? *b.begin() : k;
            REQUIRE(a.erase(is));
            b.erase(is);
        }
    }
}

template <typename Map, typename Std>
void same_map(const Map& a, const Std& b, size_t keys)
{
    REQUIRE(a.size() == b.size());
    REQUIRE(a.empty() == b.empty());
    size_t n = 0;
    for (const auto& [k, v]: a) {
        REQUIRE(b.contains(k));
        REQUIRE(b.at(k) == v);
        n++;
    }
    REQUIRE(n == b.size());
    for (uint64_t k = 0; k < keys + 2; k++) {
        const auto it = b.find(k);
        REQUIRE(a.contains(k) == (it != b.end()));
        REQUIRE((a.get(k) == nullptr) == (it == b.end()));
        if (it != b.end()) {
            REQUIRE(a.at(k) == it->second);
        }
    }
}

template <typename Map, typename Std>
void change_map(Map& a, Std& b, Rng& one, size_t keys, size_t n, size_t of_ten)
{
    for (size_t i = 0; i < n; i++) {
        const uint64_t k = one(keys), v = one(1000);
        if (one(10) < of_ten) {
            switch (one(5)) {
                case 0: REQUIRE(a.emplace(k, v) == b.emplace(k, v).second); break;
                case 1: a.insert_or_assign(k, v); b.insert_or_assign(k, v); break;
                case 2: a[k] = v; b[k] = v; break;
                case 3: {
                    const auto [e, fresh] = a.lay(k);
                    REQUIRE(fresh == !b.contains(k));
                    e.second += v;
                    b[k] += v;
                    break;
                }
                default:
                    if (b.contains(k)) {
                        a.change(k) += v;
                        b.at(k) += v;
                    }
            }
        }
        else if (one(3) == 0) {
            const auto got = a.extract(k);
            const auto want = b.extract(k);
            REQUIRE(got.has_value() == !want.empty());
            REQUIRE((!got || *got == want.mapped()));
        }
        else {
            REQUIRE(a.erase(k) == (b.erase(k) > 0));
        }
    }
}

template <typename Map, typename Std>
void map_laws(uint64_t seed, size_t keys)
{
    INFO("seed " << seed << ", keys " << keys);
    Rng one{std::mt19937_64(seed)};
    Map base;
    Std is;
    for (const size_t of_ten: {9, 5, 2, 8}) {
        change_map(base, is, one, keys, one(2 * keys), of_ten);
        same_map(base, is, keys);
    }
    const Std was = is;
    Map a = Map::on(base), b = Map::on(base);
    Std of_a = is, of_b = is;
    for (const size_t of_ten: {6, 1, 9}) {
        change_map(a, of_a, one, keys, one(keys), of_ten);
        change_map(b, of_b, one, keys, one(keys), of_ten);
        same_map(a, of_a, keys);
        same_map(b, of_b, keys);
    }
    same_map(base, was, keys);
    std::set<uint64_t> gone, want;
    a.each_gone([&](uint64_t k) { REQUIRE(gone.insert(k).second); });
    for (const auto& [k, v]: was) {
        if (!of_a.contains(k)) {
            want.insert(k);
        }
    }
    REQUIRE(gone == want);
    Map copy = a;
    a.clear();
    same_map(a, Std{}, keys);
    same_map(copy, of_a, keys);
    Map moved = std::move(copy);
    same_map(moved, of_a, keys);
}

}

TEST_CASE("packed numbers are as a set of them, on others too (C1)", "[circuit][packed]")
{
    for (uint64_t seed = 0; seed < 60; seed++) {
        const size_t kind = seed % 5;
        INFO("seed " << seed);
        Rng one{std::mt19937_64(seed)};
        OverIds base;
        std::set<uint64_t> is;
        const size_t n = kind == 1 ? 9000 : 300;
        for (const size_t of_ten: {10, 9, 2, 8}) {          // over the measure of a bitmap, and back
            change_set(base, is, one, kind, one(2 * n), of_ten);
            same_set(base, is, one, kind);
        }
        const auto was = is;
        auto a = OverIds::on(base), b = OverIds::on(base);
        auto of_a = is, of_b = is;
        for (const size_t of_ten: {5, 1, 9}) {
            change_set(a, of_a, one, kind, one(n), of_ten);
            change_set(b, of_b, one, kind, one(n), of_ten);
            same_set(a, of_a, one, kind);
            same_set(b, of_b, one, kind);
        }
        same_set(base, was, one, kind);
        for (const uint64_t k: a.own()) {
            REQUIRE((!was.contains(k) && of_a.contains(k)));
        }
        for (const uint64_t k: a.gone()) {
            REQUIRE((was.contains(k) && !of_a.contains(k)));
        }
        auto copy = a;
        a.clear();
        same_set(a, {}, one, kind);
        same_set(copy, of_a, one, kind);
        const auto moved = std::move(copy);
        same_set(moved, of_a, one, kind);
    }
}

TEST_CASE("a packed map is as one of std, on another too (C1)", "[circuit][packed]")
{
    for (uint64_t seed = 0; seed < 120; seed++) {
        const size_t keys = seed % 3 == 0 ? 6 : seed % 3 == 1 ? 60 : 1500;
        map_laws<OverFlat<uint64_t>, std::unordered_map<uint64_t, uint64_t>>(seed, keys);
    }
}

TEST_CASE("a few things are kept as they are, within and not (C1)", "[circuit][packed]")
{
    for (size_t n = 0; n < 12; n++) {
        std::vector<char> is(n);
        std::ranges::iota(is, char(1));
        const Few<char, 8> a(is);
        Few<char, 8> b = a, c, d;
        c = a;
        d = std::move(b);
        CHECK(b.size() == 0);
        for (const auto* const of: std::initializer_list<const Few<char, 8>*>{&a, &c, &d}) {
            CHECK(of->size() == n);
            CHECK(std::ranges::equal(*of, is));
        }
        d = Few<char, 8>();
        CHECK(d.size() == 0);
    }
    static_assert(sizeof(Few<uint32_t, 2>) == 12);
}

TEST_CASE("packed containers of a million (C1)", "[circuit][packed]")
{
    // Numbers that come in their order, as those of rules do.
    OverIds dense;
    OverFlat<uint64_t> flat;
    const size_t N = 1'000'000;
    for (uint64_t i = 0; i < N; i++) {
        dense.insert(i);
        flat.emplace(i, 3 * i);
    }
    CHECK(dense.size() == N);
    size_t n = 0;
    for (const uint64_t i: dense) {
        n += i == n;
    }
    CHECK(n == N);
    for (uint64_t i = 0; i < N; i++) {
        if (*flat.get(i) != 3 * i) {
            FAIL(i);
        }
    }
}
