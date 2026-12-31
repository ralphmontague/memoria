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

// A program that its rules change (docs/deem-program-design.md, 7).

#include "kept.hpp"

#include <memoria/ee/analysis.hpp>

namespace {

using Reader = Machine::Reader;

size_t relation(const Machine& m, const std::string& name)
{
    const int r = m.declared().find_rel(name);
    REQUIRE(r >= 0);
    return size_t(r);
}

struct Change {
    std::string name, text;
    int weight;
    auto operator<=>(const Change&) const = default;
};

void wish(Machine& m, const std::vector<Change>& of)
{
    for (const auto& c: of) {
        const Word cells[] = {m.symbols().intern(c.name), m.symbols().intern(c.text)};
        REQUIRE(m.change(relation(m, "sys_program"), cells, c.weight));
    }
}

std::unexpected<Error> no_fact() { return make_error(ErrorCode::INVALID_ARGUMENT, "a text has rules, and 's' is a state"); }

// The text in or out by the calls of somebody outside.
Expected<void> by_hand(Machine& m, const Reader& reader, const Change& c)
{
    LOGOS_TRY(auto p, reader(c.text, "{" + c.name + "}", m.declared()));
    if (c.weight > 0) {
        const auto no = [](const char* why) { return make_error(ErrorCode::INVALID_ARGUMENT, "{}", why); };
        if (!p.budgets.empty()) return no("a budget stays when a text goes");
        for (const auto& r: p.rels) {
            const int was = m.declared().find_rel(r.name);
            if (was >= 0 && ee::relations_with(r.name).empty() && !ee::same_declaration(m.declared().rels[size_t(was)], r)) return no("is declared already, and otherwise");
        }
        ee::Program is = p;
        is.rels = {};
        is.by_name.clear();
        for (const auto& r: p.rels) {
            if (m.declared().find_rel(r.name) < 0) is.add_rel(r);
        }
        LOGOS_TRY_VOID(m.declare(is));
    }
    for (const auto& r: p.rules) {
        if (c.weight > 0) {
            if (r.body.empty() && m.declared().rels[relation(m, r.head.rel)].is != ee::RelKind::plain) return no_fact();
            LOGOS_TRY(auto notes, m.add(r, p.file_of(r.loc)));
            (void)notes;
        }
        else if (auto gone = m.remove(r, p.file_of(r.loc), true); !gone && !std::string_view(gone.error().message()).contains("no such rule")) return gone;
    }
    return {};
}

// By its definition: what the texts that are to be there give, one after the other, a name whole or not at all. What was refused, and why.
std::set<std::pair<std::string, std::string>> by_hand(Machine& m, const Reader& reader, std::map<std::string, std::string>& texts, const std::map<std::string, std::vector<Change>>& wishes)
{
    std::set<std::pair<std::string, std::string>> refused;
    std::set<std::string> stay, firm;
    const auto all = [&](bool tries) -> bool {
        for (const int weight: {-1, 1}) {
            for (const auto& [name, changes]: wishes) {
                for (const auto& c: changes) {
                    if (c.weight != weight || stay.contains(name)) continue;
                    if (auto st = by_hand(m, reader, c); !st) {
                        REQUIRE(tries);
                        // Of a text that declares something, what is wrong with a rule by itself is said before what is wrong with it here.
                        refused.emplace(name, c.text.contains(".decl") ? "" : std::string(st.error().message()));
                        if (std::ranges::any_of(changes, [](const auto& c) { return c.weight < 0; })) {
                            // The old text stays, and those that were refused without it are tried with it.
                            std::erase_if(refused, [&](const auto& r) { return r.first != name && !firm.contains(r.first); });
                            stay = firm;
                            firm.insert(name);
                        }
                        stay.insert(name);
                        return false;
                    }
                }
            }
        }
        return true;
    };
    for (bool done = false; !done;) {
        REQUIRE(m.suppose());
        done = all(true);
        REQUIRE(m.drop());
    }
    all(false);
    for (const auto& [name, changes]: wishes) {
        if (stay.contains(name)) continue;
        for (const auto& c: changes) {
            if (c.weight > 0) texts[name] = c.text;
            else if (texts[name] == c.text) texts.erase(name);
        }
    }
    return refused;
}

// What there is, but for what is told of the texts themselves. A relation that only a refused text declared may be in one of the two machines.
std::map<std::string, Lines> without_texts(std::map<std::string, Lines> all)
{
    std::erase_if(all, [](const auto& is) { return is.second.empty() || is.first.contains("sys_program") || is.first == "sys_refused" || is.first == "sys_noted" || is.first == "the rest"; });
    return all;
}

std::set<std::pair<std::string, std::string>> pairs(Machine& m, const std::string& rel)
{
    std::set<std::pair<std::string, std::string>> out;
    m.rows(relation(m, rel), [&](auto row) { out.emplace(m.symbols().text(row[0]), m.symbols().text(row[1])); });
    return out;
}

}

// What one has and the other has not.
std::string apart(const std::map<std::string, Lines>& a, const std::map<std::string, Lines>& b, const std::string& one, const std::string& other)
{
    std::string out;
    for (const auto& [here, there, who]: {std::tuple(&a, &b, one), std::tuple(&b, &a, other)}) {
        for (const auto& [n, l]: *here) {
            for (const auto& line: l) {
                if (!there->contains(n) || !std::ranges::contains(there->at(n), line)) out += who + n + ": " + line + "\n";
            }
        }
    }
    return out;
}

