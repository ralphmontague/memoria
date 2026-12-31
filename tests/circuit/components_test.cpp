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

// Components (docs/deem-components-design.md, 6): a component is its text, and those of the library against plain models.

#include "seeds.hpp"
#include "stories.hpp"

#include <memoria/deem/library.hpp>

#include <numeric>
#include <regex>
#include <sstream>

namespace {

// A machine by a text that may use the library.
struct Kept {
    std::unique_ptr<Machine> own = std::make_unique<Machine>();
    Machine& m = *own;
    size_t refused{};
    std::string last;
    sql::DatalogLibrary library = deem::library();

    explicit Kept(const std::string& text) { give(text); }
    Kept(sql::DatalogLibrary of, const std::string& text): library(std::move(of)) { give(text); }
    void give(const std::string& text, int weight = 1)
    {
        const auto p = sql::parse_datalog(text, "t.dl", &m.declared(), &library);
        if (!p) FAIL(text << "\n" << p.error().message());
        if (weight > 0) {
            if (auto d = m.declare(*p); !d) FAIL(d.error().message());
        }
        for (const auto& r: p->rules) {
            if (weight < 0) {
                if (auto gone = m.remove(r, p->file_of(r.loc)); !gone) FAIL(gone.error().message());
            }
            else if (auto a = m.add(r, p->file_of(r.loc)); !a) {
                refused++;
                last = a.error().message();
            }
        }
    }
    void step(int64_t time, const std::string& facts = "", const std::string& gone = "")
    {
        if (!gone.empty()) give(gone, -1);
        if (!facts.empty()) give(facts);
        if (auto r = m.step(time); !r) FAIL(r.error().message());
    }
    // `gap`: those that may be so.
    std::set<std::string> rows(const std::string& rel, bool gap = false)
    {
        const int r = m.declared().find_rel(rel);
        REQUIRE(r >= 0);
        std::set<std::string> out;
        const auto put = [&](auto row) {
            std::string s;
            for (size_t i = 0; i < row.size(); i++) {
                const auto k = m.declared().rels[size_t(r)].attrs[i].kind;
                s += (i ? " " : "") + (k == ee::Kind::symbol ? std::string(m.symbols().text(row[i])) : std::to_string(flow::int_of_word(row[i])));
            }
            out.insert(std::move(s));
        };
        if (gap) m.gap(size_t(r), put);
        else m.rows(size_t(r), put);
        return out;
    }
};

// Facts of two numbers, as a text: those that came, and those that went.
struct Changes {
    std::string in, out;
    void of(const char* rel, const std::set<std::pair<int, int>>& was, const std::set<std::pair<int, int>>& is)
    {
        for (const auto& [x, y]: is) if (!was.contains({x, y})) in += std::format("{}({}, {}). ", rel, x, y);
        for (const auto& [x, y]: was) if (!is.contains({x, y})) out += std::format("{}({}, {}). ", rel, x, y);
    }
};

using Facts = std::vector<std::tuple<std::string, Row, int>>;

void change(Machine& m, const Facts& facts, const std::string& prefix, const std::set<std::string>& outside)
{
    for (const auto& [rel, row, w]: facts) {
        const std::string name = rel.starts_with("not ") ? "not " + (outside.contains("o") ? "" : prefix) + rel.substr(4) : (outside.contains(rel) ? "" : prefix) + rel;
        const Word words[] = {flow::word_of_int(row[0]), flow::word_of_int(row[1])};
        const int r = m.declared().find_rel(name);
        INFO(name);
        REQUIRE(r >= 0);
        REQUIRE(m.change(size_t(r), words, w));
    }
}

// What is told of an instance, in the names of the program that it was made of.
std::map<std::string, Lines> told_of(Machine& m, const std::string& prefix, const std::set<std::string>& outside, bool alone)
{
    std::map<std::string, Lines> out;
    const auto without = [&](std::string s) {
        for (size_t at; (at = s.find(prefix)) != s.npos;) s.erase(at, prefix.size());
        return s;
    };
    for (auto& [name, lines]: told(m, true)) {
        const std::string is = without(name);
        const bool own = is != name || outside.contains(is) || std::ranges::any_of(outside, [&](const auto& o) { return is == "not " + o || is == "may " + o || is == "gap " + o || is == "? " + o; });
        if (!own && !alone) continue;           // of all instances together
        for (auto& l: lines) l = without(l);
        std::ranges::sort(lines);
        out[is] = std::move(lines);
    }
    return out;
}

}

