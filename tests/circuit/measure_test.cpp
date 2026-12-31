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

// The library's measure, code and learn (docs/deem-measure-design.md, 5).

#include "kept.hpp"

#include <memoria/ee/chance.hpp>
#include <memoria/ee/path.hpp>

#include <cmath>

namespace {

int64_t bits(int64_t w, int64_t s) { return ee::code_length(w, s).value(); }

// The change from one set of facts to another, as texts.
struct Change {
    std::string in, out;
    Change(const std::set<std::string>& was, const std::set<std::string>& is)
    {
        for (const auto& f: is) if (!was.contains(f)) in += f + ". ";
        for (const auto& f: was) if (!is.contains(f)) out += f + ". ";
    }
};

}

TEST_CASE("the library: measure.Tally and measure.Counts (M1)", "[machine][components][library][measure]")
{
    size_t rows = 0, gone = 0;
    for (const uint64_t seed: seeds(100)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        const bool tally = dice(2);
        Kept k(std::string(".use measure\n.decl come(k: number, x: number, i: number, w: number) event\n.decl of(k: number, x: number, w: number) input\n") +
               (tally ? ".init t = measure.Tally<number, number, number>(come)\n.init m = measure.Counts<number, number>(t.of)\n" : ".init m = measure.Counts<number, number>(of)\n") +
               ".decl costs(k: number, x: number, b: number)\n.decl from(k: number, x: number)\nfrom(k, x) :- " + (tally ? "t.of" : "of") + "(k, x, _).\ncosts(k, x, b) :- from(k, x), m.cost(k, x, b).\n.output costs\n.output m.entropy\n.output m.kinds\n");
        INFO(k.last);
        REQUIRE(k.refused == 0);
        std::map<int, std::map<int, int64_t>> is;
        std::string log;
        for (int64_t step = 1; step < 20; step++) {
            std::string in, out;
            for (size_t n = dice(5); n-- > 0;) {
                const int key = int(dice(3)), x = int(dice(4));
                const int64_t w = 1 + int64_t(dice.rnd() >> (32 + dice(32)));
                if (tally) {
                    in += std::format("come({}, {}, {}, {}). ", key, x, n, w);
                    is[key][x] += w;
                    if (dice(4) == 0) {                         // alike in all but its name
                        in += std::format("come({}, {}, {}, {}). ", key, x, n + 10, w);
                        is[key][x] += w;
                    }
                }
                else {
                    auto& of = is[key];
                    if (const auto was = of.find(x); was != of.end()) {
                        if (in.contains(std::format("of({}, {}, {}). ", key, x, was->second))) continue;
                        out += std::format("of({}, {}, {}). ", key, x, was->second);
                        of.erase(was);
                        gone++;
                        if (dice(2)) {
                            if (of.empty()) is.erase(key);
                            continue;
                        }
                    }
                    if (out.contains(std::format("of({}, {}, {}). ", key, x, w))) {
                        if (of.empty()) is.erase(key);
                        continue;
                    }
                    of[x] = w;
                    in += std::format("of({}, {}, {}). ", key, x, w);
                }
            }
            log += std::format("@{} +{} -{}\n", step, in, out);
            INFO(log);
            k.step(step, in, out);
            while (k.m.waiting()) k.step(step);
            if (tally) k.step(step);                            // what is derived rests on the states as the step began
            std::set<std::string> total, kinds, cost;
            const auto entropy = k.rows("m.entropy");
            REQUIRE(entropy.size() == is.size());
            for (const auto& [key, of]: is) {
                int64_t s = 0;
                for (const auto& [x, w]: of) s += w;
                total.insert(std::format("{} {}", key, s));
                kinds.insert(std::format("{} {}", key, of.size()));
                long double h = 0;
                for (const auto& [x, w]: of) {
                    cost.insert(std::format("{} {} {}", key, x, bits(w, s)));
                    h += (long double)w / (long double)s * std::log2((long double)s / (long double)w) * 65536;
                }
                const auto at = std::ranges::find_if(entropy, [&](const std::string& e) { return e.starts_with(std::format("{} ", key)); });
                REQUIRE(at != entropy.end());
                CAPTURE(*at, double(h));
                REQUIRE(std::abs((long double)std::stoll(at->substr(at->find(' ') + 1)) - h) < 4);
                rows += of.size();
            }
            REQUIRE(k.rows("m.total") == total);
            REQUIRE(k.rows("m.kinds") == kinds);
            REQUIRE(k.rows("costs") == cost);
        }
    }
    CHECK(rows > 5000);
    CHECK(gone > 500);
}