TEST_CASE("a program is its texts (S1, S2)", "[machine][program]")
{
    size_t in = 0, out = 0, replaced = 0, refused = 0, kept = 0, backs = 0, supposed = 0, rows = 0;
    const Reader reader = deem::reader();
    for (const uint64_t seed: seeds(300, {46035, 58317})) {
        INFO("seed " << seed);
        Story story(seed, false);                       // a trace names the texts, and of the other machine there are none
        story.programmed = true;
        Dice& dice = story.dice;
        const auto a = story.made(), b = story.made();
        for (Machine* const m: {a.get(), b.get()}) {
            m->set_history(20);
            m->set_reader(reader);
        }
        std::vector<std::map<std::string, std::string>> texts{{}};             // after each step
        std::string log = story.decls;
        for (size_t step = 0; step < 12; step++) {
            Given g = story.some(a->time().value_or(0), step == 0);
            g.programs.clear();
            // Several names at once, one that gives way to another among them.
            std::map<std::string, std::vector<Change>> wishes;
            std::map<std::string, std::string> is = texts.back();
            for (const std::string name: {"p", "q", "r"}) {
                if (dice(2)) continue;
                Given one;
                story.program(one);
                std::string text;
                for (const auto& [n, t, w]: one.programs) text = w > 0 ? t : text;
                auto& to = wishes[name];
                if (is.contains(name)) to.push_back({name, is[name], -1});
                if (!text.empty() && text != (is.contains(name) ? is[name] : "")) to.push_back({name, text, 1});
                if (to.empty()) wishes.erase(name);
            }
            for (const auto& [r, w]: g.rules) log += (w > 0 ? "  + " : "  - ") + r + "\n";
            for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
            for (const auto& [n, cs]: wishes) for (const auto& c: cs) log += std::format("  {}program {}: {}\n", c.weight > 0 ? "+" : "-", n, c.text);
            log += std::format("step {}\n", g.time);
            INFO(log);
            REQUIRE(give(*a, g) == give(*b, g));
            const bool supposes = dice(5) == 0;
            for (size_t round = 0; round < (supposes ? 2 : 1); round++) {
                const bool tries = supposes && round == 0;
                if (tries) {
                    REQUIRE(a->suppose());
                    REQUIRE(b->suppose());
                    supposed++;
                }
                std::map<std::string, std::string> now = texts.back();
                for (const auto& [n, cs]: wishes) wish(*a, cs);
                const auto why = by_hand(*b, reader, now, wishes);
                for (Machine* const m: {a.get(), b.get()}) {
                    if (auto st = m->step(g.time); !st) FAIL(st.error().message());
                }
                {
                    const auto x = without_texts(told(*a, true)), y = without_texts(told(*b, true));
                    INFO(apart(x, y, "by texts ", "by hand "));
                    REQUIRE(x == y);
                }
                REQUIRE(pairs(*a, "sys_program") == std::set<std::pair<std::string, std::string>>(now.begin(), now.end()));
                std::set<std::pair<std::string, std::string>> said;
                for (const auto& line: told(*a, false)["sys_refused"]) {
                    for (const auto& [name, message]: why) {
                        if (line.contains("sys_program(\"" + name + "\"") && line.contains(message)) said.emplace(name, message);
                    }
                }
                std::string both;
                for (const auto& line: told(*a, false)["sys_refused"]) both += "  told " + line + "\n";
                for (const auto& [name, message]: why) both += "  want " + name + " " + message + "\n";
                INFO(both);
                REQUIRE(said == why);
                const Lines lines = told(*a, false)["sys_refused"];
                REQUIRE(size_t(std::ranges::count_if(lines, [](const auto& l) { return l.contains("sys_program("); })) == why.size());
                if (tries) {
                    REQUIRE(a->drop());
                    REQUIRE(b->drop());
                    continue;
                }
                refused += why.size();
                for (const auto& [n, cs]: wishes) {
                    const bool stays = std::ranges::any_of(why, [&](const auto& w) { return w.first == n; });
                    kept += stays && cs.size() > 1;
                    if (stays) continue;
                    replaced += cs.size() > 1;
                    in += cs.size() == 1 && cs[0].weight > 0;
                    out += cs.size() == 1 && cs[0].weight < 0;
                }
                texts.push_back(std::move(now));
            }
            for (const auto& [n, l]: told(*a, false)) rows += l.size();
            if (dice(4) == 0) {
                const size_t n = 1 + dice(std::min<size_t>(3, texts.size() - 1));
                for (size_t i = 0; i < n; i++) {
                    REQUIRE(a->back());
                    REQUIRE(b->back());
                }
                backs += n;
                log += std::format("back {}\n", n);
                {
                    // What was given for the step after waits. A rule from outside is in already, and by it a relation may have another side or one less; the
                    // text's is not.
                    auto x = without_texts(told(*a, false)), y = without_texts(told(*b, false));
                    for (auto* const of: {&x, &y}) std::erase_if(*of, [](const auto& is) { return is.first.starts_with("gap "); });
                    INFO(apart(x, y, "by texts ", "by hand "));
                    REQUIRE(x == y);
                }
                for (size_t i = 0; i < n; i++) {
                    if (auto st = a->forward(); !st) FAIL(st.error().message());
                    if (auto st = b->forward(); !st) FAIL(st.error().message());
                }
                REQUIRE(without_texts(told(*a, true)) == without_texts(told(*b, true)));
                REQUIRE(pairs(*a, "sys_program") == std::set<std::pair<std::string, std::string>>(texts.back().begin(), texts.back().end()));
            }
        }
    }
    CAPTURE(in, out, replaced, refused, kept, backs, supposed, rows);
    CHECK(in > 300);
    CHECK(out > 100);
    CHECK(replaced > 100);
    CHECK(refused > 100);
    CHECK(kept > 30);
    CHECK(backs > 300);
    CHECK(supposed > 200);
}

namespace {

const std::string TEXTS = ".decl i(x: number) input\n.decl d(x: number)\n.decl a(x: number) action\n.decl put(n: symbol, t: symbol) event\n.decl take(n: symbol) event\n"
                          ".decl why(n: symbol, w: symbol) action\n+sys_program(n, t) :- put(n, t).\n-sys_program(n, t) :- take(n), sys_program(n, t).\n"
                          "a(x) :- now(_), d(x).\nwhy(n, w) :- sys_refused(fact sys_program(n, _), w).\nwhy(n, w) :- sys_noted(fact sys_program(n, _), w).\n";

}

TEST_CASE("a text of rules without a reader is refused", "[machine][program]")
{
    Kept k(TEXTS + "i(1).\nsys_program(\"mine\", \"d(x) :- i(x).\").\n");
    k.step(1);
    CHECK(k.rows("sys_program").empty());
    CHECK(k.rows("why") == std::set<std::string>{"mine nobody here reads the texts of rules: 'sys_program' stays as it is"});
    k.m.set_reader(deem::reader());
    k.step(2, "sys_program(\"mine\", \"d(x) :- i(x).\").");
    CHECK(k.rows("d") == std::set<std::string>{"1"});
}

