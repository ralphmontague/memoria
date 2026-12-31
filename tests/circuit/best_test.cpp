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

// The least and the greatest in a recursion (docs/deem-circles-design.md, 3): against an evaluation over sets, and what it costs.

#include "kept.hpp"
#include "seeds.hpp"

#include <memoria/ee/analysis.hpp>

#include <functional>

namespace {

constexpr int PLACES = 6;

// The rules below, evaluated from nothing: what is had at the least number first, as often as it takes.
struct Roads {
    std::map<std::tuple<int, int, int>, int> roads;     // how often there
    std::set<int> from, near;
    std::set<size_t> gone;                              // rules that are not there
    std::map<int, int> dist, seen, back;                // the number; of `seen` the least that it is had with
    std::set<std::string> left_out;

    void made(bool most)
    {
        const int sign = most ? -1 : 1;                 // numbers with the sign that makes the best one the least
        dist.clear(), seen.clear(), back.clear(), left_out.clear();
        std::set<std::tuple<int, char, int>> todo;      // number, which, place
        const auto better = [&](std::map<int, int>& of, int place, int number, char which) {
            const auto it = of.find(place);
            if (it != of.end() && it->second <= number) return;
            if (it != of.end()) todo.erase({it->second, which, place});
            of[place] = number;
            todo.insert({number, which, place});
        };
        const auto is = [&](size_t rule) { return !gone.contains(rule); };
        for (const int p: from) {
            if (is(0)) better(dist, p, 0, 'd');
        }
        while (!todo.empty()) {
            const auto [number, which, p] = *todo.begin();
            todo.erase(todo.begin());
            const auto give = [&](std::map<int, int>& of, const char* name, int place, int n, char w) {
                if (n < number) left_out.insert(std::format("{} {} {}", name, place, sign * n));
                else better(of, place, n, w);
            };
            if (which == 'd') {
                for (const auto& [r, times]: roads) {
                    if (is(1) && std::get<0>(r) == p) give(dist, "dist", std::get<1>(r), number + sign * std::get<2>(r), 'd');
                }
                if (is(2)) better(seen, p, number, 's');
                if (is(4) && near.contains(p)) give(back, "back", p, number + 1, 'b');
            }
            else if (which == 's') {
                if (is(3) && near.contains(p)) give(dist, "dist", (p + 1) % PLACES, 3, 'd');
            }
            else if (is(5) && number % 2 == 0) give(dist, "dist", (p + 2) % PLACES, number, 'd');
        }
        for (auto* const of: {&dist, &back}) {
            for (auto& [p, n]: *of) n *= sign;
        }
    }
    static std::set<std::string> rows(const std::map<int, int>& of)
    {
        std::set<std::string> out;
        for (const auto& [p, n]: of) out.insert(std::format("{} {}", p, n));
        return out;
    }
};

std::vector<std::string> rules_of(bool most)
{
    return {"dist(p, 0) :- from(p).", "dist(q, d + w) :- dist(p, d), road(p, q, w).", "seen(p) :- dist(p, _).", std::format("dist(q, {}) :- seen(p), near(p), at(p, q).", most ? "-3" : "3"),
            std::format("back(p, {}) :- dist(p, d), near(p).", most ? "d - 1" : "d + 1"), "dist((p + 2) % 6, d) :- back(p, d), d % 2 = 0."};
}

std::string text_of(bool most)
{
    const std::string best = most ? "greatest" : "least";
    std::string rules;
    for (const auto& r: rules_of(most)) rules += r + "\n";
    return ".phase one\n.phase two\n.phase one\n.decl road(p: number, q: number, w: number) state\n.decl from(p: number) state\n.decl near(p: number) state\n.decl at(p: number, q: number) input\n"
           ".decl dist(p: number, d: number) " + best + " d\n.decl seen(p: number)\n.decl back(p: number, d: number) " + best + " d\n" + rules +
           ".decl no(r: symbol, p: number, d: number, why: symbol) action\nno(\"dist\", p, d, w) :- sys_refused(fact dist(p, d), w).\nno(\"back\", p, d, w) :- sys_refused(fact back(p, d), w).\n.decl more(r: symbol)\n.output more\n"
           ".decl sure(r: symbol, p: number) action\nsure(\"dist\", p) :- now(_), dist(p, _).\nsure(\"seen\", p) :- now(_), seen(p).\n.phase two\nmore(r) :- sys_unfinished(_, r, _).\n" + [] {
               std::string s;
               for (int p = 0; p < PLACES; p++) s += std::format("at({}, {}). ", p, (p + 1) % PLACES);
               return s;
           }();
}

}