TEST_CASE("a component is its text (C1, C3, C4)", "[machine][components]")
{
    size_t rows = 0, gaps = 0, actions = 0, moved = 0, second = 0, in_place = 0, taken = 0;
    for (const uint64_t seed: seeds(1200)) {
        INFO("seed " << seed);
        Story story(seed * 2 + 1, seed % 10 == 0);
        // 0: alone; 1: another instance beside it; 2: what it does not write is given to it.
        const size_t way = seed % 3;
        std::string decls = story.decls;
        if (way == 1) decls = std::regex_replace(decls, std::regex("\\.budget[^\n]*\n"), "");       // that is cut is told of a phase, whosever rules they are
        std::vector<std::string> rules;
        for (size_t i = 10; i-- > 0;) rules.push_back(story.rule());
        const std::set<std::string> outside = way == 2 ? std::set<std::string>{"e", "s", "i", "o"} : std::set<std::string>{};
        std::string own = decls, given, takes, gives;
        if (way == 2) {
            std::erase_if(rules, [](const std::string& r) { return std::regex_search(r, std::regex("\n(\\+|-|\\+!|may )[so]\\(")); });
            std::string inside;
            for (const auto& line: std::views::split(decls, '\n')) {
                const std::string l(std::string_view(line.begin(), line.end()));
                std::smatch is;
                (std::regex_search(l, is, std::regex("^\\.decl ([esio])\\(")) ? own : inside) += l + "\n";
                if (!is.empty()) {
                    takes += (takes.empty() ? "" : ", ") + ("given_" + is[1].str()) + "(x: number, y: number)";
                    gives += (gives.empty() ? "" : ", ") + is[1].str();
                    given += l + "\n";
                }
            }
            own = inside;
        }
        std::string body = own, plain = decls;
        for (const auto& r: rules) {
            plain += r + "\n";
            body += (way == 2 ? std::regex_replace(r, std::regex("\\b([esio])\\("), "given_$1(") : r) + "\n";
        }
        const std::string comp = ".comp P" + (takes.empty() ? "" : "(" + takes + ")") + " {\n" + body + "}\n";
        const std::string args = gives.empty() ? "" : "(" + gives + ")";
        INFO(plain << "\n" << given << comp);
        // The order of a rule's joins may go by the names of its relations, so those of the program itself are in the order of the instance's: p_a, p.a.
        std::string names;
        for (const auto& line: std::views::split(own, '\n')) {
            const std::string l(std::string_view(line.begin(), line.end()));
            std::smatch is;
            if (std::regex_search(l, is, std::regex("^\\.decl (\\w+)\\("))) names += (names.empty() ? "" : "|") + is[1].str();
        }
        plain = std::regex_replace(plain, std::regex("\\b(" + names + ")\\b(?=\\(| \\d)"), "p_$1");
        Kept a(plain), b(given + comp);
        if (way == 1) b.give(".init q = P\n");
        const size_t q = b.refused;
        b.give(".init p = P" + args + "\n");
        INFO(a.last << "\n" << b.last);
        REQUIRE(b.refused - q == a.refused);
        taken += a.m.rules();
        int64_t time = 0;
        for (size_t step = 0; step < 6; step++) {
            const Given g = story.some(time, step == 0);
            time = g.time;
            change(a.m, g.facts, "p_", outside);
            change(b.m, g.facts, "p.", outside);
            if (way == 1) {
                change(b.m, story.some(time, false).facts, "q.", {});
                second++;
            }
            // A rule out by the text that is told of it, and in again.
            if (step && way != 1 && a.m.rules()) {
                const auto numbers = a.m.numbers(), others = b.m.numbers();
                REQUIRE(numbers.size() == others.size());
                const size_t n = story.dice(numbers.size());
                for (auto* const k: {&a, &b}) {
                    const auto told = k->m.rule((k == &a ? numbers : others)[n]);
                    REQUIRE(told);
                    const std::string text = ".phase " + k->m.phases()[told->phase] + "\n" + told->text;
                    INFO(text);
                    const size_t before = k->m.rules();
                    k->give(text, -1);
                    if (step % 2) k->give(text);
                    REQUIRE(k->m.rules() <= before);
                }
                REQUIRE(a.m.rules() == b.m.rules());
                moved++;
            }
            REQUIRE(a.m.step(time));
            REQUIRE(b.m.step(time));
            auto is = told_of(b.m, "p.", outside, way != 1), want = told_of(a.m, "p_", outside, true);
            for (const auto& [name, lines]: want) {
                if (way == 1 && !is.contains(name)) {
                    REQUIRE((name.contains("sys_") || name == "now" || name == "the rest"));
                    continue;
                }
                INFO(name);
                REQUIRE(is.at(name) == lines);
                rows += lines.size();
                gaps += name.starts_with("gap ") ? lines.size() : 0;
                actions += name == "a" ? lines.size() : 0;
            }
            if (way != 1) {
                const auto x = a.m.circuit().sizes(), y = b.m.circuit().sizes();
                REQUIRE(x.tokens == y.tokens);
                REQUIRE(x.facts == y.facts);
            }
            in_place += way == 2;
        }
    }
    CAPTURE(rows, gaps, actions, moved, second, in_place, taken);
    CHECK(rows > 80'000);
    CHECK(gaps > 200);
    CHECK(actions > 100);
    CHECK(moved > 500);
}

TEST_CASE("a component's texts are kept, and where they were written", "[machine][components]")
{
    Kept k(".decl hot(m: number) state\n\n  .comp Held(on(x: number)) {\n    .decl held(x: number)\n    held(x) :- on(x).\n}\n");
    REQUIRE(k.m.rules() == 0);
    k.give(".init h = Held(hot)");
    const auto told = k.m.rule(k.m.numbers().at(0));
    REQUIRE(told);
    CHECK(told->place == "t.dl:5:5");
    CHECK(told->text == "h.held(x) :- hot(x).");
    CHECK(k.m.declared().components.get("Held")->loc.line == 3);
    // One line, begun in the middle of it.
    k.give(".decl more(x: number) .comp One(on(x: number)) { .decl r(x: number) r(x) :- on(x). }");
    k.give(".init o = One(hot)");
    CHECK(k.m.place_of(k.m.newest()) == "t.dl:1:69");
    // Without an instance nothing is read of what is kept.
    const auto p = sql::parse_datalog("more(1).", "u.dl", &k.m.declared());
    REQUIRE(p);
    CHECK(p->texts.empty());
}

TEST_CASE("what a text defines is told once", "[machine][components]")
{
    Kept k(".decl hot(m: number) state\n.comp Outer(on(x: number)) { .comp Inner { .decl i(x: number) i(1). } .init in = Inner .decl r(x: number) r(x) :- on(x). }\n");
    CHECK(k.m.declared().components.size() == 1);
    // What only makes use of it does not define it, nor does one that uses the library.
    const auto p = sql::parse_datalog(".init o = Outer(hot)", "u.dl", &k.m.declared());
    REQUIRE(p);
    CHECK(p->components.size() == 0);
    const auto q = sql::parse_datalog(".use time .init h = time.Held<number>(hot)", "u.dl", &k.m.declared(), &k.library);
    REQUIRE(q);
    CHECK(q->components.size() == 0);
    CHECK(q->uses.size() == 1);
}

TEST_CASE("a rule's text has the names of its own instance", "[machine][components]")
{
    Kept k(".decl hot(x: number) state\n.decl on(x: number) state\n.comp C(on(x: number)) { .decl r(x: number) r(x) :- on(x). }\n.init a = C(hot)\n.init b = C(on)\n");
    std::set<std::string> texts;
    for (const uint64_t n: k.m.numbers()) texts.insert(k.m.rule(n)->text);
    CHECK(texts == std::set<std::string>{"a.r(x) :- hot(x).", "b.r(x) :- on(x)."});
}

TEST_CASE("the library's text that a machine has is the one it goes on with", "[machine][components][library]")
{
    const auto library = [](std::string text) {
        return sql::DatalogLibrary{[text](std::string_view name) { return name == "own" ? std::optional(text) : std::nullopt; }, {"own"}};
    };
    const std::string old = "// Old.\n.comp Base(on(x: number)) { .decl r(x: number) r(x) :- on(x). }\n.comp Both(on(x: number)) : Base(on) { .init in = Base(on) }\n";
    Kept k(library(old), ".use own\n.decl hot(x: number) state\n.init a = own.Both(hot)\n");
    k.library = library(".comp Both(on(x: number)) { .decl r(x: number) r(x + 1) :- on(x). }\n");
    // Named again, named by its text alone, and without a library at all.
    k.give(".use own\n.init b = own.Both(hot)\n");
    k.give(".init c = own.Both(hot)\n");
    const auto p = sql::parse_datalog(".use own\n.init d = own.Both(hot)\n", "t.dl", &k.m.declared());
    REQUIRE(p);
    k.step(1, "hot(7).");
    for (const char* r: {"a.r", "a.in.r", "b.r", "b.in.r", "c.r"}) CHECK(k.rows(r) == std::set<std::string>{"7"});
    // Somebody who does not know the machine, and has another text.
    const auto other = sql::parse_datalog(".use own", "o.dl", nullptr, &k.library);
    REQUIRE(other);
    const auto refused = k.m.declare(*other);
    REQUIRE(!refused);
    CHECK(refused.error().message() == "o.dl: the library's text 'own' is in use already, and is another one");

    k.library = library(".comp C { }\n.decl r(x: number)\n");
    const auto wrong = sql::parse_datalog(".use own", "w.dl", nullptr, &k.library);
    REQUIRE(!wrong);
    CHECK(wrong.error().message() == "library/own.dl:2:1: a text of the library has components only");
}

TEST_CASE("names that begin as a directive does", "[machine][components]")
{
    Kept k(".comp C { .decl overdue(x: number) .decl used(x: number) .decl over(x: number) .decl use(x: number) overdue(1). used(2). over(3). use(4). }\n"
           ".init a = C\n.decl r(x: number) r(x) :- a.overdue(x). r(x) :- a.used(x). r(x) :- a.over(x). r(x) :- a.use(x).\n");
    REQUIRE(k.refused == 0);
    k.step(1);
    CHECK(k.rows("r") == std::set<std::string>{"1", "2", "3", "4"});
}

TEST_CASE("the library: time.Held", "[machine][components][library]")
{
    size_t came = 0, held = 0;
    for (const uint64_t seed: seeds(200)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        const bool state = dice(2);
        Kept k(std::string(".use time\n.decl s(x: number) ") + (state ? "state" : "input") + "\n.decl on(x: number)\non(x) :- s(x), x != 9.\n");
        std::map<int, int64_t> since;
        std::set<int> on, spans;
        std::set<std::string> want_held;
        std::map<std::pair<int, int>, bool> told;               // of an x since it is on, a span
        const bool late = dice(3) == 0;                        // the instance comes when there is something already
        const std::string init = ".init h = time.Held<number>(on)\n";
        if (!late) k.give(init);
        bool made = !late;
        int64_t time = 10;
        std::string log;
        for (size_t step = 0; step < 25; step++) {
            time += int64_t(dice(4));
            std::string in, out;
            if (!made && step == 5) {
                k.give(init);
                made = true;
            }
            for (int x = 0; x < 3; x++) {
                if (dice(3)) continue;
                const std::string f = std::format("s({}). ", x);
                on.contains(x) ? out += f : in += f;
                if (!on.erase(x)) on.insert(x);
            }
            if (made && dice(4) == 0) {
                const int s = int(dice(6));
                (spans.contains(s) ? out : in) += std::format("h.span({}). ", s);
                if (!spans.erase(s)) spans.insert(s);
            }
            log += std::format("@{} +{} -{}\n", time, in, out);
            INFO(log);
            if (!in.empty()) k.give(in);
            if (!out.empty()) k.give(out, -1);
            // A step, and those that it asks for at the same time.
            std::set<std::string> now, want;
            size_t more = 0;
            do {
                REQUIRE(k.m.step(time));
                if (made) now.merge(k.rows("h.came"));
                REQUIRE(++more < 10);
            } while (k.m.waiting());
            if (!made) continue;
            for (int x = 0; x < 3; x++) {
                if (!on.contains(x)) {
                    since.erase(x);
                    std::erase_if(told, [&](const auto& t) { return t.first.first == x; });
                    continue;
                }
                since.emplace(x, time);
            }
            std::erase_if(told, [&](const auto& t) { return !spans.contains(t.first.second); });
            std::set<std::string> times, holds;
            for (const auto& [x, t]: since) {
                times.insert(std::format("{} {}", x, t));
                for (const int s: spans) {
                    if (time - t < s) continue;
                    holds.insert(std::format("{} {}", x, s));
                    if (!std::exchange(told[{x, s}], true)) want.insert(std::format("{} {}", x, s));
                }
            }
            REQUIRE(k.rows("h.since") == times);
            REQUIRE(k.rows("h.held") == holds);
            REQUIRE(now == want);
            came += want.size();
            held += holds.size();
        }
        REQUIRE(k.refused == 0);
    }
    CHECK(came > 1000);
    CHECK(held > 3000);
}

TEST_CASE("the library: time.Spans and time.Allen (V6)", "[machine][components][library]")
{
    std::map<std::string, size_t> seen;
    size_t apart = 0, never = 0;
    for (const uint64_t seed: seeds(120)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(".use time\n.decl at(x: number, a: number, b: number) input\n.init s = time.Spans<number>(at)\n.init h = time.Allen<number>(at, s.meet)\n.output h.how\n.output h.next\n");
        REQUIRE(k.refused == 0);
        // Few places and many ends that are equal; or long ones, far from 0 on either side.
        const int64_t wide = std::array<int64_t, 4>{8, 40, int64_t(1) << 33, int64_t(1) << 61}[dice(4)], from = dice(2) ? -wide / 2 : dice(2) ? 0 : -wide;
        std::map<int, std::pair<int64_t, int64_t>> is;
        std::string log;
        for (int64_t step = 1; step < 14; step++) {
            std::string in, out;
            for (int x = 0; x < 9; x++) {
                if (dice(3)) continue;
                if (const auto was = is.find(x); was != is.end()) {
                    out += std::format("at({}, {}, {}). ", x, was->second.first, was->second.second);
                    is.erase(was);
                    if (dice(2)) continue;
                }
                int64_t a = from + int64_t(dice.rnd() % uint64_t(wide)), b = from + int64_t(dice.rnd() % uint64_t(wide));
                if (a > b && dice(8)) std::swap(a, b);
                if (!is.empty() && dice(3) == 0) a = is.begin()->second.first;
                if (!is.empty() && dice(3) == 0) b = is.rbegin()->second.second;
                if (!is.empty() && dice(5) == 0) a = is.begin()->second.second;
                is[x] = {a, b};
                in += std::format("at({}, {}, {}). ", x, a, b);
            }
            log += std::format("@{} +{} -{}\n", step, in, out);
            INFO(log);
            k.step(step, in, out);
            std::set<std::string> meet, how, next;
            for (const auto& [x, p]: is) {
                const auto [a, b] = p;
                never += a >= b;
                for (const auto& [y, q]: is) {
                    const auto [c, d] = q;
                    if (x == y || a >= b || c >= d) continue;
                    if (b == c) next.insert(std::format("{} {}", x, y));
                    if (b <= c || d <= a) {
                        apart++;
                        continue;
                    }
                    meet.insert(std::format("{} {}", x, y));
                    const std::string r = a == c ? (b == d ? "equals" : b < d ? "starts" : "started")
                                        : b == d ? (a > c ? "finishes" : "finished")
                                        : a < c ? (b < d ? "overlaps" : "contains") : (b < d ? "during" : "overlapped");
                    how.insert(std::format("{} {} {}", x, y, r));
                    seen[r]++;
                }
            }
            REQUIRE(k.rows("s.meet") == meet);
            REQUIRE(k.rows("h.how") == how);
            REQUIRE(k.rows("h.next") == next);
        }
    }
    CHECK(seen.size() == 9);
    for (const auto& [r, n]: seen) CHECK(n > 300);
    CHECK(apart > 2000);
    CHECK(never > 100);
}

TEST_CASE("the library: tree.Tree and tree.Default", "[machine][components][library]")
{
    size_t circles = 0, values = 0, commons = 0;
    for (const uint64_t seed: seeds(200)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        const int n = 3 + int(dice(8));
        const bool wild = dice(3) == 0;            // any pairs; else a node lies below one with a smaller number
        Kept k(".use tree\n.decl up(x: number, y: number) input\n.decl says(x: number, v: number) input\n.init t = tree.Tree<number>(up)\n"
               ".init d = tree.Default<number, number>(t.within, t.depth, says)\n");
        REQUIRE(k.refused == 0);
        std::set<std::pair<int, int>> up, says;
        for (size_t step = 0; step < 8; step++) {
            const auto up_was = up, says_was = says;
            const auto flip = [&](auto& of, int x, int y) {
                if (!of.erase({x, y})) of.insert({x, y});
            };
            for (size_t i = step ? 2 : size_t(n); i-- > 0;) {
                const int x = int(dice(size_t(n)));
                if (!wild) {
                    const auto was = std::ranges::find(up, x, &std::pair<int, int>::first);
                    if (was != up.end()) flip(up, x, was->second);
                    else if (x) flip(up, x, int(dice(size_t(x))));
                }
                else flip(up, x, int(dice(size_t(n))));
                if (dice(2)) flip(says, int(dice(size_t(n))), int(dice(3)));
            }
            Changes c;
            c.of("up", up_was, up);
            c.of("says", says_was, says);
            k.step(int64_t(step), c.in, c.out);
            // The model: a walk up from each node.
            std::set<int> nodes;
            for (const auto& [x, y]: up) nodes.insert({x, y});
            std::map<int, std::set<int>> above;
            for (const int x: nodes) {
                std::vector<int> todo{x};
                while (!todo.empty()) {
                    const int at = todo.back();
                    todo.pop_back();
                    if (!above[x].insert(at).second) continue;
                    for (const auto& [a, b]: up) if (a == at) todo.push_back(b);
                }
            }
            std::set<std::string> within, depth, circle, parents, from, value;
            const auto text = [](auto... x) { std::string s; ((s += (s.empty() ? "" : " ") + std::to_string(x)), ...); return s; };
            for (const int x: nodes) {
                depth.insert(text(x, above[x].size()));
                size_t most = 0;
                for (const int y: above[x]) {
                    within.insert(text(x, y));
                    if (std::ranges::contains(says, y, &std::pair<int, int>::first)) most = std::max(most, above[y].size());
                }
                for (const int y: above[x]) {
                    if (above[y].size() != most) continue;
                    for (const auto& [node, v]: says) {
                        if (node != y) continue;
                        from.insert(text(x, y));
                        value.insert(text(x, v));
                    }
                }
            }
            for (const auto& [x, y]: up) {
                if (above[y].contains(x)) circle.insert(text(x));
                for (const auto& [a, b]: up) if (a == x && y < b) parents.insert(text(x, y, b));
            }
            REQUIRE(k.rows("t.within") == within);
            REQUIRE(k.rows("t.depth") == depth);
            REQUIRE(k.rows("t.circle") == circle);
            REQUIRE(k.rows("t.parents") == parents);
            REQUIRE(k.rows("d.from") == from);
            REQUIRE(k.rows("d.value") == value);
            for (size_t i = 0; i < 4 && !nodes.empty(); i++) {
                const int x = *std::next(nodes.begin(), ptrdiff_t(dice(nodes.size()))), y = *std::next(nodes.begin(), ptrdiff_t(dice(nodes.size())));
                size_t most = 0;
                std::set<int> want, got;
                for (const int z: above[x]) if (above[y].contains(z)) most = std::max(most, above[z].size());
                for (const int z: above[x]) if (above[y].contains(z) && above[z].size() == most) want.insert(z);
                const std::optional<Word> cells[] = {flow::word_of_int(x), flow::word_of_int(y), std::nullopt};
                REQUIRE(k.m.ask(size_t(k.m.declared().find_rel("t.common")), cells, [&](auto row) { got.insert(int(flow::int_of_word(row[2]))); }));
                REQUIRE(got == want);
                commons += want.size();
            }
            circles += circle.size();
            values += value.size();
        }
    }
    CHECK(circles > 100);
    CHECK(values > 2000);
    CHECK(commons > 1000);
}

TEST_CASE("the library: precedent.Precedent", "[machine][components][library]")
{
    size_t certain = 0, conflicts = 0, open = 0;
    for (const uint64_t seed: seeds(200)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        const std::vector<std::string> outcomes = dice(2) ? std::vector<std::string>{"yes", "no"} : std::vector<std::string>{"yes", "no", "later"};
        const int factors = 2 + int(dice(4));
        Kept k(".use precedent\n.decl level(c: number, f: symbol, n: number) input\n.decl favours(f: symbol, o: symbol) input\n"
               ".decl decided(c: number, o: symbol) input\n.decl asked(c: number) input\n.init j = precedent.Precedent<number>(level, favours, decided, asked)\n");
        INFO(k.last);
        REQUIRE(k.refused == 0);
        std::map<int, std::string> favours;
        std::string in;
        for (int f = 0; f < factors; f++) {
            favours[f] = dice.of(outcomes);
            in += std::format("favours(\"f{}\", \"{}\"). ", f, favours[f]);
        }
        std::map<std::pair<int, int>, int> level;
        std::map<int, std::string> decided;
        std::set<int> asked;
        std::set<std::string> there;                // the facts of all three
        k.give(in);
        for (size_t step = 0; step < 6; step++) {
            for (size_t i = step ? 3 : 12; i-- > 0;) {
                const std::pair at{int(dice(10)), int(dice(size_t(factors)))};
                if (!level.erase(at)) level[at] = 1 + int(dice(3));
            }
            for (size_t i = step ? 2 : 8; i-- > 0;) {
                const int c = int(dice(10)), a = int(dice(10));
                if (!decided.erase(c)) decided[c] = dice.of(outcomes);
                if (!asked.erase(a)) asked.insert(a);
            }
            std::set<std::string> facts;
            for (const auto& [at, n]: level) facts.insert(std::format("level({}, \"f{}\", {}). ", at.first, at.second, n));
            for (const auto& [c, o]: decided) facts.insert(std::format("decided({}, \"{}\"). ", c, o));
            for (const int c: asked) facts.insert(std::format("asked({}). ", c));
            std::string come, gone;
            for (const auto& f: facts) if (!there.contains(f)) come += f;
            for (const auto& f: there) if (!facts.contains(f)) gone += f;
            there = std::move(facts);
            k.step(int64_t(step), come, gone);
            const auto at = [&](int c, int f) { const auto l = level.find({c, f}); return l == level.end() ? 0 : l->second; };
            std::set<std::string> all, sure, maybe, follows, closest;
            for (const auto& [f, o]: favours) all.insert(o);
            for (const int c: asked) {
                std::set<std::string> say;
                std::map<int, int> far;
                for (const auto& [p, o]: decided) {
                    int lacks = 0;
                    for (int f = 0; f < factors; f++) lacks += favours[f] == o ? at(c, f) < at(p, f) : at(c, f) > at(p, f);
                    far[p] = lacks;
                    if (lacks) continue;
                    say.insert(o);
                    follows.insert(std::format("{} {} {}", c, p, o));
                }
                if (say.size() == 1) sure.insert(std::format("{} {}", c, *say.begin()));
                else for (const auto& o: say.empty() && all.size() > 1 ? all : say) maybe.insert(std::format("{} {}", c, o));
                certain += say.size() == 1;
                conflicts += say.size() > 1;
                open += say.empty();
                if (!say.empty() || far.empty()) continue;
                const int least = std::ranges::min(far | std::views::values);
                for (const auto& [p, n]: far) if (n == least) closest.insert(std::format("{} {} {}", c, p, n));
            }
            REQUIRE(k.rows("j.follows") == follows);
            REQUIRE(k.rows("j.outcome") == sure);
            REQUIRE(k.rows("j.outcome", true) == maybe);
            REQUIRE(k.rows("j.closest") == closest);
        }
    }
    CHECK(certain > 500);
    CHECK(conflicts > 100);
    CHECK(open > 500);
}

TEST_CASE("the library: cases.Cases", "[machine][components][library]")
{
    // Rules over open facts u0 .. u3 of a question say what comes out; the same said by a table of all the ways they can be.
    struct Rule {
        std::vector<std::pair<int, bool>> on;
        int says;
        bool operator()(unsigned way) const { return std::ranges::all_of(on, [&](const auto& l) { return bool(way >> l.first & 1) == l.second; }); }
    };
    size_t settled = 0, turns = 0, left = 0, at_once = 0, several = 0;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        const int unknown = 1 + int(dice(4));
        std::string text = ".use cases\n.decl q(c: number) input\n.decl out(c: number, n: number)\n.decl also(c: number, n: number)\n.decl way(c: number, n: number, f: fact)\n"
                           ".decl outcome(c: number, f: fact)\noutcome(c, fact out(c, n)) :- out(c, n).\n";
        // The numbers say in which order they are split, and need not follow each other.
        std::vector<int> number(static_cast<size_t>(unknown));
        for (int u = 0; u < unknown; u++) {
            number[size_t(u)] = u ? number[size_t(u) - 1] + 1 + int(dice(3)) : int(dice(3));
        }
        std::ranges::shuffle(number, dice.rnd);
        for (int u = 0; u < unknown; u++) {
            text += std::format(".decl u{0}(c: number) state open\nmay u{0}(c) :- q(c).\nway(c, {1}, fact u{0}(c)) :- q(c), gap u{0}(c).\nway(c, {1}, fact !u{0}(c)) :- q(c), gap u{0}(c).\n", u, number[size_t(u)]);
        }
        std::vector<Rule> rules;
        for (size_t i = 1 + dice(5); i-- > 0;) {
            Rule r{{}, int(dice(3))};
            for (int u = 0; u < unknown; u++) {
                if (dice(3) == 0) r.on.emplace_back(u, dice(2));
            }
            // By a relation between, at times.
            text += std::format("{}(c, {}) :- q(c)", dice(3) ? "out" : "also", r.says);
            for (const auto& [u, is]: r.on) text += std::format(", {}u{}(c)", is ? "" : "!", u);
            text += ".\n";
            rules.push_back(std::move(r));
        }
        text += "out(c, n) :- also(c, n).\n.init k = cases.Cases<number>(way, outcome)\n";
        INFO(text);
        Kept k(text);
        INFO(k.last);
        REQUIRE(k.refused == 0);
        constexpr int QUESTIONS = 3;
        for (int c = 0; c < QUESTIONS; c++) k.give(std::format("q({}).", c));
        std::map<std::pair<int, int>, bool> known;      // of a question and an unknown
        for (int64_t time = 1; time < 6; time++) {
            std::string facts;
            for (size_t i = dice(4); i-- > 0;) {
                const int c = int(dice(QUESTIONS)), u = int(dice(size_t(unknown)));
                known[{c, u}] = dice(2);
                facts += std::format("{}u{}({}).\n", known[{c, u}] ? "" : "!", u, c);
            }
            std::map<int, int> asked;
            for (size_t i = 1 + dice(3); i-- > 0;) {
                const int c = int(dice(QUESTIONS));
                const int work = std::array{100'000, 100'000, 300, 60}[dice(4)];
                asked[c] = std::max(asked[c], work);
                facts += std::format("k.ask({}, {}).\n", c, work);
            }
            INFO(facts);
            // At times the question comes once more while it is at work.
            size_t steps = 0;
            const size_t again = dice(3) ? 100 : dice(4);
            for (const auto& line: std::views::split(facts, '\n')) {
                if (const std::string l(std::string_view(line.begin(), line.end())); !l.empty()) k.give(l);
            }
            // What is derived in a step is of the states as they were before it.
            auto were = told(k.m, false).at("k.done");
            std::set<int> anew;
            do {
                if (steps == again) k.give(std::format("k.ask({}, {}).", asked.begin()->first, asked.begin()->second));
                k.step(time);
                REQUIRE(++steps < 100);
                const auto now = told(k.m, false);
                for (const auto& row: now.at("k.settled")) REQUIRE(std::ranges::contains(were, row.substr(0, 2)));
                were = now.at("k.done");
                for (const auto& [c, work]: asked) if (!std::ranges::contains(were, std::format("{} ", c))) anew.insert(c);
                // What comes out is told of the cases that are decided, and of no others.
                for (const auto& row: now.at("k.so")) {
                    REQUIRE(std::ranges::any_of(now.at("k.case"), [&](const auto& c) { return row.starts_with(c); }));
                }
            } while (k.m.waiting());
            const auto is_now = told(k.m, false);
            const auto rows = [&](const char* rel) { return std::set<std::string>(std::from_range, is_now.at(rel)); };
            const auto done = rows("k.done"), settles = rows("k.settled"), on = rows("k.turns_on"), open = rows("k.left"), cases = rows("k.case");
            for (const auto& [c, work]: asked) {
                INFO("of " << c << ", work " << work);
                REQUIRE(done.contains(std::format("{} ", c)));
                // It came to be done, though it had been: who asks waits for `+done`.
                REQUIRE(anew.contains(c));
                const auto say = [&](unsigned way) {
                    std::set<int> s;
                    for (const auto& r: rules) if (r(way)) s.insert(r.says);
                    return s;
                };
                std::vector<unsigned> ways;
                std::set<int> all{0, 1, 2}, turning;
                for (unsigned way = 0; way < 1u << unknown; way++) {
                    bool can = true;
                    for (int u = 0; u < unknown; u++) can &= !known.contains({c, u}) || known[{c, u}] == bool(way >> u & 1);
                    if (!can) continue;
                    ways.push_back(way);
                    for (int o = 0; o < 3; o++) if (!say(way).contains(o)) all.erase(o);
                    for (int u = 0; u < unknown; u++) if (!known.contains({c, u}) && say(way) != say(way ^ 1u << u)) turning.insert(u);
                }
                const std::string of = std::to_string(c) + " ";
                const bool part = std::ranges::any_of(open, [&](const auto& l) { return l.starts_with(of); });
                REQUIRE((!part || work < 100'000));
                left += part;
                at_once += ways.size() > 1 && cases.contains(of + "nil ");
                for (int o = 0; o < 3; o++) {
                    INFO("outcome " << o);
                    const bool is = settles.contains(std::format("{} fact out({}, {}) ", c, c, o));
                    REQUIRE((is ? all.contains(o) : part || !all.contains(o)));
                    settled += is;
                }
                several += all.size() > 1;
                for (int u = 0; u < unknown; u++) {
                    INFO("unknown " << u);
                    const bool is = on.contains(std::format("{} {} ", c, number[size_t(u)]));
                    REQUIRE((is ? turning.contains(u) : part || !turning.contains(u)));
                    turns += is;
                }
            }
        }
    }
    CAPTURE(settled, turns, left, at_once, several);
    CHECK(settled > 500);
    CHECK(turns > 500);
    CHECK(left > 100);
    CHECK(at_once > 100);
}

TEST_CASE("the library: need.Choice (N1, N2)", "[machine][components][library]")
{
    // Of a matter, rows that are there for certain, and those that hang on one of the open facts u(c, 0) .. u(c, 2).
    constexpr int MATTERS = 2, ACTS = 3, NEEDS = 2, OPEN = 3;
    using Serves = std::tuple<int, int, int, int, int, int>;    // c, a, k, gain, the open fact or -1, whether it is so
    using Never = std::tuple<int, int, int, int>;               // c, a, the open fact or -1, whether it is so
    const std::string text = ".use need\n.decl mat(c: number) input\n.decl num(n: number) input\n.decl u(c: number, n: number) state open\nmay u(c, n) :- mat(c), num(n).\n"
                             ".decl weight(k: symbol, w: number) input\n.decl s0(c: number, a: number, k: symbol, g: number, n: number) input\n"
                             ".decl s1(c: number, a: number, k: symbol, g: number, n: number) input\n.decl s(c: number, a: number, k: symbol, g: number, n: number) input\n"
                             ".decl n0(c: number, a: number, n: number) input\n.decl n1(c: number, a: number, n: number) input\n.decl n(c: number, a: number, n: number) input\n"
                             ".decl serves(c: number, a: number, k: symbol, g: number)\nserves(c, a, k, g) :- s(c, a, k, g, _).\n"
                             "serves(c, a, k, g) :- s1(c, a, k, g, n), u(c, n).\nserves(c, a, k, g) :- s0(c, a, k, g, n), !u(c, n).\n"
                             ".decl never(c: number, a: number)\nnever(c, a) :- n(c, a, _).\nnever(c, a) :- n1(c, a, n), u(c, n).\nnever(c, a) :- n0(c, a, n), !u(c, n).\n"
                             ".decl near(n: number) input\n.init h = need.Choice<number, number>(weight, serves, never)\nh.close(n) :- near(n).\n";
    size_t chosen = 0, conflicts = 0, stuck = 0, by_gap = 0, narrow = 0;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(text);
        INFO(k.last);
        REQUIRE(k.refused == 0);
        k.give("mat(0). mat(1). num(0). num(1). num(2).");
        std::set<std::string> there;
        for (int64_t time = 1; time < 6; time++) {
            const int weights[NEEDS] = {int(dice(4)), int(dice(4))}, close = int(dice(4));
            std::set<Serves> serves;
            std::set<Never> never;
            std::map<std::pair<int, int>, bool> known;
            for (int c = 0; c < MATTERS; c++) {
                for (size_t i = 1 + dice(7); i-- > 0;) {
                    const int on = dice(2) ? int(dice(OPEN)) : -1;
                    serves.emplace(c, int(dice(ACTS)), int(dice(NEEDS)), int(dice(9)) - 3, on, on < 0 ? 1 : int(dice(2)));
                }
                for (size_t i = dice(4); i-- > 0;) {
                    const int on = dice(3) ? int(dice(OPEN)) : -1;
                    never.emplace(c, int(dice(ACTS)), on, on < 0 ? 1 : int(dice(2)));
                }
                for (int u = 0; u < OPEN; u++) if (dice(3) == 0) known[{c, u}] = dice(2);
            }
            std::set<std::string> facts;
            for (int i = 0; i < NEEDS; i++) facts.insert(std::format("weight(\"k{}\", {}).\n", i, weights[i]));
            if (dice(3)) facts.insert(std::format("near({}).\n", close));
            else facts.insert(std::format("near({}).\nnear({}).\n", close, close / 2));
            for (const auto& [c, a, n, g, on, is]: serves) facts.insert(std::format("{}({}, {}, \"k{}\", {}, {}).\n", on < 0 ? "s" : is ? "s1" : "s0", c, a, n, g, std::max(on, 0)));
            for (const auto& [c, a, on, is]: never) facts.insert(std::format("{}({}, {}, {}).\n", on < 0 ? "n" : is ? "n1" : "n0", c, a, std::max(on, 0)));
            for (const auto& [of, is]: known) facts.insert(std::format("{}u({}, {}).\n", is ? "" : "!", of.first, of.second));
            std::string come, gone;
            for (const auto& f: facts) if (!there.contains(f)) come += f;
            for (const auto& f: there) if (!facts.contains(f)) gone += f;
            there = std::move(facts);
            INFO(come << "gone\n" << gone);
            k.step(time, come, gone);
            const auto must = k.rows("h.choice"), may = k.rows("h.choice", true), is_stuck = k.rows("h.stuck"), conflict = k.rows("h.conflict");
            // Whether there is a conflict is not itself in the gap.
            for (const char* const r: {"h.stuck", "h.conflict", "h.stake", "h.pulls"}) REQUIRE(!k.m.has_sides(size_t(k.m.declared().find_rel(r))));
            const auto stakes = k.rows("h.stake"), values = k.rows("h.value"), pulls = k.rows("h.pulls");
            for (int c = 0; c < MATTERS; c++) {
                INFO("matter " << c);
                std::set<int> acts;
                std::set<int> needs;
                for (const auto& s: serves) {
                    const int on = std::get<4>(s);
                    if (std::get<0>(s) != c || (on >= 0 && known.contains({c, on}) && known[{c, on}] != bool(std::get<5>(s)))) continue;
                    acts.insert(std::get<1>(s));
                    needs.insert(std::get<2>(s));
                }
                const auto named = [&](const std::set<std::string>& rows, int a) { return rows.contains(std::format("{} {}", c, a)); };
                size_t ways = 0;
                bool all_stuck = true, all_sure = true;
                int64_t stake = 0;
                std::map<int, std::pair<int64_t, int64_t>> range;
                std::set<int> last;
                for (int way = 0; way < 1 << OPEN; way++) {
                    bool can = true;
                    for (int u = 0; u < OPEN; u++) can &= !known.contains({c, u}) || known[{c, u}] == bool(way >> u & 1);
                    if (!can) continue;
                    ways++;
                    const auto so = [&](int on, int is) { return on < 0 || int(way >> on & 1) == is; };
                    std::map<int, std::set<std::pair<int, int>>> rows;      // of an act: need, gain
                    for (const int a: acts) rows[a];
                    for (const auto& [d, a, n, g, on, is]: serves) if (d == c && so(on, is)) rows[a].emplace(n, g);
                    std::map<int, int64_t> value;
                    for (const auto& [a, r]: rows) {
                        int64_t v = 0;
                        for (const auto& [n, g]: r) v += weights[n] * g;
                        const auto [it, first] = range.try_emplace(a, v, v);
                        it->second = {std::min(it->second.first, v), std::max(it->second.second, v)};
                        if (!std::ranges::any_of(never, [&](const Never& x) { return std::get<0>(x) == c && std::get<1>(x) == a && so(std::get<2>(x), std::get<3>(x)); })) {
                            value[a] = v;
                        }
                    }
                    last.clear();
                    for (const auto& [a, v]: value) {
                        if (std::ranges::none_of(value, [&](const auto& b) { return b.first != a && b.second > v + close; })) last.insert(a);
                    }
                    all_stuck &= value.empty();
                    for (const int a: last) REQUIRE((named(must, a) || named(may, a)));
                    for (const int a: acts) if (named(must, a)) REQUIRE(last == std::set{a});
                    if (last.size() > 1) {
                        const auto of = last | std::views::transform([&](int a) { return value[a]; });
                        stake = std::max(stake, std::ranges::max(of) - std::ranges::min(of));
                    }
                }
                for (const auto& [a, r]: range) {
                    // The interval has every value, and is the narrowest if no open fact is there twice.
                    const auto [least, most] = r;
                    std::set<int> facts_of;
                    std::set<std::pair<int, int>> gains;
                    bool twice = false;
                    for (const auto& [d, b, n, g, on, is]: serves) {
                        if (d != c || b != a) continue;
                        twice |= (on >= 0 && !facts_of.insert(on).second) || !gains.emplace(n, g).second;
                    }
                    const std::string of = std::format("{} {} ", c, a);
                    const auto row = std::ranges::find_if(values, [&](const auto& v) { return v.starts_with(of); });
                    REQUIRE(row != values.end());
                    int64_t l = 0, m = 0;
                    std::istringstream(row->substr(of.size())) >> l >> m;
                    INFO(*row << ", is " << least << " " << most);
                    REQUIRE((l <= least && m >= most));
                    if (!twice) REQUIRE((l == least && m == most));
                    narrow += !twice && l < m;
                }
                for (const auto& s: serves) all_sure &= std::get<0>(s) != c || std::get<4>(s) < 0 || known.contains({c, std::get<4>(s)});
                for (const auto& s: never) all_sure &= std::get<0>(s) != c || std::get<2>(s) < 0 || known.contains({c, std::get<2>(s)});
                const auto one = std::to_string(c);
                const bool in_gap = std::ranges::any_of(acts, [&](int a) { return named(may, a); });
                REQUIRE(conflict.contains(one) == in_gap);
                if (is_stuck.contains(one)) REQUIRE((all_stuck && !acts.empty()));
                const auto at_stake = std::ranges::find_if(stakes, [&](const auto& v) { return v.starts_with(one + " "); });
                REQUIRE((at_stake != stakes.end()) == in_gap);
                if (in_gap) REQUIRE(std::stoll(at_stake->substr(2)) >= stake);
                if (all_sure) {
                    for (const int a: acts) {
                        REQUIRE(named(must, a) == (last == std::set{a}));
                        REQUIRE(named(may, a) == (last.size() > 1 && last.contains(a)));
                    }
                    REQUIRE(is_stuck.contains(one) == (last.empty() && !acts.empty()));
                    if (in_gap) REQUIRE(std::stoll(at_stake->substr(2)) == stake);
                    std::set<std::string> want;
                    for (const int n: needs) {
                        std::map<int, int64_t> by;
                        for (const int a: acts) {
                            std::set<int> gains;
                            for (const auto& [d, b, m, g, on, is]: serves) {
                                if (d == c && b == a && m == n && (on < 0 || known[{c, on}] == bool(is))) gains.insert(g);
                            }
                            by[a] = std::accumulate(gains.begin(), gains.end(), 0) * weights[n];
                        }
                        const int64_t best = std::ranges::max(by | std::views::values);
                        for (const auto& [a, v]: by) if (v == best) want.insert(std::format("{} k{} {}", c, n, a));
                    }
                    std::set<std::string> have;
                    for (const auto& p: pulls) if (p.starts_with(one + " ")) have.insert(p);
                    REQUIRE(have == want);
                }
                chosen += std::ranges::any_of(acts, [&](int a) { return named(must, a); });
                conflicts += in_gap;
                stuck += is_stuck.contains(one);
                by_gap += ways > 1 && std::ranges::any_of(acts, [&](int a) { return named(must, a); });
            }
        }
    }
    CAPTURE(chosen, conflicts, stuck, by_gap, narrow);
    CHECK(chosen > 500);
    CHECK(conflicts > 500);
    CHECK(stuck > 50);
    CHECK(by_gap > 200);
    CHECK(narrow > 200);
}

TEST_CASE("the library: need.Level", "[machine][components][library]")
{
    for (const uint64_t seed: seeds(100)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(".use need\n.decl want(k: number, t: number) input\n.init l = need.Level<number>(want)\n");
        REQUIRE(k.refused == 0);
        std::map<int, int> target, is, trend;
        for (int64_t time = 1; time < 30; time++) {
            std::string come, gone;
            for (int n = 0; n < 3; n++) {
                if (dice(5) == 0) {
                    if (target.contains(n)) gone += std::format("want({}, {}). ", n, target[n]);
                    if (dice(4)) come += std::format("want({}, {}). ", n, target[n] = 100 + int(dice(50)) + int(time) * 100);
                    else target.erase(n);
                }
                if (dice(3)) continue;
                int least = 1000;
                for (size_t i = 1 + dice(2); i-- > 0;) {
                    const int v = int(dice(10));
                    least = std::min(least, v);
                    come += std::format("l.got({}, {}). ", n, v);
                }
                if (is.contains(n)) trend[n] = is[n] - least;
                is[n] = least;
            }
            INFO(come << " gone " << gone);
            k.step(time, come, gone);
            while (k.m.waiting()) k.step(time);
            std::set<std::string> off, was, now;
            for (const auto& [n, v]: is) {
                now.insert(std::format("{} {}", n, v));
                if (target.contains(n)) off.insert(std::format("{} {}", n, target[n] - v));
            }
            for (const auto& [n, d]: trend) was.insert(std::format("{} {}", n, d));
            REQUIRE(k.rows("l.is") == now);
            REQUIRE(k.rows("l.off") == off);
            REQUIRE(k.rows("l.trend") == was);
        }
    }
}

TEST_CASE("the library: question.Question (N3)", "[machine][components][library]")
{
    constexpr int MATTERS = 2, UNKNOWN = 3, LIMIT = 5;
    const std::string text = ".use question\n.decl mat(c: number) input\n.decl num(n: number) input\n.decl u(c: number, n: number) state open\nmay u(c, n) :- mat(c), num(n).\n"
                             ".decl way(c: number, n: number, f: fact)\nway(c, n, fact u(c, n)) :- gap u(c, n), mat(c), num(n).\nway(c, n, fact !u(c, n)) :- gap u(c, n), mat(c), num(n).\n"
                             ".decl worth(c: number, n: number, w: number) input\n.decl bad(c: number, n: number) input\n.decl wrong(g: fact)\nwrong(fact u(c, n)) :- u(c, n), bad(c, n).\n"
                             ".init q = question.Question<number>(way, worth, wrong)\nq.limit(5).\n+u(c, n) :- q.said(_, _, fact u(c, n)).\n+!u(c, n) :- q.said(_, _, fact !u(c, n)).\n";
    using At = std::pair<int, int>;                             // a matter and an unknown
    size_t answered = 0, late = 0, moot = 0, misses = 0, wrong = 0, several = 0, belated = 0, untried = 0, anew = 0, overtaken = 0;
    for (const uint64_t seed: seeds(200)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(text);
        INFO(k.last);
        REQUIRE(k.refused == 0);
        k.give("mat(0). mat(1). num(0). num(1). num(2).");
        std::map<At, int> worth;
        std::set<At> bad;
        std::map<At, bool> known;
        std::map<int, std::pair<int, int64_t>> waits;
        std::map<At, std::string> closed;
        std::set<std::tuple<int, int, bool, bool>> tried;       // and whether it is wrong
        std::set<std::tuple<int, int, bool>> said;
        std::set<At> put;
        int64_t time = 0;
        std::string story;
        for (int turn = 0; turn < 25; turn++) {
            time += 1 + int64_t(dice(4));
            std::string come, gone;
            std::set<std::tuple<int, int, bool>> answers;
            std::set<At> missed;
            std::set<int> again;
            // Nobody else speaks of what an answer is about to bring.
            const auto on_its_way = [&](int c, int n) {
                const auto of = [&](const auto& s) { return s.contains({c, n, false}) || s.contains({c, n, true}); };
                return of(said);
            };
            for (int c = 0; c < MATTERS; c++) {
                for (int n = 0; n < UNKNOWN; n++) {
                    if (dice(6) == 0) {
                        if (worth.contains({c, n})) gone += std::format("worth({}, {}, {}). ", c, n, worth[{c, n}]);
                        worth[{c, n}] = int(dice(5)) - 1 + turn * 10 * int(dice(2));
                        come += std::format("worth({}, {}, {}). ", c, n, worth[{c, n}]);
                    }
                    if (dice(10) == 0) {
                        if (bad.erase({c, n})) gone += std::format("bad({}, {}). ", c, n);
                        else { bad.insert({c, n}); come += std::format("bad({}, {}). ", c, n); }
                    }
                    const size_t luck = dice(24);
                    if (on_its_way(c, n)) continue;
                    if (luck == 0) { known[{c, n}] = dice(2); come += std::format("{}u({}, {}). ", known[{c, n}] ? "" : "!", c, n); }
                    else if (luck < 4 && known.contains({c, n})) {       // it is not known any more
                        gone += std::format("{}u({}, {}). ", known[{c, n}] ? "" : "!", c, n);
                        known.erase({c, n});
                    }
                }
                if (dice(2)) {
                    const int n = waits.contains(c) && dice(5) ? waits[c].first : int(dice(UNKNOWN));
                    const bool is = dice(2);
                    answers.emplace(c, n, is);
                    if (dice(5) == 0) answers.emplace(c, n, !is);
                }
                if (dice(8) == 0) missed.emplace(c, waits.contains(c) ? waits[c].first : int(dice(UNKNOWN)));
                if (dice(8) == 0) again.insert(c);
            }
            for (const auto& [c, n, is]: answers) come += std::format("q.answer({0}, {1}, fact {2}u({0}, {1})). ", c, n, is ? "" : "!");
            for (const auto& [c, n]: missed) come += std::format("q.misses({}, {}, \"no\"). ", c, n);
            for (const int c: again) come += std::format("q.again({}). ", c);
            // It is there from the step's beginning; what an answer brings is written at the end of the step that knows of it.
            for (int step = 0;; step++) {
                // While an answer is tried, the same may come to be known, or the question to be wrong.
                if (step && !tried.empty() && dice(4) == 0) {
                    const auto [c, n, is, no] = *tried.begin();
                    if (dice(2)) {
                        missed.emplace(c, n);
                        come += std::format("q.misses({}, {}, \"no\"). ", c, n);
                    }
                    else if (!known.contains({c, n}) && !on_its_way(c, n)) {
                        known[{c, n}] = is;
                        come += std::format("{}u({}, {}). ", is ? "" : "!", c, n);
                        overtaken++;
                    }
                }
                story += std::format("at {}, step {}: {} gone {}\n", time, step, come, gone);
                INFO(story);
                REQUIRE(step < 50);
                std::set<std::string> refuse, against;
                std::set<At> puts = std::exchange(put, {}), taken;
                const auto open = [&](int c, int n) { return !known.contains({c, n}); };
                const auto is_closed = [&](int c, int n, const char* how) { const auto it = closed.find({c, n}); return it != closed.end() && it->second == how; };
                const auto asked = [&](int c, int n) { return (waits.contains(c) && waits[c].first == n) || is_closed(c, n, "late"); };
                const auto refused = [&](int c, int n, bool is, const char* how) { refuse.insert(std::format("{0} {1} fact {2}u({0}, {1}) {3} ", c, n, is ? "" : "!", how)); };
                std::map<At, std::set<bool>> good;
                for (const auto& [c, n, is, no]: std::exchange(tried, {})) {
                    if (!asked(c, n)) refused(c, n, is, "not asked");
                    else if (!open(c, n)) refused(c, n, is, "not a way");
                    else if (no) {
                        refused(c, n, is, "wrong");
                        against.insert(std::format("{0} {1} fact u({0}, {1}) fact u({0}, {1}) ", c, n));
                        wrong++;
                    }
                    else good[{c, n}].insert(is);
                }
                std::set<std::tuple<int, int, bool>> says;
                for (const auto& [at, is]: good) {
                    if (is.size() > 1) {
                        for (const bool one: is) refused(at.first, at.second, one, "not one");
                        several++;
                        continue;
                    }
                    taken.insert(at);
                    says.emplace(at.first, at.second, *is.begin());
                    answered++;
                    belated += is_closed(at.first, at.second, "late");
                }
                std::vector<std::tuple<int, int, bool>> to_try;
                for (const auto& [c, n, is]: answers) {
                    if (!asked(c, n)) { refused(c, n, is, "not asked"); untried++; }
                    else if (!open(c, n)) refused(c, n, is, "not a way");
                    else to_try.emplace_back(c, n, is);
                }
                std::map<At, std::string> ends;
                for (int c = 0; c < MATTERS; c++) {
                    for (int n = 0; n < UNKNOWN; n++) {
                        const bool waiting = waits.contains(c) && waits[c].first == n;
                        if (taken.contains({c, n})) ends[{c, n}] = "answered";
                        else if (missed.contains({c, n}) && asked(c, n)) { ends[{c, n}] = "misses"; misses++; }
                        else if (waiting && !open(c, n)) { ends[{c, n}] = "moot"; moot++; }
                        else if (waiting && time >= waits[c].second + LIMIT) { ends[{c, n}] = "late"; late++; }
                    }
                }
                std::map<int, std::pair<int, int64_t>> next = waits;
                for (int c = 0; c < MATTERS; c++) {
                    if (waits.contains(c)) continue;
                    int best = 0, which = -1;
                    for (int n = 0; n < UNKNOWN; n++) {
                        const auto w = worth.find({c, n});
                        if (w != worth.end() && w->second > best && open(c, n) && !closed.contains({c, n})) { best = w->second; which = n; }
                    }
                    if (which >= 0) { next[c] = {which, time}; put.emplace(c, which); }
                }
                for (auto it = closed.begin(); it != closed.end();) {
                    if (again.contains(it->first.first)) { it = closed.erase(it); anew++; }
                    else ++it;
                }
                for (const auto& [at, how]: ends) {
                    if (next.contains(at.first) && waits.contains(at.first) && next[at.first].first == at.second) next.erase(at.first);
                    closed[at] = how;
                }
                waits = std::move(next);
                for (const auto& [c, n, is]: std::exchange(said, std::move(says))) known[{c, n}] = is;
                k.step(time, std::exchange(come, {}), std::exchange(gone, {}));
                for (const auto& [c, n, is]: to_try) tried.emplace(c, n, is, is && bad.contains({c, n}) && !(known.contains({c, n}) && known[{c, n}]));
                answers.clear();
                missed.clear();
                again.clear();
                const auto is = told(k.m, false);
                const auto rows = [&](const char* rel) { return std::set<std::string>(std::from_range, is.at(rel)); };
                std::set<std::string> w, c, p;
                for (const auto& [m, at]: waits) w.insert(std::format("{} {} {} ", m, at.first, at.second));
                for (const auto& [at, how]: closed) c.insert(std::format("{} {} {} ", at.first, at.second, how));
                for (const auto& [m, n]: puts) p.insert(std::format("{} {} ", m, n));
                REQUIRE(rows("q.refused") == refuse);
                REQUIRE(rows("q.against") == against);
                REQUIRE(rows("q.put") == p);
                REQUIRE(rows("q.waits") == w);
                REQUIRE(rows("q.closed") == c);
                if (!k.m.waiting() || dice(10) == 0) break;     // or time goes on before all is done
            }
        }
        REQUIRE(!k.m.has_sides(size_t(k.m.declared().find_rel("q.good"))));
    }
    CAPTURE(overtaken, answered, late, moot, misses, wrong, several, belated, untried, anew);
    CHECK(answered > 200);
    CHECK(late > 100);
    CHECK(moot > 50);
    CHECK(misses > 50);
    CHECK(wrong > 50);
    CHECK(several > 20);
    CHECK(belated > 20);
    CHECK(untried > 100);
    CHECK(anew > 50);
    CHECK(overtaken > 20);
}

TEST_CASE("the library: commit.Commit (N4)", "[machine][components][library]")
{
    constexpr int MATTERS = 5, ACTS = 3, REASONS = 3, SPAN = 6;
    const std::string text = ".use commit\n.decl like(c: number, p: number) input\n.decl mat(c: number) input\n.decl r(c: number, n: number) input\n.decl o(c: number) state open\n"
                             "may o(c) :- mat(c).\n.decl reason(c: number, f: fact)\nreason(c, fact r(c, n)) :- r(c, n).\nreason(c, fact o(c)) :- o(c).\nreason(c, fact !o(c)) :- mat(c), !o(c).\n"
                             ".init m = commit.Commit<number, number>(like, reason)\n";
    size_t bound_ = 0, pressed = 0, revised = 0, ended = 0, rested = 0, in_gap = 0, shaky = 0;
    for (const uint64_t seed: seeds(200)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(text);
        INFO(k.last);
        REQUIRE(k.refused == 0);
        REQUIRE(!k.m.has_sides(size_t(k.m.declared().find_rel("m.news"))));
        const bool span = dice(3);
        if (span) k.give(std::format("m.span({}).", SPAN));
        for (int c = 0; c < MATTERS; c++) k.give(std::format("mat({}).", c));
        std::set<std::pair<int, int>> like, given, rests;
        std::map<int, bool> open;
        std::map<int, int> bound;
        std::map<int, int64_t> since;
        std::map<int, std::set<int>> heard;                     // the reasons; -1 and -2: o is so, or not
        const auto known = [&](int c) {
            std::set<int> s;
            for (const auto& [d, n]: given) if (d == c) s.insert(n);
            if (open.contains(c)) s.insert(open[c] ? -1 : -2);
            return s;
        };
        int64_t time = 0;
        for (int turn = 0; turn < 30; turn++) {
            time += 1 + int64_t(dice(3));
            std::string come, gone;
            const auto like_was = like, given_was = given;
            for (size_t i = dice(3); i-- > 0;) {
                const std::pair p{int(dice(MATTERS)), int(dice(MATTERS))};
                if (!like.erase(p)) like.insert(p);
            }
            for (size_t i = dice(2); i-- > 0;) {
                const std::pair p{int(dice(MATTERS)), int(dice(REASONS))};
                if (!given.erase(p)) given.insert(p);
            }
            Changes changes;
            changes.of("like", like_was, like);
            changes.of("r", given_was, given);
            come += changes.in;
            gone += changes.out;
            if (dice(8) == 0) {
                const int c = int(dice(MATTERS));
                come += std::format("{}o({}). ", (open[c] = dice(2)) ? "" : "!", c);
            }
            std::map<int, std::set<int>> decide;
            for (size_t i = dice(4); i-- > 0;) decide[int(dice(MATTERS))].insert(int(dice(ACTS)));
            for (const auto& [c, acts]: decide) for (const int a: acts) come += std::format("m.decide({}, {}). ", c, a);
            INFO("at " << time << ": " << come << " gone " << gone);
            std::set<std::string> refused;
            const auto was = bound;
            const auto was_since = since;
            std::set<int> over;
            for (const auto& [c, t]: was_since) if (span && time >= t + SPAN) over.insert(c);
            std::map<int, int> take;
            for (const auto& [c, acts]: decide) {
                const auto now = known(c);
                const bool news = was.contains(c) && !std::ranges::includes(heard[c], now);
                const bool free = !was.contains(c) || news;
                for (const int a: acts) {
                    if (free ? acts.size() > 1 : was.at(c) != a) refused.insert(std::format("{} {} ", c, a));
                }
                if (free && acts.size() == 1) {
                    take[c] = *acts.begin();
                    revised += news && was.at(c) != take[c];
                }
            }
            pressed += refused.size();
            ended += over.size();
            for (const int c: over) {
                bound.erase(c);
                since.erase(c);
                heard.erase(c);
                std::erase_if(rests, [&](const auto& r) { return r.first == c; });
            }
            for (const auto& [c, a]: take) {
                bound[c] = a;
                since[c] = time;
                heard[c].insert_range(known(c));
                std::erase_if(rests, [&](const auto& r) { return r.first == c; });
                for (const auto& [d, p]: like) if (d == c && p != c && was.contains(p) && was.at(p) == a) rests.emplace(c, p);
                bound_++;
            }
            k.step(time, come, gone);
            {
                const auto is = told(k.m, false);
                REQUIRE(std::set<std::string>(std::from_range, is.at("m.refused")) == refused);
            }
            while (k.m.waiting()) k.step(time);
            k.step(time);                                       // what is derived, of the states as they are now
            std::set<std::string> b, s, r, must, may, news, costs, shaken;
            for (const auto& [c, a]: bound) b.insert(std::format("{} {}", c, a));
            for (const auto& [c, t]: since) s.insert(std::format("{} {}", c, t));
            for (const auto& [c, p]: rests) {
                r.insert(std::format("{} {}", c, p));
                if (bound.contains(p) && bound[p] != bound[c]) shaken.insert(std::format("{} {}", c, p));
            }
            for (int c = 0; c < MATTERS; c++) {
                std::set<int> acts;
                if (bound.contains(c)) acts.insert(bound[c]);
                else for (const auto& [d, p]: like) if (d == c && bound.contains(p)) acts.insert(bound[p]);
                for (const int a: acts) (acts.size() == 1 ? must : may).insert(std::format("{} {}", c, a));
                if (!bound.contains(c)) continue;
                if (!std::ranges::includes(heard[c], known(c))) news.insert(std::to_string(c));
                std::set<int> upon;
                std::vector<int> todo{c};
                while (!todo.empty()) {
                    const int p = todo.back();
                    todo.pop_back();
                    for (const auto& [d, q]: rests) if (q == p && upon.insert(d).second) todo.push_back(d);
                }
                costs.insert(std::format("{} {}", c, upon.size()));
            }
            rested += rests.size();
            in_gap += may.size();
            shaky += shaken.size();
            REQUIRE(k.rows("m.bound") == b);
            REQUIRE(k.rows("m.since") == s);
            REQUIRE(k.rows("m.rests") == r);
            REQUIRE(k.rows("m.follows") == must);
            REQUIRE(k.rows("m.follows", true) == may);
            REQUIRE(k.rows("m.cost") == costs);
            REQUIRE(k.rows("m.shaken") == shaken);
            std::set<std::string> new_of;
            for (const auto& row: k.rows("m.news")) new_of.insert(row.substr(0, 1));
            REQUIRE(new_of == news);
        }
    }
    CAPTURE(bound_, pressed, revised, ended, rested, in_gap, shaky);
    CHECK(bound_ > 1000);
    CHECK(pressed > 500);
    CHECK(revised > 100);
    CHECK(ended > 200);
    CHECK(rested > 200);
    CHECK(in_gap > 200);
    CHECK(shaky > 50);
}

TEST_CASE("the library: forecast.Forecast (F1)", "[machine][components][library]")
{
    constexpr int MATTERS = 3, ACTS = 2;
    const std::vector<std::string> MODELS{"a", "b", "none", "poor", "bad"};     // supposes something; nothing; has no work; supposes what cannot be
    // `op` may be so of every matter, for all that is known: it is no outcome until somebody says so.
    const std::string text = ".use forecast\n.decl mat(c: number) input\n.decl put(c: number, a: number) event\n.decl dec(c: number, a: number) state\n+dec(c, a) :- put(c, a).\n.decl undo(c: number) event\n"
                             "-dec(c, a) :- undo(c), dec(c, a).\n.decl op(c: number) state open\nmay op(c) :- mat(c).\n.decl act(c: number) action\nact(c) :- put(c, 7).\n"
                             ".decl out(c: number, o: fact)\nout(c, fact dec(c, a)) :- dec(c, a).\nout(c, fact op(c)) :- op(c).\n.decl model(s: symbol, work: number) input\n.decl guess(c: number, s: symbol, a: number) input\n"
                             ".decl under(c: number, s: symbol, f: fact)\nunder(c, s, fact put(c, a)) :- guess(c, s, a).\nunder(c, \"bad\", fact act(c)) :- mat(c).\n"
                             ".init p = forecast.Forecast<number>(model, under, out)\np.whole(\"none\").\nmat(0). mat(1). mat(2).\n";
    size_t foretold_ = 0, open_ = 0, cost_ = 0, refused_ = 0, late_ = 0, right_ = 0, self_ = 0, world_ = 0, does_ = 0, curved_ = 0, forgot = 0;
    for (const uint64_t seed: seeds(200)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(text);
        INFO(k.last);
        REQUIRE(k.refused == 0);
        using Set = std::set<std::string>;
        std::map<std::string, int> models;
        std::set<std::tuple<int, std::string, int>> guess;
        std::map<int, std::set<int>> dec;
        std::set<int> op, waits, fresh;
        std::map<int, Set> came;
        std::map<std::pair<int, std::string>, Set> foretold;
        std::map<std::pair<int, std::string>, std::string> unsaid;
        std::map<std::pair<int, std::string>, std::pair<std::string, Set>> answers;
        std::map<std::string, std::pair<int, int>> counts;
        std::optional<std::pair<int, int>> bar;
        int64_t time = 0;
        std::string story;
        for (int step = 0; step < 60; step++) {
            time += int64_t(dice(2));
            std::string come, gone;
            for (const auto& s: MODELS) {
                if (dice(step ? 15 : 2) == 0) {
                    const int work = s == "poor" ? 5 : 1000;
                    if (models.erase(s)) gone += std::format("model(\"{}\", {}). ", s, work);
                    else { models[s] = work; come += std::format("model(\"{}\", {}). ", s, work); }
                }
            }
            if (dice(3) == 0) {
                const std::tuple g{int(dice(MATTERS)), std::string(dice(3) ? "a" : "b"), int(dice(ACTS))};
                const bool there = guess.erase(g);
                if (!there) guess.insert(g);
                (there ? gone : come) += std::format("guess({}, \"{}\", {}). ", std::get<0>(g), std::get<1>(g), std::get<2>(g));
            }
            if (dice(12) == 0) {
                if (bar) gone += std::format("p.bar({}, {}). ", bar->first, bar->second);
                bar = {std::array{1, 400, 700}[dice(3)], 1 + int(dice(4))};
                come += std::format("p.bar({}, {}). ", bar->first, bar->second);
            }
            std::set<int> foresee, forget;
            std::map<int, std::set<int>> puts;
            std::set<int> undo;
            for (int c = 0; c < MATTERS; c++) {
                if (dice(4) == 0) foresee.insert(c);
                if (dice(14) == 0) forget.insert(c);
                if (dice(6) == 0) puts[c].insert(int(dice(ACTS)));
                if (dice(20) == 0) puts[c].insert(int(dice(ACTS)));
                if (dice(6) == 0) undo.insert(c);
                if (dice(15) == 0) {
                    const bool there = op.erase(c);
                    if (!there) op.insert(c);
                    (there ? gone : come) += std::format("op({}). ", c);
                }
            }
            for (const int c: foresee) come += std::format("p.foresee({}). ", c);
            for (const int c: forget) come += std::format("p.forget({}). ", c);
            for (const int c: undo) come += std::format("undo({}). ", c);
            for (const auto& [c, acts]: puts) for (const int a: acts) come += std::format("put({}, {}). ", c, a);
            story += std::format("at {}: {} gone {}\n", time, come, gone);
            INFO(story);
            const auto out = [&](int c) {
                Set s;
                for (const int a: dec[c]) s.insert(std::format("fact dec({}, {})", c, a));
                if (op.contains(c)) s.insert(std::format("fact op({})", c));
                return s;
            };
            // What is derived, of the states as the step began.
            Set right, missed, share, does, curved, late;
            std::map<std::string, std::pair<int, int>> more;
            for (int c = 0; c < MATTERS; c++) {
                if (!came.contains(c)) continue;
                std::map<std::string, bool> was;
                for (const auto& s: MODELS) {
                    const std::pair at{c, s};
                    if (foretold.contains(at)) was[s] = foretold[at] == came[c];
                    else if (unsaid.contains(at) && unsaid[at] != "refused") was[s] = false;
                }
                const bool some = std::ranges::any_of(was, [](const auto& w) { return w.second; });
                for (const auto& [s, is]: was) {
                    if (is) right.insert(std::format("{} {} ", c, s));
                    else missed.insert(std::format("{} {} {} ", c, s, some ? "self" : "world"));
                    if (fresh.contains(c)) {
                        more[s].first++;
                        more[s].second += !is;
                        (is ? right_ : some ? self_ : world_)++;
                    }
                }
            }
            bool few = false, any = false;
            std::optional<int> least;
            for (const auto& [s, n]: counts) {
                share.insert(std::format("{} {} ", s, 1000 * n.second / n.first));
                if (bar && n.first >= bar->second && 1000 * n.second / n.first < bar->first && s != "none") { does.insert(s + " "); any = true; }
            }
            for (const auto& [s, w]: models) {
                if (s == "none") continue;
                const auto n = counts.find(s);
                few = few || !bar || n == counts.end() || n->second.first < bar->second;
                if (n != counts.end()) least = std::min(least.value_or(9999), 1000 * n->second.second / n->second.first);
            }
            if (bar && !any && !few && least) curved.insert(std::format("{} ", *least));
            does_ += any;
            curved_ += !curved.empty();
            // And what the step does.
            for (const auto& [s, n]: more) {
                counts[s].first += n.first;
                counts[s].second += n.second;
            }
            const auto waited = waits;
            const auto said = std::exchange(answers, {});
            fresh.clear();
            std::set<int> begins;
            for (int c = 0; c < MATTERS; c++) {
                const auto is = out(c);
                const bool open = waited.contains(c) && !forget.contains(c);
                if (foresee.contains(c) && !waited.contains(c)) {
                    if (is.empty()) begins.insert(c);
                    else { late.insert(std::format("{} ", c)); late_++; }
                }
                if (begins.contains(c) || forget.contains(c)) {
                    std::erase_if(foretold, [&](const auto& f) { return f.first.first == c; });
                    std::erase_if(unsaid, [&](const auto& f) { return f.first.first == c; });
                    came.erase(c);
                    waits.erase(c);
                    forgot += forget.contains(c) && waited.contains(c);
                }
                if (begins.contains(c)) waits.insert(c);
                if (!open) continue;
                for (const auto& [at, answer]: said) {
                    if (at.first != c) continue;
                    if (answer.first == "done" && !answer.second.empty()) { foretold[at] = answer.second; foretold_++; }
                    else {
                        unsaid[at] = answer.first == "done" ? "open" : answer.first;
                        (answer.first == "done" ? open_ : answer.first == "cost" ? cost_ : refused_)++;
                    }
                }
                if (!is.empty()) {
                    came[c] = is;
                    waits.erase(c);
                    fresh.insert(c);
                }
            }
            for (const int c: undo) dec[c].clear();
            for (const auto& [c, acts]: puts) dec[c].insert_range(acts);
            for (const int c: begins) {
                for (const auto& [s, work]: models) {
                    auto& [how, set] = answers[{c, s}];
                    how = s == "bad" ? "refused" : s == "poor" ? "cost" : "done";
                    if (how != "done") continue;
                    set = out(c);
                    for (const auto& [d, of, a]: guess) if (d == c && of == s) set.insert(std::format("fact dec({}, {})", c, a));
                }
            }
            k.step(time, come, gone);
            const auto is = told(k.m, false);
            const auto rows = [&](const char* rel) { return Set(std::from_range, is.at(rel)); };
            Set f, u, m, w, t, n;
            for (const auto& [at, all]: foretold) for (const auto& o: all) f.insert(std::format("{} {} {} ", at.first, at.second, o));
            for (const auto& [at, how]: unsaid) u.insert(std::format("{} {} {} ", at.first, at.second, how));
            for (const auto& [c, all]: came) for (const auto& o: all) m.insert(std::format("{} {} ", c, o));
            for (const int c: waits) w.insert(std::format("{} ", c));
            for (const auto& [s, of]: counts) {
                t.insert(std::format("{} {} ", s, of.first));
                n.insert(std::format("{} {} ", s, of.second));
            }
            REQUIRE(rows("p.late") == late);
            REQUIRE(rows("p.foretold") == f);
            REQUIRE(rows("p.unsaid") == u);
            REQUIRE(rows("p.waits") == w);
            REQUIRE(rows("p.came") == m);
            REQUIRE(rows("p.right") == right);
            REQUIRE(rows("p.missed") == missed);
            REQUIRE(rows("p.tried") == t);
            REQUIRE(rows("p.wrong") == n);
            REQUIRE(rows("p.share") == share);
            REQUIRE(rows("p.does") == does);
            REQUIRE(rows("p.curved") == curved);
        }
        REQUIRE(!k.m.has_sides(size_t(k.m.declared().find_rel("p.is"))));
    }
    CAPTURE(foretold_, open_, cost_, refused_, late_, right_, self_, world_, does_, curved_, forgot);
    CHECK(foretold_ > 500);
    CHECK(open_ > 200);
    CHECK(cost_ > 200);
    CHECK(refused_ > 200);
    CHECK(late_ > 200);
    CHECK(right_ > 200);
    CHECK(self_ > 100);
    CHECK(world_ > 100);
    CHECK(does_ > 100);
    CHECK(curved_ > 100);
    CHECK(forgot > 20);
}

TEST_CASE("the library: a forecast is what the machine does, unless it acts against it (F2, F3)", "[machine][components][library]")
{
    // A way with holes, one place at a step. `brief` takes it that behind the next place there are none.
    const std::string walk = ".use forecast\n.decl case(c: number, from: number) input\n.decl road(x: number, y: number) input\n.decl hole(x: number) input\n.decl at(c: number, x: number) state\n"
                             ".decl brief(n: number) state\n.decl act(c: number, a: symbol) state\n+at(c, x) :- +case(c, x).\n.decl next(c: number, y: number)\nnext(c, y) :- at(c, x), road(x, y), !hole(x), !act(c, _).\n"
                             "-at(c, x) :- next(c, _), at(c, x).\n+at(c, y) :- next(c, y).\n+act(c, \"back\") :- at(c, x), hole(x).\n+act(c, \"on\") :- at(c, x), !hole(x), !road(x, _).\n"
                             "+act(c, \"on\") :- at(c, x), !hole(x), brief(_).\n.decl out(c: number, o: fact)\nout(c, fact act(c, a)) :- act(c, a).\n.decl model(s: symbol, work: number) input\n"
                             ".decl under(c: number, s: symbol, f: fact)\nunder(c, \"brief\", fact brief(1)) :- case(c, _).\n.init p = forecast.Forecast<number>(model, under, out)\n"
                             "model(\"brief\", 1000). model(\"whole\", 9000). p.whole(\"whole\"). p.bar(100, 5).\n+p.foresee(c) :- +case(c, _).\n";
    size_t foreseen = 0, short_of = 0;
    for (const uint64_t seed: seeds(40)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(walk);
        REQUIRE(k.refused == 0);
        std::string road;
        for (int x = 0; x < 40; x++) {
            if (x % 8 != 7) road += std::format("road({}, {}). ", x, x + 1);
            if (dice(8) == 0) road += std::format("hole({}). ", x);
        }
        k.step(1, road);
        for (int c = 0; c < 12; c++) {
            k.step(c + 2, std::format("case({}, {}).", c, dice(40)));
            while (k.m.waiting()) k.step(c + 2);
        }
        k.step(20);
        std::set<std::string> misses = k.rows("p.missed");
        for (const std::string& r: misses) REQUIRE(r.ends_with(" brief self"));
        size_t whole = 0;
        for (const std::string& r: k.rows("p.right")) whole += r.ends_with(" whole");
        REQUIRE(whole == k.rows("p.came").size());
        REQUIRE(whole > 5);
        foreseen += k.rows("p.right").size() - whole;
        short_of += misses.size();
    }
    CHECK(foreseen > 50);
    CHECK(short_of > 20);
    // Who does the other thing than foretold is not foreseen, however much work there is for it.
    Kept k(".use forecast\n.decl turn(c: number) event\n.decl act(c: number, a: symbol) state\n.decl model(s: symbol, work: number) input\nmodel(\"small\", 200). model(\"great\", 90000).\n"
           ".decl under(c: number, s: symbol, f: fact)\nunder(c, s, fact turn(c)) :- c = 1, s = \"small\".\nunder(c, s, fact turn(c)) :- c = 1, s = \"great\".\nunder(c, s, fact turn(c)) :- c = 2, s = \"small\".\n"
           "under(c, s, fact turn(c)) :- c = 2, s = \"great\".\n.decl out(c: number, o: fact)\nout(c, fact act(c, a)) :- act(c, a).\n.init p = forecast.Forecast<number>(model, under, out)\np.bar(1000, 2).\n"
           ".decl avoids(c: number)\navoids(c) :- p.foretold(c, _, f), f = fact act(_, \"yes\").\n+act(c, \"yes\") :- turn(c), !avoids(c).\n+act(c, \"no\") :- turn(c), avoids(c).\n");
    INFO(k.last);
    REQUIRE(k.refused == 0);
    k.step(1, "p.foresee(1). p.foresee(2).");
    while (k.m.waiting()) k.step(1);
    REQUIRE(k.rows("p.foretold").size() == 4);
    k.step(2, "turn(1). turn(2).");
    while (k.m.waiting()) k.step(2);
    k.step(3);
    CHECK(k.rows("act") == std::set<std::string>{"1 no", "2 no"});
    CHECK(k.rows("p.missed") == std::set<std::string>{"1 great world", "1 small world", "2 great world", "2 small world"});
    CHECK(k.rows("p.curved") == std::set<std::string>{"1000"});
}

TEST_CASE("the library: observer.Observer (O1 to O4)", "[machine][components][library]")
{
    // An act rests on some of the sources: places of states, some through several rules; an event; what nobody knows; and earlier acts, by the row that
    // keeps each of them. `st` is a state, `dt` a dated one, and a hand may write into either past the rules.
    constexpr int ACTS = 4, PLACES = 3;
    const auto text = [](int work) {
        return ".use observer\n.decl uses(c: number, s: symbol, k: number) input\n.decl go(c: number) event\n.decl in(k: number) input\n.decl w(s: symbol, k: number) event\n.decl u(s: symbol, k: number) event\n"
               ".decl st(k: number) state\n.decl dt(k: number) state dated\n.decl op(k: number) state open\n.decl num(k: number) input\nnum(0). num(1). num(2).\nmay op(k) :- num(k).\n"
               "+st(k) :- w(\"st\", k).\n-st(k) :- u(\"st\", k).\n+dt(k) :- w(\"dt\", k).\n-dt(k) :- u(\"dt\", k).\n.decl bound(c: number) state\n-bound(c) :- u(\"bound\", c).\n"
               ".decl src(s: symbol, k: number)\n.decl far(k: number)\nfar(k) :- st(k), num(k).\n.decl farther(k: number)\nfarther(k) :- far(k).\nsrc(\"st\", k) :- farther(k).\nsrc(\"dt\", k) :- dt(k).\nsrc(\"in\", k) :- in(k).\n"
               "src(\"op\", k) :- gap op(k), num(k).\nsrc(\"bound\", c) :- bound(c).\n"
               ".decl both(c: number)\nboth(c) :- go(c), uses(c, s, k), src(s, k), uses(c, t, j), src(t, j), uses(c, x, i), src(x, i), s < t, t < x.\n+sys_trace(fact both(c), " + std::to_string(work) + ") :- both(c).\n"
               ".decl own(f: fact)\nown(f) :- sys_end(f, _, _, _), f = fact both(_).\n.decl mark(f: fact, g: fact)\nmark(fact both(c), fact bound(c)) :- bound(c).\n.decl blind(f: fact, why: symbol, place: symbol)\n"
               ".decl failed(c: number, place: symbol) input\nblind(fact both(c), \"forecast\", p) :- failed(c, p).\n.init o = observer.Observer(own, mark, blind)\n+bound(c) :- +o.looked(fact both(c)).\n";
    };
    size_t looked_ = 0, mine_ = 0, strange_ = 0, closed_ = 0, through = 0, less_mine = 0, moved_in = 0, tainted_ = 0, off_ = 0, itself = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Kept k(text(1000)), small(text(1 + int(dice(9))));
        INFO(k.last);
        REQUIRE(k.refused == 0);
        using Set = std::set<std::string>;
        using Rest = std::set<std::array<std::string, 3>>;                      // where, kind, place
        std::map<int, std::array<int, 3>> uses;                                 // places of st, dt or in, bound or op
        std::map<int, std::array<std::string, 3>> of;
        std::set<int> in, op;
        std::map<std::string, std::map<int, bool>> rows{{"st", {}}, {"dt", {}}, {"bound", {}}};   // and whether a hand put it there
        std::map<std::string, bool> by_hand, by_rule;
        std::map<int, Rest> left;
        std::map<int, bool> tainted;                                            // by what is true and not by what the machine can see
        std::map<int, bool> kept_tainted;
        std::map<int, std::set<int>> upon;
        std::map<int, std::string> failed;
        std::set<std::string> off;
        std::string facts;
        for (int c = 0; c < ACTS; c++) {
            std::array<std::string, 3> s{dice(2) ? "bound" : "dt", dice(2) ? "in" : "op", "st"};
            of[c] = s;
            for (int i = 0; i < 3; i++) {
                uses[c][size_t(i)] = int(dice(s[size_t(i)] == "bound" ? ACTS : PLACES));
                facts += std::format("uses({}, \"{}\", {}). ", c, s[size_t(i)], uses[c][size_t(i)]);
            }
        }
        k.give(facts);
        small.give(facts);
        int64_t time = 0;
        std::string story = facts + "\n";
        for (int turn = 0; turn < 25; turn++) {
            time++;
            std::string come, gone;
            std::set<int> go, forget;
            const auto hand = [&](const std::string& s, int n) {
                come += std::format("{}({}). ", s, n);
                by_hand[s] = true;
                if (!rows[s].contains(n)) rows[s][n] = true;
            };
            // First what the world and hands do, and the rules' own writing; then, in a step of their own, the acts.
            for (int n = 0; n < PLACES; n++) {
                for (const std::string s: {"st", "dt"}) {
                    if (rows[s].contains(n) ? dice(6) == 0 : dice(2)) {
                        const bool there = rows[s].contains(n);
                        come += std::format("{}(\"{}\", {}). ", there ? "u" : "w", s, n);
                        if (there) rows[s].erase(n);
                        else rows[s][n] = false;
                        by_rule[s] = true;
                    }
                    else if (dice(60) == 0) hand(s, n);
                }
                if (dice(5) == 0) {
                    const bool there = in.erase(n);
                    if (!there) in.insert(n);
                    (there ? gone : come) += std::format("in({}). ", n);
                }
                if (dice(20) == 0) {
                    const bool there = op.erase(n);
                    if (!there) op.insert(n);
                    (there ? gone : come) += std::format("op({}). ", n);
                }
            }
            for (int c = 0; c < ACTS; c++) {
                if (dice(12) == 0 && rows["bound"].erase(c)) come += std::format("u(\"bound\", {}). ", c);
                else if (dice(80) == 0) hand("bound", c);
                if (of[c][0] == "bound" && dice(6) == 0) {                   // else none rests on itself: it would have had to be there before
                    const int to = int(dice(ACTS));
                    if (to != uses[c][0]) {
                        gone += std::format("uses({}, \"bound\", {}). ", c, uses[c][0]);
                        come += std::format("uses({}, \"bound\", {}). ", c, uses[c][0] = to);
                    }
                }
                if (dice(12) == 0) {
                    if (failed.contains(c)) gone += std::format("failed({}, \"{}\"). ", c, failed[c]);
                    const std::string p = dice(3) ? "self" : "world";
                    if (failed.contains(c) && dice(2)) failed.erase(c);
                    else come += std::format("failed({}, \"{}\"). ", c, failed[c] = p);
                }
            }
            if (dice(10) == 0) {
                const std::string part = std::array{"meets", "concludes", "acts"}[dice(3)];
                const bool there = off.erase(part);
                if (!there) off.insert(part);
                (there ? gone : come) += std::format("o.off(\"{}\"). ", part);
            }
            const auto both = [&](const std::string& facts, const std::string& less) {
                k.step(time, facts, less);
                small.step(time, facts, less);
                while (k.m.waiting() || small.m.waiting()) {
                    k.step(time);
                    small.step(time);
                }
            };
            both(come, gone);
            for (int c = 0; c < ACTS; c++) {
                if (dice(2)) go.insert(c);
                else if (dice(10) == 0) forget.insert(c);
            }
            std::string turns;
            for (const int c: go) turns += std::format("go({}). ", c);
            story += std::format("{}: {} gone {}\n   {}\n", time, come, gone, turns);
            INFO(story);
            k.step(time, turns);
            small.step(time, turns);
            const auto old = left;
            const auto rest_of = [&](int c, const auto& from) {
                Rest r;
                if (const auto it = from.find(c); it != from.end()) r = it->second;
                if (failed.contains(c)) r.insert({"nil", "forecast", failed[c]});
                return r;
            };
            std::map<int, Rest> now;
            std::map<int, std::set<int>> now_upon;
            std::map<int, bool> now_tainted;
            for (const int c: go) {
                Rest r;
                bool all = true, dirty = false;
                std::set<int> through_;
                for (size_t i = 0; i < 3; i++) {
                    const std::string s = of[c][i], g = std::format("fact {}({})", s, uses[c][i]);
                    const int n = uses[c][i];
                    if (s == "in") { all &= in.contains(n); continue; }
                    if (s == "op") { all &= !op.contains(n); r.insert({g, "open", "world"}); continue; }
                    if (!rows[s].contains(n)) { all = false; continue; }
                    const bool hand_ = rows[s][n];
                    dirty |= hand_ || (s == "bound" && old.contains(n) && kept_tainted[n]);
                    if (s == "dt") r.insert(hand_ ? std::array<std::string, 3>{g, "given", "unseen"} : std::array<std::string, 3>{g, "lost", "self"});
                    else if (by_hand[s]) r.insert({g, by_rule[s] ? "lost" : "given", "unseen"});
                    else if (s == "bound" && old.contains(n)) {
                        r.insert_range(rest_of(n, old));
                        through_.insert(n);
                        itself += n == c;
                        through++;
                    }
                    else r.insert({g, "lost", "self"});
                }
                if (!all || off.contains("meets")) continue;
                now[c] = r;
                now_upon[c] = through_;
                now_tainted[c] = dirty;
            }
            Set foreign, was_told;
            for (const auto& [c, r]: now) {
                left[c] = r;
                upon[c] = now_upon[c];
                tainted[c] = now_tainted[c];
                looked_++;
                tainted_ += tainted[c];
            }
            const auto is_strange = [&](const std::array<std::string, 3>& r) { return r[2] == "unseen" || (r[2] == "world" && r[1] != "open"); };
            for (const auto& [c, r]: now) {
                const Rest before = old.contains(c) ? old.at(c) : Rest{};
                std::set<std::string> where;
                for (const auto& one: rest_of(c, left)) if (is_strange(one)) where.insert(one[0]);
                for (const auto& one: r) {
                    if (!before.contains(one) && where.contains(one[0]) && !off.contains("concludes") && !off.contains("acts")) foreign.insert(std::format("fact both({}) {} {} {} ", c, one[0], one[1], one[2]));
                }
                if (!old.contains(c) || !rows["bound"].contains(c)) {
                    if (!old.contains(c) && !rows["bound"].contains(c)) {
                        rows["bound"][c] = false;
                        by_rule["bound"] = true;
                    }
                }
                kept_tainted[c] = tainted[c];
            }
            while (k.m.waiting() || small.m.waiting()) {
                k.step(time);
                small.step(time);
                const auto is = told(k.m, false);
                was_told.insert_range(is.at("o.foreign"));
            }
            REQUIRE(was_told == foreign);
            std::string drop;
            for (const int c: forget) {
                drop += std::format("o.forget(fact both({})). ", c);
                left.erase(c);
                upon.erase(c);
                tainted.erase(c);
            }
            if (!drop.empty()) story += "   " + drop + "\n";
            both(drop, "");
            k.step(time);
            small.step(time);
            Set l, u, looked, open, mine, stands, rest;
            const auto put = [&](Set& to, int c, const Rest& r) { for (const auto& one: r) to.insert(std::format("fact both({}) {} {} {} ", c, one[0], one[1], one[2])); };
            for (int c = 0; c < ACTS; c++) {
                const std::string f = std::format("fact both({}) ", c);
                if (left.contains(c)) { looked.insert(f); put(l, c, left[c]); }
                for (const int p: upon[c]) u.insert(f + std::format("fact both({}) ", p));
                const Rest r = rest_of(c, left);
                put(rest, c, r);
                const bool strange = std::ranges::any_of(r, is_strange);
                if (off.contains("concludes")) continue;
                if (!r.empty()) open.insert(f);
                if (!r.empty() && !strange) mine.insert(f);
                if (left.contains(c) && !strange && !off.contains("acts")) stands.insert(f);
                strange_ += strange;
                closed_ += r.empty() && left.contains(c);
            }
            const auto is = told(k.m, false), less = told(small.m, false);
            const auto all = [](const auto& from, const char* rel) { return Set(std::from_range, from.at(rel)); };
            REQUIRE(all(is, "bound") == all(less, "bound"));
            REQUIRE(all(is, "o.looked") == looked);
            REQUIRE(all(is, "o.left") == l);
            REQUIRE(all(is, "o.upon") == u);
            REQUIRE(all(is, "o.rest") == rest);
            REQUIRE(all(is, "o.open_to_me") == open);
            REQUIRE(all(is, "o.mine") == mine);
            REQUIRE(all(is, "o.stands") == stands);
            off_ += !off.empty();
            mine_ += mine.size();
            // O2, by what is true.
            for (int c = 0; c < ACTS; c++) {
                const std::string f = std::format("fact both({}) ", c);
                if (left.contains(c) && tainted[c]) REQUIRE((!mine.contains(f) && !stands.contains(f)));
            }
            // O3: less work concludes no more than more of it, and takes nothing for its own that is not.
            const auto less_stands = all(less, "o.stands"), of_less = all(less, "o.mine");
            REQUIRE(std::ranges::includes(stands, less_stands));
            less_mine += of_less.size();
            for (const auto& f: of_less) REQUIRE((mine.contains(f) || !open.contains(f)));
            moved_in += stands.size() - less_stands.size();
        }
    }
    CAPTURE(looked_, mine_, strange_, closed_, through, less_mine, moved_in, tainted_, off_, itself);
    CHECK(looked_ > 1000);
    CHECK(mine_ > 1000);
    CHECK(strange_ > 500);
    CHECK(through > 200);
    CHECK(less_mine > 100);
    CHECK(moved_in > 100);
    CHECK(tainted_ > 50);
    CHECK(itself > 10);
    CHECK(off_ > 100);
}
