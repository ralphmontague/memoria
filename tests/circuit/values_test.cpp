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

// Lengths of codes, lots, places in a tree (docs/deem-values-design.md, 5).

#include "seeds.hpp"
#include "stories.hpp"

#include <memoria/ee/analysis.hpp>
#include <memoria/ee/chance.hpp>
#include <memoria/ee/path.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <catch2/matchers/catch_matchers_string.hpp>

#include <cmath>
#include <limits>

namespace {

constexpr int64_t MOST = std::numeric_limits<int64_t>::max();

int64_t lot(int64_t w, uint64_t seed, int64_t y)
{
    ee::Lot l;
    l.unsigned_(seed);
    l.number(y);
    return l.of(w).value();
}

}

TEST_CASE("bits: a length is never too short, nor two units too long (V1)", "[values]")
{
    CHECK(!ee::code_length(0, 5));
    CHECK(!ee::code_length(-1, 5));
    CHECK(!ee::code_length(6, 5));
    CHECK(!ee::code_length(-3, -2));
    CHECK(ee::code_length(1, 1) == 0);
    CHECK(ee::code_length(MOST, MOST) == 0);
    CHECK(ee::code_length(1, 2) == 65536);
    CHECK(ee::code_length(1, int64_t(1) << 62) == 62 * 65536);
    CHECK(ee::code_length(3, 24) == 3 * 65536);
    CHECK(ee::code_length(1, MOST) == 63 * 65536);
    CHECK(ee::code_length(MOST - 1, MOST) == 1);
    std::mt19937_64 rnd(1);
    const auto check = [](int64_t w, int64_t s) {
        const auto is = ee::code_length(w, s);
        REQUIRE(is);
        // As a sum near 1, where a quotient of large numbers has no places left.
        const long double exact = w > s / 2 ? std::log1p((long double)(s - w) / (long double)w) / std::log(2.0L) : std::log2((long double)s / (long double)w);
        CAPTURE(w, s, *is, double(exact * 65536));
        REQUIRE((long double)*is >= exact * 65536 - 1e-9L);
        REQUIRE((long double)*is < exact * 65536 + 2);
    };
    for (int i = 0; i < 200'000; i++) {
        const int64_t s = 1 + int64_t(rnd() >> (1 + rnd() % 62)) % MOST, w = i % 2 ? 1 + int64_t(rnd() % uint64_t(s)) : std::max<int64_t>(1, s - int64_t(rnd() % 5));
        check(w, s);
    }
    for (int64_t s = 1; s < 300; s++) {
        for (int64_t w = 1; w <= s; w++) {
            check(w, s);
            if (w > 1) REQUIRE(ee::code_length(w, s) <= ee::code_length(w - 1, s));
        }
    }
    // The lengths of all that comes under one number belong to a code that there is.
    for (int i = 0; i < 2000; i++) {
        std::vector<int64_t> w(1 + rnd() % 40);
        int64_t s = 0;
        for (auto& x: w) s += x = 1 + int64_t(rnd() % (1u << (rnd() % 20)));
        long double sum = 0;
        for (const auto x: w) sum += std::exp2(-(long double)ee::code_length(x, s).value() / 65536);
        REQUIRE(sum <= 1 + 1e-15L);
        REQUIRE(sum > 0.9999L);
    }
}