TEST_CASE("the least and the greatest in a recursion are those of an evaluation from nothing (L1, L3)", "[machine][best]")
{
    size_t rows = 0, left = 0, moved = 0, cut = 0;
    for (const uint64_t seed: seeds(60)) {
        std::mt19937_64 rnd(seed);
        const auto dice = [&](size_t n) { return int(rnd() % n); };
        const bool most = seed % 2, budget = seed % 3 == 0;
        Kept k(text_of(most) + (budget ? ".budget dist 3\n" : ""));
        INFO(k.last);
        REQUIRE(k.refused == 0);
        Roads w;
        std::string log = std::format("seed {}\n", seed);
        std::set<std::string> were, left_before;
        for (int64_t at = 1; at <= 40; at++) {
            log += std::format("@{}\n", at);
            const auto give = [&](const std::string& fact, bool is) {
                log += (is ? "  - " : "  ") + fact + "\n";
                k.give(fact, is ? -1 : 1);
            };
            for (int n = at == 1 ? 8 : dice(4); n-- > 0;) {
                if (const int what = dice(10); what < 8) {
                    // Few that would make it better: they are left out, and leave little to look at.
                    const int p = dice(PLACES), q = dice(PLACES), by = dice(12) == 0 ? -1 - dice(2) : dice(4);
                    const std::tuple road{p, q, most ? -by : by};
                    const bool is = w.roads.contains(road);
                    give(std::format("road({}, {}, {}).", p, q, std::get<2>(road)), is);
                    is ? (void)w.roads.erase(road) : (void)(w.roads[road] = 1);
                }
                else {
                    std::set<int>& of = what == 8 ? w.from : w.near;
                    const int p = dice(PLACES);
                    const bool is = of.contains(p);
                    give(std::format("{}({}).", what == 8 ? "from" : "near", p), is);
                    is ? (void)of.erase(p) : (void)of.insert(p);
                }
            }
            if (dice(4) == 0) {
                const size_t rule = size_t(dice(6));
                const bool is = !w.gone.contains(rule);
                const std::string text = ".phase one\n" + rules_of(most)[rule];
                log += (is ? "  - " : "  + ") + text + "\n";
                k.give(text, is ? -1 : 1);
                is ? (void)w.gone.insert(rule) : (void)w.gone.erase(rule);
            }
            w.made(most);
            INFO(log);
            k.step(at);
            for (int rest = 0; budget && !k.rows("more").empty(); rest++) {
                // Nothing is certain till it is done.
                REQUIRE(rest < 200);
                REQUIRE(k.rows("sure").empty());
                k.step(at);
                cut++;
            }
            const auto dist = k.rows("dist");
            REQUIRE(dist == Roads::rows(w.dist));
            REQUIRE(k.rows("back") == Roads::rows(w.back));
            std::set<std::string> seen;
            for (const auto& [p, n]: w.seen) seen.insert(std::to_string(p));
            REQUIRE(k.rows("seen") == seen);
            REQUIRE(k.rows("sure").size() == dist.size() + seen.size());
            rows += dist.size();
            for (const auto& r: dist) moved += !were.contains(r);
            were = dist;
            left += w.left_out.size();
            if (!budget) {
                // The events are of the step after it.
                k.step(at);
                std::set<std::string> told;
                for (const auto& r: k.rows("no")) told.insert(r.substr(0, r.find(" it is better")));
                REQUIRE(std::ranges::includes(w.left_out, told));
                for (const auto& r: w.left_out) REQUIRE((told.contains(r) || left_before.contains(r)));
                left_before = w.left_out;
            }
        }
    }
    INFO(rows << " " << left << " " << moved << " " << cut);
    if (seeds(60).size() >= 60) CHECK((rows > 4000 && left > 300 && moved > 500 && cut > 150));
}

