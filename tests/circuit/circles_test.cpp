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

// Circles through a negation (docs/deem-circles-design.md): the rounds against an evaluation over sets, and against every stable model.

#include "kept.hpp"
#include "seeds.hpp"

#include <memoria/ee/analysis.hpp>

#include <array>
#include <bitset>

namespace {

constexpr int DOMAIN = 3, RELATIONS = 3;
using Atoms = std::bitset<DOMAIN * RELATIONS>;
enum Of: int { edge, item, asked, circular };       // e(x, y), i(x), o(x), and a, b or c

struct Condition {
    Of of;
    int relation;           // of the circular ones
    bool negated;
    int variable;           // 0: x, 1: y
    auto operator<=>(const Condition&) const = default;
};
struct Ground {
    int head;
    bool edge_first;        // `e(x, y)`, or `i(x)`
    std::vector<Condition> body;

    std::string text() const
    {
        const auto var = [](int v) { return v ? "y" : "x"; };
        std::string s = std::format("{}(x) :- {}", "abc"[head], edge_first ? "e(x, y)" : "i(x)");
        for (const auto& c: body) {
            s += std::format(", {}{}({})", c.negated ? "!" : "", c.of == circular ? std::string(1, "abc"[c.relation]) : c.of == asked ? "o" : "i", var(c.variable));
        }
        return s + ".";
    }
};
struct World {
    std::set<std::pair<int, int>> edges;
    std::set<int> items;
    std::array<int, DOMAIN> open{};                 // 1: known to be so, -1: known not to be, 0: not known

    // What the rules give, if of what is negated `no` says what is not so. `most`: an open fact counts as it may be.
    template <typename No>
    Atoms least(const std::vector<Ground>& rules, bool most, const No& no) const
    {
        Atoms out;
        for (bool more = true; std::exchange(more, false);) {
            for (const auto& r: rules) {
                for (int x = 0; x < DOMAIN; x++) {
                    for (int y = 0; y < (r.edge_first ? DOMAIN : 1); y++) {
                        const bool holds = (r.edge_first ? edges.contains({x, y}) : items.contains(x)) && std::ranges::all_of(r.body, [&](const Condition& c) {
                            const int v = c.variable ? y : x;
                            if (c.of == item) return items.contains(v) != c.negated;
                            if (c.of == asked) return c.negated ? open[size_t(v)] < (most ? 1 : 0) : open[size_t(v)] > (most ? -1 : 0);
                            const size_t atom = size_t(c.relation * DOMAIN + v);
                            return c.negated ? no(atom) : out.test(atom);
                        });
                        const size_t head = size_t(r.head * DOMAIN + x);
                        if (holds && !out.test(head)) {
                            out.set(head);
                            more = true;
                        }
                    }
                }
            }
        }
        return out;
    }
    std::pair<Atoms, Atoms> founded(const std::vector<Ground>& rules) const
    {
        Atoms must, may;
        for (;;) {
            may = least(rules, true, [&](size_t a) { return !must.test(a); });
            const Atoms now = least(rules, false, [&](size_t a) { return !may.test(a); });
            if (now == must) return {must, may};
            must = now;
        }
    }
};

std::string text(const Atoms& a)
{
    std::string s;
    for (size_t i = 0; i < a.size(); i++) {
        if (a.test(i)) s += std::format("{}({}) ", "abc"[i / DOMAIN], i % DOMAIN);
    }
    return s;
}

const std::string DECLS = ".phase one\n.phase two\n.decl e(x: number, y: number) state\n.decl i(x: number) state\n.decl o(x: number) state open\n.decl all(x: number) input\n"
                          "all(0). all(1). all(2).\n.decl a(x: number) circular\n.decl b(x: number) circular\n.decl c(x: number) circular\n.decl more(r: symbol)\n.output more\n"
                          ".phase one\nmay o(x) :- all(x).\n.phase two\nmore(r) :- sys_unfinished(_, r, \"rounds\").\n";

std::pair<Atoms, Atoms> sides(Kept& k)
{
    Atoms must, may;
    for (int r = 0; r < RELATIONS; r++) {
        const std::string name(1, "abc"[r]);
        for (const auto& row: k.rows(name)) must.set(size_t(r * DOMAIN + std::stoi(row)));
        for (const auto& row: k.rows(name, true)) {
            REQUIRE_FALSE(must.test(size_t(r * DOMAIN + std::stoi(row))));
            may.set(size_t(r * DOMAIN + std::stoi(row)));
        }
    }
    return {must, may | must};
}

bool within(const Atoms& a, const Atoms& b) { return (a & ~b).none(); }

}