TEST_CASE("lot: the least is a row's as often as its weight says (V2)", "[values]")
{
    const std::vector<int64_t> weights{1, 2, 3, 10, 100, 384};      // of 500
    constexpr uint64_t DRAWS = 200'000;
    std::vector<uint64_t> won(weights.size());
    std::vector<std::vector<uint64_t>> then(weights.size(), won);    // and by the next seed
    size_t last = weights.size();
    for (uint64_t seed = 0; seed < DRAWS; seed++) {
        size_t best = 0;
        for (size_t y = 1; y < weights.size(); y++) {
            if (lot(weights[y], seed, int64_t(y)) < lot(weights[best], seed, int64_t(best))) best = y;
        }
        won[best]++;
        if (last < weights.size()) then[last][best]++;
        last = best;
    }
    double chi = 0, together = 0;
    for (size_t y = 0; y < weights.size(); y++) {
        const double p = double(weights[y]) / 500, want = p * double(DRAWS);
        chi += (double(won[y]) - want) * (double(won[y]) - want) / want;
        CAPTURE(y, won[y], want);
        for (size_t x = 0; x < weights.size(); x++) {
            const double both = p * double(weights[x]) / 500 * double(DRAWS);
            if (both > 5) together += (double(then[y][x]) - both) * (double(then[y][x]) - both) / both;
        }
    }
    CHECK(chi < 20.5);                  // of 5 degrees: one in a thousand goes past it
    CHECK(together < 60);               // of about 25
    // One in a million is found, and a weight that is nearly all wins nearly always.
    uint64_t rare = 0;
    for (uint64_t seed = 0; seed < 4'000'000; seed++) rare += lot(1, seed, 0) < lot(999'999, seed, 1);
    CHECK(rare >= 0);
    CHECK(rare <= 14);
}

TEST_CASE("lot: a winner stays (V3)", "[values]")
{
    std::mt19937_64 rnd(7);
    for (int i = 0; i < 100'000; i++) {
        const uint64_t seed = rnd();
        const int64_t y = int64_t(rnd()), w = 1 + int64_t(rnd() >> (32 + rnd() % 32)), more = std::min(ee::Lot::MAX_WEIGHT, w + int64_t(rnd() % 1000));
        const int64_t is = lot(w, seed, y);
        REQUIRE(is >= 0);
        REQUIRE(lot(more, seed, y) <= is);          // so with more weight only its own row can win
    }
}

TEST_CASE("lot: some values, for every machine (V4)", "[values]")
{
    // Made apart from the code, with 60 places.
    const auto of = [](int64_t w, auto&&... put) {
        ee::Lot l;
        (put(l), ...);
        return l.of(w).value();
    };
    const auto text = [](std::string_view s) { return [s](ee::Lot& l) { l.text(s); }; };
    const auto number = [](int64_t v) { return [v](ee::Lot& l) { l.number(v); }; };
    const auto near = [](int64_t is, int64_t want) { return is - want <= 8 && want - is <= 8; };
    CHECK(near(of(1, text("day"), number(1)), 293108255417497321));
    CHECK(near(of(1, text("day"), number(2)), 23029259252912273));
    CHECK(near(of(5, text("day"), number(1)), 58621651083499464));
    CHECK(near(of(4294967296, text("a longer text than eight"), text("x"), number(-3)), 99010854));
    CHECK(near(of(3, [](ee::Lot& l) { l.real(0.5); }, [](ee::Lot& l) { l.unsigned_(7); }), 318042263713458832));
    CHECK(near(of(2, text(""), text("")), 144097311167525694));
    CHECK(of(1, [](ee::Lot& l) { l.real(0.0); }) == of(1, [](ee::Lot& l) { l.real(-0.0); }));
    CHECK(of(1, [](ee::Lot& l) { l.real(std::nan("1")); }) == of(1, [](ee::Lot& l) { l.real(-std::nan("2")); }));
    CHECK(of(1, text("ab"), text("c")) != of(1, text("a"), text("bc")));
    CHECK(of(1, text("a")) != of(1, text(std::string_view("a\0", 2))));
    CHECK(of(1, number(5)) != of(1, [](ee::Lot& l) { l.unsigned_(5); }));
    // Values, found backwards, for which u is the least there is, and 1.
    CHECK(of(1, [](ee::Lot& l) { l.unsigned_(12898201362671221160u); }) == MOST);
    CHECK(of(2, [](ee::Lot& l) { l.unsigned_(12898201362671221160u); }) == int64_t(1) << 62);
    CHECK(of(1, [](ee::Lot& l) { l.unsigned_(9410731555093342056u); }) == 0);
    ee::Lot l;
    CHECK(!l.of(0));
    CHECK(!l.of(-1));
    CHECK(l.of(ee::Lot::MAX_WEIGHT));
    CHECK(!l.of(ee::Lot::MAX_WEIGHT + 1));
}

// The rows of these relations by the engine over batches, and by a machine that has met other texts before.
size_t both_have(const std::string& text, const std::vector<std::string>& rels)
{
    INFO(text);
    auto p = sql::parse_datalog(text, "t.dl");
    if (!p) FAIL(p.error().message());
    auto q = ee::analyse(std::move(*p));
    if (!q) FAIL(q.error().message());
    sql::DatalogEngine e(std::move(*q));
    if (auto run = e.run(); !run) FAIL(run.error().message());
    // Other texts first, so that a symbol's number is another one.
    Machine m;
    const std::string other = ".decl before(y: symbol) input\nbefore(\"" + std::string(5, 'b') + "\"). before(\"zz\").\n";
    for (const std::string& t: {other, text}) {
        const auto more = sql::parse_datalog(t, "t.dl", &m.declared());
        if (!more) FAIL(more.error().message());
        if (auto d = m.declare(*more); !d) FAIL(d.error().message());
        for (const auto& r: more->rules) {
            if (auto a = m.add(r, "t.dl"); !a) FAIL(a.error().message());
        }
    }
    if (auto s = m.step(1); !s) FAIL(s.error().message());
    size_t rows = 0;
    for (const std::string& rel: rels) {
        const auto lines = e.lines(rel);
        const std::set<std::string> want(lines.begin(), lines.end());
        std::set<std::string> is;
        const size_t r = size_t(m.declared().find_rel(rel));
        m.rows(r, [&](auto row) {
            std::string s;
            for (size_t i = 0; i < row.size(); i++) s += (i ? "\t" : "") + deem::circuit_text(m, m.declared(), "", m.declared().rels[r].attrs[i].kind, row[i], false);
            is.insert(s);
        });
        REQUIRE(is == want);
        rows += is.size();
    }
    return rows;
}

TEST_CASE("bits and lot: the circuit has what the engine has (V4)", "[values]")
{
    size_t rows = 0;
    for (const uint64_t seed: seeds(60)) {
        INFO("seed " << seed);
        std::mt19937_64 rnd(seed);
        std::string text = ".decl r(w: number, s: number, y: symbol, f: float, u: unsigned) input\n.decl b(w: number, s: number, n: number)\n"
                           ".decl l(w: number, y: symbol, n: number)\n.decl m(w: number, y: symbol, n: number)\n.decl won(s: number, y: symbol)\n"
                           "b(w, s, bits(w, s)) :- r(w, s, _, _, _).\nl(w, y, lot(w, s, y)) :- r(w, s, y, _, _).\nm(w, y, lot(w, f, u, y, s, -1)) :- r(w, s, y, f, u).\n"
                           "won(s, y) :- r(_, s, _, _, _), _ = min n : { r(w, s, y, _, _), n = lot(w, s, y) }.\n";
        for (int i = 0; i < 30; i++) {
            const auto v = [&] { return int64_t(rnd() >> (rnd() % 64)) * (rnd() % 9 ? 1 : -1); };
            text += std::format("r({}, {}, \"{}\", {}.5, {}).\n", v() / 2, rnd() % 3 ? int64_t(rnd() % 4) : v() / 2, std::string(rnd() % 20, char('a' + rnd() % 3)), rnd() % 9, rnd());
        }
        rows += both_have(text, {"b", "l", "m", "won"});
    }
    CHECK(rows > 2000);
}

TEST_CASE("lot: names for seeds, and what it refuses", "[values]")
{
    size_t rice = 0;
    for (int day = 0; day < 20'000; day++) {
        const auto of = [&](int64_t w, std::string_view y) {
            ee::Lot l;
            l.text(std::format("day {}", day));
            l.text(y);
            return l.of(w).value();
        };
        rice += of(5, "rice") < std::min(of(1, "soup"), of(2, "fish"));
    }
    CHECK(rice > 12'225);           // of 12,500, four deviations of 68 to a side
    CHECK(rice < 12'775);

    const auto refused = [](const std::string& decls, const std::string& rule) -> std::string {
        const auto p = sql::parse_datalog(decls + "\n.decl a(n: number)\n" + rule, "t.dl");
        if (!p) return std::string(p.error().message());
        Machine m;
        if (auto d = m.declare(*p); !d) return std::string(d.error().message());
        for (const auto& r: p->rules) {
            if (auto is = m.add(r, "t.dl"); !is) return std::string(is.error().message());
        }
        return std::string();
    };
    // Of a record and a fact there is a number in the machine's table only, and another machine has another one.
    CHECK_THAT(refused(".type R = [a: number]\n.decl r(x: R)", "a(lot(1, x)) :- r(x)."), Catch::Matchers::ContainsSubstring("variable x is a record, and 'lot' is not of records"));
    CHECK_THAT(refused(".decl r(x: fact)", "a(lot(1, x)) :- r(x)."), Catch::Matchers::ContainsSubstring("variable x is a record, and 'lot' is not of records"));
    CHECK_THAT(refused(".decl r(x: fact)", "a(x + 1) :- r(x)."), Catch::Matchers::ContainsSubstring("variable x is a record, and '+' is not of records"));
    CHECK_THAT(refused(".decl r(x: number)\n.decl b(f: fact)", "b(x + 1) :- r(x)."), Catch::Matchers::ContainsSubstring("what '+' gives is a number, where 'f' is of the type 'fact'"));
    CHECK_THAT(refused(".decl r(x: number)", "a(lot(x)) :- r(x)."), Catch::Matchers::ContainsSubstring("'lot' takes 2 or more arguments, not 1"));
    CHECK_THAT(refused(".decl r(x: symbol)", "a(lot(x, 1)) :- r(x)."), Catch::Matchers::ContainsSubstring("variable x is a symbol, not a number"));
    CHECK_THAT(refused(".decl r(x: float)", "a(bits(x, 1)) :- r(x)."), Catch::Matchers::ContainsSubstring("variable x is a float, not a number"));
    CHECK(refused(".decl r(x: float)", "a(bits(1, 2)).\na(lot(1, x, x, \"s\")) :- r(x).").empty());
}

TEST_CASE("path: places as strings of steps (V5)", "[values]")
{
    std::mt19937_64 rnd(3);
    const auto some = [&](size_t most) {
        std::string s(rnd() % (most + 1), '0');
        for (char& c: s) c = char('0' + rnd() % 2);
        return s;
    };
    std::vector<std::pair<std::string, uint64_t>> all;
    for (int i = 0; i < 100'000; i++) {
        const std::string a = some(i % 3 ? 63 : 5), b = i % 2 ? a.substr(0, rnd() % (a.size() + 1)) + some(3) : some(i % 3 ? 63 : 5);
        CAPTURE(a, b);
        const auto p = ee::path_of(a), q = ee::path_of(b);
        REQUIRE(p);
        REQUIRE(*p != 0);
        REQUIRE(ee::path_steps(*p) == a);
        REQUIRE(ee::path_len(*p) == int(a.size()));
        const int64_t n = int64_t(rnd() % 67) - 2;
        const auto up = ee::path_up(*p, n);
        REQUIRE(up.has_value() == (n >= 0 && n <= int64_t(a.size())));
        if (up) REQUIRE(ee::path_steps(*up) == a.substr(0, size_t(n)));
        REQUIRE(q.has_value() == (b.size() <= 63));
        if (!q) continue;
        REQUIRE((*p == *q) == (a == b));
        const size_t same = size_t(std::ranges::mismatch(a, b).in1 - a.begin());
        const auto common = ee::path_common(*p, *q);
        REQUIRE(common);
        REQUIRE(ee::path_steps(*common) == a.substr(0, same));
        REQUIRE(ee::path_common(*q, *p) == common);
        // From left to right, a node between its sides.
        const auto less = [&](std::string x, std::string y) {
            for (std::string* s: {&x, &y}) for (char& c: *s) c = c == '0' ? 'a' : 'c';
            return x + "b" < y + "b";
        };
        if (a != b) REQUIRE((*p < *q) == less(a, b));
        // The first steps of a number.
        const int64_t v = int64_t(rnd() >> 1);
        std::string bits;
        for (int k = 62; k >= 0; k--) bits += char('0' + (v >> k & 1));
        const auto of = ee::path_of(v, n);
        REQUIRE(of.has_value() == (n >= 0 && n <= 63));
        if (of) REQUIRE(ee::path_steps(*of) == bits.substr(0, size_t(n)));
        REQUIRE(!ee::path_of(-1 - v, 3));
    }
    CHECK(!ee::path_of(std::string(64, '0')));
    CHECK(!ee::path_of("01x"));
    CHECK(!ee::path_of("0/"));
    CHECK(ee::path_of("") == uint64_t(1) << 63);
    CHECK(!ee::path_up(0, 0));
    CHECK(!ee::path_common(0, 1));
    CHECK(!ee::path_common(1, 0));
    CHECK(!ee::path_steps(0));
}

TEST_CASE("path: the circuit has what the engine has (V4)", "[values]")
{
    size_t rows = 0;
    for (const uint64_t seed: seeds(40)) {
        INFO("seed " << seed);
        std::mt19937_64 rnd(seed);
        std::string text = ".decl r(s: symbol, v: number, n: number, z: unsigned) input\n.decl at(p: path, s: symbol, n: number)\n.decl of(p: path, s: symbol)\n.decl up(p: path, q: path)\n"
                           ".decl both(p: path, q: path, c: path)\n.decl in(s: symbol, t: symbol)\n"
                           "at(p, steps(p), len(p)) :- r(s, _, _, _), p = path(s).\nat(z, steps(z), -1) :- r(_, _, _, z).\nat(z, \"\", len(z)) :- r(_, _, _, z).\nof(p, steps(p)) :- r(_, v, n, _), p = path(v, n).\nup(p, up(p, n)) :- at(p, _, _), r(_, _, n, _).\n"
                           "both(p, q, common(p, q)) :- at(p, _, _), at(q, _, _).\nin(s, t) :- at(p, s, _), n = range(0, len(p) + 1), q = up(p, n), at(q, t, _).\n";
        for (int i = 0; i < 12; i++) {
            std::string s(rnd() % 6, '0');
            for (char& c: s) c = char('0' + rnd() % 2);
            if (rnd() % 8 == 0) s += "x";
            text += std::format("r(\"{}\", {}, {}, {}).\n", s, int64_t(rnd()) >> (rnd() % 9), int64_t(rnd() % 68) - 2, rnd() % 3 ? rnd() << (rnd() % 64) : 0);
        }
        rows += both_have(text, {"at", "of", "up", "both", "in"});
    }
    CHECK(rows > 4000);
}