TEST_CASE("what would be better than what it rests on is left out and told, once", "[machine][best]")
{
    Kept k(text_of(false));
    const std::string why = "it is better than what it rests on: no step may make better what is kept as the least or the greatest";
    const auto told = [&](int64_t at) {
        k.step(at);
        std::set<std::string> before = k.rows("no");
        k.step(at);
        CHECK(before.empty());
        return k.rows("no");
    };
    k.give("from(0). road(0, 1, 5). road(1, 2, -2).");
    CHECK(told(1) == std::set<std::string>{"dist 2 3 " + why});
    CHECK(k.rows("dist") == std::set<std::string>{"0 0", "1 5"});
    CHECK(told(2).empty());
    // One that leads there as well is taken; that the first is there still is not told again.
    k.give("road(0, 2, 9).");
    CHECK(told(3).empty());
    CHECK(k.rows("dist") == std::set<std::string>{"0 0", "1 5", "2 9"});
    k.give("road(1, 2, -2).", -1);
    CHECK(told(4).empty());
    // Two bounds of what is counted.
    k.give("road(0, 3, 70368744177663). road(0, 4, 70368744177664). road(0, 4, -70368744177664).");
    CHECK(told(5) == std::set<std::string>{"dist 4 70368744177664 its number is out of bounds: what is kept as the least or the greatest is less than 70368744177664 either way",
                                           "dist 4 -70368744177664 its number is out of bounds: what is kept as the least or the greatest is less than 70368744177664 either way"});
    CHECK(k.rows("dist").contains("3 70368744177663"));
}

TEST_CASE("steps that do not change the number", "[machine][best]")
{
    // A chain of free roads: as long as the count of steps goes, and one more.
    constexpr int MOST = 65'535;
    Kept k(".decl road(p: number, q: number) state\n.decl from(p: number, d: number) state\n.decl dist(p: number, d: number) least d\ndist(p, d) :- from(p, d).\n"
           "dist(q, d) :- dist(p, d), road(p, q).\n.decl no(p: number, d: number, why: symbol) action\nno(p, d, w) :- sys_refused(fact dist(p, d), w).\n");
    std::string roads;
    for (int p = 0; p < MOST + 2; p++) roads += std::format("road({}, {}).\n", p, p + 1);
    k.give(roads);
    k.give("from(0, 7).");
    k.step(1);
    CHECK(k.rows("dist").size() == MOST + 1);
    k.step(1);
    CHECK(k.rows("no") == std::set<std::string>{std::format("{} 7 it is more than 65535 steps away from where its number was reached", MOST + 1)});
    // From a nearer place it is less than that. What is had already keeps its count, as in any recursion, until it is had in no other way.
    k.give("from(10, 7).");
    k.step(2);
    CHECK(k.rows("dist").size() == MOST + 1);
    k.give("from(0, 7).", -1);
    k.step(3);
    CHECK(k.rows("dist").size() == MOST - 9);
}

