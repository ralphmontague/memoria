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
    LOGOS_TRY(auto p, reader(c.text, "<" + c.name + ">", m.declared()));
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
        else if (auto gone = m.remove(r, p.file_of(r.loc)); !gone && !std::string_view(gone.error().message()).contains("no such rule")) return gone;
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

TEST_CASE("a program is its texts (S1, S2)", "[machine][program]")
{
    size_t in = 0, out = 0, replaced = 0, refused = 0, kept = 0, backs = 0, supposed = 0, rows = 0;
    const Reader reader = deem::reader();
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Story story(seed);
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
                REQUIRE(without_texts(told(*a, true)) == without_texts(told(*b, true)));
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
                REQUIRE(told(*a, false)["sys_refused"].size() == why.size());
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
                REQUIRE(without_texts(told(*a, false)) == without_texts(told(*b, false)));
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
    REQUIRE(k.m.place_of(numbers.back()) == "<p>:1:22");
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
    CHECK(k.rows("why") == std::set<std::string>{"p <p>:1:3: variable x in the head is not grounded"});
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
    CHECK(k.rows("why") == std::set<std::string>{"o <o>:1:1: nothing fills 'f': no rule, no fact, and it is no input"});
    // What was odd only as long as the name's old text was away is not told, since it stays.
    k.step(9, "sys_program(\"b\", \".decl e(x: number) e(x) :- i(x), x < 3.\").");
    CHECK(k.rows("why") == std::set<std::string>{"b <b>:1:20: no rule reads 'e', and it is no output"});
    k.step(10, "sys_program(\"a\", \"d(x) :- e(x).\"). sys_program(\"b\", \"e(x) :- i(y).\").", "sys_program(\"b\", \".decl e(x: number) e(x) :- i(x), x < 3.\").");
    CHECK(k.rows("why") == std::set<std::string>{"b <b>:1:3: variable x in the head is not grounded"});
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
    CHECK(told == std::set<std::string>{"p <p>:1:1: the rule closes a circle through a negation:\n  h reads f, negated (<p>:1:1)\n  f reads g (t.dl:14:1)\n  g reads h (t.dl:15:1)"});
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
    CHECK(told == std::set<std::string>{"p <p>:1:1: the rule closes a circle through a negation:\n  may d reads f, negated (<p>:1:1)\n  f reads d (t.dl:15:1)\n"
                                        "  d reads may f, negated (<p>:1:1)\n  may f reads may d (t.dl:15:1)"});
}

TEST_CASE("a circle through what stands beside a relation", "[machine][program]")
{
    // A key's labels and the other side of an open state are relations of their own in the circuit, and a rule that reads the one rests on the rules of the other.
    Kept k(TEXTS + ".decl b(x: number, v: symbol) key x\n.decl f(x: number)\none: b(x, \"v\") :- i(x), d(x).\nf(x) :- b(x, _).\ni(1).\n");
    k.m.set_reader(deem::reader());
    k.step(1, "sys_program(\"p\", \"d(x) :- i(x), !f(x).\").");
    CHECK(k.rows("why") == std::set<std::string>{"p <p>:1:1: the rule closes a circle through a negation:\n  d reads may f, negated (<p>:1:1)\n  may f reads may b (t.dl:15:1)\n"
                                                  "  'may b' has a key: whether a row of it stays rests on every other one with that key\n  may b reads b (:0:0)\n  b reads d (t.dl:14:6)"});
}

TEST_CASE("what a text of a refused rule declares, and what is declared otherwise", "[machine][program]")
{
    Kept k(TEXTS + "i(1).\n.decl plain(x: number)\n.decl two(x: number, y: number)\n.decl in(x: number)\n.input in\n.decl st(x: number) state\n.decl ev(x: number) event\n"
                   "plain(x) :- in(x).\n+st(x) :- ev(x).\ntwo(x, x) :- in(x).\n");
    k.m.set_reader(deem::reader());
    // What is wrong with a rule by itself is found before anything is declared.
    k.step(1, "sys_program(\"p\", \".decl mine(x: number) mine(x) :- i(x). d(x) :- mine(y).\").");
    CHECK(k.rows("why") == std::set<std::string>{"p <p>:1:42: variable x in the head is not grounded"});
    CHECK(k.m.declared().find_rel("mine") < 0);
    int64_t at = 2;
    for (const std::string decl: {"plain(y: number)", "plain(x: symbol)", "plain(x: number, y: number)", "plain(x: number) event", "plain(x: number) state", "plain(x: number) demand",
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
