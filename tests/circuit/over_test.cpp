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


// The containers that stand on others (docs/datalog-memory-design.md, 9): T4, and what stands so in flow and the circuit.

#include <memoria/circuit/records.hpp>
#include <memoria/ee/over.hpp>
#include <memoria/flow/arrangement.hpp>
#include <memoria/flow/batch.hpp>
#include <memoria/flow/symbols.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace memoria;
using namespace memoria::ee;

namespace {

template <typename T>
T must(Expected<T> r)
{
    if (!r) {
        FAIL(r.error().message());
    }
    if constexpr (!std::is_void_v<T>) {
        return std::move(*r);
    }
}

// What a container says of all it has, against the std one with the same.
template <typename Over, typename Std>
void same(const Over& a, const Std& b)
{
    REQUIRE(a.size() == b.size());
    REQUIRE(a.empty() == b.empty());
    constexpr bool map = requires { typename Std::mapped_type; };
    const auto key = [](const auto& v) -> const auto& {
        if constexpr (map) {
            return v.first;
        }
        else {
            return v;
        }
    };
    if constexpr (requires { b.lower_bound(typename Std::key_type{}); }) {
        REQUIRE(std::ranges::equal(a, b));
        // Back too, and from any place.
        std::vector<typename Std::key_type> back;
        for (auto i = a.end(); i != a.begin();) {
            back.push_back(key(*--i));
        }
        std::vector<typename Std::key_type> want;
        for (auto i = b.end(); i != b.begin();) {
            want.push_back(key(*--i));
        }
        REQUIRE(back == want);
        for (typename Std::key_type k = 0; k < 42; k++) {
            REQUIRE(std::equal(a.lower_bound(k), a.end(), b.lower_bound(k), b.end()));
            REQUIRE(std::equal(a.upper_bound(k), a.end(), b.upper_bound(k), b.end()));
        }
    }
    else {
        size_t n = 0;
        for (const auto& v: a) {
            const auto it = b.find(key(v));
            REQUIRE(it != b.end());
            REQUIRE(*it == v);
            n++;
        }
        REQUIRE(n == b.size());
    }
    for (typename Std::key_type k = 0; k < 42; k++) {
        const auto it = b.find(k);
        REQUIRE(a.contains(k) == (it != b.end()));
        if constexpr (map) {
            REQUIRE((a.get(k) == nullptr) == (it == b.end()));
            if (it != b.end()) {
                REQUIRE(a.at(k) == it->second);
            }
        }
    }
}

template <typename Over, typename Std>
void random_changes(Over& a, Std& b, std::mt19937_64& rng, size_t n)
{
    const auto one = [&](size_t below) { return std::uniform_int_distribution<size_t>(0, below - 1)(rng); };
    for (size_t i = 0; i < n; i++) {
        const uint64_t k = one(40), v = one(1000);
        if constexpr (requires { typename Std::mapped_type; }) {
            switch (one(7)) {
                case 0: REQUIRE(a.emplace(k, v) == b.emplace(k, v).second); break;
                case 1: a.insert_or_assign(k, v); b.insert_or_assign(k, v); break;
                case 2: a[k] = v; b[k] = v; break;
                case 3:
                    if (b.contains(k)) {
                        a.change(k) += v;
                        b.at(k) += v;
                    }
                    break;
                case 4: {
                    const auto got = a.extract(k);
                    auto want = b.extract(k);
                    REQUIRE(got.has_value() == !want.empty());
                    REQUIRE((!got || *got == want.mapped()));
                    break;
                }
                default: REQUIRE(a.erase(k) == (b.erase(k) > 0));
            }
        }
        else if (one(2)) {
            REQUIRE(a.insert(k) == b.insert(k).second);
        }
        else {
            REQUIRE(a.erase(k) == (b.erase(k) > 0));
        }
    }
}

template <typename Over, typename Std>
void laws(uint64_t seed)
{
    std::mt19937_64 rng(seed);
    Over base;
    Std is;
    random_changes(base, is, rng, seed % 3 * 30);
    same(base, is);
    const Std was = is;
    // Two on one, each with its own.
    Over a = Over::on(base), b = Over::on(base);
    Std of_a = is, of_b = is;
    for (size_t i = 0; i < 12; i++) {
        random_changes(a, of_a, rng, 5);
        same(a, of_a);
        random_changes(b, of_b, rng, 3);
        same(b, of_b);
    }
    same(base, was);
    REQUIRE((a == b) == (of_a == of_b));
    Over copy = a;
    random_changes(copy, is = of_a, rng, 20);
    same(copy, is);
    same(a, of_a);
    // The keys that are gone from the base, and no others.
    std::set<uint64_t> gone, want;
    a.each_gone([&](uint64_t k) { REQUIRE(gone.insert(k).second); });
    for (const auto& v: was) {
        uint64_t k;
        if constexpr (requires { typename Std::mapped_type; }) {
            k = v.first;
        }
        else {
            k = v;
        }
        if (!of_a.contains(k)) {
            want.insert(k);
        }
    }
    REQUIRE(gone == want);
    a.clear();
    same(a, Std{});
    same(base, was);
}

// One that has another in it.
struct Holds {
    std::string name;
    OverSet<uint64_t> of;

