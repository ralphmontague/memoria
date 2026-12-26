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

// The laws of docs/datalog-events-design.md, section 7.

#include <memoria/circuit/machine.hpp>
#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace memoria;
using Catch::Matchers::ContainsSubstring;
using circuit::Machine;
using circuit::Word;
using Lines = std::vector<std::string>;

namespace {

ee::Program read(const std::string& text)
{
    auto p = sql::parse_datalog(text, "t.dl");
    if (!p) FAIL(p.error().message());
    return std::move(*p);
}

// A machine by text.
struct Body {
    Machine m;

    explicit Body(const std::string& text)
    {
        const auto p = read(text);
        auto d = m.declare(p);
        if (!d) FAIL(d.error().message());
        for (const auto& r: p.rules) {
            auto a = m.add(r, "t.dl");
            if (!a) FAIL(a.error().message());
        }
    }
    // The first rule of the text that is refused; its message.
    static std::string refused(const std::string& text)
    {
        const auto p = read(text);
        Machine m;
        if (auto d = m.declare(p); !d) return std::string(d.error().message());
        for (const auto& r: p.rules) {
            if (auto a = m.add(r, "t.dl"); !a) return std::string(a.error().message());
        }
        return "taken";
    }
    std::string rule(const std::string& text, int w = 1)
    {
        for (const auto& r: read(text).rules) {
            if (w > 0) {
                if (auto a = m.add(r, "t.dl"); !a) return std::string(a.error().message());
            }
            else if (auto a = m.remove(r, "t.dl"); !a) return std::string(a.error().message());
        }
        return "";
    }
    // Facts, as the program's text has them, and a step.
    void step(int64_t time, const std::string& facts = "", const std::string& gone = "")
    {
        CHECK(rule(gone, -1) == "");
        CHECK(rule(facts) == "");
        auto r = m.step(time);
        if (!r) FAIL(r.error().message());
    }
    std::string text(size_t rel, std::span<const Word> row)
    {
        std::string s;
        for (size_t i = 0; i < row.size(); i++) {
            const auto k = m.declared().rels[rel].attrs[i].kind;
            s += (i ? " " : "") + (k == ee::Kind::symbol ? std::string(m.symbols().text(row[i])) : std::to_string(flow::int_of_word(row[i])));
        }
        return s;
    }
    Lines rows(const std::string& rel)
    {
        const int r = m.declared().find_rel(rel);
        REQUIRE(r >= 0);
        Lines out;
        m.rows(size_t(r), [&](auto row) { out.push_back(text(size_t(r), row)); });
        std::ranges::sort(out);
        return out;
    }
    Lines actions()
    {
        Lines out;
        m.actions([&](size_t r, auto row) { out.push_back(m.declared().rels[r].name + ": " + text(r, row)); });
        std::ranges::sort(out);
        return out;
    }
};

const std::string ORDERS = R"(
.decl order(id: number, amount: number) event
.decl paid(id: number) event
.decl open(id: number, amount: number) state
.decl remind(at: number, id: number) timer
.decl send(id: number, text: symbol) action

.phase sense
+open(id, s) :- order(id, s).
+remind(t + 60, id) :- order(id, _), now(t).
-open(id, s) :- paid(id), open(id, s).

.phase act
send(id, "thanks") :- order(id, s), open(id, s).
send(id, "still open") :- remind(_, id), open(id, _).
send(id, "closed") :- -open(id, _).
)";

}

TEST_CASE("a machine: orders, a state, a timer, actions", "[machine]")
{
    Body b(ORDERS);
    CHECK_FALSE(b.m.waiting());
    b.step(100, "order(1, 10). order(2, 20).");
    // `act` reads the state with what `sense` wished.
    CHECK(b.actions() == Lines{"send: 1 thanks", "send: 2 thanks"});
    CHECK(b.rows("open") == Lines{"1 10", "2 20"});
    CHECK(b.rows("remind") == Lines{"160 1", "160 2"});
    CHECK(b.m.wake() == 160);
    CHECK(b.m.waiting());                   // the state changed: one phase saw it, the other did not yet
    b.step(110);
    CHECK(b.actions().empty());
    CHECK_FALSE(b.m.waiting());
    b.step(120, "paid(1).");
    CHECK(b.actions() == Lines{"send: 1 closed"});
    CHECK(b.rows("open") == Lines{"2 20"});
    b.step(159);
    CHECK(b.actions().empty());
    b.step(165);                            // both timers are due, one order is still open
    CHECK(b.actions() == Lines{"send: 2 still open"});
    CHECK(b.rows("remind").empty());
    CHECK_FALSE(b.m.wake());
    // The same event again is an event again.
    b.step(170, "order(3, 5).");
    b.step(171, "order(3, 5).");
    CHECK(b.actions() == Lines{"send: 3 thanks"});
    CHECK(b.rows("remind") == Lines{"230 3", "231 3"});
    // Time does not go back, and asking for it changes nothing.
    CHECK_THAT(std::string(b.m.step(100).error().message()), ContainsSubstring("time does not go back"));
    b.step(171);
    CHECK(b.actions().empty());
}

