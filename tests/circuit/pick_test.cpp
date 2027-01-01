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

// `pick`: a row by its weight (docs/deem-pick-design.md, 6).

#include "kept.hpp"

#include <memoria/ee/analysis.hpp>
#include <memoria/ee/chance.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <cmath>

namespace {

struct Offer {
    std::string y;
    int64_t z;
    auto operator<=>(const Offer&) const = default;
};
using Group = std::map<Offer, std::map<int64_t, bool>>;           // the weights that it comes with

// The row by the definition: in the order of the hashes, the one where the running sum passes the number.
std::optional<std::pair<Offer, int64_t>> drawn(const Group& g, int64_t seed)
{
    std::vector<std::tuple<uint64_t, Offer, int64_t>> rows;
    uint64_t sum = 0;
    for (const auto& [o, ws]: g) {
        int64_t w = 0;
        for (const auto& [x, there]: ws) w += there && x >= 1 && x <= ee::Lot::MAX_WEIGHT ? x : 0;
        if (!w) continue;
        ee::Lot l;
        l.text(o.y);
        l.number(o.z);
        rows.emplace_back(l.hash(), o, w);
        sum += uint64_t(w);
    }
    if (rows.empty()) return {};
    std::ranges::sort(rows);
    ee::Lot by;
    by.number(seed);
    uint64_t at = ee::pick_below(by.of(1).value(), sum);
    for (const auto& [h, o, w]: rows) {
        if (at < uint64_t(w)) return std::pair{o, w};
        at -= uint64_t(w);
    }
    FAIL("past the sum");
    return {};
}

const char* const DECLS = ".decl offer(q: number, y: symbol, z: number, w: number) input\n.decl ask(q: number, seed: number) input\n"
                          ".decl won(q: number, seed: number, n: number, y: symbol, z: number)\n"
                          "won(q, s, n, y, z) :- ask(q, s), n = pick w by s : { offer(q, y, z, w) }.\n.output won\n";

}

TEST_CASE("pick: the row by the definition, after any changes (P1, P3)", "[machine][pick]")
{
    size_t rows = 0, none = 0, big = 0;
    for (const uint64_t seed: seeds(120)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        const bool large = seed % 10 == 0;                          // of more rows than the newest frame has
        big += large;
        const auto text = [&](const std::string& facts) { return std::string(DECLS) + facts; };
        Kept k(".decl before(y: symbol) input\nbefore(\"zz\"). before(\"b\"). before(\"aaa\").\n");      // another number for each symbol
        k.give(DECLS);
        REQUIRE(k.refused == 0);
        std::map<int64_t, Group> is;
        std::set<std::pair<int64_t, int64_t>> asks;
        std::set<std::string> facts;
        for (int64_t step = 1; step < (large ? 6 : 14); step++) {
            for (size_t n = large ? 400 + dice(1500) : dice(8); n-- > 0;) {
                const int64_t w = int64_t(dice.rnd() >> (32 + dice(33))) - 1;
                const Offer o{std::string(dice(3), char('a' + dice(3))), int64_t(dice(large ? 300 : 3))};
                bool& there = is[int64_t(dice(3))][o][dice(3) ? w : int64_t(dice(3))];
                there = !there;
            }
            for (size_t n = dice(4); n-- > 0;) {
                const std::pair a{int64_t(dice(4)), int64_t(dice(1000))};
                if (!asks.erase(a)) asks.insert(a);
            }
            if (dice(4) == 0 && !asks.empty()) asks.erase(asks.begin());
            std::set<std::string> now;
            for (const auto& [q, g]: is) for (const auto& [o, ws]: g) for (const auto& [w, there]: ws) if (there) now.insert(std::format("offer({}, \"{}\", {}, {})", q, o.y, o.z, w));
            for (const auto& [q, s]: asks) now.insert(std::format("ask({}, {})", q, s));
            std::string in, out;
            for (const auto& f: now) if (!facts.contains(f)) in += f + ". ";
            for (const auto& f: facts) if (!now.contains(f)) out += f + ". ";
            facts = now;
            if (!large) INFO(in << " gone " << out);
            k.step(step, in, out);
            std::set<std::string> want;
            for (const auto& [q, s]: asks) {
                if (const auto d = drawn(is[q], s)) want.insert(std::format("{} {} {} {} {}", q, s, d->second, d->first.y, d->first.z));
                else none++;
            }
            REQUIRE(k.rows("won") == want);
            rows += want.size();
            // A machine that has never seen anything else, and the engine over batches.
            if (step % 5 == 0) {
                std::string all;
                for (const auto& f: now) all += f + ". ";
                Kept fresh(text(all));
                fresh.step(1);
                REQUIRE(fresh.rows("won") == want);
                auto p = sql::parse_datalog(text(all), "t.dl");
                REQUIRE(p);
                auto q = ee::analyse(std::move(*p));
                REQUIRE(q);
                sql::DatalogEngine e(std::move(*q));
                if (auto run = e.run(); !run) FAIL(run.error().message());
                std::set<std::string> lines;
                for (auto l: e.lines("won")) {
                    std::ranges::replace(l, '\t', ' ');
                    lines.insert(l);
                }
                REQUIRE(lines == want);
            }
        }
    }
    CHECK(rows > 2000);
    CHECK(none > 200);
    CHECK(big >= 1);
}