    static Holds on(const Holds& base) { return {base.name, OverSet<uint64_t>::on(base.of)}; }
};

using Weights = std::map<std::vector<flow::Word>, int64_t>;

flow::Batch batch(size_t columns, const Weights& rows)
{
    auto b = must(flow::Batch::make(columns, rows.size()));
    const auto f = b.frame();
    size_t i = 0;
    for (const auto& [row, w]: rows) {
        for (size_t c = 0; c < columns; c++) {
            f.column(c)[i] = row[c];
        }
        f.weights()[i++] = w;
    }
    f.set_rows(i);
    return b;
}

Weights sum_of(std::span<const flow::Arrangement::Run> runs, size_t columns)
{
    Weights out;
    for (const auto& run: runs) {
        std::vector<flow::Word> last;
        for (size_t i = 0; i < run.rows.rows(); i++) {
            std::vector<flow::Word> row;
            for (size_t c = 0; c < columns; c++) {
                row.push_back(run.rows.column(c)[i]);
            }
            REQUIRE((i == 0 || last < row));
            if ((out[row] += run.rows.weights()[i]) == 0) {
                out.erase(row);
            }
            last = std::move(row);
        }
    }
    return out;
}

}

TEST_CASE("maps and sets that stand on others are as those with all of it (T4)", "[circuit][over]")
{
    for (uint64_t seed = 0; seed < 60; seed++) {
        INFO("seed " << seed);
        laws<OverMap<uint64_t, uint64_t>, std::map<uint64_t, uint64_t>>(seed);
        laws<OverHashMap<uint64_t, uint64_t>, std::unordered_map<uint64_t, uint64_t>>(seed);
        laws<OverSet<uint64_t>, std::set<uint64_t>>(seed);
        laws<OverHashSet<uint64_t>, std::unordered_set<uint64_t>>(seed);
    }
}

TEST_CASE("a vector that stands on another is as one with all of it (T4)", "[circuit][over]")
{
    for (uint64_t seed = 0; seed < 100; seed++) {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        const auto one = [&](size_t below) { return std::uniform_int_distribution<size_t>(0, below - 1)(rng); };
        OverVector<std::string> base;
        std::vector<std::string> is;
        for (size_t n = one(60); n > 0; n--) {
            is.push_back(std::to_string(one(1000)));
            base.push_back(is.back());
        }
        const auto was = is;
        auto a = OverVector<std::string>::on(base);
        std::set<size_t> own;
        for (size_t i = 0; i < 80; i++) {
            const size_t what = one(6), at = is.empty() ? 0 : one(is.size());
            if (what == 0) {
                own.insert(is.size());
                is.push_back("new");
                a.push_back("new");
            }
            else if (what == 1 && at < was.size()) {
                is[at] = was[at];
                a.forget(at);
                own.erase(at);
            }
            else if (!is.empty()) {
                is[at] += "!";
                a.change(at) += "!";
                own.insert(at);
            }
            REQUIRE(std::ranges::equal(a, is));
        }
        std::set<size_t> mine;
        a.each_own([&](size_t i, std::string& s) {
            REQUIRE(mine.insert(i).second);
            REQUIRE(s == is[i]);
        });
        REQUIRE(mine == own);
        REQUIRE(std::ranges::equal(base, was));
        auto copy = a;
        if (!is.empty()) {
            copy.change(0) = "other";
            REQUIRE(a[0] == is[0]);
        }
        a.grow_to(is.size() + 3);
        REQUIRE(a.size() == is.size() + 3);
        REQUIRE(a.back().empty());
    }
}

TEST_CASE("what is in a container that stands on another stands on what is in that one (T4)", "[circuit][over]")
{
    OverVector<Holds> base;
    base.push_back({"a", std::set<uint64_t>{1, 2, 3}});
    OverMap<uint64_t, Holds> named;
    named.emplace(7, Holds{"b", std::set<uint64_t>{4}});
    auto v = OverVector<Holds>::on(base);
    v.change(0).of.erase(2);
    v.change(0).of.insert(9);
    CHECK(v[0].of == OverSet<uint64_t>(std::set<uint64_t>{1, 3, 9}));
    CHECK(v[0].of.own().size() == 1);
    CHECK(base[0].of.size() == 3);
    auto m = OverMap<uint64_t, Holds>::on(named);
    m.change(7).of.insert(5);
    CHECK(m.at(7).of.size() == 2);
    CHECK(m.at(7).of.own().size() == 1);
    CHECK(named.at(7).of.size() == 1);
}