TEST_CASE("a machine: a chain of steps, events that rules raise", "[machine]")
{
    Body b(".decl c(n: number) state\n.decl tick(n: number) event\n.decl done(n: number) action\n"
           "c(0).\n"
           "-c(n), +c(n + 1) :- tick(_), c(n).\n"
           "+tick(k - 1) :- tick(k), k > 1.\n"
           "done(n) :- tick(1), c(n).\n");
    b.step(0, "tick(5).");
    int steps = 1;
    for (; b.m.waiting(); steps++) {
        REQUIRE(steps < 20);
        CHECK(b.actions().empty() == (steps != 5));
        b.step(0);
    }
    CHECK(steps == 6);
    CHECK(b.rows("c") == Lines{"5"});
    // Both wished: the row is there.
    CHECK(b.rule("-c(n), +c(n) :- tick(7), c(n).") == "");
    b.step(1, "tick(7).");
    CHECK(b.rows("c") == Lines{"5", "6"});
}

TEST_CASE("a machine: a wish that lasts, and one taken back", "[machine]")
{
    Body b(".decl on(x: number) state\n.decl lamp(x: number) state\n.decl out(x: number) action\n"
           "+lamp(x) :- on(x).\nout(x) :- +lamp(x).\nout(x + 100) :- -lamp(x).\n");
    b.step(0, "on(1).");
    CHECK(b.rows("lamp") == Lines{"1"});    // the next step begins with it
    CHECK(b.actions().empty());
    b.step(0);
    CHECK(b.actions() == Lines{"out: 1"});
    b.step(0);
    CHECK(b.actions().empty());
    // Taken away from outside while it is wished: it comes again.
    b.step(0, "", "lamp(1).");
    CHECK(b.actions() == Lines{"out: 101"});
    CHECK(b.rows("lamp") == Lines{"1"});
    b.step(0);
    CHECK(b.actions() == Lines{"out: 1"});
    // Unsaid before it came, the wish lasts, and is there after the next step.
    b.step(0, "on(2).");
    CHECK(b.rows("lamp") == Lines{"1", "2"});
    CHECK(b.rule("lamp(2).", -1) == "");
    CHECK(b.rows("lamp") == Lines{"1"});
    b.step(0);
    CHECK(b.rows("lamp") == Lines{"1", "2"});
    b.step(0, "", "on(2).");
    b.step(0, "", "lamp(2).");
    // No longer wished, it stays till someone takes it.
    b.step(0, "", "on(1).");
    b.step(0);
    CHECK(b.rows("lamp") == Lines{"1"});
    b.step(0, "", "lamp(1).");
    CHECK(b.rows("lamp").empty());
}