TEST_CASE("what cannot be kept as the least, and what is said of it", "[machine][best]")
{
    const auto declared = [](const std::string& text) {
        const auto p = sql::parse_datalog(text, "t.dl");
        if (!p) return std::string(p.error().message());
        Machine m;
        const auto st = m.declare(*p);
        return st ? "taken" : std::string(st.error().message());
    };
    CHECK(declared(".decl d(p: number, d: number) least d") == "taken");
    CHECK(declared(".decl d(p: number, d: number) greatest d output") == "taken");
    CHECK(declared(".decl d(d: number) least d") == "taken");
    CHECK(declared(".decl d(p: number, d: number) least") == "t.dl:1:7: relation 'd': `least` names a column, `least d`");
    CHECK(declared(".decl d(p: number, d: number) least x") == "t.dl:1:37: least: relation 'd' has no attribute x");
    CHECK(declared(".decl d(p: number, d: number) greatest p") == "t.dl:1:40: greatest: attribute p of relation 'd' has to be the last one");
    CHECK(declared(".decl d(p: number, d: float) least d") == "t.dl:1:7: least: attribute d of relation 'd' has to be a number");
    CHECK(declared(".decl d(p: number, d: number) least d greatest d") == "t.dl:1:39: relation 'd' keeps the least already");
    CHECK(declared(".decl d(p: number, d: number) state least d") == "t.dl:1:7: 'd' keeps the least and is a state: only of what rules derive can it be kept. A relation derived from this one can");
    CHECK(declared(".decl d(p: number, d: number) input greatest d") == "t.dl:1:7: 'd' keeps the greatest and is an input: only of what rules derive can it be kept. A relation derived from this one can");
    CHECK(declared(".decl d(p: number, d: number) least d demand") == "t.dl:1:7: 'd' keeps the least and is on demand: a relation cannot be both");
    CHECK(declared(".decl d(p: number, d: number) least d circular") == "t.dl:1:7: 'd' keeps the least and is circular: a relation cannot be both");
    CHECK(declared(".decl d(p: number, d: number) least d key p") == "t.dl:1:7: 'd' keeps the least and has a key: a relation cannot be both");
    auto run = sql::parse_datalog(".decl d(p: number, d: number) least d\n.output d\nd(1, 1).", "t.dl");
    REQUIRE(run);
    const auto st = ee::analyse(std::move(*run));
    REQUIRE_FALSE(st);
    CHECK(st.error().message() == "t.dl:1:7: 'd' keeps the least: it needs steps, and this is a run");

    const auto refused = [](const std::string& text) {
        Kept k(".decl m(x: number, y: number) state\n.decl open(x: number) state open\n.decl a(x: number, d: number) least d\n.decl b(x: number, d: number) greatest d\n.decl p(x: number)\n");
        k.give(text);
        return k.last;
    };
    CHECK(refused("a(y, d) :- b(x, d), m(x, y). b(y, d) :- a(x, d), m(x, y).") == "t.dl:1:30: with this rule 'a', which keeps the least, and 'b', which keeps the greatest, rest on each other: "
                                                                                  "on a circle all that keep one of them keep the same");
    CHECK(refused("a(x, 1) :- open(x).") == "t.dl:1:1: 'open' is an open state, and the least of what is certain is not certainly the least. Decide first: wish for a state by it, and read that");
    CHECK(refused("b(x, 1) :- p(x). p(x) :- open(x).").ends_with("'p' rests on an open state, and the greatest of what is certain is not certainly the greatest. Decide first: wish for a state by it, and read that"));
    CHECK(refused("a(x, 1) :- gap open(x). b(x, 1) :- a(x, _). a(x, d) :- a(y, d), m(x, y). p(x) :- a(x, 1).").empty());
    CHECK(refused("a(x, n) :- m(x, _), n = count : { a(_, _) }.").contains("the rule closes a circle through an aggregate:"));
    CHECK(refused("a(x, 1) :- m(x, _), !a(x, 0).").contains("the rule closes a circle through a negation:"));
}

TEST_CASE("a way that is no better costs what a row costs, however many there are (L2)", "[machine][best]")
{
    std::map<int, uint64_t> work, lost;
    for (const int size: {100, 2000}) {
        Kept k(".decl road(p: number, q: number, w: number) state\n.decl from(p: number) state\n.decl dist(p: number, d: number) least d\ndist(p, 0) :- from(p).\n"
               "dist(q, d + w) :- dist(p, d), road(p, q, w).\n");
        std::string roads = "from(0). ";
        for (int p = 1; p <= size; p++) roads += std::format("road(0, {0}, {0}). road({0}, 100000, 5). road(100000, {1}, 1).\n", p, 200000 + p);
        k.give(roads);
        k.step(1);
        const auto cost = [&](const std::string& fact, int weight, int64_t at) {
            k.give(fact, weight);
            k.step(at);
            return k.m.circuit().stats().rows;
        };
        // To the place where all roads meet, and from which as many lead on.
        work[size] = cost("road(1, 100000, 77).", 1, 2) + cost("road(1, 100000, 77).", -1, 3) + cost(std::format("road({}, 100000, 5).", size), -1, 4);
        CHECK(k.rows("dist").contains("100000 6"));
        // A leaf's only road, and its next best.
        cost("road(0, 200001, 50).", 1, 5);
        lost[size] = cost("road(100000, 200001, 1).", -1, 6);
        CHECK(k.rows("dist").contains("200001 50"));
    }
    CHECK(work[2000] <= work[100] + 10);
    CHECK(lost[2000] <= lost[100] + 10);
}