TEST_CASE("circles through a negation: the rounds are the well-founded model, or enclose it (B3)", "[machine][circular]")
{
    size_t undecided = 0, short_of = 0, whole = 0, tight = 0, stable = 0;
    for (const uint64_t seed: seeds(60)) {
        std::mt19937_64 rnd(seed);
        const auto dice = [&](size_t n) { return size_t(rnd() % n); };
        std::string log = std::format("seed {}\n", seed);
        Kept k(DECLS), better(DECLS);
        World w;
        std::vector<Ground> rules;
        size_t rounds = 4;
        const auto both = [&](const std::string& text, int weight = 1) {
            log += (weight > 0 ? "  " : "  - ") + text + "\n";
            INFO(log);
            for (Kept* x: {&k, &better}) x->give(".phase one\n" + text, weight);
            REQUIRE(k.refused + better.refused == 0);
        };
        for (int64_t at = 1; at <= 25; at++) {
            log += std::format("@{}\n", at);
            for (size_t n = at == 1 ? 4 : dice(3); n-- > 0;) {
                Ground g{int(dice(RELATIONS)), dice(3) > 0, {}};
                for (size_t c = 1 + dice(2); c-- > 0;) {
                    const Of of = dice(4) ? circular : dice(3) ? asked : item;
                    g.body.push_back({of, int(dice(RELATIONS)), dice(3) > 0, g.edge_first ? int(dice(2)) : 0});
                }
                both(g.text());
                rules.push_back(std::move(g));
            }
            for (size_t n = at == 1 ? 0 : dice(3); n-- > 0 && !rules.empty();) {
                const size_t which = dice(rules.size());
                both(rules[which].text(), -1);
                rules.erase(rules.begin() + ptrdiff_t(which));
            }
            for (size_t n = (at == 1 ? 6 : 0) + dice(4); n-- > 0;) {
                const int x = int(dice(DOMAIN)), y = int(dice(DOMAIN));
                if (const size_t what = dice(4); what < 2) {
                    const bool is = w.edges.contains({x, y});
                    both(std::format("e({}, {}).", x, y), is ? -1 : 1);
                    is ? (void)w.edges.erase({x, y}) : (void)w.edges.insert({x, y});
                }
                else if (what == 2) {
                    const bool is = w.items.contains(x);
                    both(std::format("i({}).", x), is ? -1 : 1);
                    is ? (void)w.items.erase(x) : (void)w.items.insert(x);
                }
                else {
                    int& is = w.open[size_t(x)];
                    if (is) both(std::format("{}o({}).", is < 0 ? "!" : "", x), -1);
                    is = is ? 0 : dice(2) ? 1 : -1;
                    if (is) both(std::format("{}o({}).", is < 0 ? "!" : "", x));
                }
            }
            if (dice(3) == 0) {
                rounds = std::array<size_t, 6>{2, 2, 2, 3, 7, 11}[dice(6)];
                log += std::format("  rounds {}\n", rounds);
                k.give(std::format(".budget a {}\n.budget b {}\n.budget c {}", rounds, rounds, rounds));
            }
            better.give(std::format(".budget a {0}\n.budget b {0}\n.budget c {0}", rounds + 1 + dice(2)));
            INFO(log);
            k.step(at);
            better.step(at);
            const auto [must, may] = w.founded(rules);
            const auto [is, may_be] = sides(k);
            const auto [more, less] = sides(better);
            INFO("must " << text(must) << "\nmay " << text(may) << "\nis " << text(is) << "\nmay be " << text(may_be) << "\nwith more rounds " << text(more) << "\nand " << text(less));
            REQUIRE(within(is, more));
            REQUIRE(within(more, must));
            REQUIRE(within(must, may));
            REQUIRE(within(may, less));
            REQUIRE(within(less, may_be));
            const bool all = k.rows("more").empty();
            REQUIRE((all || is != may_be));         // with nothing in the gap there is nothing left to find out
            if (all || rounds > DOMAIN * RELATIONS) {
                REQUIRE(is == must);
                REQUIRE(may_be == may);
                REQUIRE(all);
            }
            (all ? whole : short_of)++;
            undecided += must != may;
            tight += all && rounds < 4;
            // Whatever is so in every way in which what is open can turn out.
            for (int way = 0, ways = dice(12) ? 0 : 1 << DOMAIN; way < ways; way++) {
                World known = w;
                for (size_t x = 0; x < DOMAIN; x++) {
                    if (!known.open[x]) known.open[x] = way >> x & 1 ? 1 : -1;
                }
                for (uint32_t guess = 0; guess < 1u << DOMAIN * RELATIONS; guess++) {
                    const Atoms of(guess);
                    if (known.least(rules, false, [&](size_t a) { return !of.test(a); }) == of) {
                        REQUIRE(within(must, of));
                        REQUIRE(within(of, may));
                        stable++;
                    }
                }
            }
        }
    }
    INFO(undecided << " " << short_of << " " << whole << " " << tight << " " << stable);
    if (seeds(60).size() >= 60) CHECK((undecided > 300 && short_of > 0 && whole > 700 && tight > 100 && stable > 500));
}