TEST_CASE("a machine: what is refused, and why", "[machine]")
{
    const std::string d = ".decl e(x: number) event\n.decl s(x: number) state\n.decl t(at: number, x: number) timer\n"
                          ".decl a(x: number) action\n.decl p(x: number)\n.decl q(x: number)\n.decl i(x: number) input\n";
    const auto why = [&](const std::string& rules) { return Body::refused(d + rules); };
    CHECK_THAT(why("a(x) :- s(x)."), ContainsSubstring("t.dl:8:1: 'a' is an action, and nothing in the rule says when: it would come at every step. "
                                                       "Match an event, now(t), or what came or went, `+r(...)` or `-r(...)`"));
    CHECK_THAT(why("+e(x) :- s(x), !e(x)."), ContainsSubstring("'e' is an event, and nothing in the rule says when"));
    CHECK_THAT(why("+t(1, x) :- s(x)."), ContainsSubstring("'t' is a timer, and nothing in the rule says when"));
    CHECK(why("a(x) :- +s(x).") == "taken");
    CHECK(why("a(x) :- s(x), now(_).") == "taken");
    CHECK_THAT(why("s(x) :- e(x)."), ContainsSubstring("'s' is a state: a rule changes it for the next phase or step by `+s(...)` or `-s(...)`"));
    CHECK_THAT(why("e(x) :- e(x)."), ContainsSubstring("a rule raises one for the next phase or step by `+e(...)`"));
    CHECK_THAT(why("-e(x) :- e(x)."), ContainsSubstring("'e' is an event: it goes by itself at the step's end"));
    CHECK_THAT(why("+p(x) :- e(x)."), ContainsSubstring("'p' is derived by rules: `+` is a wish for a state, an event or a timer"));
    CHECK_THAT(why("+a(x) :- e(x)."), ContainsSubstring("'a' is an action: `+` is a wish"));
    CHECK_THAT(why("p(x) :- a(x)."), ContainsSubstring("t.dl:8:9: 'a' is an action: it is handed out, and no rule reads it"));
    CHECK_THAT(why("p(x) :- +e(x)."), ContainsSubstring("'e' is an event, there for one step: match it without `+`"));
    CHECK_THAT(why("p(x) :- +w(x)."), ContainsSubstring("relation 'w' is not declared"));
    CHECK_THAT(why("now(x) :- e(x)."), ContainsSubstring("no rule makes it"));
    CHECK_THAT(Body::refused(".decl t(x: symbol) timer\n"), ContainsSubstring("t.dl:1:7: the first attribute of the timer 't' is its time, a number"));
    CHECK_THAT(Body::refused(".decl now(x: number)\n"), ContainsSubstring("'now' is the step's time, which every program has"));

    // What an action rests on may not last, whichever rule comes first.
    CHECK_THAT(why("p(x) :- e(x).\nq(x) :- p(x).\na(x) :- q(x).\np(x) :- s(x)."),
               ContainsSubstring("t.dl:11:1: with this rule 'p' has rows that stay from step to step, and 'a', an action, rests on them (t.dl:10:1)"));
    CHECK_THAT(why("p(x) :- e(x).\np(x) :- s(x).\nq(x) :- p(x).\na(x) :- q(x)."), ContainsSubstring("t.dl:11:1: 'a' is an action"));
    CHECK_THAT(why("a(x) :- i(x)."), ContainsSubstring("'a' is an action, and nothing"));
    // Relations that rest on each other only.
    CHECK(why("p(x) :- e(x).\np(x) :- q(x).\nq(x) :- p(x).\na(x) :- q(x).") == "taken");
    Body b(d + "p(x) :- e(x).\np(x) :- q(x).\nq(x) :- p(x).\np(x) :- s(x).\n");
    CHECK_THAT(b.rule("a(x) :- q(x)."), ContainsSubstring("nothing in the rule says when"));
    CHECK(b.rule("p(x) :- s(x).", -1) == "");
    CHECK(b.rule("a(x) :- q(x).") == "");
    const Word one[] = {flow::word_of_int(1)};
    CHECK_THAT(std::string(b.m.change(size_t(b.m.declared().find_rel("p")), one, 1).error().message()),
               ContainsSubstring("given from outside, 'p' has rows that stay from step to step, and 'a', an action, rests on them"));

    // Phases.
    CHECK_THAT(why(".phase one\nq(x) :- p(x).\n.phase two\np(x) :- e(x)."), ContainsSubstring("t.dl:11:1: 'p' is read in the earlier phase 'one'"));
    CHECK_THAT(why(".phase one\nq(x) :- e(x).\n.phase two\np(x) :- e(x).\n.phase one\nq(x) :- p(x)."),
               ContainsSubstring("t.dl:13:9: 'p' is derived in the later phase 'two' (t.dl:11:1): carry it over by a state"));
    CHECK_THAT(why(".phase one\np(x) :- e(x).\n.phase two\np(x) :- s(x)."),
               ContainsSubstring("'p' is derived in phase 'one' (t.dl:9:1), and this rule is in phase 'two'"));

    // A run has no steps.
    const auto run = [&](const std::string& text) { return std::string(ee::analyse(read(text)).error().message()); };
    CHECK_THAT(run(".decl e(x: number) event\n"), ContainsSubstring("t.dl:1:7: 'e' is an event: it needs steps, and this is a run"));
    CHECK_THAT(run(".decl e(x: number)\n.decl f(x: number)\nf(x) :- +e(x).\n"), ContainsSubstring("t.dl:3:9: `+e(...)` asks what changed"));
}