TEST_CASE("an arrangement on another is the sum of both, and leaves that one alone (T4)", "[circuit][over]")
{
    for (uint64_t seed = 0; seed < 12; seed++) {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        const auto one = [&](size_t below) { return std::uniform_int_distribution<size_t>(0, below - 1)(rng); };
        const size_t values = seed % 2 ? 40 : 4000;
        const auto some = [&](size_t n) {
            Weights w;
            for (size_t i = 0; i < n; i++) {
                w[{one(values), one(3)}] = one(2) ? 1 : -1;
            }
            return w;
        };
        const auto add = [](Weights& to, const Weights& by) {
            for (const auto& [row, w]: by) {
                if ((to[row] += w) == 0) {
                    to.erase(row);
                }
            }
        };
        auto base = must(flow::Arrangement::make(2));
        Weights is;
        for (size_t i = 0; i < seed; i++) {
            const auto change = some(700);
            add(is, change);
            must(base.add(batch(2, change).view()));
        }
        must(base.settle());
        CHECK(base.runs().size() <= 1);
        CHECK((sum_of(base.runs(), 2) == is));
        CHECK(base.rows() == is.size());
        const auto number = base.runs().empty() ? 0 : base.runs()[0].number;
        const Weights was = is;
        auto a = flow::Arrangement::on(base);
        CHECK(a.bytes() == 0);
        CHECK((sum_of(a.runs(), 2) == is));
        for (size_t i = 0; i < 30; i++) {
            const auto change = some(1 + one(i % 5 ? 20 : 1500));
            add(is, change);
            must(a.add(batch(2, change).view()));
            REQUIRE((sum_of(a.runs(), 2) == is));
        }
        // All that it took from the base, and put back.
        Weights own = sum_of(a.own(), 2), back;
        for (const auto& [row, w]: own) {
            back[row] = -w;
        }
        must(a.add(batch(2, back).view()));
        CHECK((sum_of(a.runs(), 2) == was));
        CHECK(a.rows() == base.rows());
        CHECK(a.bytes() == 0);
        CHECK((base.runs().empty() || base.runs()[0].number == number));
        CHECK((sum_of(base.runs(), 2) == was));
    }
}

TEST_CASE("symbols and records on others have one number a text, and sweep their own (T4)", "[circuit][over]")
{
    flow::Symbols base;
    for (size_t i = 0; i < 100; i++) {
        CHECK(base.intern("text " + std::to_string(i)) == i);
    }
    auto a = flow::Symbols::on(base), b = flow::Symbols::on(base);
    CHECK(a.size() == 0);
    CHECK(a.numbers() == 100);
    CHECK(a.intern("text 7") == 7);
    CHECK(a.find("mine") == std::nullopt);
    CHECK(a.intern("mine") == 100);
    CHECK(a.intern("other") == 101);
    CHECK(b.intern("other") == 100);
    CHECK(a.find("mine") == 100);
    CHECK(a.text(7) == "text 7");
    CHECK(a.text(100) == "mine");
    CHECK(a.used(7));
    CHECK(a.used(101));
    CHECK_FALSE(a.used(102));
    CHECK(base.find("mine") == std::nullopt);
    a.watch();
    const flow::Word held[] = {101, 3, 5000};
    a.mark(held);
    CHECK(a.sweep() == 1);
    CHECK(a.find("mine") == std::nullopt);
    CHECK(a.find("text 9") == 9);                   // not marked, and not its own
    CHECK(a.find("other") == 101);
    CHECK(a.touched() == std::vector<flow::Word>{100});
    CHECK(a.intern("again") == 100);
    // A copy of its own put back.
    auto c = flow::Symbols::on(base);
    const std::pair<flow::Word, std::string_view> texts[] = {{101, "x"}, {104, "y"}};
    c.restore(texts);
    CHECK(c.size() == 2);
    CHECK(c.find("y") == 104);
    CHECK(c.find("text 1") == 1);
    CHECK(c.intern("z") == 100);

    circuit::Records records;
    const auto pair = [](flow::Word x, flow::Word y) {
        return std::vector<circuit::Records::Field>{{Kind::symbol, x}, {Kind::number, y}};
    };
    const flow::Word one = records.intern(pair(3, circuit::Records::NIL));
    auto own = circuit::Records::on(records);
    CHECK(own.intern(pair(3, circuit::Records::NIL)) == one);
    const flow::Word two = own.intern(pair(101, one)), three = own.intern(pair(100, two));
    CHECK(two != one);
    CHECK(own.field(one, 0)->word == 3);
    CHECK(own.field(three, 1)->word == two);
    CHECK(records.field(two, 0) == std::nullopt);
    // What a record holds is held, and the base's need no mark.
    const flow::Word keep[] = {two};
    own.mark(keep, a);
    CHECK(own.sweep() == 1);
    CHECK(a.sweep() == 1);
    CHECK(a.find("other") == 101);
    CHECK(own.field(two, 1)->word == one);
    CHECK(own.field(three, 1) == std::nullopt);
    CHECK(own.field(one, 0)->word == 3);
}