TEST_CASE("a rule of a text that somebody else took out, or has too", "[machine][program]")
{
    Kept k(TEXTS + "i(1). i(2).\n");
    k.m.set_reader(deem::reader());
    k.step(1, "put(\"p\", \"d(x) :- i(x), x < 2. d(x) :- i(x), x > 1.\").");
    k.step(1);
    REQUIRE(k.rows("d") == std::set<std::string>{"1", "2"});
    const auto numbers = k.m.numbers();
    REQUIRE(k.m.place_of(numbers.back()) == "{p}:1:22");
    REQUIRE(k.m.remove(numbers.back()));
    k.step(2);
    CHECK(k.rows("d") == std::set<std::string>{"1"});
    CHECK(k.rows("sys_program").size() == 1);
    // The same rule from outside is there twice, and stays when the text goes.
    k.step(3, "d(x) :- i(x), x < 2.");
    k.step(4, "take(\"p\").");
    k.step(4);
    CHECK(k.rows("sys_program").empty());
    CHECK(k.rows("d") == std::set<std::string>{"1"});
    CHECK(k.rows("why").empty());
}

TEST_CASE("a step past a limit takes the texts back that it put in", "[machine][program]")
{
    Kept k(TEXTS + ".decl n(x: number)\nn(x) :- i(x).\nn(x + 1) :- n(x), x < 3000.\n");
    k.m.set_reader(deem::reader());
    k.step(1);
    k.m.set_limits({.levels = {}, .work = 1000});
    k.give("i(1). sys_program(\"p\", \"d(x) :- i(x).\"). sys_program(\"q\", \"d(x :- i(x).\").");
    const size_t rules = k.m.rules();
    REQUIRE_FALSE(k.m.step(2));
    CHECK(k.m.rules() == rules);
    CHECK(k.rows("d").empty());
    CHECK(k.rows("why").empty());
    k.m.set_limits({});
    k.step(2);                                          // all that was given waits still
    CHECK(k.m.rules() == rules + 1);
    CHECK(k.rows("d") == std::set<std::string>{"1"});
    CHECK(k.rows("sys_program") == std::set<std::string>{"p d(x) :- i(x)."});
    CHECK(k.rows("why").size() == 1);
}

TEST_CASE("texts of one name: two are none, and the one that is there stays", "[machine][program]")
{
    Kept k(TEXTS + "i(1). i(2). i(3).\n");
    k.m.set_reader(deem::reader());
    const std::string one = "sys_program(\"p\", \"d(x) :- i(x), x = 1.\").", two = "sys_program(\"p\", \"d(x) :- i(x), x = 2.\").",
                      bad = "sys_program(\"p\", \"d(x) :- i(y).\").", twice = "'p' would have 2 texts: take the one that is there away in the same step";
    k.step(1, one + two);
    CHECK(k.rows("d").empty());
    CHECK(k.rows("why") == std::set<std::string>{"p " + twice});
    k.step(2, one);
    CHECK(k.rows("d") == std::set<std::string>{"1"});
    k.step(3, two);
    CHECK(k.rows("d") == std::set<std::string>{"1"});
    CHECK(k.rows("why") == std::set<std::string>{"p " + twice});
    k.step(4, bad, one);
    CHECK(k.rows("d") == std::set<std::string>{"1"});
    CHECK(k.rows("why") == std::set<std::string>{"p {p}:1:3: variable x in the head is not grounded"});
    CHECK(k.rows("sys_program").size() == 1);
    k.step(5, two, one);
    CHECK(k.rows("d") == std::set<std::string>{"2"});
    CHECK(k.rows("why").empty());
    // Of two names one takes the place of the other's rule, and has to wait for the other to have gone.
    k.step(6, "sys_program(\"q\", \".decl f(x: number) f(x) :- i(x), !d(x). d(x) :- i(x), x > 2.\").");
    k.step(7, "sys_program(\"o\", \"d(x) :- f(x).\").");
    CHECK(k.rows("sys_program").size() == 2);
    k.step(8, "sys_program(\"o\", \"d(x) :- f(x).\").", "sys_program(\"q\", \".decl f(x: number) f(x) :- i(x), !d(x). d(x) :- i(x), x > 2.\").");
    CHECK(k.rows("sys_program").size() == 2);
    CHECK(k.rows("why") == std::set<std::string>{"o {o}:1:1: nothing fills 'f': no rule, no fact, and it is no input"});
    // What was odd only as long as the name's old text was away is not told, since it stays.
    k.step(9, "sys_program(\"b\", \".decl e(x: number) e(x) :- i(x), x < 3.\").");
    CHECK(k.rows("why") == std::set<std::string>{"b {b}:1:20: no rule reads 'e', and it is no output"});
    k.step(10, "sys_program(\"a\", \"d(x) :- e(x).\"). sys_program(\"b\", \"e(x) :- i(y).\").", "sys_program(\"b\", \".decl e(x: number) e(x) :- i(x), x < 3.\").");
    CHECK(k.rows("why") == std::set<std::string>{"b {b}:1:3: variable x in the head is not grounded"});
    CHECK(k.rows("d") == std::set<std::string>{"1", "2"});
}

TEST_CASE("why a text closes a circle is told alike, whatever was asked before", "[machine][program]")
{
    const std::string rules = TEXTS + ".decl f(x: number) demand\n.decl g(x: number) demand\nf(x) :- g(x).\ng(x) :- h(x).\n.decl h(x: number)\nh(x) :- i(x).\ni(1).\n";
    std::set<std::string> told;
    for (const bool asks: {false, true}) {
        Kept k(rules);
        k.m.set_reader(deem::reader());
        k.step(1);
        if (asks) {
            const std::optional<Word> any[] = {std::nullopt};
            REQUIRE(k.m.ask(relation(k.m, "f"), any, [](auto) {}));
        }
        k.step(2, "sys_program(\"p\", \"h(x) :- i(x), !f(x).\").");
        for (const auto& w: k.rows("why")) told.insert(w);
    }
    CHECK(told == std::set<std::string>{"p {p}:1:1: the rule closes a circle through a negation:\n  h reads f, negated ({p}:1:1)\n  f reads g (t.dl:14:1)\n  g reads h (t.dl:15:1)"});         // no word of `circular`: they are on demand
}

