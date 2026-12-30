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

// Facts as values, traces and suppositions (docs/deem-traces-design.md, 6).

#include "seeds.hpp"
#include "stories.hpp"

#include "tell.hpp"

#include <functional>
#include <regex>

namespace {

struct Told {
    Machine m;

    explicit Told(const std::string& text) { give(text); }
    void give(const std::string& text, bool in = true)
    {
        const auto p = sql::parse_datalog(text, "t.dl", &m.declared());
        if (!p) FAIL(text << "\n" << p.error().message());
        if (auto d = m.declare(*p); !d) FAIL(text << "\n" << d.error().message());
        for (const auto& r: p->rules) {
            if (in) {
                if (auto a = m.add(r, "t.dl"); !a) FAIL(text << "\n" << a.error().message());
            }
            else if (auto a = m.remove(r, "t.dl"); !a) FAIL(text << "\n" << a.error().message());
        }
    }
    void step(int64_t time)
    {
        do {
            if (auto r = m.step(time); !r) FAIL(r.error().message());
        } while (m.waiting());
    }
    // As a program writes them.
    std::set<std::string> rows(const std::string& rel)
    {
        const int r = m.declared().find_rel(rel);
        REQUIRE(r >= 0);
        std::set<std::string> out;
        m.rows(size_t(r), [&](auto row) {
            std::string s;
            for (size_t i = 0; i < row.size(); i++) {
                const auto& a = m.declared().rels[size_t(r)].attrs[i];
                s += (i ? ", " : "") + deem::circuit_text(m, m.declared(), a.record, a.kind, row[i], true);
            }
            REQUIRE(out.insert(std::move(s)).second);
        });
        return out;
    }
};

}

TEST_CASE("a fact is what was written (T1)", "[machine][facts]")
{
    static const std::vector<std::pair<std::string, std::function<std::string(Story&)>>> KINDS{
        {"number", [](Story& s) { return std::to_string(int64_t(s.dice(7)) - 3); }},
        {"float", [](Story& s) { return std::to_string(s.dice(9)) + (s.dice(2) ? ".5" : ""); }},
        {"unsigned", [](Story& s) { return std::to_string(s.dice(5)); }},
        {"symbol", [](Story& s) { return std::vector<std::string>{"\"\"", "\"a\"", "\"r0\"", "\"a \\\"b\\\" \\\\\"", "\"1\""}[s.dice(5)]; }},
        {"P", [](Story& s) { return s.dice(3) ? "[" + std::to_string(s.dice(3)) + ", \"x\"]" : "nil"; }},
        {"E", [](Story& s) { return s.dice(2) ? "$Yes" : "$No"; }},
        {"V", [](Story& s) { return s.dice(2) ? "$Some(" + std::to_string(s.dice(3)) + ")" : "$None"; }},
        {"fact", [](Story& s) { return s.dice(2) ? "fact q(" + std::to_string(s.dice(3)) + ")" : "fact !q(1)"; }},
    };
    size_t rows = 0, nested = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        Story story(seed);
        std::string text = ".type P = [a: number, b: symbol]\n.type E = Yes {} | No {}\n.type V = Some {n: number} | None {}\n.decl q(x: number) state open\n"
                           ".decl kept(f: fact) state\n.decl again(f: fact) input\n.output again\n";
        std::vector<std::vector<size_t>> kinds;
        for (size_t r = 0; r < 3; r++) {
            std::string cols, vars;
            kinds.emplace_back();
            for (size_t i = 0, n = 1 + story.dice(4); i < n; i++) {
                kinds.back().push_back(story.dice(KINDS.size()));
                cols += (i ? ", " : "") + std::format("c{}: {}", i, KINDS[kinds.back().back()].first);
                vars += (i ? ", " : "") + std::format("x{}", i);
            }
            text += std::format(".decl r{0}({1}) input\n.decl out{0}({1})\n.output out{0}\n+kept(fact r{0}({2})) :- r{0}({2}).\nout{0}({2}) :- kept(fact r{0}({2})).\n", r, cols, vars);
            nested += std::ranges::count(kinds.back(), 7u);
        }
        INFO(text);
        Told k(text);
        std::map<size_t, std::set<std::string>> there;
        std::set<std::string> kept;
        for (int64_t step = 1; step < 5; step++) {
            for (size_t n = story.dice(6); n-- > 0;) {
                const size_t r = story.dice(3);
                std::string row;
                for (const size_t c: kinds[r]) row += (row.empty() ? "" : ", ") + KINDS[c].second(story);
                if (there[r].insert(row).second) k.give(std::format("r{}({}).", r, row));
            }
            // One goes, by its text.
            std::set<std::string> gone;
            if (!kept.empty() && story.dice(2)) {
                const std::string f = *std::next(kept.begin(), std::ptrdiff_t(story.dice(kept.size())));
                k.give("kept(" + f + ").", false);
            }
            k.step(step);
            // What it was made of is there still, so it comes back.
            kept.clear();
            for (size_t r = 0; r < 3; r++) {
                CHECK(k.rows("r" + std::to_string(r)) == there[r]);
                REQUIRE(k.rows("out" + std::to_string(r)) == there[r]);
                for (const auto& row: there[r]) kept.insert(std::format("fact r{}({})", r, row));
            }
            REQUIRE(k.rows("kept") == kept);
            rows += kept.size();
        }
        // Read as they are told, into another machine that has met no fact yet.
        std::string all;
        for (const auto& f: kept) all += "again(" + f + ").\n";
        k.give(all);
        k.step(9);
        REQUIRE(k.rows("again") == kept);
        Told other(std::regex_replace(text, std::regex("\n(\\+kept|out)[^\n]*:-[^\n]*"), ""));
        other.give(all);
        other.step(1);
        REQUIRE(other.rows("again") == kept);
    }
    CHECK(rows > 3000);
    CHECK(nested > 50);
}

TEST_CASE("a fact in a text that is read without the machine", "[machine][facts]")
{
    Told k(".decl r(x: number) input\n.decl kept(f: fact) state\n");
    // The reader does not know what `kept` has, and the machine says it.
    const auto p = read(".decl r(x: number) input\nkept([1]). kept(fact r(1)). kept(7).");
    CHECK(p.records.empty());
    const auto wrong = k.m.add(p.rules[0], "t.dl");
    REQUIRE_FALSE(wrong);
    CHECK(std::string(wrong.error().message()).contains("t.dl:2:6: a record where a fact is wanted: `fact r(..)`"));
    REQUIRE(k.m.add(p.rules[1], "t.dl"));
    REQUIRE_FALSE(k.m.add(p.rules[2], "t.dl"));
    CHECK(k.rows("kept") == std::set<std::string>{"fact r(1)"});
}