TEST_CASE("circles through a negation: a game decided from its end, with too few rounds and with enough", "[machine][circular]")
{
    constexpr size_t MOST = 12;
    const std::string decls = ".phase one\n.phase two\n.decl move(p: number, q: number) state\n.decl win(p: number) circular\n.decl more(r: symbol)\n.output more\n"
                              ".phase one\nwin(p) :- move(p, q), !win(q).\n.phase two\nmore(r) :- sys_unfinished(_, r, \"rounds\").\n";
    size_t short_of = 0, whole = 0, drawn = 0;
    for (const uint64_t seed: seeds(40)) {
        std::mt19937_64 rnd(seed);
        const auto dice = [&](size_t n) { return size_t(rnd() % n); };
        std::string log = std::format("seed {}\n", seed);
        Kept k(decls), better(decls);
        std::set<std::pair<size_t, size_t>> moves;
        size_t rounds = 4, own = 4;
        std::optional<size_t> row;              // of sys_budget: before the program's own
        for (int64_t at = 1; at <= 30; at++) {
            log += std::format("@{}\n", at);
            for (size_t n = at == 1 ? MOST : dice(4); n-- > 0;) {
                // Mostly a long way in one direction, so that there is an end to decide it from.
                const size_t p = dice(MOST), q = dice(3) ? std::min(p + 1, MOST - 1) : dice(MOST);
                const bool is = !moves.insert({p, q}).second;
                if (is) moves.erase({p, q});
                const std::string fact = std::format("move({}, {}).", p, q);
                log += (is ? "  - " : "  ") + fact + "\n";
                for (Kept* x: {&k, &better}) x->give(fact, is ? -1 : 1);
            }
            if (dice(3) == 0) {
                own = 2 + dice(7);
                k.give(std::format(".budget win {}", own));
            }
            if (dice(4) == 0) {
                if (row) k.give(std::format("sys_budget(\"win\", {}).", *row), -1);
                row = row && dice(2) ? std::nullopt : std::optional(2 + dice(7));
                if (row) k.give(std::format("sys_budget(\"win\", {}).", *row));
            }
            rounds = row.value_or(own);
            log += std::format("  rounds {}\n", rounds);
            better.give(std::format(".budget win {}", rounds + 1));
            std::set<std::string> won, lost, open;
            for (bool again = true; std::exchange(again, false);) {
                for (size_t p = 0; p < MOST; p++) {
                    const std::string is = std::to_string(p);
                    if (won.contains(is) || lost.contains(is)) continue;
                    bool wins = false, loses = true;
                    for (const auto& [from, to]: moves) {
                        if (from != p) continue;
                        wins |= lost.contains(std::to_string(to));
                        loses &= won.contains(std::to_string(to));
                    }
                    if (wins || loses) {
                        (wins ? won : lost).insert(is);
                        again = true;
                    }
                }
            }
            for (size_t p = 0; p < MOST; p++) {
                if (const std::string is = std::to_string(p); !won.contains(is) && !lost.contains(is)) open.insert(is);
            }
            INFO(log);
            k.step(at);
            better.step(at);
            const auto certain = k.rows("win"), gap = k.rows("win", true), closer = better.rows("win"), narrower = better.rows("win", true);
            const auto may = [](std::set<std::string> a, const std::set<std::string>& b) {
                a.insert(b.begin(), b.end());
                return a;
            };
            REQUIRE(std::ranges::includes(closer, certain));
            REQUIRE(std::ranges::includes(won, closer));
            REQUIRE(std::ranges::includes(may(certain, gap), may(closer, narrower)));
            REQUIRE(std::ranges::includes(may(closer, narrower), may(won, open)));
            REQUIRE(k.m.budget(size_t(k.m.declared().find_rel("win"))) == rounds);
            const bool all = k.rows("more").empty();
            REQUIRE((all || !gap.empty()));
            if (all || rounds > MOST / 2) {
                REQUIRE(all);
                REQUIRE(certain == won);
                REQUIRE(gap == open);
            }
            else if (certain != won || gap != open) {
                short_of++;
            }
            whole += all;
            drawn += !open.empty();
        }
    }
    INFO(short_of << " " << whole << " " << drawn);
    if (seeds(40).size() >= 40) CHECK((short_of > 20 && whole > 700 && drawn > 200));
}

TEST_CASE("a group is settled before the first round of one that reads it", "[machine][circular]")
{
    // A chain of eight takes four rounds. The second begins with what the first one's last round finds, and has as many of its own.
    Kept k(".phase early\n.phase late\n.decl move(p: number, q: number) state\n.decl win(p: number) circular\n.decl then(p: number) circular\n"
           ".phase early\nwin(p) :- move(p, q), !win(q).\nthen(10) :- win(1).\nthen(p) :- p = q + 1, up(q), !then(q).\n"
           ".decl up(q: number) input\nup(10). up(11). up(12). up(13). up(14). up(15).\n"
           ".decl more(r: symbol)\n.output more\n.phase late\nmore(r) :- sys_unfinished(_, r, \"rounds\").\n");
    std::string moves;
    for (int p = 1; p < 8; p++) moves += std::format("move({}, {}). ", p, p + 1);
    k.give(moves);
    k.step(1);
    const std::set<std::string> odd{"1", "3", "5", "7"}, even{"10", "12", "14", "16"};
    CHECK(k.rows("win") == odd);
    CHECK(k.rows("then") == even);
    CHECK(k.rows("win", true).empty());
    CHECK(k.rows("then", true).empty());
    CHECK(k.rows("more").empty());
    // As one group they have the same rounds, and these do not do.
    k.give("win(p) :- then(p), p < 0.");
    k.step(2);
    CHECK(k.rows("win") == odd);
    CHECK(k.rows("then") == std::set<std::string>{"10"});
    CHECK(k.rows("more") == std::set<std::string>{"then", "win"});
    k.give(".budget then 8");
    k.step(3);
    CHECK(k.rows("then") == even);
    k.give(".budget then 2");
    k.step(4);
    CHECK(k.rows("win") == std::set<std::string>{"5", "7"});
    k.give("win(p) :- then(p), p < 0.", -1);
    k.step(5);
    CHECK(k.rows("win") == odd);
    CHECK(k.rows("then") == std::set<std::string>{"10", "12"});
    CHECK(k.rows("more") == std::set<std::string>{"then"});
}