TEST_CASE("a rule that a machine of a type has more of joins the type's recursion", "[machine][best]")
{
    for (const std::string best: {"least", "greatest"}) {
        INFO(best);
        const std::string d = best == "least" ? "d + w" : "d - w";
        auto of = std::make_unique<Machine>();
        const auto p = sql::parse_datalog(".decl road(p: number, q: number, w: number) state\n.decl over(p: number, q: number) state\n.decl dist(p: number, d: number) " + best + " d\n"
                                          ".decl at(p: number)\ndist(0, 0).\ndist(q, " + d + ") :- dist(p, d), road(p, q, w).\nat(p) :- dist(p, _).\n", "t.dl");
        REQUIRE(p);
        REQUIRE(of->declare(*p));
        for (const auto& r: p->rules) REQUIRE(of->add(r, "t.dl"));
        const auto type = circuit::MachineType::make(std::move(of));
        REQUIRE(type);
        Kept k("");
        k.own = std::make_unique<Machine>(*type);
        const auto tell = [&](const std::string& text, int weight = 1) {
            const auto more = sql::parse_datalog(text, "u.dl", &k.own->declared());
            REQUIRE(more);
            for (const auto& r: more->rules) {
                if (weight > 0) REQUIRE(k.own->add(r, "u.dl"));
                else REQUIRE(k.own->remove(r, "u.dl"));
            }
        };
        const auto rows = [&](const char* of_rel) {
            std::set<std::pair<int64_t, int64_t>> out;
            k.own->rows(size_t(k.own->declared().find_rel(of_rel)), [&](auto row) { out.emplace(flow::int_of_word(row[0]), row.size() > 1 ? flow::int_of_word(row[1]) : 0); });
            return out;
        };
        const int64_t s = best == "least" ? 1 : -1;
        using Rows = std::set<std::pair<int64_t, int64_t>>;
        tell("road(0, 1, 4). road(1, 2, 3). road(0, 2, 9). over(2, 3). over(3, 1).");
        REQUIRE(k.own->step(1));
        CHECK(rows("dist") == Rows{{0, 0}, {1, 4 * s}, {2, 7 * s}});
        // Its number does not change on the way: a step as in any recursion, in a group whose levels are numbers.
        tell("dist(q, d) :- at(p), dist(p, d), over(p, q).");
        REQUIRE(k.own->step(2));
        CHECK(rows("dist") == Rows{{0, 0}, {1, 4 * s}, {2, 7 * s}, {3, 7 * s}});
        tell("road(1, 2, 3).", -1);
        REQUIRE(k.own->step(3));
        CHECK(rows("dist") == Rows{{0, 0}, {1, 4 * s}, {2, 9 * s}, {3, 9 * s}});
        CHECK(rows("at").size() == 4);
        tell("dist(q, d) :- at(p), dist(p, d), over(p, q).", -1);
        REQUIRE(k.own->step(4));
        CHECK(rows("dist") == Rows{{0, 0}, {1, 4 * s}, {2, 9 * s}});
        // In another machine one that reads what the type's recursion reads already: the type's group stays, with one rule more.
        k.own = std::make_unique<Machine>(*type);
        tell("road(0, 1, 4). road(0, 2, 9). over(2, 3). over(3, 1).");
        tell("dist(q, d) :- dist(p, d), over(p, q).");
        REQUIRE(k.own->step(1));
        CHECK(rows("dist") == Rows{{0, 0}, {1, 4 * s}, {2, 9 * s}, {3, 9 * s}});
        tell("road(1, 2, 3).");
        REQUIRE(k.own->step(2));
        CHECK(rows("dist") == Rows{{0, 0}, {1, 4 * s}, {2, 7 * s}, {3, 7 * s}});
        tell("road(0, 1, 4).", -1);
        REQUIRE(k.own->step(3));
        CHECK(rows("dist") == Rows{{0, 0}, {2, 9 * s}, {3, 9 * s}, {1, 9 * s}});
    }
}

TEST_CASE("the least is kept without a recursion, before it and after it, and of rows from outside too", "[machine][best]")
{
    Kept k(".decl road(p: number, q: number, w: number) state\n.decl from(p: number, d: number) state\n.decl dist(p: number, d: number) least d\n.decl near(p: number)\n.output near\n"
           "dist(p, d) :- from(p, d).\nnear(p) :- dist(p, d), d < 5.\n");
    using Rows = std::set<std::string>;
    k.step(1, "from(1, 7). from(1, 3). from(2, 6). road(1, 2, 1). road(2, 1, 1).");
    CHECK(k.rows("dist") == Rows{"1 3", "2 6"});
    k.give("dist(q, d + w) :- dist(p, d), road(p, q, w).");
    k.step(2);
    CHECK(k.rows("dist") == Rows{"1 3", "2 4"});
    CHECK(k.rows("near") == Rows{"1", "2"});
    k.give("dist(q, d + w) :- dist(p, d), road(p, q, w).", -1);
    k.step(3);
    CHECK(k.rows("dist") == Rows{"1 3", "2 6"});
    k.step(4, "from(2, 4). from(2, 9).", "from(1, 3).");
    CHECK(k.rows("dist") == Rows{"1 7", "2 4"});
    CHECK(k.rows("near") == Rows{"2"});
    const auto outside = [&](int64_t p, int64_t d, int weight) {
        const Word row[] = {flow::word_of_int(p), flow::word_of_int(d)};
        REQUIRE(k.m.change(size_t(k.m.declared().find_rel("dist")), row, weight));
    };
    outside(1, 5, 1);
    outside(1, 6, 1);
    outside(2, 8, 1);
    k.step(5);
    CHECK(k.rows("dist") == Rows{"1 5", "2 4"});
    k.give("dist(q, d + w) :- dist(p, d), road(p, q, w).");
    outside(1, 5, -1);
    outside(3, 1, 1);
    k.step(6);
    CHECK(k.rows("dist") == Rows{"1 5", "2 4", "3 1"});
    outside(1, 6, -1);
    k.step(7, "", "from(2, 4).");
    CHECK(k.rows("dist") == Rows{"1 7", "2 6", "3 1"});
}