TEST_CASE("which of two circles is told rests on the rules' places", "[machine][program]")
{
    // Both have two sides, whose relations in the circuit come with the first rule that needs them.
    Kept k(TEXTS + ".decl s(x: number) state open\n.decl f(x: number)\n.decl g(x: number)\nf(x) :- s(x), d(x).\ng(x) :- s(x), d(x).\ni(1).\n");
    k.m.set_reader(deem::reader());
    std::set<std::string> told;
    for (int i = 0; i < 3; i++) {
        k.step(i, "sys_program(\"p\", \"d(x) :- i(x), !f(x), !g(x).\").");
        for (const auto& w: k.rows("why")) told.insert(w);
        // The first one goes and comes back where it was, so it is the last one made.
        const std::string rule = "f(x) :- s(x), d(x).", lines(14, '\n');
        k.give(lines + rule, -1);
        k.give(lines + rule);
    }
    CHECK(told == std::set<std::string>{"p {p}:1:1: the rule closes a circle through a negation:\n  may d reads f, negated ({p}:1:1)\n  f reads d (t.dl:15:1)\n"
                                        "  d reads may f, negated ({p}:1:1)\n  may f reads may d (t.dl:15:1)" + IF_MEANT});
}

TEST_CASE("a circle through what stands beside a relation", "[machine][program]")
{
    // A key's labels and the other side of an open state are relations of their own in the circuit, and a rule that reads the one rests on the rules of the other.
    Kept k(TEXTS + ".decl b(x: number, v: symbol) key x\n.decl f(x: number)\none: b(x, \"v\") :- i(x), d(x).\nf(x) :- b(x, _).\ni(1).\n");
    k.m.set_reader(deem::reader());
    k.step(1, "sys_program(\"p\", \"d(x) :- i(x), !f(x).\").");
    CHECK(k.rows("why") == std::set<std::string>{"p {p}:1:1: the rule closes a circle through a negation:\n  d reads may f, negated ({p}:1:1)\n  may f reads may b (t.dl:15:1)\n"
                                                  "  'may b' has a key: whether a row of it stays rests on every other one with that key\n  may b reads b\n  b reads d (t.dl:14:6)" + IF_MEANT});
}

TEST_CASE("a circle through a state that several phases write names no key", "[machine][program]")
{
    Kept k(".phase one\n.phase two\n.phase three\n.decl i(x: number) input\n.decl s(x: number) state\n.decl d(x: number, v: symbol) key x\n.decl why(w: symbol) action\n"
           ".phase one\n-s(x) :- d(x, _).\n.phase two\n+s(x) :- i(x).\n"
           ".phase three\nwhy(w) :- sys_refused(_, w).\n");
    k.m.set_reader(deem::reader());
    k.step(1, "sys_program(\"p\", \".phase three\\nsys_over(\\\"one\\\", \\\"many\\\") :- s(1).\").");
    CHECK(k.rows("why") == std::set<std::string>{"{p}:2:1: the rule closes a circle through a negation:\n  sys_over reads s ({p}:2:1)\n  s reads -s, negated\n  -s reads d (t.dl:9:1)\n"
                                                  "  'd' has a key: whether a row of it stays rests on every other one with that key\n  d reads above, negated\n"
                                                  "  above reads over by any way, negated\n  over by any way reads sys_over"});
}

TEST_CASE("which of two circles is told does not rest on the order in which relations were declared", "[machine][program]")
{
    std::set<std::string> said;
    for (const std::string decls: {".decl a(x: number)\n.decl b(x: number)\n", ".decl b(x: number)\n.decl a(x: number)\n"}) {
        Kept k(".decl i(x: number) input\n" + decls + ".decl h(x: number)\na(x) :- h(x).\nb(x) :- h(x).\n");
        const auto st = k.m.add(deem::reader()("h(x) :- i(x), !b(x), !a(x).", "o", k.m.declared())->rules[0], "o");
        REQUIRE_FALSE(st);
        said.emplace(st.error().message());
    }
    CHECK(said == std::set<std::string>{"o:1:1: the rule closes a circle through a negation:\n  h reads a, negated (o:1:1)\n  a reads h (t.dl:5:1)" + IF_MEANT});
}

TEST_CASE("a circle through a rule that two texts have names the place that is told of it", "[machine][program]")
{
    Kept k(TEXTS + ".decl f(x: number)\ni(1).\n");
    k.m.set_reader(deem::reader());
    k.step(1, "sys_program(\"b\", \"// later in its line\nf(x) :- d(x).\").");
    k.step(2, "sys_program(\"a\", \"f(x) :- d(x).\").");
    k.step(3, "sys_program(\"z\", \"d(x) :- i(x), !f(x).\").");
    CHECK(k.rows("why") == std::set<std::string>{"z {z}:1:1: the rule closes a circle through a negation:\n  d reads f, negated ({z}:1:1)\n  f reads d ({a}:1:1)" + IF_MEANT});
    // The same is told outside.
    const auto st = k.m.add(deem::reader()("d(x) :- i(x), !f(x).", "o", k.m.declared())->rules[0], "o");
    REQUIRE_FALSE(st);
    CHECK(st.error().message() == "o:1:1: the rule closes a circle through a negation:\n  d reads f, negated (o:1:1)\n  f reads d ({a}:1:1)" + IF_MEANT);
}

TEST_CASE("what a text of a refused rule declares, and what is declared otherwise", "[machine][program]")
{
    Kept k(TEXTS + "i(1).\n.decl plain(x: number)\n.decl two(x: number, y: number)\n.decl in(x: number)\n.input in\n.decl st(x: number) state\n.decl ev(x: number) event\n"
                   "plain(x) :- in(x).\n+st(x) :- ev(x).\ntwo(x, x) :- in(x).\n");
    k.m.set_reader(deem::reader());
    // What is wrong with a rule by itself is found before anything is declared.
    k.step(1, "sys_program(\"p\", \".decl mine(x: number) mine(x) :- i(x). d(x) :- mine(y).\").");
    CHECK(k.rows("why") == std::set<std::string>{"p {p}:1:42: variable x in the head is not grounded"});
    CHECK(k.m.declared().find_rel("mine") < 0);
    int64_t at = 2;
    for (const std::string decl: {"plain(y: number)", "plain(x: symbol)", "plain(x: number, y: number)", "plain(x: number) event", "plain(x: number) state", "plain(x: number) demand", "plain(x: number) circular", "plain(x: number) least x",
                                  "plain(x: number) .input plain", "in(x: number)", "st(x: number) event", "st(x: number) state open", "st(x: number) state dated",
                                  "ev(x: number) event said", "ev(x: number)", "two(x: number, y: number) key x"}) {
        INFO(decl);
        k.step(at++, "sys_program(\"p\", \".decl " + decl + " d(x) :- i(x).\").");
        CHECK(k.rows("sys_program").empty());
        const auto why = k.rows("why");
        REQUIRE(why.size() == 1);
        INFO(*why.begin());
        CHECK(why.begin()->ends_with("is declared already, and otherwise"));
    }
    for (const std::string decl: {"plain(x: number)", "in(x: number) .input in", "st(x: number) state", "ev(x: number) event"}) {
        INFO(decl);
        k.step(at++, "sys_program(\"p\", \".decl " + decl + " d(x) :- i(x).\").");
        CHECK(k.rows("sys_program").size() == 1);
        k.step(at++, "", "sys_program(\"p\", \".decl " + decl + " d(x) :- i(x).\").");
    }
    // What is wrong with a rule by itself is said first also when all that the text declares is there from another time.
    const std::string bad = "sys_program(\"p\", \".decl own(x: number) d(x) :- i(x), !d(x). own(x) :- i(y).\").", good = "sys_program(\"p\", \".decl own(x: number) own(x) :- i(x).\").";
    k.step(at++, bad);
    const auto why = k.rows("why");
    REQUIRE(why.size() == 1);
    CHECK(why.begin()->contains("not grounded"));
    k.step(at++, good);
    CHECK(k.rows("sys_program").size() == 1);
    k.step(at++, bad, good);
    CHECK(k.rows("why") == why);
}