TEST_CASE("groups by what reads what, and the rounds that they have", "[machine][circular]")
{
    const std::string text = ".decl m(x: number, y: number) state\n.decl o(x: number) state open\n.decl w(x: number) circular\n.decl v(x: number) circular\n.decl p(x: number)\n.decl q(x: number)\n"
                             "w(x) :- m(x, y), !w(y).\nv(x) :- m(x, y), !v(y).\n";
    const auto rounds = [](Kept& k) {
        const auto of = [&](const char* name) { return *k.m.budget(size_t(k.m.declared().find_rel(name))); };
        return std::pair{of("w"), of("v")};
    };
    using Two = std::pair<size_t, size_t>;
    for (const bool other: {false, true}) {
        // The least that one of them has, whichever that is.
        Kept k(text);
        CHECK(rounds(k) == Two{4, 4});
        k.give(other ? ".budget w 5\n.budget v 8" : ".budget w 8\n.budget v 5");
        CHECK(rounds(k) == (other ? Two{5, 8} : Two{8, 5}));
        k.give("v(x) :- w(x).");
        CHECK(rounds(k) == (other ? Two{5, 8} : Two{8, 5}));
        k.give("w(x) :- v(x), m(x, x).");
        CHECK(rounds(k) == Two{5, 5});
        k.give("w(x) :- v(x), m(x, x).", -1);
        CHECK(rounds(k) == (other ? Two{5, 8} : Two{8, 5}));
        // A rule that is refused leaves them as they were.
        CHECK(k.refused == 0);
        k.give("w(x) :- v(x), gap w(x).");
        CHECK(k.refused == 1);
        CHECK(rounds(k) == (other ? Two{5, 8} : Two{8, 5}));
    }
    // What may be is asked of the end, and that makes no group.
    Kept apart(".decl m(x: number, y: number) state\n.decl w(x: number) circular\n.decl v(x: number) circular\n.budget v 5\nw(x) :- m(x, _), may v(x).\nv(x) :- m(x, y), w(y).\n");
    CHECK(apart.refused == 0);
    CHECK(rounds(apart) == Two{4, 5});
    // One that is circular has two sides, whatever becomes of what it reads.
    Kept k(text);
    k.give("p(x) :- o(x).\nw(x) :- m(x, _), p(x).");
    k.step(1, "m(1, 1). m(2, 3).");
    CHECK(k.rows("w") == std::set<std::string>{"2"});
    CHECK(k.rows("w", true) == std::set<std::string>{"1"});
    k.give("p(x) :- o(x).", -1);
    k.step(2, "m(4, 4).");
    CHECK(k.rows("w", true) == std::set<std::string>{"1", "4"});
}

TEST_CASE("a group whose rounds stay is not touched by a rule for another one", "[machine][circular]")
{
    Kept k(".decl m(x: number, y: number) state\n.decl w(x: number) circular\n.decl u(x: number) circular\n.decl v(x: number) circular\nw(x) :- m(x, y), !w(y).\nu(x) :- v(x), x < 0.\n");
    std::string moves;
    for (int p = 0; p < 1000; p++) moves += std::format("m({}, {}). ", p, p + p % 7);
    k.give(moves);
    k.step(1);
    k.give("v(x) :- u(x).");
    k.step(2);
    CHECK(k.m.circuit().stats().rows < 1000);
    k.give(".budget u 9");
    k.step(3);
    CHECK(k.m.circuit().stats().rows < 1000);
}