TEST_CASE("pick: many groups that change at once, of two columns, whatever their order (P1)", "[machine][pick]")
{
    // The groups come in the order of `k` and stand in that of (a, b); most have more than one new row. What is drawn is told by floats and unsigned
    // numbers too.
    const std::string text = ".decl row(k: number, y: float, u: unsigned, w: number) input\n.decl of(k: number, a: number, b: symbol) input\n.decl ask(s: number) input\n"
                             ".decl won(a: number, b: symbol, s: number, y: float, u: unsigned, n: number)\n"
                             "won(a, b, s, y, u, n) :- ask(s), of(_, a, b), n = pick w by s : { row(k, y, u, w), of(k, a, b) }.\n.output won\n";
    size_t moved = 0;
    for (const uint64_t seed: seeds(6)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        std::set<std::string> facts{"ask(1)", "ask(2)"};
        Kept k(text + "ask(1). ask(2).\n");
        REQUIRE(k.refused == 0);
        const auto rows = [](Machine& m) {
            std::set<std::vector<std::string>> out;
            m.rows(size_t(m.declared().find_rel("won")), [&](auto r) {
                out.insert({std::to_string(flow::int_of_word(r[0])), std::string(m.symbols().text(r[1])), std::to_string(flow::int_of_word(r[2])),
                            std::format("{}", flow::real_of_word(r[3])), std::format("{}", r[4]), std::to_string(flow::int_of_word(r[5]))});
            });
            return out;
        };
        std::set<std::vector<std::string>> was;
        for (int64_t step = 1; step < 6; step++) {
            std::string in, out;
            for (int n = 0; n < 1500; n++) {
                const auto key = dice(700);
                const std::string f = dice(3) ? std::format("row({}, {}.{}, {}u, {})", key, dice(3), dice(2) * 5, dice(3), dice(50)) : std::format("of({}, {}, \"{}\")", key, dice(20), char('a' + dice(8)));
                if (facts.insert(f).second) in += f + ". ";
                else if (in.find(f) == std::string::npos && out.find(f) == std::string::npos) {
                    facts.erase(f);
                    out += f + ". ";
                }
            }
            k.step(step, in, out);
            std::string all;
            for (const auto& f: facts) all += f + ". ";
            auto p = sql::parse_datalog(text + all, "t.dl");
            REQUIRE(p);
            auto q = ee::analyse(std::move(*p));
            REQUIRE(q);
            sql::DatalogEngine e(std::move(*q));
            if (auto run = e.run(); !run) FAIL(run.error().message());
            std::set<std::vector<std::string>> want;
            for (const auto& l: e.lines("won")) {
                std::vector<std::string> cells(1);
                for (const char c: l) {
                    if (c == '\t') cells.emplace_back();
                    else cells.back() += c;
                }
                want.insert(std::move(cells));
            }
            const auto is = rows(k.m);
            size_t other = 0;
            std::string first;
            for (const auto* const two: std::initializer_list<const std::set<std::vector<std::string>>*>{&is, &want}) {
                for (const auto& r: *two) {
                    if ((two == &is ? want : is).contains(r)) continue;
                    if (++other < 9) first += (two == &is ? "is: " : "to be: ") + r[0] + " " + r[1] + " by " + r[2] + ": " + r[3] + " " + r[4] + " of " + r[5] + "\n";
                }
            }
            CAPTURE(step, first);
            REQUIRE(other == 0);
            moved += was != is;
            was = is;
        }
    }
    CHECK(moved >= 5);
}