TEST_CASE("what a text has of the library is that text's, and comes and goes with it", "[machine][program]")
{
    Kept k(".decl hot(x: symbol) state\n.decl cold(x: symbol) state\n.decl num(x: number) state\n.decl whose(n: symbol, p: symbol)\nwhose(n, p) :- sys_rule(_, _, p, _, _, n), n != \"\".\n.output whose\n"
           ".decl why(w: symbol) action\nwhy(w) :- sys_refused(fact sys_program(_, _), w).\nhot(\"a\").\n");
    k.m.set_reader(deem::reader());
    const auto text = [](const std::string& name, const std::string& inst, const std::string& on, const std::string& of = "symbol") {
        return std::format("sys_program(\"{0}\", \".use time .init {1} = time.Held<{3}>({2}) .decl d(x: symbol) .output d\\nd(x) :- {1}.since(x, _). {1}.span(60).\").", name, inst, on, of);
    };
    int64_t at = 1;
    const auto step = [&](const std::string& facts, const std::string& gone = "") {
        k.step(at++, facts, gone);
        std::string why;
        k.m.actions([&](size_t, auto row) { why += std::string(k.m.symbols().text(row[0])); });
        k.step(at++);
        return why;
    };
    const auto whose = [&](const std::string& name) {
        size_t own = 0, library = 0;
        for (const auto& w: k.rows("whose")) {
            own += w.starts_with(std::format("{0} {{{0}}}:", name));
            library += w.starts_with(std::format("{0} {{{0}}}/library/time.dl:", name));
        }
        CHECK(own + library == k.rows("whose").size());
        CHECK(k.m.rules() == 2 + own + library);
        return std::pair(own, library);
    };
    using Counts = std::pair<size_t, size_t>;
    CHECK(step(text("p", "h", "hot")) == "");
    CHECK(whose("p") == Counts(2, 8));
    CHECK(k.rows("d") == std::set<std::string>{"a"});
    // Its instance is there: nobody else makes one of this name, on the same relation or on another.
    CHECK(step(text("q", "h", "hot")) == "{q}:1:11: there is an instance 'h' already");
    CHECK(step(text("q", "h", "cold")) == "{q}:1:11: there is an instance 'h' already");
    CHECK(whose("p") == Counts(2, 8));
    CHECK(step("", text("p", "h", "hot")) == "");
    CHECK(whose("p") == Counts(0, 0));
    // Now it is not, and another text may have one, as it was declared.
    CHECK(step(text("q", "h", "num", "number")) == "{q}/library/time.dl:12:11: relation 'h.since' is declared already, and otherwise");
    CHECK(step(text("q", "h", "cold")) == "");
    CHECK(whose("q") == Counts(2, 8));
    // One takes the other's place.
    CHECK(step(text("q", "h", "hot"), text("q", "h", "cold")) == "");
    CHECK(whose("q") == Counts(2, 8));
    CHECK(k.rows("d") == std::set<std::string>{"a"});
    // Twice in one text, and from outside.
    CHECK(step("sys_program(\"r\", \".use time .init u = time.Held<symbol>(hot) .init u = time.Held<symbol>(hot) .decl v(x: symbol) v(x) :- u.since(x, _).\").")
          == "{r}:1:44: there is an instance 'u' already");
    const auto outside = sql::parse_datalog(".use time .init h = time.Held<symbol>(hot)", "t.dl", &k.m.declared(), &k.library);
    REQUIRE_FALSE(outside);
    CHECK(std::string(outside.error().message()) == "t.dl:1:11: there is an instance 'h' already");
}