TEST_CASE("rounds go with their relation to another phase", "[machine][circular][key]")
{
    const std::string rules = "w(x) :- m(x, y), !w(y).\none: k(x, y) :- m(x, y), f(x).\ntwo: k(x, y) :- m(x, z), m(z, y), m(y, v), !k(z, v).\n.over one two\n";
    Kept k(".phase one\n.phase two\n.phase three\n.decl m(x: number, y: number) state\n.decl f(x: number) state\n.decl w(x: number) circular\n.decl k(x: number, y: number) key x circular\n"
           ".decl note(p: symbol, r: symbol, came: number, went: number) action\n.phase three\nnote(p, r, n, l) :- sys_changed(p, r, n, l), r != \"+note\".\n");
    k.give(".phase two\n" + rules);
    k.step(0);
    k.give(".budget w 12\n.budget k 12");             // the rounds are made for the second phase
    k.step(1);
    k.give(".phase two\n" + rules, -1);
    k.give(".phase one\n" + rules);
    std::string moves;
    for (int p = 0; p < 30; p++) moves += std::format("m({}, {}). ", p, p + 3) + (p % 5 == 0 || p % 7 == 0 ? std::format("f({}). ", p) : "");
    k.give(moves);
    k.step(2);
    // All of them come in the first phase, and none goes again in the second.
    CHECK(k.rows("k").size() > 10);
    CHECK(k.rows("note") == std::set<std::string>{std::format("one k {} 0", k.rows("k").size()), std::format("one w {} 0", k.rows("w").size())});
}

TEST_CASE("a rule that makes one there impossible is refused, and all is as before", "[machine][circular]")
{
    for (const std::string sort: {"circular", "key x circular"}) {
        Kept k(".decl m(x: number, y: number) state\n.decl w(x: number, y: number) " + sort + "\n.decl v(x: number, y: number) circular\n.decl u(x: number, y: number) circular\n"
               "w(x, y) :- m(x, y), !w(y, x).\nv(x, y) :- m(x, y), gap w(x, y).\nu(x, y) :- v(x, y), !u(x, y).\n");
        k.step(1, "m(1, 2). m(2, 1). m(3, 4).");
        CHECK(k.refused == 0);
        const auto w = k.rows("w"), v = k.rows("v"), u = k.rows("u", true);
        CHECK(w == std::set<std::string>{"3 4"});
        CHECK(v == std::set<std::string>{"1 2", "2 1"});
        CHECK(u == std::set<std::string>{"1 2", "2 1"});
        k.give("w(x, x) :- u(x, _).");
        CHECK(k.refused == 1);
        INFO(k.last);
        CHECK(k.last == "t.dl:1:1: the rule closes a circle through a negation:"
                              "\n  may w reads may u (t.dl:1:1)\n  may u reads may v (t.dl:7:1)\n  may v reads may w (t.dl:6:1)\n  may w reads w, negated (t.dl:5:1)\n  w reads may w, negated (t.dl:5:1)"
                              + std::string(sort == "circular" ? "" : "\n  'may w' has a key: whether a row of it stays rests on every other one with that key"));
        k.step(2);
        CHECK(k.rows("w") == w);
        CHECK(k.rows("v") == v);
        CHECK(k.rows("u", true) == u);
        // And each rule is there, to be taken away.
        k.give("v(x, y) :- m(x, y), gap w(x, y).", -1);
        k.step(3);
        CHECK(k.rows("v").empty());
        k.give("w(x, x) :- u(x, _).");
        CHECK(k.refused == 1);
        k.step(4);
        CHECK(k.rows("w") == w);
    }
}

TEST_CASE("what is asked is not bound by what may be of a state that rests on the answer", "[machine][demand]")
{
    Kept k(".decl s(x: number, y: number) state\n.decl o(x: number, y: number) state open\n.decl d(x: number, y: number) demand\n.decl p(x: number, y: number)\n"
           ".decl q(x: number, y: number)\nd(x, y) :- s(x, y).\np(x, y) :- s(x, y).\nq(x, y) :- s(x, y).\n"
           "+!o(1, 1) :- s(_, _), may o(1, 0), !d(_, _).\nmay o(x, 1) :- p(x, _), q(_, _), n = count : { d(x, _) }, n < 3.\n");
    CHECK(k.refused == 0);
    // Now `p` rests on what is asked too, and the rule before it asks without it.
    k.give("p(x, n) :- s(x, _), n = count : { d(_, _) }.");
    INFO(k.last);
    CHECK(k.refused == 0);
    k.step(1, "s(1, 2). s(3, 4).");
    CHECK(k.rows("p") == std::set<std::string>{"1 2", "3 4", "3 2"});
    CHECK(k.rows("o", true) == std::set<std::string>{"1 1", "3 1"});
    k.give("p(x, n) :- s(x, _), n = count : { d(_, _) }.", -1);
    k.step(2);
    CHECK(k.rows("p") == std::set<std::string>{"1 2", "3 4"});
}