// ---- E1 to E4: against section 2 done over sets, each phase a run of the batch engine

namespace {

using Row = std::vector<int64_t>;
using Set = std::set<Row>;

struct RandomAtom {
    char sign{};
    std::string rel;
    std::vector<std::string> args;
    bool negated{};
};
struct RandomRule {
    size_t phase;
    RandomAtom head;
    std::vector<RandomAtom> body;
    std::string condition;

    static std::string text(const RandomAtom& a, bool plain)
    {
        std::string s = a.negated ? "!" : "";
        s += a.sign ? (plain ? std::string(a.sign == '+' ? "in_" : "out_") : std::string(1, a.sign)) : "";
        s += a.rel + "(";
        for (size_t i = 0; i < a.args.size(); i++) s += (i ? ", " : "") + a.args[i];
        return s + ")";
    }
    // `plain`: for a run, `+r` a relation in_r.
    std::string text(bool plain) const
    {
        std::string s = text(head, plain) + " :- ";
        for (size_t i = 0; i < body.size(); i++) {
            RandomAtom a = body[i];
            if (plain && a.sign) {
                a.rel = (a.sign == '+' ? "came_" : "went_") + a.rel;
                a.sign = 0;
            }
            s += (i ? ", " : "") + text(a, plain);
        }
        return s + condition + ".";
    }
};

const std::vector<std::string> STATES{"s", "r"}, EVENTS{"e", "f"}, TIMERS{"t"}, ACTIONS{"a"}, DERIVED{"d", "g", "h"}, INPUTS{"i"};
const std::string PHASES[] = {"one", "two", "three"};

struct Interpreter {
    std::vector<RandomRule> rules;
    size_t phases;
    std::map<std::string, Set> state, raised, input, derived;
    Set timers, actions;
    std::vector<std::map<std::string, Set>> last;   // what each phase saw