TEST_CASE("steps of a relation without a number, in the recursion of one that has it", "[machine][best]")
{
    constexpr int MOST = 65'535;
    Kept k(".decl road(p: number, q: number) state\n.decl dist(p: number, d: number) least d\n.decl at(p: number)\ndist(0, 5).\nat(p) :- dist(p, _).\nat(q) :- at(p), road(p, q).\n"
           "dist(p, 5) :- at(p), p = 3.\n.decl no(p: number, why: symbol) action\nno(p, w) :- sys_refused(fact at(p), w).\n");
    REQUIRE(k.refused == 0);
    std::string roads;
    for (int p = 0; p < MOST + 2; p++) roads += std::format("road({}, {}).\n", p, p + 1);
    k.give(roads);
    k.step(1);
    CHECK(k.rows("at").size() == MOST);
    CHECK(k.rows("dist") == std::set<std::string>{"0 5", "3 5"});
    k.step(1);
    CHECK(k.rows("no") == std::set<std::string>{std::format("{} it is more than 65535 steps away from where its number was reached", MOST)});
}

TEST_CASE("a recursion that a budget cut goes on from where it was, also after steps that never were", "[machine][best][budget]")
{
    for (const std::string best: {"least", "greatest"}) {
        const std::string text = ".decl road(p: number, q: number, w: number) state\n.decl dist(p: number, d: number) " + best + " d\n.budget dist 2\ndist(0, 0).\ndist(q, " +
                                 (best == "least" ? "d + w" : "d - w") + ") :- dist(p, d), road(p, q, w).\n";
        const std::string roads = "road(0, 1, 9). road(0, 2, 2). road(2, 1, 3). road(1, 3, 1). road(3, 4, 40). road(2, 5, 70). road(5, 4, 1). road(4, 6, 70000).";
        Kept twin(text);
        std::vector<std::set<std::string>> want;
        for (int t = 1; t <= 6; t++) {
            twin.step(t, t == 1 ? roads : t == 4 ? "road(0, 5, 30)." : "", t == 4 ? "road(2, 1, 3)." : "");
            want.push_back(twin.rows("dist"));
        }
        CHECK(want[0].size() == 2);
        CHECK(want[2] != want[1]);
        for (const std::string way: {"suppose", "back", "refused"}) {
            INFO(best << ", " << way);
            Kept k(text);
            if (way == "back") k.m.set_history(3);
            if (way == "refused") k.m.set_limits({.levels = {}, .work = 1'000'000});
            for (int t = 1; t <= 6; t++) {
                const std::string in = t == 1 ? roads : t == 4 ? "road(0, 5, 30)." : "", out = t == 4 ? "road(2, 1, 3)." : "";
                if (way == "suppose") {
                    REQUIRE(k.m.suppose());
                    k.step(t, "road(0, 3, 1).", "");
                    k.step(t + 1);
                    REQUIRE(k.m.drop());
                }
                if (way == "back" && t > 1) {
                    k.step(t, "road(0, 3, 1).", "");
                    REQUIRE(k.m.back());
                    REQUIRE(k.m.take_back());
                }
                if (way == "refused" && t > 1) {
                    k.m.set_limits({.levels = {}, .work = 1});
                    k.give("road(0, 3, 1).");
                    REQUIRE_FALSE(k.m.step(t));
                    REQUIRE(k.m.take_back());
                    k.m.set_limits({.levels = {}, .work = 1'000'000});
                }
                k.step(t, in, out);
                CHECK(k.rows("dist") == want[size_t(t - 1)]);
            }
        }
    }
}