TEST_CASE("which of a rule's places goes", "[machine][program]")
{
    Kept k(".decl i(x: number) input\n.decl d(x: number)\ni(1).\n");
    k.m.set_reader(deem::reader());
    k.m.set_history(100);
    // The same rule, `line` lines down in `file`.
    const auto of = [&](const std::string& file, size_t line) {
        auto p = deem::reader()(std::string(line, '\n') + "d(x) :- i(x).", file, k.m.declared());
        REQUIRE(p);
        REQUIRE(p->rules.size() == 1);
        return p->rules[0];
    };
    int64_t at = 1;
    const auto add = [&](const std::string& file, size_t line) {
        REQUIRE(k.m.add(of(file, line), file));
        REQUIRE(k.m.step(at++));
    };
    const auto remove = [&](const std::string& file, size_t line, bool own = false) {
        const auto st = k.m.remove(of(file, line), file, own);
        REQUIRE(k.m.step(at++));
        return st.has_value();
    };
    const auto is = [&]() {
        REQUIRE(k.m.rules() == 2);         // i(1) is one
        const auto r = k.m.rule(k.m.numbers().back());
        REQUIRE(r);
        return std::format("{} {}", r->place, r->times);
    };
    // What was given for the last step goes with the step before it.
    const auto undone = [&]() {
        REQUIRE((k.m.back() && k.m.back()));
        const auto was = is();
        REQUIRE((k.m.forward() && k.m.forward()));
        CHECK(k.rows("d") == std::set<std::string>{"1"});
        return was;
    };
    REQUIRE(k.m.step(at++));
    add("x", 1);
    add("x", 4);
    CHECK(is() == "x:2:1 2");
    // The one that came last goes, though another of its file is told first.
    CHECK(undone() == "x:2:1 1");
    CHECK(is() == "x:2:1 2");
    CHECK(remove("x", 1));
    CHECK(is() == "x:5:1 1");
    CHECK(undone() == "x:2:1 2");
    // None is at this line: one of this file, and not another's, whichever is told first or came last.
    add("w", 0);
    add("y", 0);
    CHECK(is() == "w:1:1 3");
    CHECK(remove("x", 7));
    CHECK(is() == "w:1:1 2");
    CHECK(remove("w", 7));
    CHECK(is() == "y:1:1 1");
    CHECK(undone() == "w:1:1 2");
    // None of this file: the last one that no text has.
    add("z", 0);
    add("{t}", 0);
    CHECK(remove("other", 0));
    CHECK(is() == "y:1:1 2");
    CHECK(undone() == "y:1:1 3");
    // By its number the one that is told goes.
    add("y", 1);
    CHECK(is() == "y:1:1 3");
    REQUIRE(k.m.remove(k.m.numbers().back()));
    REQUIRE(k.m.step(at++));
    CHECK(is() == "y:2:1 2");
    add("a", 3);
    CHECK(is() == "a:4:1 3");
    REQUIRE(k.m.remove(k.m.numbers().back()));
    REQUIRE(k.m.step(at++));
    CHECK(is() == "y:2:1 2");
    add("y", 0);
    CHECK(is() == "y:1:1 3");
    CHECK(remove("y", 1));
    CHECK_FALSE(remove("other", 0, true));
    CHECK(is() == "y:1:1 2");
    CHECK(remove("other", 0));
    CHECK(is() == "{t}:1:1 1");
    CHECK_FALSE(remove("{u}", 0, true));
    CHECK(is() == "{t}:1:1 1");
    // One from outside is told before a text's, whatever its file is called.
    add("~x", 0);
    CHECK(is() == "~x:1:1 2");
    CHECK(remove("~x", 0, true));
    // What did not go is not what was done last, and nothing waits for a step by it.
    REQUIRE(k.m.add(deem::reader()("d(x) :- i(x), x > 0.", "x", k.m.declared())->rules[0], "x"));
    REQUIRE(k.m.step(at++));
    const auto last = k.m.last();
    CHECK_FALSE(k.m.remove(of("{u}", 0), "{u}", true));
    CHECK(k.m.last() == last);
    CHECK(k.m.why(relation(k.m, "d"), std::vector<Word>{flow::word_of_int(1)}));
    REQUIRE(k.m.remove(last));
    CHECK(remove("other", 0));
    CHECK(k.m.rules() == 1);
}

TEST_CASE("a rule supposes a text", "[machine][program][supposed]")
{
    Kept k(TEXTS + "i(1).\n.decl go(x: number) event\n.decl out(x: number) action\nout(x) :- d(x), now(_).\n"
                   "+sys_suppose(fact go(x), fact sys_program(\"p\", \"d(x) :- i(x).\"), 5000) :- go(x).\n"
                   ".decl would(x: number) state\n+would(x) :- sys_would(_, fact out(x)).\n.decl how(s: symbol) state\n+how(s) :- sys_supposed(_, s).\n");
    k.m.set_reader(deem::reader());
    k.step(1, "go(1).");
    k.step(2);
    k.step(3);
    CHECK(k.rows("how") == std::set<std::string>{"done"});
    CHECK(k.rows("would") == std::set<std::string>{"1"});
    CHECK(k.rows("d").empty());
    CHECK(k.rows("sys_program").empty());
}

TEST_CASE("whose a rule is that two texts have, or a text and somebody outside", "[machine][program]")
{
    // A trace goes on through the text whose rule it is, also when another one that had it is gone.
    Kept k(".decl i(x: number) input\n.decl d(x: number)\n.decl whose(x: symbol, p: symbol)\nwhose(n, p) :- sys_rule(_, _, p, _, _, n), n != \"\".\n.output whose\n.decl ask(x: number) event\n"
           "+sys_trace(fact d(1), 50) :- ask(_).\n.decl by(n: symbol) state\n-by(n) :- ask(_), by(n).\n+by(n) :- sys_step(_, fact d(1), _, fact sys_program(n, _)).\ni(1).\n.output d\n");
    k.m.set_reader(deem::reader());
    const auto text = [](const std::string& name, const std::string& more = "") { return "sys_program(\"" + name + "\", \"" + more + "d(x) :- i(x).\")."; };
    int64_t at = 1;
    const auto by = [&](const std::string& facts, const std::string& gone = "") {
        k.step(at++, facts, gone);
        k.step(at++, "ask(1).");
        k.step(at++);
        k.step(at++);
        const auto whose = k.rows("whose"), traced = k.rows("by");
        REQUIRE(k.rows("d") == std::set<std::string>{"1"});
        REQUIRE(whose.size() <= 1);
        if (whose.empty()) REQUIRE(traced.empty());
        else REQUIRE(traced == std::set<std::string>{whose.begin()->substr(0, whose.begin()->find(' '))});
        return whose.empty() ? "" : *whose.begin();
    };
    CHECK(by(text("p", "// later in its line\n")) == "p {p}:2:1");
    CHECK(by(text("q")) == "p {p}:2:1");
    CHECK(by("", text("p", "// later in its line\n")) == "q {q}:1:1");
    CHECK(by(text("b")) == "b {b}:1:1");
    CHECK(by("", text("b")) == "q {q}:1:1");
    // From outside as well: it would be there without the text. Somebody outside takes away what is from outside.
    CHECK(by("d(x) :- i(x).") == "");
    CHECK(k.m.rule(k.m.numbers().back())->times == 2);
    CHECK(by("", "d(x) :- i(x).") == "q {q}:1:1");
    CHECK(by("d(x) :- i(x).", text("q")) == "");
    CHECK(by(text("q")) == "");
    // Who takes away what a text gave leaves the text without it, and it takes no other's when it goes.
    CHECK(by("", "\n\nd(x) :- i(x).") == "q {q}:1:1");
    REQUIRE(k.m.remove(k.m.numbers().back()));
    CHECK(k.m.rules() == 5);
    k.give("d(x) :- i(x).");
    CHECK(by("", text("q")) == "");
}