    void step(int64_t time)
    {
        last.resize(phases);
        std::map<std::string, Set> events = std::exchange(raised, {});
        while (!timers.empty() && (*timers.begin())[0] <= time) {
            events["t"].insert(*timers.begin());
            timers.erase(timers.begin());
        }
        events["now"] = {Row{time}};
        derived.clear();
        actions.clear();
        for (size_t p = 0; p < phases; p++) {
            std::map<std::string, Set> sees = state;
            for (const auto& [n, rows]: derived) sees[n] = rows;
            for (const auto& [n, rows]: input) sees[n] = rows;
            std::string text = ".decl now(x: number)\n";
            const auto decl = [&](const std::string& n, const Set* rows) {
                text += ".decl " + n + "(x: number, y: number)\n";
                for (const auto& r: rows ? *rows : Set{}) text += std::format("{}({}, {}).\n", n, r[0], r[1]);
            };
            text += std::format("now({}).\n", time);
            std::vector<std::string> heads;
            for (const auto& n: EVENTS) decl(n, &events[n]);
            for (const auto& n: TIMERS) decl(n, &events[n]);
            for (const auto* ns: {&STATES, &INPUTS, &DERIVED}) {
                for (const auto& n: *ns) {
                    decl(n, &sees[n]);
                }
            }
            // The relations that this phase derives: `+` and `-` of them are of what they come to.
            for (const auto* ns: {&STATES, &INPUTS, &DERIVED}) {
                for (const auto& n: *ns) {
                    text += std::format(".decl came_{}(x: number, y: number)\n.decl went_{}(x: number, y: number)\n", n, n);
                    decl("last_" + n, &last[p][n]);
                    text += std::format("came_{0}(x, y) :- {0}(x, y), !last_{0}(x, y).\nwent_{0}(x, y) :- last_{0}(x, y), !{0}(x, y).\n", n);
                }
            }
            for (const auto& n: ACTIONS) decl(n, nullptr);
            for (const auto* ns: {&STATES, &EVENTS, &TIMERS}) {
                for (const auto& n: *ns) {
                    decl("in_" + n, nullptr);
                    decl("out_" + n, nullptr);
                }
            }
            for (const auto& r: rules) {
                if (r.phase == p) text += r.text(true) + "\n";
            }
            INFO(text);
            auto an = ee::analyse(read(text));
            if (!an) FAIL(an.error().message());
            sql::DatalogEngine en(std::move(*an));
            auto ran = en.run();
            if (!ran) FAIL(ran.error().message());
            const auto rows = [&](const std::string& n) {
                Set s;
                for (const auto& t: en.tuples(n)) s.insert(Row{t[0].i, t[1].i});
                return s;
            };
            for (const auto& n: DERIVED) derived[n] = rows(n);
            for (const auto* ns: {&STATES, &INPUTS, &DERIVED}) {
                for (const auto& n: *ns) last[p][n] = rows(n);
            }
            for (const auto& r: rows("a")) actions.insert(r);
            for (const auto& n: STATES) {
                for (const auto& r: rows("out_" + n)) state[n].erase(r);
                for (const auto& r: rows("in_" + n)) state[n].insert(r);
            }
            for (const auto& n: EVENTS) {
                for (const auto& r: rows("in_" + n)) (p + 1 == phases ? raised : events)[n].insert(r);
            }
            for (const auto& r: rows("out_t")) timers.erase(r);
            for (const auto& r: rows("in_t")) timers.insert(r);
        }
    }
};

struct Dice {
    std::mt19937_64 rnd;
    size_t operator()(size_t n) { return size_t(rnd() % n); }
    const std::string& of(const std::vector<std::string>& v) { return v[(*this)(v.size())]; }
};

RandomRule random_rule(Dice& dice, size_t phases)
{
    RandomRule r{dice(phases), {}, {}, {}};
    std::vector<std::string> bound;
    const std::string vars[] = {"x", "y", "z"};
    const auto term = [&](bool only_bound) -> std::string {
        if (dice(8) == 0 || (only_bound && bound.empty())) return std::to_string(dice(4));
        return only_bound ? bound[dice(bound.size())] : vars[dice(3)];
    };
    const size_t n = 1 + dice(3);
    for (size_t i = 0; i < n; i++) {
        RandomAtom a;
        const size_t k = i ? dice(12) : dice(8);        // most have something that says when
        a.rel = k < 3 ? dice.of(EVENTS) : k < 4 ? dice.of(TIMERS) : k < 8 ? dice.of(STATES) : k < 9 ? dice.of(INPUTS) : dice.of(DERIVED);
        if (k >= 4 && dice(4) == 0) a.sign = dice(2) ? '+' : '-';
        a.args = {term(false), term(false)};
        for (const auto& v: a.args) {
            if (!std::isdigit(uint8_t(v[0]))) bound.push_back(v);
        }
        r.body.push_back(std::move(a));
    }
    if (dice(3) == 0) {
        RandomAtom a;
        const size_t k = dice(4);
        a.rel = k == 0 ? dice.of(EVENTS) : k < 3 ? dice.of(STATES) : dice.of(DERIVED);
        a.negated = true;
        a.args = {term(true), term(true)};
        r.body.push_back(std::move(a));
    }
    const size_t k = dice(15);
    const auto value = [&] {
        const std::string t = term(true);
        return dice(4) == 0 ? "(" + t + " + 1) % 4" : t;
    };
    r.head.args = {value(), value()};
    if (k < 5) {
        r.head.rel = dice.of(DERIVED);
    }
    else if (k < 7 || k == 14) {
        r.head.rel = "a";
    }
    else if (k < 11) {
        r.head.rel = dice.of(STATES);
        r.head.sign = dice(2) ? '+' : '-';
    }
    else if (k < 12) {
        r.head.rel = dice.of(EVENTS);
        r.head.sign = '+';
    }
    else {
        r.head.rel = "t";
        r.head.sign = dice(5) ? '+' : '-';
        r.condition = ", now(n)";
        r.head.args[0] = "n + " + std::to_string(1 + dice(3));
    }
    return r;
}

Set rows_of(const Machine& m, const std::string& rel)
{
    Set s;
    m.rows(size_t(m.declared().find_rel(rel)), [&](auto row) { s.insert(Row{flow::int_of_word(row[0]), flow::int_of_word(row[1])}); });
    return s;
}

}