TEST_CASE("a rule on demand goes though its text names another phase", "[machine][demand]")
{
    Kept k(".phase one\n.phase two\n.phase three\n.decl s(x: number, y: number) state\n.decl d(x: number, y: number) demand\n.decl p(x: number, y: number)\n.output p\n"
           ".decl q(x: number, y: number)\n.output q\n.phase one\nd(x, y) :- s(y, x).\np(1, y) :- d(1, y).\n.phase three\nq(x, 2) :- d(x, 2), s(x, _).\n");
    k.step(1, "s(3, 1). s(2, 4). s(4, 1).");
    CHECK(k.rows("p") == std::set<std::string>{"1 3", "1 4"});
    CHECK(k.rows("q") == std::set<std::string>{"4 2"});
    REQUIRE(k.m.suppose());
    k.give(".phase three\nd(x, y) :- s(y, x).\n", -1);
    k.step(2);
    CHECK(k.rows("p").empty());
    CHECK(k.rows("q").empty());
    // The same rule is a new one, in whichever phase.
    k.give(".phase three\np(1, y) :- d(1, y).\n", -1);
    k.give(".phase two\nd(x, y) :- s(y, x).\n");
    CHECK(k.refused == 0);
    k.step(3);
    CHECK(k.rows("p").empty());
    CHECK(k.rows("q") == std::set<std::string>{"4 2"});
    REQUIRE(k.m.drop());
    CHECK(k.rows("p") == std::set<std::string>{"1 3", "1 4"});
}

TEST_CASE("what may be of a circular relation has its turn in the relation's phase", "[machine][circular]")
{
    // In the first phase its recursion would read what later ones change under it, and go round for ever.
    Kept k(".phase one\n.phase two\n.phase three\n.decl s(x: number, y: number) state\n.decl e(x: number, y: number) event\n.decl i(x: number, y: number) input\n"
           ".decl d0(x: number, y: number)\n.decl d1(x: number, y: number)\n.decl d3(x: number, y: number) circular\n"
           ".phase two\n+s(y, u) :- s(w, y), s(z, w), d0(u, _).\n"
           ".phase three\nd3(x, z) :- d3(x, y), i(y, w), s(z, z).\nd1(y, y) :- e(y, y).\nd1((z + 1) % 4, 2) :- d1(x, z), e(y, z).\n"
           "d3(z, (w + 1) % 4) :- d1(y, w), d1(x, y), i(z, _), w < 3.\n");
    k.step(4, "e(0, 0). i(3, 3). s(0, 0). e(3, 3).");
    CHECK(k.rows("d3") == std::set<std::string>{"3 0", "3 1", "3 3"});
    k.step(5, "i(0, 3).");
    CHECK(k.rows("d3").empty());
    CHECK(k.rows("d3", true).empty());
}

TEST_CASE("rounds have their turns with the phase", "[machine][circular][key]")
{
    // As much work in a later phase as in the first: no turn is taken before what it rests on has come.
    std::map<bool, uint64_t> turns;
    for (const bool late: {false, true}) {
        Kept k(".phase one\n.phase two\n.decl m(x: number, y: number) state\n.decl more(x: number, y: number)\n.decl far(x: number, y: number)\n.decl w(x: number) circular\n"
               ".decl k(x: number, y: number) key x circular\n" + std::string(late ? ".phase two\n" : ".phase one\n") +
               "more(x, y) :- m(x, y).\nfar(x, y) :- more(x, z), more(z, y).\nw(x) :- m(x, y), !w(y).\nw(x) :- far(x, y), !w(y).\n"
               "one: k(x, y) :- m(x, y), !k(y, x).\ntwo: k(x, y) :- far(x, y), !k(y, y).\n.over one two\n");
        std::string moves;
        for (int p = 0; p < 15; p++) moves += std::format("m({}, {}). ", p, p + 3);
        k.give(moves);
        k.step(1);
        CHECK(k.rows("w").size() > 3);
        k.give(".budget w 7\n.budget k 7");
        k.step(2);
        for (int p = 0; p < 15; p += 3) k.give(std::format("m({}, {}).", p, (p * 7 + 3) % 20), -1);
        k.step(3);
        turns[late] = k.m.circuit().stats().relations;
    }
    INFO(turns[true] << " " << turns[false]);
    CHECK(turns[true] <= turns[false]);
}