TEST_CASE("pick: the room that its sums take is told, and what others read is looked at by them alone", "[machine][pick]")
{
    // A table of three words a row, and a word more of a pick.
    const auto room = [](const std::string& how) {
        std::string facts;
        for (int i = 0; i < 20'000; i++) facts += std::format("offer({}, {}). ", i, i % 7 + 1);
        Kept k(".decl offer(y: number, w: number) input\n.decl ask(s: number) input\n.decl won(y: number)\nwon(y) :- ask(s), _ = " + how + " : { offer(y, w) }.\n" + facts + "ask(1).\n");
        k.step(1);
        CHECK(k.rows("won").size() == 1);
        return k.m.circuit().bytes();
    };
    CHECK(room("pick w by s") >= room("min w") + 20'000 * 7);
}

TEST_CASE("pick: as often as the weight says (P2)", "[machine][pick]")
{
    Kept k(std::string(DECLS) + "offer(1, \"a\", 0, 1). offer(1, \"b\", 0, 2). offer(1, \"c\", 0, 5). offer(1, \"d\", 0, 0).\n");
    std::string asks;
    constexpr int N = 20'000;
    for (int i = 0; i < N; i++) asks += std::format("ask(1, {}). ", i);
    k.step(1, asks);
    std::map<char, int> times;
    for (const auto& r: k.rows("won")) times[r[r.size() - 3]]++;
    CHECK(times.size() == 3);
    for (const auto& [y, w]: std::map<char, int>{{'a', 1}, {'b', 2}, {'c', 5}}) {
        const double p = w / 8.0, off = 4 * std::sqrt(N * p * (1 - p));
        CAPTURE(y, times[y]);
        CHECK(std::abs(times[y] - N * p) < off);
    }
}

TEST_CASE("pick: more than one by the same number, in rules that act, and with others", "[machine][pick]")
{
    // The numbers, a constant, a text, a float: each draws apart. And the group is told by its variables and constants, as an aggregate's.
    Kept k(".decl offer(q: number, y: symbol, w: number) input\n.decl go(n: number) event\n.decl taken(y: symbol) state\n.decl act(n: number, y: symbol) action\n"
           "act(n, y) :- go(n), _ = pick w by n, \"x\", 1.5, 7u : { offer(1, y, w), !taken(y) }.\n+taken(y) :- go(n), _ = pick w by n, \"x\", 1.5, 7u : { offer(1, y, w), !taken(y) }.\n"
           ".decl two(y: symbol, z: symbol)\ntwo(y, z) :- _ = pick w by 1 : offer(1, y, w), _ = pick w by 2 : offer(2, z, w).\n.output two\n"
           ".decl many(q: number, s: number, m: number)\nmany(q, s, m) :- go(s), q = range(1, 3), m = sum n : { n = pick w by s : { offer(q, y, w) }, r(y) }.\n"
           ".decl r(y: symbol) input\n");
    // `y` is of the sum there, and not of the head.
    CHECK(k.refused == 1);
    CHECK(k.last.find("a pick gives a row by the variables of its body that the head has") != std::string::npos);
    std::string facts;
    for (int i = 0; i < 9; i++) facts += std::format("offer(1, \"y{}\", {}). offer(2, \"z{}\", 1). ", i, i, i);
    k.step(1, facts);
    CHECK(k.rows("two").size() == 1);
    std::set<std::string> acted;
    for (int n = 0; n < 12; n++) {
        k.step(2 + n, std::format("go({}). ", n));
        k.m.actions([&](size_t, auto row) { acted.insert(std::string(k.m.symbols().text(row[1]))); });
    }
    // Each but the one of the weight 0, and none twice.
    CHECK(acted.size() == 8);
    CHECK(k.rows("taken").size() == 8);
    CHECK_FALSE(acted.contains("y0"));
}

TEST_CASE("pick: what it refuses (P4)", "[pick]")
{
    const auto refused = [](const std::string& rule) -> std::string {
        const auto p = sql::parse_datalog(".type R = [a: number]\n.decl o(y: symbol, w: number)\n.decl f(y: symbol, w: float)\n.decl t(r: R, w: number)\n.decl s(n: number)\n.decl a(y: symbol)\n.decl b(r: R)\n" + rule, "t.dl");
        if (!p) return std::string(p.error().message());
        const auto q = ee::analyse(std::move(*p));
        return q ? "" : std::string(q.error().message());
    };
    const auto has = [](const std::string& is, std::string_view what) {
        INFO(is);
        CHECK(is.find(what) != std::string::npos);
    };
    CHECK(refused("a(y) :- s(n), _ = pick w by n : o(y, w).") == "");
    has(refused("a(y) :- s(n), _ = pick w : o(y, w)."), "a pick says by what it draws: `pick w by seed : {...}`");
    has(refused("a(y) :- s(n), _ = pick w from n : o(y, w)."), "syntax error near 'from'");
    has(refused("a(y) :- s(n), _ = draw w by n : o(y, w)."), "syntax error near 'w'");
    // The two words are names elsewhere, and a function's value is summed as before.
    CHECK(refused("a(pick) :- s(by), _ = pick w by by : o(pick, w).") == "");
    CHECK(refused(".decl pick(by: number)\npick(by) :- s(by), pick(by - 1). a(\"x\") :- pick(by), by = pick, pick(pick).") == "");
    CHECK(refused("a(y) :- s(n), _ = pick (w + 1) by (n + 1), to_string(n) : { o(y, w), pick = n }.") == "");
    CHECK(refused("a(\"x\") :- n = sum strlen(y) : { o(y, _) }, s(n).") == "");
    CHECK(refused("a(\"x\") :- n = count : { o(_, w), s(w) }, s(n), n = pick * 2 - 1, s(pick).") == "");
    has(refused("a(y) :- s(n), _ = pick w by n : f(y, w)."), "the weight of a pick is a number, and this one is a float");
    has(refused("a(\"x\") :- s(n), _ = pick w by n : o(y, w)."), "a pick gives a row by the variables of its body that the head has");
    has(refused("a(y) :- _ = pick w by n : o(y, w)."), "the type of variable n is not known");
    has(refused("a(y) :- n > 1, n < 5, _ = pick w by n : o(y, w)."), "variable y in the head is not grounded");
    has(refused("b(r) :- s(n), _ = pick w by n : t(r, w)."), "variable r is of the type 'R': what is drawn is told by what it says");
    has(refused("a(y) :- t(r, _), _ = pick w by r : o(y, w)."), "variable r is a record, and 'pick .. by' is not of records");
    // A pick in another aggregate, and in an atom.
    CHECK(refused("a(y) :- s(n), _ = min z : { s(z), _ = pick w by z : { o(y, w) } }.") == "");
    has(refused("a(y) :- s(n), _ = min z : { s(z), _ = pick w : { o(y, w) } }."), "a pick says by what it draws");
    has(refused("a(y) :- s(n), o(y, pick w : { o(_, w) })."), "a pick says by what it draws");
    has(refused("a(y) :- s(n), o(_, pick w by \"x\", n : { o(y, w) })."), "variable y in the head is not grounded");
    // Beside a record, a number, and of a type with names alone.
    CHECK(refused(".decl of(m: number, w: number)\n.decl b2(m: number)\nb2(m) :- s(n), _ = pick w by n : { of(m, w) }.") == "");
    CHECK(refused("a(y) :- t(r, _), s(n), _ = pick w by n : { o(y, w) }.") == "");
    CHECK(refused(".type E = A {} | B {}\n.decl of(e: E, w: number)\n.decl e(x: E)\ne(x) :- s(n), t(r, _), _ = pick w by n : { of(x, w) }.") == "");
    // The words are names as before.
    CHECK(refused(".decl pick(by: number)\npick(by) :- s(by).\na(\"x\") :- pick(by), by > 1.") == "");
}

TEST_CASE("pick: in another aggregate, and in a program that is analysed once more", "[machine][pick]")
{
    const std::string facts = "o(\"x\", 1). o(\"y\", 2). o(\"z\", 9). s(3). s(1). s(2). s(4). s(5). s(6). s(7). s(8). s(9).\n",
                      text = ".decl o(y: symbol, w: number) input\n.decl s(n: number) input\n.decl a(n: number, y: symbol)\n.decl b(n: number, y: symbol)\n"
                             "a(n, y) :- s(n), _ = min z : { s(z), z >= n, _ = pick w by z : { o(y, w) } }.\nb(n, y) :- s(n), _ = pick w by n : { o(y, w) }.\n.output a\n.output b\n";
    Kept k(text + facts);
    REQUIRE(k.refused == 0);
    k.step(1);
    CHECK(k.rows("a").size() == 9);
    CHECK(k.rows("b") == k.rows("a"));
    auto p = sql::parse_datalog(text + facts, "t.dl");
    REQUIRE(p);
    auto once = ee::analyse(std::move(*p));
    REQUIRE(once);
    auto twice = ee::analyse(std::move(once->program));
    if (!twice) FAIL(twice.error().message());
    sql::DatalogEngine e(std::move(*twice));
    if (auto run = e.run(); !run) FAIL(run.error().message());
    for (const char* const rel: {"a", "b"}) {
        std::set<std::string> lines;
        for (auto l: e.lines(rel)) {
            std::ranges::replace(l, '\t', ' ');
            lines.insert(l);
        }
        CHECK(lines == k.rows(rel));
    }
}

TEST_CASE("pick: a number that goes and comes again within a step", "[machine][pick]")
{
    // The same is drawn for two rules. The first ceases to ask before the second begins to, and the rows come after both, by the order of the relations: what
    // was drawn before goes once.
    Kept k(".decl offer(y: symbol, w: number) input\n.decl a(s: number) input\n.decl b(s: number) input\n.decl won(s: number, y: symbol)\n.output won\n.decl of(y: symbol, w: number)\n"
           "won(s, y) :- a(s), _ = pick w by s : { of(y, w) }.\n");
    std::string chain = ".decl b0(s: number)\nb0(s) :- b(s).\n";
    for (int i = 1; i < 12; i++) chain += std::format(".decl b{0}(s: number)\nb{0}(s) :- b{1}(s), !b{1}(s + 100).\n", i, i - 1);
    k.give(chain);
    k.give("won(s, y) :- b11(s), _ = pick w by s : { of(y, w) }.\nof(y, w) :- offer(y, w), !b11(w).\noffer(\"x\", 2). a(1).\n");
    REQUIRE(k.refused == 0);
    k.step(1);
    CHECK(k.rows("won") == std::set<std::string>{"1 x"});
    k.step(2, "b(1). offer(\"y\", 1000000). ", "a(1). ");
    CHECK(k.rows("won") == std::set<std::string>{"1 y"});
    k.step(3, "a(1). ", "b(1). offer(\"y\", 1000000). ");
    CHECK(k.rows("won") == std::set<std::string>{"1 x"});
    k.step(4, "b(1). ", "a(1). ");
    CHECK(k.rows("won") == std::set<std::string>{"1 x"});
    k.step(5, "", "b(1). ");
    CHECK(k.rows("won").empty());
}

TEST_CASE("a question for what an aggregate chooses does not choose", "[machine][pick][demand]")
{
    // Of `min`, `max` and `pick`: what is asked for is there or it is not, and is not looked for among the rows that would do.
    Kept k(".decl s(x: number, y: number) input\n.decl lo(x: number, y: number) demand\n.decl hi(x: number, y: number) demand\n.decl by(x: number, y: number) demand\n.decl all(x: number, y: number)\n"
           "lo(x, y) :- s(x, _), _ = min v : { s(v, y), v > x - 5 }.\nhi(x, y) :- s(x, _), _ = max v : { s(v, y), v < x + 5 }.\n"
           ".decl least(v: number, y: number) demand\nleast(v, y) :- s(x, _), v = min z : { s(z, y), z >= x }.\n"
           // Names within that are names outside: of the number itself, and one that the rule has before.
           ".decl many(x: number, n: number) demand\nmany(x, n) :- s(x, _), n = count : { s(n, _), n >= x }.\n"
           ".decl turned(x: number, n: number) demand\nturned(x, n) :- s(x, _), count : { s(n, _), n >= x } = n.\n"
           ".decl two(x: number, n: number) demand\ntwo(x, n) :- s(x, _), n = count : { s(z, _), z >= x }, m = count : { s(n, _) }, m > 0.\n"
           "by(x, y) :- s(x, _), _ = pick w by x : { s(w, y) }.\nall(x, y) :- s(x, _), _ = pick w by x : { s(w, y) }.\n.output all\ns(1, 5). s(2, 6). s(3, 7).\n");
    REQUIRE(k.refused == 0);
    k.step(1);
    const auto ask = [&](const char* rel, int64_t x, int64_t y) {
        size_t n = 0;
        const std::optional<Word> cells[] = {flow::word_of_int(x), flow::word_of_int(y)};
        const auto st = k.m.ask(size_t(k.m.declared().find_rel(rel)), cells, [&](auto row) {
            CHECK(flow::int_of_word(row[1]) == y);
            n++;
        });
        if (!st) FAIL(st.error().message());
        return n;
    };
    for (int64_t x = 1; x <= 3; x++) {
        for (int64_t y = 5; y <= 7; y++) {
            CAPTURE(x, y);
            CHECK(ask("lo", x, y) == (y == 5));
            CHECK(ask("hi", x, y) == (y == 7));
            CHECK(ask("least", x, y) == (y == x + 4));          // the least itself is asked for
            CHECK(ask("many", x, y - 4) == (y - 4 == 4 - x));
            CHECK(ask("turned", x, y - 4) == (y - 4 == 4 - x));
            CHECK(ask("two", x, y - 4) == (y - 4 == 4 - x));
            CHECK(ask("by", x, y) == k.rows("all").count(std::format("{} {}", x, y)));
        }
    }
}

TEST_CASE("what an aggregate chooses is not passed down, and all else is", "[machine][pick][demand]")
{
    Kept k(".decl s(x: number, y: number) input\n.decl far(x: number, y: number) demand\n.decl made(x: number, y: number) demand\n.decl twice(x: number, y: number) demand\n.decl next(z: number, y: number) demand\n"
           // By an expression over what is chosen; by what a condition within gives; `x`, which is within as well, and `z`, which a condition outside gives, are passed.
           "far(x, y + 1) :- s(x, _), _ = min v : { s(v, y) }.\n"
           "made(x, y) :- s(x, _), _ = min v : { s(v, q), y = q * 2 }.\n"
           "twice(x, y) :- s(x, _), _ = min v : { s(v, y), v >= x }.\n"
           "next(z, y) :- s(x, _), z = x + 1, _ = min v : { s(v, y), v < z }.\n"
           ".decl over(x: number, y: number) demand\nover(x, y) :- s(x, _), x > count : { s(v, _), v < x }, _ = min v : { s(v, y) }.\n"
           ".decl q(x: number, y: number) input\n.decl w(n: symbol, x: number, y: number)\n.output w\n"
           "w(\"far\", x, y) :- q(x, y), far(x, y).\nw(\"made\", x, y) :- q(x, y), made(x, y).\nw(\"twice\", x, y) :- q(x, y), twice(x, y).\nw(\"next\", x, y) :- q(x, y), next(x, y).\nw(\"over\", x, y) :- q(x, y), over(x, y).\n"
           "s(1, 5). s(2, 6). s(3, 7). s(4, 8).\n");
    INFO(k.last);
    REQUIRE(k.refused == 0);
    std::string all;
    for (int x = 1; x < 6; x++) for (int y = 1; y < 20; y++) all += std::format("q({}, {}). ", x, y);
    k.step(1, all);
    CHECK(k.rows("w") == std::set<std::string>{"far 1 6", "far 2 6", "far 3 6", "far 4 6", "made 1 10", "made 2 10", "made 3 10", "made 4 10",
                                               "twice 1 5", "twice 2 6", "twice 3 7", "twice 4 8", "next 2 5", "next 3 5", "next 4 5", "next 5 5", "over 1 5", "over 2 5", "over 3 5", "over 4 5"});
    // Rows are made for what was asked for, and for no other `x`.
    k.step(2, "q(3, 7). ", all);
    CHECK(k.rows("twice") == std::set<std::string>{"3 7"});
    CHECK(k.rows("next") == std::set<std::string>{"3 5"});
    CHECK(k.rows("over") == std::set<std::string>{"3 5"});
}

TEST_CASE("pick: in a later phase nothing takes its turn twice", "[machine][pick]")
{
    // The groups are of the phase that asks. Were they of the first, what this phase has done already would be done again for each group that comes.
    const auto turns = [](const std::string& phase) {
        Kept k(".decl offer(q: number, y: number, w: number) input\n.decl busy(y: number) input\n.decl ask(q: number) input\n.phase one\n.phase two\n"
               ".decl taken(y: number)\n.decl won(q: number, y: number)\n.phase " + phase + "\ntaken(y) :- busy(y).\n"
               "won(q, y) :- ask(q), taken(_), _ = pick w by 1 : { offer(q, y, w), !taken(y) }.\n.output won\n");
        REQUIRE(k.refused == 0);
        k.step(1, "offer(1, 5, 1). offer(1, 6, 1). offer(2, 5, 3). busy(5).");
        k.step(2, "ask(1). busy(7).");
        CHECK(k.rows("won") == std::set<std::string>{"1 6"});
        const uint64_t first = k.m.circuit().stats().relations;
        k.step(3, "ask(2). offer(2, 8, 1). busy(9).", "busy(5).");
        CHECK(k.rows("won").size() == 2);
        return std::pair{first, k.m.circuit().stats().relations};
    };
    const auto one = turns("one"), two = turns("two");
    CHECK(one.first > 0);
    CHECK(one == two);
}