namespace {

// By its definition: what `.budget` would say.
std::optional<size_t> least(const std::multimap<std::string, int64_t>& rows, const std::string& relation, const std::map<std::string, size_t>& own)
{
    std::optional<size_t> is;
    for (auto [it, end] = rows.equal_range(relation); it != end; ++it) is = std::min(is.value_or(SIZE_MAX), size_t(it->second));
    return is ? is : own.contains(relation) ? std::optional(own.at(relation)) : std::nullopt;
}

}

TEST_CASE("a row's budget is for both sides of a relation", "[machine][program][budget]")
{
    Kept k(".decl e(x: number, y: number) state\n.decl o(x: number, y: number) state open\nmay o(x, y) :- e(x, y).\n.decl reach(x: number, y: number)\n.output reach\n"
           "reach(x, y) :- o(x, y).\nreach(x, z) :- reach(x, y), o(y, z).\n.decl none(r: symbol, n: number)\n.output none\nnone(r, n) :- sys_budget(r, n).\n");
    k.step(1, "sys_budget(\"reach\", 2).");
    k.step(2, "e(1, 2). e(2, 3). e(3, 4). e(4, 5). e(5, 6).");
    CHECK(k.rows("reach").empty());
    CHECK(k.rows("reach", true).size() == 5 + 4);
    k.step(3, "", "sys_budget(\"reach\", 2).");
    CHECK(k.rows("reach", true).size() == 15);
}

TEST_CASE("a rule supposes a budget", "[machine][program][budget][supposed]")
{
    Kept k(".decl e(x: number, y: number) state\n.decl reach(x: number, y: number)\nreach(x, y) :- e(x, y).\nreach(x, z) :- reach(x, y), e(y, z).\n.output reach\n.decl go(n: number) event\n"
           ".decl out(n: number) action\nout(n) :- go(_), n = 0, sys_budget(\"reach\", 1).\n+sys_suppose(fact go(n), fact sys_budget(\"reach\", n), 5000) :- go(n).\n"
           ".decl how(n: number, s: symbol) state\n+how(n, s) :- sys_supposed(fact go(n), s).\n");
    k.step(1, "e(1, 2). e(2, 3). go(1). go(3).");
    k.step(2);
    k.step(3);
    CHECK(k.rows("how") == std::set<std::string>{"1 done", "3 done"});
    CHECK(k.rows("sys_budget").empty());
}

TEST_CASE("a wish that stands and was refused is told of once, whatever was taken back", "[machine][program][budget]")
{
    for (const bool back: {false, true}) {
        INFO(back);
        Kept k(".decl on(x: number) state\n.decl d(x: number)\nd(x) :- on(x).\n+sys_budget(\"d\", 0) :- on(_).\n.decl why(w: symbol) action\nwhy(w) :- sys_refused(_, w).\n");
        k.m.set_history(10);
        k.step(1, "on(1).");
        const Word row[] = {k.m.symbols().intern("d"), flow::word_of_int(0)};
        if (back) {
            REQUIRE(k.m.change(relation(k.m, "sys_budget"), row, -1));
            REQUIRE(k.m.take_back());
        }
        k.step(2);
        CHECK(k.rows("why") == std::set<std::string>{"a budget is a number of levels, 1 or more, not 0"});
        k.step(3);
        CHECK(k.rows("why").empty());
        CHECK_FALSE(k.m.waiting());
    }
}

TEST_CASE("a step that changes the program is gone back over: nothing was given since", "[machine][program]")
{
    // What is on demand cannot be asked for when a rule was changed, before the next step.
    for (const bool refused: {false, true}) {
        INFO(refused);
        Kept k(TEXTS + ".decl far(x: number, y: number) demand\nfar(x, y) :- i(x), i(y), d(x).\ni(1). i(2).\n");
        k.m.set_reader(deem::reader());
        k.m.set_history(10);
        k.step(1, "put(\"p\", \"d(x) :- i(x).\").");
        const std::optional<Word> cells[] = {flow::word_of_int(1), std::nullopt};
        const auto asked = [&] {
            size_t n = 0;
            if (const auto st = k.m.ask(relation(k.m, "far"), cells, [&](auto) { n++; }); !st) FAIL(st.error().message());
            return n;
        };
        CHECK(asked() == 0);
        if (refused) {
            k.m.set_limits({.levels = {}, .work = 1});
            const uint64_t last = k.m.last();
            CHECK_FALSE(k.m.step(2));
            k.m.set_limits({});
            CHECK(k.m.last() == last);
            CHECK(asked() == 0);
        }
        k.step(2);
        CHECK(asked() == 2);
        REQUIRE(k.m.back());
        CHECK(asked() == 0);
    }
}

TEST_CASE("a rule that comes and goes before a step is no change of it, with a history and without", "[machine][budget]")
{
    // w is read by the recursion, and is in it while the rule is there.
    const auto p = read(".decl i(x: number)\n.input i\n.decl up(x: number)\n.budget up 1\n.output up\n.decl w(x: number)\nup(x) :- i(x).\nup(x) :- w(x).\nup(x + 1) :- up(x), x < 8.\n"
                        "w(x) :- up(x), x > 100.\n");
    std::vector<uint64_t> work;
    for (const bool history: {false, true}) {
        for (const bool comes: {false, true}) {
            Machine m;
            if (history) m.set_history(10);
            REQUIRE(m.declare(p));
            for (size_t n = 0; n < 3; n++) REQUIRE(m.add(p.rules[n], "t.dl"));
            const auto give = [&](int x) {
                const Word row[] = {flow::word_of_int(x)};
                REQUIRE(m.change(size_t(m.declared().find_rel("i")), row, 1));
            };
            give(0);
            for (int t = 1; t < 12; t++) REQUIRE(m.step(t));
            CHECK(m.circuit().finished());
            if (comes) {
                REQUIRE(m.add(p.rules[3], "t.dl"));
                REQUIRE(m.remove(p.rules[3], "t.dl"));
            }
            give(8);
            REQUIRE(m.step(12));
            CHECK(m.circuit().finished());
            CHECK(told(m, false)["up"].size() == 9);
            work.push_back(m.circuit().stats().rows);
        }
    }
    CHECK(work[1] == work[0]);
    CHECK(work[2] == work[0]);
    CHECK(work[3] == work[0]);
}