TEST_CASE("what cannot be on a circle, and what is said of it", "[machine][circular]")
{
    const auto refused = [](const std::string& text) {
        Kept k(".decl m(x: number, y: number) state\n.decl w(x: number) circular\n.decl v(x: number) circular\n.decl p(x: number)\n");
        k.give(text);
        return k.last;
    };
    const auto declared = [](const std::string& text) {
        const auto p = sql::parse_datalog(text, "t.dl");
        REQUIRE(p);
        Machine m;
        const auto st = m.declare(*p);
        return st ? "taken" : std::string(st.error().message());
    };
    CHECK(refused("w(x) :- m(x, y), !w(y).").empty());
    CHECK(refused("w(x) :- m(x, y), !v(y). v(x) :- m(x, y), w(y).").empty());
    CHECK(refused("p(x) :- m(x, _), !w(x). w(x) :- m(x, y), p(y).") == "t.dl:1:25: the rule closes a circle through a negation:\n  w reads p (t.dl:1:25)\n  p reads may w, negated (t.dl:1:1)\n"
          "  may w reads may p (t.dl:1:25)\n  may p reads w, negated (t.dl:1:1)" + IF_MEANT);
    CHECK(refused("p(x) :- m(x, y), !p(y).").ends_with("each relation on it is declared `circular`, and what the rules do not decide is in the gap"));
    CHECK(refused("w(x) :- m(x, _), 2 < n, n = count : { w(_) }.").ends_with("'w' is circular, and rules can leave it undecided, so there may be more of it, and an aggregate of that is not known. "
          "Aggregate where something is done, or decide first: wish for a state by it, and aggregate that"));
    // What may be is asked of the end of the rounds: that closes a circle with a negation, and without one it is a recursion.
    for (const std::string word: {"may", "gap"}) {
        CHECK(refused("w(x) :- m(x, _), !w(x). w(x) :- m(x, y), " + word + " w(y).").contains("the rule closes a circle through a negation:"));
        CHECK(refused("w(x) :- m(x, _), !w(x). p(x) :- m(x, y), " + word + " w(y). w(x) :- p(x).").contains("the rule closes a circle through a negation:"));
        CHECK(refused("v(x) :- m(x, y), " + word + " w(y).").empty());
    }
    // Nothing is said of `circular` where it is there already, or cannot be.
    CHECK(refused("w(x) :- m(x, y), gap w(y).") == "t.dl:1:1: the rule closes a circle through a negation:\n  w reads w, negated (t.dl:1:1)");
    CHECK_FALSE(refused(".decl d(x: number) demand\nd(x) :- m(x, _), !p(x). p(x) :- m(x, _), d(x).").contains("circular"));
    const std::string both = refused(".decl q(x: number)\np(x) :- m(x, _), !q(x). q(x) :- m(x, _), 2 < n, n = count : { p(_) }.");
    CHECK(both.contains("the rule closes a circle through a negation:"));
    CHECK_FALSE(both.contains("circular"));
    // Rounds are not told of: neither is what stands beside a relation with a key.
    CHECK(refused(".decl k(x: number, y: number) key x circular\nk(x, y) :- m(x, y), may k(y, x).") ==
          "t.dl:2:1: the rule closes a circle through a negation:\n  may k reads may k (t.dl:2:1)\n  'may k' has a key: whether a row of it stays rests on every other one with that key");
    // One with a key as its two relations, whether it is on the circle by its rivals or by its rows.
    CHECK(refused(".decl k(x: number, y: number) key x\nk(x, y) :- m(x, y), k(y, x).").ends_with("what the rules do not decide is in the gap"));
    CHECK(refused(".decl k(x: number, y: number) key x circular\nk(x, y) :- m(x, y), p(x). p(x) :- m(x, _), !k(x, x).").ends_with("what the rules do not decide is in the gap"));
    CHECK(refused("w(x) :- m(x, y), may w(y).").empty());
    CHECK(declared(".decl w(x: number) state circular") == "t.dl:1:7: 'w' is circular and a state: only what rules derive can be on a circle through a negation");
    CHECK(declared(".decl w(x: number) event circular") == "t.dl:1:7: 'w' is circular and an event: only what rules derive can be on a circle through a negation");
    CHECK(declared(".decl w(x: number) circular .input w") == "t.dl:1:7: 'w' is circular and an input: only what rules derive can be on a circle through a negation");
    CHECK(declared(".decl w(x: number) circular demand") == "t.dl:1:7: 'w' is circular and on demand: what is on demand cannot be on a circle yet");
    CHECK(declared(".decl w(x: number) circular .budget w 256") == "taken");
    CHECK(declared(".decl w(x: number) circular .budget w 2") == "taken");
    CHECK(declared(".decl w(x: number) circular .budget w 1") == "t.dl:1:29: 'w' is circular, and that is told by two rounds: a budget of 2 at least, not 1");
    CHECK(declared(".decl w(x: number) circular .budget w 257") == "t.dl:1:29: 'w' is circular, and each round of it is a copy of its rows: a budget of 256 at most, not 257");
    auto run = sql::parse_datalog(".decl w(x: number) circular\n.output w\nw(1).", "t.dl");
    REQUIRE(run);
    const auto st = ee::analyse(std::move(*run));
    REQUIRE_FALSE(st);
    CHECK(st.error().message() == "t.dl:1:7: 'w' is circular: it needs steps, and this is a run");
}