TEST_CASE("a machine equals its interpreter (E1-E4)", "[machine]")
{
    size_t taken = 0, refused = 0, acted = 0, later = 0;
    for (uint64_t seed = 1; seed <= 150; seed++) {
        INFO("seed " << seed);
        Dice dice{std::mt19937_64(seed)};
        Interpreter want;
        want.phases = 1 + dice(3);
        std::string decls;
        const auto declare = [&](const std::vector<std::string>& ns, const std::string& is) {
            for (const auto& n: ns) decls += ".decl " + n + "(x: number, y: number) " + is + "\n";
        };
        declare(STATES, "state");
        declare(EVENTS, "event");
        declare(TIMERS, "timer");
        declare(ACTIONS, "action");
        declare(DERIVED, "");
        declare(INPUTS, "input");
        for (size_t p = 0; p < want.phases; p++) decls += ".phase " + PHASES[p] + "\n";
        const auto made = [&] {
            auto m = std::make_unique<Machine>();
            REQUIRE(m->declare(read(decls)));
            return m;
        };
        const auto rule = [&](const RandomRule& r) { return read(".phase " + PHASES[r.phase] + "\n" + r.text(false)).rules[0]; };
        auto m = made();
        const auto id = [&](const std::string& n) { return size_t(m->declared().find_rel(n)); };
        const auto give = [&](const std::string& n, const Row& row, int w) {
            const Word words[] = {flow::word_of_int(row[0]), flow::word_of_int(row[1])};
            auto r = m->change(id(n), words, w);
            if (!r) FAIL(r.error().message());
        };
        std::vector<RandomRule> no;
        int64_t time = 0;
        for (int step = 0; step < 12; step++) {
            // Rules in and out, most at the beginning.
            for (size_t i = step ? dice(3) : 10; i-- > 0;) {
                const RandomRule r = random_rule(dice, want.phases);
                const auto a = m->add(rule(r), "t.dl");
                if (a) {
                    want.rules.push_back(r);
                    taken++;
                    later += r.phase > 0;
                }
                else {
                    INFO(r.text(false) << "  " << a.error().message());
                    REQUIRE(error_code(a.error()) == ErrorCode::INVALID_ARGUMENT);
                    refused++;
                    no.push_back(r);
                }
            }
            if (step && !want.rules.empty() && dice(2) == 0) {
                const size_t i = dice(want.rules.size());
                auto r = m->remove(rule(want.rules[i]), "t.dl");
                if (!r) FAIL(r.error().message());
                want.rules.erase(want.rules.begin() + ptrdiff_t(i));
                no.clear();             // may be taken now
            }
            for (size_t i = 2 + dice(6); i-- > 0;) {
                const Row row{int64_t(dice(4)), int64_t(dice(4))};
                switch (dice(5)) {
                    case 4:
                    case 0: {
                        const auto& n = dice.of(EVENTS);
                        want.raised[n].insert(row);
                        give(n, row, 1);
                        break;
                    }
                    case 1: {
                        const auto& n = dice.of(STATES);
                        const bool on = dice(2);
                        on ? void(want.state[n].insert(row)) : void(want.state[n].erase(row));
                        give(n, row, on ? 1 : -1);
                        break;
                    }
                    case 2: {
                        const Row at{time + int64_t(dice(5)), row[1]};
                        want.timers.insert(at);
                        give("t", at, 1);
                        break;
                    }
                    default: {
                        const bool on = !want.input["i"].contains(row);
                        on ? void(want.input["i"].insert(row)) : void(want.input["i"].erase(row));
                        give("i", row, on ? 1 : -1);
                    }
                }
            }
            time += int64_t(dice(3));
            std::string program;
            for (const auto& r: want.rules) program += PHASES[r.phase] + "  " + r.text(false) + "\n";
            INFO("step " << step << " at " << time << "\n" << program);
            want.step(time);
            auto r = m->step(time);
            if (!r) FAIL(r.error().message());
            REQUIRE(rows_of(*m, "a") == want.actions);
            for (const auto& n: STATES) REQUIRE(rows_of(*m, n) == want.state[n]);
            for (const auto& n: DERIVED) REQUIRE(rows_of(*m, n) == want.derived[n]);
            REQUIRE(rows_of(*m, "t") == want.timers);
            REQUIRE(m->wake() == (want.timers.empty() ? std::nullopt : std::optional((*want.timers.begin())[0])));
            acted += !want.actions.empty();
        }
        // The rules in another order are taken all the same, and what was refused is refused.
        auto again = made();
        auto rules = want.rules;
        std::ranges::shuffle(rules, dice.rnd);
        for (const auto& r: rules) {
            auto a = again->add(rule(r), "t.dl");
            INFO(r.text(false) << (a ? "" : a.error().message()));
            REQUIRE(a);
        }
        for (const auto& r: no) {
            INFO(r.text(false));
            REQUIRE_FALSE(again->add(rule(r), "t.dl"));
        }
    }
    INFO(taken << " rules taken, " << refused << " refused, " << acted << " steps with actions");
    CHECK(taken > 1500);
    CHECK(refused > 200);
    CHECK(acted > 300);
    CHECK(later > 500);
}