TEST_CASE("the library: measure.Places (M1, M2)", "[machine][components][library][measure]")
{
    std::map<int64_t, size_t> levels;
    for (const uint64_t seed: seeds(100)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(".use measure\n.decl of(p: path, x: number, w: number) input\n.decl asked(p: path, x: number) input\n.init m = measure.Places<number>(of, asked)\n.output m.cost\n");
        INFO(k.last);
        REQUIRE(k.refused == 0);
        constexpr int KINDS = 6;                                // and the last is never seen
        const size_t deep = dice(8) ? 4 : 63;
        const auto place = [&] {
            std::string s;
            for (size_t n = dice(deep + 1); n-- > 0;) s += char('0' + (deep == 63 ? s.size() % 2 : dice(2)));
            return s;
        };
        std::map<std::pair<std::string, int>, int64_t> of;
        std::set<std::string> asked, facts;
        for (int64_t step = 1; step < 8; step++) {
            for (size_t n = dice(6); n-- > 0;) {
                const std::pair at{place(), int(dice(KINDS - 1))};
                if (!of.erase(at) || dice(2)) of[at] = 1 + int64_t(dice(dice(3) ? 5 : 100'000));
            }
            if (dice(2)) asked.insert(place());
            if (dice(3) == 0 && !asked.empty()) asked.erase(asked.begin());
            std::set<std::string> now;
            const auto cell = [](const std::string& p) { return std::to_string(ee::path_of(p).value()); };
            for (const auto& [at, w]: of) now.insert(std::format("of({}, {}, {})", cell(at.first), at.second, w));
            for (const auto& p: asked) for (int x = 0; x < KINDS; x++) now.insert(std::format("asked({}, {})", cell(p), x));
            const Change c(facts, now);
            facts = now;
            INFO(c.in << " gone " << c.out);
            k.step(step, c.in, c.out);
            std::map<std::string, std::map<int, int64_t>> all;
            for (const auto& [at, w]: of) for (size_t n = 0; n <= at.first.size(); n++) all[at.first.substr(0, n)][at.second] += w;
            const auto total = [&](const std::string& p) {
                int64_t s = 0;
                for (const auto& [x, w]: all[p]) s += w;
                return s;
            };
            std::set<std::string> level, cost, everywhere, totals, kinds;
            const auto shown = [](const std::string& p) { return std::to_string(flow::int_of_word(ee::path_of(p).value())); };
            for (const auto& [p, xs]: std::map(all)) {
                for (const auto& [x, w]: xs) everywhere.insert(std::format("{} {} {}", shown(p), x, w));
                totals.insert(std::format("{} {}", shown(p), total(p)));
                kinds.insert(std::format("{} {}", shown(p), xs.size()));
            }
            for (const auto& p: asked) {
                long double together = 0;
                bool fresh = false;
                for (int x = 0; x < KINDS; x++) {
                    int64_t b = 0, n = int64_t(p.size());
                    for (; n >= 0; n--) {
                        const std::string q = p.substr(0, size_t(n));
                        if (!all.contains(q)) continue;
                        const int64_t s = total(q), d = int64_t(all[q].size());
                        if (const auto w = all[q].find(x); w != all[q].end()) {
                            b += bits(w->second, s + d);
                            break;
                        }
                        b += bits(d, s + d);
                    }
                    level.insert(std::format("{} {} {}", shown(p), x, n));
                    cost.insert(std::format("{} {} {}", shown(p), x, b));
                    levels[n]++;
                    // That it is new is one thing to say, whatever it is.
                    if (n >= 0 || !fresh) together += std::exp2(-(long double)b / 65536);
                    fresh |= n < 0;
                }
                if (!all.empty()) REQUIRE(together <= 1 + 1e-12L);
            }
            REQUIRE(k.rows("m.all") == everywhere);
            REQUIRE(k.rows("m.total") == totals);
            REQUIRE(k.rows("m.kinds") == kinds);
            REQUIRE(k.rows("m.level") == level);
            REQUIRE(k.rows("m.cost") == cost);
        }
    }
    for (const int64_t n: {-1, 0, 1, 2, 3}) {
        CAPTURE(n);
        CHECK(levels[n] > 100);
    }
}

TEST_CASE("the library: code.Alike and code.Distance (M3)", "[machine][components][library][measure]")
{
    size_t near_ = 0, same = 0, far = 0;
    for (const uint64_t seed: seeds(100)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(".use code\n.decl has(x: number, f: number) input\n.decl asked(x: number) input\n.init a = code.Alike<number, number>(has, asked)\n.output a.near\n"
               ".decl alone(x: number, b: number) input\n.decl both(x: number, y: number, b: number) input\n.init d = code.Distance<number>(alone, both)\n.output d.ncd\n");
        INFO(k.last);
        REQUIRE(k.refused == 0);
        std::map<int, std::set<int>> has;
        std::set<int> asked;
        std::map<int, int64_t> alone;
        std::map<std::pair<int, int>, int64_t> both;
        std::set<std::string> facts;
        for (int64_t step = 1; step < 12; step++) {
            for (size_t n = dice(8); n-- > 0;) {
                auto& of = has[int(dice(6))];
                const int f = int(dice(5));
                if (!of.erase(f)) of.insert(f);
            }
            if (const int x = int(dice(6)); !asked.erase(x)) asked.insert(x);
            alone[int(dice(4))] = int64_t(dice(5)) * int64_t(dice(1000));
            both[{int(dice(4)), int(dice(4))}] = int64_t(dice(5000));
            std::set<std::string> now;
            for (const auto& [x, of]: has) for (const int f: of) now.insert(std::format("has({}, {})", x, f));
            for (const int x: asked) now.insert(std::format("asked({})", x));
            for (const auto& [x, b]: alone) now.insert(std::format("alone({}, {})", x, b));
            for (const auto& [p, b]: both) now.insert(std::format("both({}, {}, {})", p.first, p.second, b));
            const Change c(facts, now);
            facts = now;
            k.step(step, c.in, c.out);
            std::set<std::string> near, ncd;
            for (const int x: asked) {
                for (const auto& [y, of]: has) {
                    if (x == y) continue;
                    std::set<int> common;
                    std::ranges::set_intersection(has[x], of, std::inserter(common, common.end()));
                    if (common.empty()) continue;
                    const size_t p = 1000 * common.size() / (has[x].size() + of.size() - common.size());
                    near.insert(std::format("{} {} {}", x, y, p));
                    near_++;
                    same += p == 1000;
                }
            }
            for (const auto& [p, b]: both) {
                if (!alone.contains(p.first) || !alone.contains(p.second)) continue;
                const int64_t less = std::min(alone[p.first], alone[p.second]), most = std::max(alone[p.first], alone[p.second]);
                if (most == 0) continue;
                ncd.insert(std::format("{} {} {}", p.first, p.second, 1000 * (b - less) / most));
                far++;
            }
            REQUIRE(k.rows("a.near") == near);
            REQUIRE(k.rows("d.ncd") == ncd);
        }
    }
    CHECK(near_ > 3000);
    CHECK(same > 50);
    CHECK(far > 1000);
}

TEST_CASE("the library: learn.Worth and learn.Clash (M4, M6)", "[machine][components][library][measure]")
{
    size_t worth_ = 0, unshown_ = 0, clash_ = 0, neither = 0, two = 0;
    for (const uint64_t seed: seeds(100)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(".use learn\n.decl sees(c: number, a: number) input\n.decl outcome(c: number, y: symbol) input\n.decl says(r: number, y: symbol) input\n.decl price(r: number, b: number) input\n"
               ".decl covers(r: number, c: number)\ncovers(r, c) :- sees(c, r).\n.init w = learn.Worth<number, number, symbol>(covers, says, outcome, price)\n.init q = learn.Clash<number, number, symbol>(sees, outcome)\n"
               ".output w.worth\n.output w.unshown\n.output q.clash\n");
        INFO(k.last);
        REQUIRE(k.refused == 0);
        constexpr int RULES = 4;
        std::map<int, std::set<int>> sees;
        std::map<int, std::set<std::string>> outcome;
        std::map<int, std::pair<std::string, std::optional<int64_t>>> rules;
        std::set<std::string> facts;
        const int cases = 4 + int(dice(20));
        for (int64_t step = 1; step < 10; step++) {
            for (int n = 0; n < cases; n++) {
                if (step > 1 && dice(6)) continue;
                const int c = step == 1 ? n : int(dice(size_t(cases)));
                sees[c].clear();
                for (int a = 0; a < RULES; a++) if (dice(3) == 0) sees[c].insert(a);
                outcome[c].clear();
                if (dice(8)) outcome[c].insert(sees[c].contains(0) && dice(9) ? "yes" : dice(3) ? "no" : "yes");
                if (dice(12) == 0) outcome[c].insert("perhaps");
            }
            const int r = int(dice(RULES));
            rules[r] = {std::array{"yes", "no", "perhaps"}[dice(5) ? dice(2) : 2], dice(6) ? std::optional(int64_t(dice(6)) * 50'000) : std::nullopt};
            std::set<std::string> now;
            for (const auto& [c, as]: sees) for (const int a: as) now.insert(std::format("sees({}, {})", c, a));
            for (const auto& [c, ys]: outcome) for (const auto& y: ys) now.insert(std::format("outcome({}, \"{}\")", c, y));
            for (const auto& [r, is]: rules) {
                now.insert(std::format("says({}, \"{}\")", r, is.first));
                if (is.second) now.insert(std::format("price({}, {})", r, *is.second));
            }
            const Change ch(facts, now);
            facts = now;
            INFO("@" << step << " " << ch.in << " gone " << ch.out);
            k.step(step, ch.in, ch.out);
            std::set<std::string> tried, gain, worth, unshown, clash;
            int64_t n = 0;
            for (const auto& [c, ys]: outcome) {
                n += ys.size() == 1;
                two += ys.size() == 2;
            }
            const auto length = [](int64_t n, int64_t k) {
                if (n == 0) return int64_t{0};
                const int64_t b = (k ? k * bits(k, n) : 0) + (n - k ? (n - k) * bits(n - k, n) : 0) + bits(1, n) / 2 + 65536;
                // And what it stands for.
                const auto h = [&](int64_t w) { return w ? double(w) * std::log2(double(n) / double(w)) : 0.0; };
                REQUIRE(std::abs(double(b) / 65536 - (h(k) + h(n - k) + std::log2(double(n)) / 2 + 1)) < double(2 * n + 3) / 65536);
                return b;
            };
            for (const auto& [r, is]: rules) {
                int64_t q = 0, m = 0, right = 0;
                for (const auto& [c, ys]: outcome) {
                    if (ys.size() != 1) continue;
                    const bool yes = ys.contains(is.first);
                    q += yes;
                    m += sees[c].contains(r);
                    right += yes && sees[c].contains(r);
                }
                tried.insert(std::format("{} {} {}", r, m, right));
                if (!is.second) continue;
                const int64_t g = length(n, q) - length(m, right) - length(n - m, q - right) - *is.second;
                gain.insert(std::format("{} {}", r, g));
                const bool better = right * n > q * m;
                if (better) (g > 0 ? worth : unshown).insert(std::to_string(r));
                neither += !better;
            }
            for (const auto& [c, as]: sees) {
                for (const auto& [d, bs]: sees) {
                    const auto differs = [&] { return std::ranges::any_of(outcome[c], [&](const auto& y) { return std::ranges::any_of(outcome[d], [&](const auto& z) { return y != z; }); }); };
                    if (c != d && as == bs && differs()) clash.insert(std::format("{} {}", c, d));
                }
            }
            REQUIRE(k.rows("w.tried") == tried);
            REQUIRE(k.rows("w.gain") == gain);
            REQUIRE(k.rows("w.worth") == worth);
            REQUIRE(k.rows("w.unshown") == unshown);
            REQUIRE(k.rows("q.clash") == clash);
            worth_ += worth.size();
            unshown_ += unshown.size();
            clash_ += clash.size();
        }
    }
    CHECK(worth_ > 100);
    CHECK(unshown_ > 500);
    CHECK(neither > 500);
    CHECK(clash_ > 1000);
    CHECK(two > 300);
}

TEST_CASE("the library: learn.Worth at its bounds, learn.Clash of equal sums (M4, M6)", "[machine][components][library][measure]")
{
    Kept k(".use learn\n.decl covers(r: number, c: number) input\n.decl outcome(c: number, y: symbol) input\n.decl says(r: number, y: symbol) input\n.decl price(r: number, b: number) input\n"
           ".init w = learn.Worth<number, number, symbol>(covers, says, outcome, price)\n.decl has(c: number, a: number) input\n.init q = learn.Clash<number, number, symbol>(has, outcome)\n"
           ".output w.worth\n.output w.unshown\n.output q.clash\n"
           "covers(1, 1). covers(1, 2). covers(1, 3). says(1, \"yes\"). outcome(1, \"yes\"). outcome(2, \"yes\"). outcome(3, \"yes\"). outcome(4, \"no\"). outcome(5, \"no\").\n");
    REQUIRE(k.refused == 0);
    // At a price of all that it saves it saves nothing.
    k.step(1, "price(1, 0).");
    const auto gain = k.rows("w.gain");
    REQUIRE(gain.size() == 1);
    const std::string saves = gain.begin()->substr(2);
    CHECK(std::stoll(saves) > 0);
    CHECK(k.rows("w.worth") == std::set<std::string>{"1"});
    k.step(2, "price(1, " + saves + ").", "price(1, 0).");
    CHECK(k.rows("w.gain") == std::set<std::string>{"1 0"});
    CHECK(k.rows("w.worth").empty());
    CHECK(k.rows("w.unshown") == std::set<std::string>{"1"});
    k.step(3, std::format("price(1, {}).", std::stoll(saves) - 1), "price(1, " + saves + ").");
    CHECK(k.rows("w.worth") == std::set<std::string>{"1"});

    // Two pairs of attributes with one sum: found by a search over the pairs of 4,000 of them.
    const auto lot = [](int64_t a) {
        ee::Lot l;
        l.number(a);
        return l.of(1024).value();
    };
    REQUIRE(lot(68952) + lot(15954) == lot(7774) + lot(33074));
    k.step(4, "has(1, 68952). has(1, 15954). has(4, 7774). has(4, 33074).");
    CHECK(k.rows("q.clash") == std::set<std::string>{"2 5", "5 2", "3 5", "5 3"});      // of which nothing is known
    k.step(5, "has(5, 15954). has(5, 68952).");
    CHECK(k.rows("q.clash") == std::set<std::string>{"1 5", "5 1"});
}

TEST_CASE("the library: nothing is learnt from noise (M5)", "[machine][components][library][measure]")
{
    size_t noise = 0, found = 0, runs = 0;
    for (const uint64_t seed: seeds(100)) {
        Dice dice{std::mt19937_64(seed)};
        Kept k(".use learn\n.decl sees(c: number, a: number) input\n.decl outcome(c: number, y: symbol) input\n.decl says(r: number, y: symbol) input\n.decl price(r: number, b: number) input\n"
               ".decl covers(r: number, c: number)\ncovers(r, c) :- sees(c, r).\n.init w = learn.Worth<number, number, symbol>(covers, says, outcome, price)\n.output w.worth\n");
        REQUIRE(k.refused == 0);
        constexpr int RULES = 8;                                // so 3 bits each to say which
        std::string facts;
        for (int r = 0; r < RULES; r++) facts += std::format("says({}, \"yes\"). price({}, {}). ", r, r, bits(1, RULES));
        for (int c = 0; c < 60; c++) {
            bool first = false;
            for (int a = 0; a < RULES; a++) {
                if (dice(3)) continue;
                facts += std::format("sees({}, {}). ", c, a);
                first |= a == 0;
            }
            // Half of the runs: the first attribute brings it, nine times of ten.
            const bool yes = seed % 2 && first ? dice(10) != 0 : dice(4) == 0;
            facts += std::format("outcome({}, \"{}\"). ", c, yes ? "yes" : "no");
        }
        k.step(1, facts);
        const auto worth = k.rows("w.worth");
        found += seed % 2 && worth.contains("0");
        for (const auto& r: worth) noise += !(seed % 2) || r != "0";
        runs++;
    }
    CAPTURE(noise, found, runs);
    CHECK(found * 20 >= runs / 2 * 19);
    CHECK(noise * 100 <= runs * 8);                             // of the rules there are, less than one in a hundred
}