TEST_CASE("a relation with a key on a circle is as its rules written out", "[machine][circular][key]")
{
    const std::string common = ".phase one\n.phase two\n.decl e(x: number, y: number) state\n.decl i(x: number) state\n.decl more(r: symbol)\n.output more\n"
                               ".phase two\nmore(r) :- sys_unfinished(_, r, \"rounds\").\n.phase one\n.decl c(x: number) circular\n.budget c 12\n";
    const std::string with_key = common + ".decl k(x: number, y: number) key x circular\n.budget k 12\n";
    const std::string by_hand = common + ".decl k(x: number, y: number) circular\n.decl by(l: symbol, x: number, y: number) circular\n.decl lost(l: symbol, x: number, y: number) circular\n"
                                ".decl tied(l: symbol, x: number, y: number) circular\n.decl over(a: symbol, b: symbol) state\n.decl every(a: symbol, b: symbol)\n.decl any(l: symbol, x: number, y: number) input\n.decl above(a: symbol, b: symbol)\n"
                                ".budget k 12\n.budget by 12\n.budget lost 12\n.budget tied 12\n"
                                "every(a, b) :- over(a, b).\nevery(a, b) :- every(a, c), over(c, b).\nabove(a, b) :- every(a, b), !every(b, a).\n"
                                // Whoever says so loses to it, whether anyone does or not: `by(l, x, y)` here would leave open what is lost either way.
                                "lost(l, x, y) :- any(l, x, y), by(m, x, z), z != y, above(m, l).\n"
                                // Neither wins: a rival that may be leaves it undecided, and that is what a rule against itself says.
                                "tied(l, x, y) :- by(l, x, y), by(m, x, z), z != y, !above(m, l), !above(l, m), !tied(l, x, y).\n"
                                "k(x, y) :- by(l, x, y), !lost(l, x, y), !tied(l, x, y).\n";
    std::string any;
    for (const char l: {'p', 'q', 'r'}) {
        for (int at = 0; at < 9; at++) any += std::format("any(\"{}\", {}, {}).\n", l, at / 3, at % 3);
    }
    size_t compared = 0, undecided = 0, circles = 0, short_of = 0;
    for (const uint64_t seed: seeds(60)) {
        std::mt19937_64 rnd(seed);
        const auto dice = [&](size_t n) { return size_t(rnd() % n); };
        std::string log = std::format("seed {}\n", seed);
        Kept a(with_key), b(by_hand + any);
        std::vector<std::pair<std::string, std::string>> there;
        std::set<std::string> facts;
        const auto give = [&](const std::string& key, const std::string& hand, int weight) {
            log += (weight > 0 ? "  " : "  - ") + key + "\n";
            INFO(log);
            a.give(".phase one\n" + key, weight);
            b.give(".phase one\n" + hand, weight);
            INFO(a.last << b.last);
            REQUIRE(a.refused + b.refused == 0);
        };
        for (int64_t at = 1; at <= 15; at++) {
            log += std::format("@{}\n", at);
            for (size_t n = at == 1 ? 4 : dice(3); n-- > 0;) {
                std::string body = dice(3) ? "e(x, y)" : "i(x), i(y)";
                for (size_t c = dice(3); c-- > 0;) {
                    const std::string v = dice(2) ? "x" : "y", u = dice(2) ? "x" : "y";
                    body += std::format(", {}{}", dice(3) ? "!" : "", dice(2) ? std::format("k({}, {})", v, u) : std::format("c({})", v));
                }
                if (dice(3) == 0) {
                    there.emplace_back("c(x) :- " + body + ".", "c(x) :- " + body + ".");
                }
                else {
                    const std::string label(1, "pqr"[dice(3)]);
                    const std::string cells = dice(2) ? "(x, y)" : "(y, x)";
                    there.emplace_back(label + ": k" + cells + " :- " + body + ".", "by(\"" + label + "\", " + cells.substr(1) + " :- " + body + ".");
                }
                circles += body.contains("!");
                give(there.back().first, there.back().second, 1);
            }
            for (size_t n = at == 1 ? 0 : dice(3); n-- > 0 && !there.empty();) {
                const size_t which = dice(there.size());
                give(there[which].first, there[which].second, -1);
                there.erase(there.begin() + ptrdiff_t(which));
            }
            for (size_t n = (at == 1 ? 6 : 0) + dice(4); n-- > 0;) {
                const auto toggled = [&](const std::string& fact) {
                    const bool is = facts.contains(fact);
                    is ? (void)facts.erase(fact) : (void)facts.insert(fact);
                    return is ? -1 : 1;
                };
                if (const size_t what = dice(5); what < 4) {
                    const std::string f = what < 3 ? std::format("e({}, {}).", dice(3), dice(3)) : std::format("i({}).", dice(3));
                    give(f, f, toggled(f));
                }
                else {
                    const std::string f = std::format("over(\"{}\", \"{}\").", "pqr"[dice(3)], "pqr"[dice(3)]);
                    give("sys_" + f, f, toggled(f));
                }
            }
            if (dice(2)) {
                const size_t rounds = dice(3) ? 2 + dice(2) : 12;
                log += std::format("  rounds {}\n", rounds);
                a.give(std::format(".budget k {0}\n.budget c {0}", rounds));
            }
            INFO(log);
            a.step(at);
            b.step(at);
            if (!b.rows("more").empty()) continue;
            for (const std::string r: {"k", "c"}) REQUIRE(std::ranges::includes(b.rows(r), a.rows(r)));
            if (!a.rows("more").empty()) {
                short_of++;
                continue;
            }
            compared++;
            for (const std::string r: {"k", "c"}) {
                INFO(r);
                REQUIRE(a.rows(r) == b.rows(r));
                REQUIRE(a.rows(r, true) == b.rows(r, true));
                undecided += !a.rows(r, true).empty();
            }
        }
    }
    INFO(compared << " " << undecided << " " << circles << " " << short_of);
    if (seeds(60).size() >= 60) CHECK((short_of > 5 && compared > 500 && undecided > 200 && circles > 200));
}