TEST_CASE("a budget of a row is as `.budget` from outside (S4)", "[machine][program][budget]")
{
    size_t rows = 0, no = 0, cut = 0, changed = 0, backs = 0, supposed = 0;
    for (const uint64_t seed: seeds(200, {44975, 150716})) {
        INFO("seed " << seed);
        Story story(2 * seed + 1, false);
        story.programmed = story.budgeted = false;
        for (size_t at; (at = story.decls.find(" circular")) != std::string::npos;) story.decls.erase(at, 9);      // rounds are always limited, and no number stands for none
        Dice& dice = story.dice;
        const auto a = story.made(), b = story.made();
        const auto p = sql::parse_datalog("a(x, y) :- sys_budget(_, x), sys_refused(_, _), y = 1.", "t.dl", &a->declared());
        REQUIRE(p);
        REQUIRE(a->declare(*p));
        a->set_history(20);
        std::map<std::string, size_t> own;
        for (int d = 0; d < 5; d++) {
            if (const auto is = b->budget(relation(*b, std::format("d{}", d)))) own[std::format("d{}", d)] = *is;
        }
        std::multimap<std::string, int64_t> there;
        std::vector<std::multimap<std::string, int64_t>> steps{{}};         // the rows after each step
        size_t outside = 1;                                                 // the last step that `.budget` came before
        const auto alike = [](std::map<std::string, Lines> all) {
            std::erase_if(all, [](const auto& is) { return is.second.empty() || is.first.contains("sys_budget") || is.first == "sys_refused" || is.first == "sys_noted" || is.first == "the rest"; });
            return all;
        };
        const auto declare = [&](Machine& m, const std::string& rel, size_t n) {
            const auto of = read(std::format(".budget {} {}\n", rel, n));
            return bool(m.declare(of));
        };
        std::string log = story.decls;
        for (int step = 0; step < 14; step++) {
            const Given g = story.some(a->time().value_or(0), step == 0);
            for (const auto& [r, w]: g.rules) log += (w > 0 ? "  + " : "  - ") + r + "\n";
            for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
            REQUIRE(give(*a, g) == give(*b, g));
            if (dice(6) == 0) {
                const std::string rel = std::format("d{}", dice(5));
                const size_t n = 1 + dice(3);
                const bool is = declare(*a, rel, n);
                if (is) own[rel] = n, outside = steps.size();
                log += std::format("  .budget {} {}\n", rel, n);
            }
            auto then = there;
            size_t refused = 0;
            std::vector<std::pair<std::string, int64_t>> gone(there.begin(), there.end());
            Given of;
            for (const auto& [rel, n]: gone) {
                if (dice(3)) continue;
                of.budgets.emplace_back(rel, n, -1);
                then.erase(std::ranges::find(then, std::pair<const std::string, int64_t>(rel, n)));
            }
            std::set<std::pair<std::string, int64_t>> fresh;
            for (size_t i = dice(3); i-- > 0;) {
                const std::string rel = dice(8) ? std::format("d{}", dice(5)) : dice.of(std::vector<std::string>{"e", "s", "nope", "by d3", "now"});
                const int64_t n = std::array<int64_t, 6>{1, 1, 2, 3, 60, 0}[dice(6)];
                if (there.contains(rel) && std::ranges::any_of(there, [&](const auto& x) { return x.first == rel && x.second == n; })) continue;
                if (!fresh.emplace(rel, n).second) continue;
                of.budgets.emplace_back(rel, n, 1);
                if (rel[0] == 'd' && n > 0 && !story.decls.contains(rel + "(x: number, y: number) demand")) then.emplace(rel, n);
                else refused++;
            }
            for (const auto& [rel, n, w]: of.budgets) log += std::format("  {}sys_budget({}, {})\n", w > 0 ? "+" : "-", rel, n);
            log += std::format("step {}\n", g.time);
            INFO(log);
            give(*a, of);
            std::map<std::string, std::optional<size_t>> now;
            for (int d = 0; d < 5; d++) {
                const std::string rel = std::format("d{}", d);
                now[rel] = least(then, rel, own);
                if (now[rel] != b->budget(relation(*b, rel)) && (now[rel] || b->budget(relation(*b, rel)) != 1'000'000)) {
                    REQUIRE(declare(*b, rel, now[rel].value_or(1'000'000)));
                    changed++;
                }
            }
            if (dice(5) == 0) {
                // Supposed first, and all is as it was.
                REQUIRE(a->suppose());
                REQUIRE(a->step(g.time));
                REQUIRE(a->drop());
                for (int d = 0; d < 5; d++) REQUIRE(a->budget(relation(*a, std::format("d{}", d))) == least(there, std::format("d{}", d), own));
                supposed++;
            }
            for (Machine* const m: {a.get(), b.get()}) {
                if (auto st = m->step(g.time); !st) FAIL(st.error().message());
            }
            for (const auto& [rel, n]: now) {
                INFO(rel);
                REQUIRE(a->budget(relation(*a, rel)) == n);
            }
            {
                const auto x = alike(told(*a, true)), y = alike(told(*b, true));
                INFO(apart(x, y, "by rows ", "by .budget "));
                REQUIRE(x == y);
            }
            REQUIRE(told(*a, false)["sys_refused"].size() == refused);
            REQUIRE(told(*a, false)["sys_budget"].size() == then.size());
            there = std::move(then);
            rows += there.size();
            no += refused;
            for (const auto& l: told(*a, false)["sys_unfinished"]) cut += !l.empty();
            steps.push_back(there);
            if (dice(4) == 0) {
                // `.budget` does not go back: the steps before it would be made again with it.
                const size_t n = 1 + dice(std::min<size_t>(3, steps.size() - outside));
                for (size_t i = 0; i < n; i++) REQUIRE(a->back());
                backs += n;
                // What the program says itself since then, it says there too.
                for (const auto& [rel, is]: now) REQUIRE(a->budget(relation(*a, rel)) == least(steps[steps.size() - 1 - n], rel, own));
                for (size_t i = 0; i < n; i++) REQUIRE(a->forward());
                for (const auto& [rel, is]: now) REQUIRE(a->budget(relation(*a, rel)) == is);
                const auto x = alike(told(*a, true)), y = alike(told(*b, true));
                INFO(std::format("{} back and again\n", n) << apart(x, y, "by rows ", "by .budget "));
                REQUIRE(x == y);
            }
        }
    }
    CAPTURE(rows, no, cut, changed, backs, supposed);
    CHECK(rows > 500);
    CHECK(no > 100);
    CHECK(changed > 500);
    CHECK(backs > 100);
    CHECK(supposed > 100);
}
