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

#include "seeds.hpp"
#include "stories.hpp"

#include <algorithm>
#include <format>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

using Catch::Matchers::ContainsSubstring;

namespace {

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

// A relation's rows stay from step to step when a rule makes them of what stays, and that not of the relation itself, through
// others or not. Whether they do is known without a look at all of its rules, wherever a rule goes.
TEST_CASE("a machine: which relations' rows stay, as rules come and go", "[machine]")
{
    constexpr int N = 5;
    for (uint32_t seed = 1; seed <= 40; seed++) {
        std::mt19937 rng(seed);
        std::string decls = ".decl s(x: number) state\n.decl e(x: number) event\n.decl a(x: number) action\n";
        for (int i = 0; i < N; i++) decls += ".decl p" + std::to_string(i) + "(x: number)\n";
        Body b(decls);
        struct Of {
            int head;
            bool event;
            std::set<int> on;
        };
        std::map<std::string, Of> rules;
        for (int turn = 0; turn < 60; turn++) {
            if (!rules.empty() && rng() % 5 < 2) {
                const auto at = std::next(rules.begin(), long(rng() % rules.size()));
                REQUIRE(b.rule(at->first, -1) == "");
                rules.erase(at);
            }
            else {
                Of r{.head = int(rng() % N), .event = rng() % 6 == 0, .on = {}};
                std::string text = "p" + std::to_string(r.head) + "(x) :- s(x), x != " + std::to_string(rng() % 3);
                for (uint32_t n = rng() % 3; n > 0; n--) r.on.insert(int(rng() % N));
                for (const int q: r.on) text += ", p" + std::to_string(q) + "(x)";
                text += r.event ? ", e(x)." : ".";
                if (rules.contains(text)) continue;
                REQUIRE(b.rule(text) == "");
                rules.emplace(text, r);
            }
            std::set<int> stay;
            for (bool more = true; std::exchange(more, false);) {
                for (const auto& [text, r]: rules) {
                    if (!r.event && std::ranges::includes(stay, r.on) && stay.insert(r.head).second) more = true;
                }
            }
            for (int i = 0; i < N; i++) {
                const std::string probe = "a(x) :- p" + std::to_string(i) + "(x).";
                const std::string said = b.rule(probe);
                INFO("seed " << seed << ", turn " << turn << ", p" << i << ": " << said);
                REQUIRE(said.empty() == !stay.contains(i));
                if (said.empty()) REQUIRE(b.rule(probe, -1) == "");
            }
        }
    }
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

TEST_CASE("a machine: what went is seen once, though the first wish made a version meanwhile", "[machine]")
{
    Body b(".decl e(x: number) event\n.decl s(x: number) state\n.decl gone(x: number) action\n.decl come(x: number) action\n"
           ".phase one\n.phase two\ngone(x) :- -s(x).\ncome(x) :- +s(x).\n");
    b.step(0, "s(1). s(2). s(3).");
    CHECK(b.actions() == Lines{"come: 1", "come: 2", "come: 3"});
    b.step(1);
    CHECK(b.actions().empty());
    // From now on the second phase reads what the first wishes too.
    CHECK(b.rule(".phase one\n+s(x) :- e(x).") == "");
    b.step(2, "", "s(1).");
    CHECK(b.actions() == Lines{"gone: 1"});
    b.step(3);
    CHECK(b.actions().empty());
    b.step(4, "e(4).", "s(2).");
    CHECK(b.actions() == Lines{"come: 4", "gone: 2"});
    b.step(5);
    CHECK(b.actions().empty());
    b.step(6, "s(1).");
    CHECK(b.actions() == Lines{"come: 1"});
}

TEST_CASE("a machine: a row wished away in the step that a rule of a later phase came", "[machine]")
{
    Body b(".decl e(x: number) event\n.decl s(x: number) state\n.decl left(x: number) action\n"
           ".phase one\n-s(x) :- e(x).\n.phase two\n");
    b.step(0, "s(1). s(2).");
    // The rule makes a version of the state, which never had the row.
    CHECK(b.rule(".phase two\nleft(x) :- e(_), s(x).") == "");
    b.step(1, "e(1).");
    CHECK(b.actions() == Lines{"left: 2"});
    CHECK(b.rows("s") == Lines{"2"});
    b.step(2, "e(5).");
    CHECK(b.actions() == Lines{"left: 2"});
    CHECK(b.rows("s") == Lines{"2"});
}

TEST_CASE("a machine: what a new rule of a later phase counts as seen", "[machine]")
{
    Body b(".decl e(x: number) event\n.decl s(x: number) state\n.decl gone(x: number) action\n.decl come(x: number) action\n"
           ".phase one\n-s(x) :- e(x).\n+s(x + 10) :- e(x).\n.phase two\n");
    b.step(0, "s(1). s(2).");
    b.step(1, "e(1).");
    CHECK(b.rows("s") == Lines{"11", "2"});
    // The first phase took 1 away and brought 11 in the last step: the second would have seen that then.
    CHECK(b.rule(".phase two\ngone(x) :- -s(x).\ncome(x) :- +s(x).") == "");
    b.step(2, "e(2).");
    CHECK(b.actions() == Lines{"come: 12", "gone: 2"});
    b.step(3);
    CHECK(b.actions().empty());
}

TEST_CASE("a machine: a timer set in a step is not one that nobody took", "[machine]")
{
    Body b(".decl e(x: number) event\n.decl t(at: number, x: number) timer\n.decl lost(at: number, x: number) action\n"
           ".phase one\n+t(n + 5, x) :- e(x), now(n).\n.phase two\n.phase three\nlost(at, x) :- sys_unanswered_t(at, x).\n");
    b.step(0, "e(1).");
    CHECK(b.actions().empty());
    b.step(5);
    CHECK(b.actions() == Lines{"lost: 5 1"});
    b.step(6);
    CHECK(b.actions().empty());
}

TEST_CASE("a machine: a rule that the circuit refuses leaves its relation's phase", "[machine]")
{
    Body b(".decl e(x: number) event\n.decl d(x: number)\n.decl s(x: number) state\n.decl a(p: symbol, r: symbol) action\n"
           ".phase one\n.phase two\n.phase three\na(p, r) :- sys_changed(p, r, _, _).\n");
    CHECK_THAT(b.rule(".phase three\nd(x) :- s(x), d(x), !d(x)."), ContainsSubstring("circle through a negation"));
    // The second phase asks for d's absence, and would wait for the third.
    CHECK(b.rule(".phase two\n+s(x) :- e(x), !d(x).") == "");
    b.step(0, "e(1).");
    CHECK(b.actions() == Lines{"a: two +s"});
    CHECK(b.rows("s") == Lines{"1"});
}

TEST_CASE("a machine: an event that nobody took, and one that nobody saw yet", "[machine]")
{
    Body b(".decl e(x: number) event\n.decl s(x: number) state\n.decl lost(x: number, p: number) action\n"
           ".phase one\n.phase two\n.phase three\n"
           "lost(x, 3) :- sys_unanswered_e(x).\n"
           ".phase two\nlost(x, 2) :- sys_unanswered_e(x).\n+s(x) :- e(x), x > 10.\n");
    b.step(0, "e(1). e(11).");
    // The second phase takes 11, which the first had left; the third sees what both left.
    CHECK(b.actions() == Lines{"lost: 1 2", "lost: 1 3", "lost: 11 2"});
    // Raised by the first, an event is the second's to take: nobody has seen it before.
    CHECK(b.rule(".phase one\n+e(x + 1) :- e(x).") == "");
    b.step(1, "e(1).");
    CHECK(b.actions() == Lines{"lost: 2 3"});
    // Raised by the second, it is the third's.
    CHECK(b.rule(".phase two\n+e(x + 100) :- e(x), x < 5.") == "");
    b.step(2, "e(1).");
    CHECK(b.actions().empty());
    CHECK(b.rule(".phase two\n+e(x + 100) :- e(x), x < 5.", -1) == "");
    CHECK(b.rule(".phase one\n+e(x + 1) :- e(x).", -1) == "");
    while (b.m.waiting()) b.step(2);
    b.step(3, "e(1).");
    CHECK(b.actions() == Lines{"lost: 1 2", "lost: 1 3"});
    // The rule that raises it may be there before anybody asks.
    Body c(".decl e(x: number) event\n.decl lost(x: number) action\n.phase one\n+e(x + 1) :- e(x).\n.phase two\n"
           "lost(x) :- sys_unanswered_e(x).\n");
    c.step(0, "e(1).");
    CHECK(c.actions().empty());
}

TEST_CASE("a machine: a recursion that was cut asks for another step", "[machine]")
{
    Body b(".decl edge(x: number, y: number) state\n.decl path(x: number, y: number)\n.budget path 2\n"
           "path(x, y) :- edge(x, y).\npath(x, z) :- path(x, y), edge(y, z).\n");
    b.step(0, "edge(1, 2). edge(2, 3). edge(3, 4). edge(4, 5). edge(5, 6).");
    CHECK(b.m.waiting());
    CHECK(b.rows("path").size() < 15);
    int steps = 0;
    for (; b.m.waiting() && steps < 10; steps++) b.step(0);
    CHECK(steps >= 1);
    CHECK(steps < 10);
    CHECK(b.rows("path").size() == 15);
}

TEST_CASE("a machine: why an action waits for a recursion that was cut", "[machine][sides][why]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state\n.decl n(x: number)\n.decl q(x: number) event\n.decl seen(x: number) state\n"
           ".decl yes(x: number) action\n.decl no(x: number) action\n.decl maybe(x: number) action\n.decl open(x: number) action\n.decl late(x: number) action\n"
           ".budget n 2\n.phase one\nn(x) :- from(x).\nn(y) :- n(x), next(x, y).\n"
           "yes(x) :- q(x), n(x).\nno(x) :- q(x), !n(x).\nmaybe(x) :- q(x), may n(x).\nopen(x) :- q(x), gap n(x).\n+seen(x) :- q(x), n(x).\n"
           ".phase two\nlate(x) :- q(x), !seen(x).\n");
    Machine& m = b.m;
    const auto reasons = [&](const char* rel, int64_t x, bool there) {
        const std::vector<std::optional<Word>> cells{flow::word_of_int(x)};
        const size_t r = size_t(m.declared().find_rel(rel));
        const auto e = there ? m.why(r, std::vector<Word>{*cells[0]}) : m.why_not(r, cells);
        if (!e) FAIL(e.error().message());
        std::string s;
        for (const auto& n: e->nodes) {
            if (n.kind != circuit::Reason::cut) continue;
            s += m.declared().rels[*n.relation].name + (n.more ? " in the way of " : " met by ") + std::to_string(int(e->nodes[n.parent].kind)) + "; ";
        }
        return s;
    };
    using circuit::Reason;
    std::string facts;
    for (int i = 1; i < 9; i++) facts += std::format("next({}, {}). ", i, i + 1);
    b.step(1, facts + "from(1). q(2). q(9). q(20).");
    // What is there of a recursion that only grew stays; what is not there may come. A state is what was decided, for a later phase.
    CHECK(b.actions() == Lines{"late: 20", "late: 9", "maybe: 2", "maybe: 20", "maybe: 9", "open: 20", "open: 9", "yes: 2"});
    const std::string in_the_way = "n in the way of " + std::to_string(int(Reason::nearly)) + "; ", met = "n met by " + std::to_string(int(Reason::derived)) + "; ";
    CHECK(reasons("no", 20, false) == in_the_way);
    CHECK(reasons("yes", 2, true) == "");
    CHECK(reasons("open", 9, true) == met);
    CHECK(reasons("maybe", 9, true) == met);
    CHECK(reasons("maybe", 2, true) == "");
    // An event that did not come is all that 30 lacks, while the recursion is not finished.
    const auto lacks_one = [&] {
        const std::vector<std::optional<Word>> cells{flow::word_of_int(30)};
        const auto e = m.why_not(size_t(m.declared().find_rel("open")), cells);
        if (!e) FAIL(e.error().message());
        return std::ranges::count_if(e->nodes, [](const Reason& r) { return r.kind == Reason::nearly && !r.more; });
    };
    CHECK(lacks_one() == 1);
    for (int i = 2; b.m.waiting(); i++) b.step(i);
    b.step(20, "q(2). q(9). q(20).");
    CHECK(b.actions() == Lines{"late: 20", "maybe: 2", "maybe: 9", "no: 20", "yes: 2", "yes: 9"});
    CHECK(reasons("open", 9, false) == "");
    CHECK(lacks_one() == 0);
    // Of the rules that `gap` makes, those that wait for something unfinished are not told of while all is finished.
    for (const int64_t x: {9, 20}) {
        const std::vector<std::optional<Word>> cells{flow::word_of_int(x)};
        const auto e = m.why_not(size_t(m.declared().find_rel("open")), cells);
        REQUIRE(e);
        std::vector<size_t> rules;
        for (size_t i = 0; i < e->nodes.size(); i++) {
            if (e->nodes[i].kind == Reason::nearly) rules.push_back(i);
        }
        CHECK(rules.size() == 1);
        for (const size_t i: rules) CHECK(std::ranges::count(e->nodes, i, &Reason::parent) > 0);
    }
    // Something goes: any of what is there may go yet.
    b.step(21, "q(2). q(9). q(20).", "from(1).");
    CHECK(b.actions() == Lines{"late: 20", "maybe: 2", "maybe: 20", "maybe: 9", "open: 2", "open: 20", "open: 9"});
    CHECK(reasons("yes", 9, false) == in_the_way);
    CHECK(reasons("open", 9, true) == met);
    for (int i = 22; b.m.waiting(); i++) b.step(i);
    b.step(40, "q(2). q(9).");
    CHECK(b.actions() == Lines{"no: 2", "no: 9"});
}

// What a phase did is told as it is once its rules that wait have been kept back.
TEST_CASE("a machine: what a phase did, with a recursion that was cut", "[machine][sides]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state\n.decl n(x: number)\n.decl q(x: number) event\n"
           ".decl no(x: number) action\n.decl told(came: number, went: number) action\n"
           ".budget n 1\n.phase one\nn(x) :- from(x).\nn(y) :- n(x), next(x, y).\nno(x) :- q(x), !n(x).\n"
           ".phase two\ntold(c, w) :- sys_changed(\"one\", \"no\", c, w).\n");
    b.step(1, "from(1). next(1, 2). next(2, 3). next(3, 4). q(20).");
    CHECK_FALSE(b.m.circuit().finished());
    CHECK(b.actions().empty());
    for (int i = 2; b.m.waiting(); i++) b.step(i);
    b.step(20, "q(20).");
    CHECK(b.actions() == Lines{"no: 20", "told: 1 0"});
}

// An event is taken by a rule that did something with it, and not by one that waits.
TEST_CASE("a machine: an event whose action waits for a recursion that was cut is not taken", "[machine][sides]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state\n.decl n(x: number)\n.decl q(x: number) event\n"
           ".decl no(x: number) action\n.decl left(x: number) action\n"
           ".budget n 1\n.phase one\nn(x) :- from(x).\nn(y) :- n(x), next(x, y).\nno(x) :- q(x), !n(x).\n"
           ".phase two\nleft(x) :- sys_unanswered_q(x).\n");
    b.step(1, "from(1). next(1, 2). next(2, 3). next(3, 4). q(20).");
    CHECK_FALSE(b.m.circuit().finished());
    CHECK(b.actions() == Lines{"left: 20"});
    for (int i = 2; b.m.waiting(); i++) b.step(i);
    b.step(20, "q(20).");
    CHECK(b.actions() == Lines{"no: 20"});
}

// A relation on demand is unfinished as any other that rests on a recursion.
TEST_CASE("a machine: an action by a relation on demand waits for a recursion that was cut", "[machine][sides]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state\n.decl m(x: number) state\n.decl n(x: number)\n.decl far(x: number) demand\n"
           ".decl q(x: number) event\n.decl yes(x: number) action\n.decl no(x: number) action\n"
           ".budget n 1\nn(x) :- from(x).\nn(y) :- n(x), next(x, y).\nfar(x) :- m(x), n(x).\nyes(x) :- q(x), far(x).\nno(x) :- q(x), !far(x).\n");
    b.step(1, "from(1). next(1, 2). next(2, 3). next(3, 4). m(1). m(4). q(1). q(4). q(5).");
    CHECK_FALSE(b.m.circuit().finished());
    CHECK(b.actions() == Lines{"yes: 1"});
    for (int i = 2; b.m.waiting(); i++) b.step(i);
    b.step(20, "q(1). q(4). q(5).");
    CHECK(b.actions() == Lines{"no: 5", "yes: 1", "yes: 4"});
}

// What a rule asks of recursions that may be cut comes after all else: rules share what they shared.
TEST_CASE("a machine: a budget takes no sharing from the rules", "[machine][sides]")
{
    const auto tokens = [](const std::string& budget) {
        std::string text = ".decl q(x: number) event\n.decl s(x: number) state\n.decl t(x: number) state\n.decl r(x: number)\n.decl a(x: number, i: number) action\n" + budget;
        for (int i = 0; i < 20; i++) text += std::format(".decl d{0}(x: number)\nd{0}(x) :- t(x), x > {0}.\na(x, {0}) :- q(x), s(x), d{0}(x).\n", i);
        Body b(text);
        std::string facts;
        for (int x = 0; x < 10; x++) facts += std::format("s({0}). q({0}). ", x);
        b.step(1, facts);
        return b.m.circuit().sizes().tokens;
    };
    CHECK(tokens(".budget r 5\n") == tokens(""));
}

// A rule with `may` is another than one without, goes when it is taken away, and may be there twice. The first brings the conditions into the rules
// that there are; what these give does not change by that.
TEST_CASE("a machine: rules with may and gap come and go", "[machine][sides]")
{
    Body b(".decl s(x: number) state\n.decl d(x: number)\n.decl q(x: number) event\n.decl a(x: number) action\n.decl w(x: number) state\n"
           "d(x) :- s(x).\na(x) :- q(x), d(x).\n+w(x) :- q(x), !d(x).\n");
    const std::string may = "a(x) :- q(x), may d(x).", gap = "+w(x) :- q(x), gap d(x).";
    CHECK_THAT(b.rule(may, -1), ContainsSubstring("there is no such rule"));
    b.step(1, "s(1). q(1). q(2).");
    CHECK(b.actions() == Lines{"a: 1"});
    CHECK(b.rows("w") == Lines{"2"});
    const auto before = b.m.numbers(0);
    CHECK(b.rule(may + " " + gap) == "");
    CHECK(b.m.numbers(0).size() == before.size() + 2);
    CHECK(b.rule(may) == "");
    CHECK(b.m.numbers(0).size() == before.size() + 2);
    b.step(2, "q(1). q(3).");
    CHECK(b.actions() == Lines{"a: 1"});
    CHECK(b.rows("w") == Lines{"2", "3"});
    CHECK(b.rule(may, -1) == "");
    CHECK(b.m.numbers(0).size() == before.size() + 2);
    CHECK(b.rule(may + " " + gap, -1) == "");
    CHECK(b.m.numbers(0) == before);
    CHECK_THAT(b.rule(gap, -1), ContainsSubstring("there is no such rule"));
    b.step(3, "q(1).");
    CHECK(b.actions() == Lines{"a: 1"});
}

// In a rule that derives, `may d(x)` has the rows of `d(x)`. The two rules are two all the same: each has its numbers, and goes by itself.
TEST_CASE("a machine: a rule that derives by may, beside the same without", "[machine][sides]")
{
    Body b(".decl s(x: number) state\n.decl d(x: number)\n.decl p(x: number)\nd(x) :- s(x).\np(x) :- s(x), d(x).\n");
    const std::string may = "p(x) :- s(x), may d(x).";
    b.step(1, "s(1). s(2).");
    const auto before = b.m.numbers(0);
    const auto why = [&] {
        const auto e = b.m.why(size_t(b.m.declared().find_rel("p")), std::vector<Word>{flow::word_of_int(1)});
        if (!e) return std::string(e.error().message());
        std::string s;
        for (const auto& n: e->nodes) s += std::to_string(int(n.kind)) + " " + std::to_string(n.rule) + "; ";
        return s;
    };
    const std::string was = why();
    REQUIRE(b.rule(may) == "");
    CHECK(b.m.numbers(0).size() == before.size() + 1);
    b.step(2);
    CHECK(b.rows("p") == Lines{"1", "2"});
    REQUIRE(b.rule(may, -1) == "");
    b.step(3);
    CHECK(b.m.numbers(0) == before);
    CHECK(b.rows("p") == Lines{"1", "2"});
    CHECK(why() == was);
    REQUIRE(b.rule(may) == "");
    REQUIRE(b.rule("p(x) :- s(x), d(x).", -1) == "");
    b.step(4);
    CHECK(b.rows("p") == Lines{"1", "2"});
    CHECK_THAT(b.rule("p(x) :- s(x), d(x).", -1), ContainsSubstring("there is no such rule"));
    REQUIRE(b.rule(may, -1) == "");
    b.step(5);
    CHECK(b.rows("p").empty());
}

TEST_CASE("a machine: why, of a recursion that was cut", "[machine][why]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) input\n.decl n(x: number)\n.decl p(x: number)\n.decl z(x: number)\n.budget n 2\n"
           "n(x) :- from(x).\nn(y) :- n(x), next(x, y).\np(x) :- n(x), x > 2.\nz(x) :- next(x, _), !n(x).\n");
    Machine& m = b.m;
    std::string facts;
    for (int i = 1; i < 14; i++) facts += std::format("next({}, {}). ", i, i + 1);
    // What there is has a reason in every step, or is told to be left, while the recursion goes on. How many are left.
    const auto all = [&] {
        size_t n = 0;
        for (const char* r: {"n", "p", "z"}) {
            const size_t rel = size_t(m.declared().find_rel(r));
            std::vector<Machine::Row> rows;
            m.rows(rel, [&](auto row) { rows.emplace_back(row.begin(), row.end()); });
            for (const auto& row: rows) {
                INFO(r << " " << flow::int_of_word(row[0]) << " at " << *m.time());
                const auto e = m.why(rel, row);
                if (!e) FAIL_CHECK(e.error().message());
                else n += size_t(std::ranges::count(e->nodes, circuit::Reason::left, &circuit::Reason::kind));
            }
        }
        return n;
    };
    b.step(1, facts + "from(1).");
    CHECK(b.rows("n").size() < 14);
    for (int i = 2; i < 12; i++) {
        CHECK(all() == 0);
        b.step(i, "");
    }
    CHECK(b.rows("n").size() == 14);
    b.step(20, "", "from(1).");
    size_t left = 0;
    for (int i = 21; i < 32; i++) {
        left += all();
        b.step(i, "");
    }
    CHECK(left > 0);
    CHECK(all() == 0);
    CHECK(b.rows("n").empty());
    b.step(40, "from(1).");
    b.step(41, "from(7).", "from(1).");
    for (int i = 42; i < 52; i++) {
        all();
        b.step(i, "");
    }
    CHECK(all() == 0);
    CHECK(b.rows("n").size() == 8);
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

    // What the machine says of itself.
    CHECK_THAT(why("sys_fired(\"\", 1, x, 1) :- e(x)."), ContainsSubstring("'sys_fired' is what the machine says of itself: no rule makes it"));
    CHECK_THAT(why("p(x) :- sys_unanswered_e(x)."), ContainsSubstring("'sys_unanswered_e' speaks of the phases before this one, and this is the first"));
    CHECK(why("a(c) :- sys_changed(_, \"p\", c, _).") == "taken");
    CHECK_THAT(why("a(r) :- sys_rule(r, _, _, _, _, _)."), ContainsSubstring("'a' is an action, and nothing in the rule says when"));
    CHECK(why("a(r) :- +sys_rule(r, _, _, _, _, _).") == "taken");
    CHECK_THAT(Body::refused(".decl sys_x(x: number)\n"), ContainsSubstring("t.dl:1:7: 'sys_x': names that begin with 'sys_' are the machine's own"));
    const Word six[] = {0, 0, 0, 0, 0, 0};
    CHECK_THAT(std::string(b.m.change(size_t(b.m.declared().find_rel("sys_rule")), six, 1).error().message()),
               ContainsSubstring("'sys_rule' has no rows from outside"));

    // Phases.
    CHECK_THAT(why(".phase one\nq(x) :- p(x).\n.phase two\np(x) :- e(x)."), ContainsSubstring("t.dl:11:1: 'p' is read in the earlier phase 'one'"));
    CHECK_THAT(why(".phase one\nq(x) :- e(x).\n.phase two\np(x) :- e(x).\n.phase one\nq(x) :- p(x)."),
               ContainsSubstring("t.dl:13:9: 'p' is derived in the later phase 'two' (t.dl:11:1): carry it over by a state"));
    CHECK_THAT(why(".phase one\np(x) :- e(x).\n.phase two\np(x) :- s(x)."),
               ContainsSubstring("'p' is derived in phase 'one' (t.dl:9:1), and this rule is in phase 'two'"));

    // Budgets.
    CHECK_THAT(Body::refused(d + ".budget e 5\n"), ContainsSubstring("t.dl:8:1: a budget is for a relation that rules derive, and 'e' is an event"));
    CHECK_THAT(Body::refused(d + ".budget w 5\n"), ContainsSubstring("and 'w' is not declared"));
    CHECK_THAT(Body::refused(".budget sys_rule 5\n"), ContainsSubstring("and 'sys_rule' is the machine's own"));
    CHECK_THAT(std::string(sql::parse_datalog(".budget p 0\n", "t.dl").error().message()), ContainsSubstring("t.dl:1:1: a budget is a number of levels, 1 or more, not 0"));

    // A run has no steps.
    const auto run = [&](const std::string& text) { return std::string(ee::analyse(read(text)).error().message()); };
    CHECK_THAT(run(".decl e(x: number) event\n"), ContainsSubstring("t.dl:1:7: 'e' is an event: it needs steps, and this is a run"));
    CHECK_THAT(run(".decl e(x: number)\n.decl f(x: number)\nf(x) :- +e(x).\n"), ContainsSubstring("t.dl:3:9: `+e(...)` asks what changed"));
    CHECK_THAT(run(".decl p(x: number)\n.budget p 5\n"), ContainsSubstring("t.dl:2:1: a budget for 'p': it needs steps, and this is a run"));
    CHECK_THAT(run(".decl p(x: fact)\n"), ContainsSubstring("t.dl:1:7: 'p' has facts as values: it needs steps, and this is a run"));
    CHECK_THAT(run(".decl p(x: number)\np(1) :- fact p(2) = fact p(2).\n"), ContainsSubstring("t.dl:2:9: `fact p(..)`: it needs steps, and this is a run"));
}

// ---- E1 to E4: against section 2 done over sets, each phase a run of the batch engine

namespace {

struct Interpreter {
    std::vector<RandomRule> rules;
    size_t phases;
    std::map<std::string, Set> state, raised, input, derived;
    Set timers, actions;
    std::map<std::string, Set> acts;                // by phase
    std::vector<std::map<std::string, Set>> last;   // what each phase saw
    // What sys_fired and sys_changed say of each phase's last run, as facts; from when somebody asked first.
    std::map<std::string, std::vector<std::set<std::string>>> says;
    std::set<std::string> asked;
    std::map<uint64_t, std::pair<size_t, std::map<Row, int64_t>>> matches;      // a rule's, by the head's row; and its phase
    std::map<std::string, Set> wished;              // by phase, sign and relation

    void asks(const RandomRule& r)
    {
        for (const auto& a: r.body) {
            if (SYS.contains(a.rel)) asked.insert(a.rel);
        }
    }

    static std::set<std::string> difference(size_t phase, uint64_t number, const std::map<Row, int64_t>& was, const std::map<Row, int64_t>& now)
    {
        std::map<Row, int64_t> by = now;
        for (const auto& [row, n]: was) by[row] -= n;
        int64_t came = 0, went = 0;
        for (const auto& [row, n]: by) (n > 0 ? came : went) += std::abs(n);
        return came || went ? std::set{std::format("sys_fired(\"{}\", {}, {}, {})", PHASES[phase], number, came, went)} : std::set<std::string>{};
    }

    std::map<std::string, size_t> derived_in;       // the phase of its rules, the last ones it had

    void step(int64_t time)
    {
        std::map<std::string, Set> answered;
        for (const auto& r: rules) {
            if (r.head.sign == 0 && r.head.rel != "a") derived_in[r.head.rel] = r.phase;
        }
        last.resize(phases);
        for (const auto& [n, attrs]: SYS) says[n].resize(phases);
        std::map<std::string, Set> unanswered, before = std::exchange(derived, {}), before_acts = std::exchange(acts, {});
        std::map<std::string, Set> events = std::exchange(raised, {});
        while (!timers.empty() && (*timers.begin())[0] <= time) {
            events["t"].insert(*timers.begin());
            timers.erase(timers.begin());
        }
        events["now"] = {Row{time}};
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
            for (const auto& [n, attrs]: SYS) {
                text += ".decl " + n + attrs + "\n";
                for (size_t of = 0; of < phases; of++) {
                    for (const auto& f: says[n][of]) text += f + ".\n";
                }
            }
            for (const auto* ns: {&EVENTS, &TIMERS}) {
                for (const auto& n: *ns) {
                    decl("sys_unanswered_" + n, &unanswered[n]);
                    decl("answered_" + n, nullptr);
                }
            }
            std::map<uint64_t, std::string> counted;
            for (const auto& r: rules) {
                if (r.phase != p || !counted.emplace(r.number, std::format("count_{}", r.number)).second) continue;
                text += r.text(true) + "\n";
                // Each match a row: of all its variables, `_` too.
                std::string columns = "h0: number, h1: number", values = r.head.args[0] + ", " + r.head.args[1];
                auto body = r.body;
                std::set<std::string> named;
                for (size_t i = 0; i < body.size(); i++) {
                    for (size_t c = 0; c < body[i].args.size(); c++) {
                        auto& a = body[i].args[c];
                        if (a == "_" && !body[i].negated) a = std::format("w{}_{}", i, c);
                        if (std::isdigit(uint8_t(a[0])) || a == "_" || !named.insert(a).second) continue;
                        const bool symbol = body[i].rel.starts_with("sys_") && (c == 0 || (c == 1 && body[i].rel == "sys_changed"))
                                            && body[i].args.size() == 4;
                        columns += ", " + a + (symbol ? ": symbol" : ": number");
                        values += ", " + a;
                    }
                }
                const std::string body_is = r.body_text(body, true);
                text += std::format(".decl count_{}({})\ncount_{}({}) :- {}.\n", r.number, columns, r.number, values, body_is);
                for (const auto& a: body) {
                    if (!a.negated && (std::ranges::find(EVENTS, a.rel) != EVENTS.end() || a.rel == "t")) {
                        text += std::format("answered_{}({}, {}) :- {}.\n", a.rel, a.args[0], a.args[1], body_is);
                    }
                }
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
            acts[PHASES[p]] = rows("a");
            // What the phase did.
            std::set<std::string> fired, changed;
            for (const auto& [number, relation]: counted) {
                auto& [phase, was] = matches[number];
                std::map<Row, int64_t> now;
                for (const auto& t: en.tuples(relation)) now[Row{t[0].i, t[1].i}]++;
                fired.merge(difference(p, number, was, now));
                phase = p;
                was = std::move(now);
            }
            std::erase_if(matches, [&](auto& m) { return m.second.first == p && !counted.contains(m.first); });
            const auto change = [&](const std::string& n, const Set& was, const Set& now) {
                const auto came = std::ranges::count_if(now, [&](const Row& r) { return !was.contains(r); });
                const auto went = std::ranges::count_if(was, [&](const Row& r) { return !now.contains(r); });
                if (came || went) changed.insert(std::format("sys_changed(\"{}\", \"{}\", {}, {})", PHASES[p], n, came, went));
            };
            for (const auto& n: DERIVED) {
                if (derived_in.contains(n) && derived_in[n] == p) change(n, before[n], rows(n));
            }
            change("a", before_acts[PHASES[p]], acts[PHASES[p]]);
            for (const auto* ns: {&STATES, &EVENTS, &TIMERS}) {
                for (const auto& n: *ns) {
                    for (const std::string sign: {"+", "-"}) {
                        const Set now = rows((sign == "+" ? "in_" : "out_") + n);
                        Set& was = wished[PHASES[p] + sign + n];
                        change(sign + n, was, now);
                        was = now;
                    }
                }
            }
            if (asked.contains("sys_fired")) says["sys_fired"][p] = fired;
            if (asked.contains("sys_changed")) says["sys_changed"][p] = changed;
            // Seen by this phase or one before, matched by none.
            for (const auto* ns: {&EVENTS, &TIMERS}) {
                for (const auto& n: *ns) {
                    for (const auto& r: rows("answered_" + n)) answered[n].insert(r);
                    unanswered[n].clear();
                    for (const auto& r: events[n]) {
                        if (!answered[n].contains(r)) unanswered[n].insert(r);
                    }
                }
            }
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

}

// Why not, in the user's terms: each rule that could give the row, by its number, with conditions of its own.
// `could`: all the rules that make the relation; `taken`: how many phases took such a row away in the last step.
size_t explained_not(Machine& m, size_t relation, const std::vector<std::optional<Word>>& cells, const std::set<uint64_t>& could, size_t taken)
{
    using circuit::Reason;
    auto e = m.why_not(relation, cells, {.rules = 1000});
    if (!e) FAIL(e.error().message());
    REQUIRE(e->whole);
    REQUIRE(e->nodes[0].kind == Reason::missing);
    REQUIRE(e->nodes[0].relation == relation);
    size_t rules = 0;
    std::set<std::string> asked;
    size_t of = 0, blocks = 1, wished = 0;
    for (size_t i = 1; i < e->nodes.size(); i++) {
        const Reason& n = e->nodes[i];
        INFO("node " << i << " of kind " << int(n.kind));
        REQUIRE(n.parent < i);
        if (n.kind == Reason::nearly) {
            REQUIRE(blocks == 1);
            const auto told = m.rule(n.rule);
            REQUIRE(told);
            const auto rule = read(told->text).rules.at(0);
            REQUIRE(rule.head.rel == m.declared().rels[relation].name);
            REQUIRE(rule.head.change != '-');
            REQUIRE(could.contains(n.rule));
            asked.clear();
            for (const auto& l: rule.body) {
                if (l.kind != ee::LitKind::constraint) asked.insert((l.atom.change ? std::string(1, l.atom.change) : "") + l.atom.rel);
            }
            rules++;
            blocks = 0;
            of = i;
            continue;
        }
        if (n.parent == 0 && n.change == '-') {
            REQUIRE(taken-- > 0);
            of = 0;
        }
        if (n.parent == 0 && n.change == '+') {
            wished++;
            of = 0;
        }
        if (n.parent != of || !of) continue;            // of what took it away
        blocks += n.kind == Reason::lacks || n.kind == Reason::against || n.kind == Reason::fails;
        if (n.relation) REQUIRE(asked.contains((n.change ? std::string(1, n.change) : "") + m.declared().rels[*n.relation].name));
    }
    REQUIRE(blocks == 1);
    REQUIRE(taken == 0);
    // Of a phase that did wish it, one rule that gave it is told.
    REQUIRE(rules + e->unfit + wished <= could.size());
    REQUIRE((wished || rules + e->unfit == could.size()));
    return rules;
}

TEST_CASE("a machine: why not, of an event that comes with the next step", "[machine][why]")
{
    Machine m;
    REQUIRE(m.declare(read(".decl e(x: number) event\n.decl f(x: number) event\n")));
    REQUIRE(m.add(read("+f(x + 1) :- e(x).").rules[0], "t.dl"));
    const Word row[] = {flow::word_of_int(1)};
    REQUIRE(m.change(size_t(m.declared().find_rel("e")), row, 1));
    REQUIRE(m.step(0));
    const std::optional<Word> asked[] = {flow::word_of_int(2)};
    const auto why = m.why_not(size_t(m.declared().find_rel("f")), asked);
    REQUIRE(why);
    REQUIRE(why->nodes.size() == 3);
    CHECK(why->nodes[0].kind == circuit::Reason::missing);
    CHECK((why->nodes[1].change == '+' && why->nodes[1].kind == circuit::Reason::derived));
    CHECK(why->nodes[2].kind == circuit::Reason::given);
}

TEST_CASE("a machine: why, where a row is met below one that is not gone into", "[machine][why]")
{
    Machine m;
    REQUIRE(m.declare(read(".decl f(x: number) event\n.decl g(x: number)\n.phase one\n.phase two\n")));
    // What nobody took rests on the event, which is told where the rule asks for it itself.
    REQUIRE(m.add(read(".phase two\ng(x) :- sys_unanswered_f(x), f(x).").rules[0], "t.dl"));
    const Word row[] = {flow::word_of_int(1)};
    REQUIRE(m.change(size_t(m.declared().find_rel("f")), row, 1));
    REQUIRE(m.step(0));
    CHECK(explained(m, size_t(m.declared().find_rel("g")), row) == 1);
}

TEST_CASE("a machine: a step past a limit, and what was given taken back", "[machine][limits]")
{
    Body b(".decl raise(x: number) event\n.decl s(x: number) state\n.decl t(at: number, x: number) timer\n.decl i(x: number) input\n"
           ".decl n(x: number)\n.decl say(x: number) action\n.phase one\n+s(x) :- raise(x).\n.phase two\nn(x) :- s(x).\n"
           "say(x) :- +n(x).\nsay(r) :- sys_fired(\"one\", r, _, _), raise(_).\nsay(-x) :- t(_, x).\n");
    Machine& m = b.m;
    m.set_limits({.levels = 20, .work = {}});
    b.step(1, "raise(1). t(3, 3).");
    CHECK(b.actions() == Lines{"say: 1"});              // what the first rule did
    const bool waits = m.waiting();
    const auto s = size_t(m.declared().find_rel("s")), n = size_t(m.declared().find_rel("n"));
    // A rule goes, one comes that has no end, facts of each kind, a timer that is due.
    CHECK(b.rule(".phase two n(x) :- s(x).", -1) == "");
    CHECK(b.rule(".phase two n(x) :- s(x), x > 0. n(x - 1) :- n(x), i(_).") == "");
    const uint64_t last = m.last();
    CHECK(b.rule("i(1). raise(7). s(8). t(9, 9).") == "");
    CHECK(b.rule("s(1). t(3, 3).", -1) == "");
    CHECK(b.rule("s(1). t(3, 3).") == "");
    const auto st = m.step(5);
    REQUIRE_FALSE(st);
    CHECK(error_code(st.error()) == ErrorCode::REFUSED);
    REQUIRE(m.diagnosis());
    const circuit::Diagnosis& d = *m.diagnosis();
    REQUIRE(d.relations.size() == 1);
    CHECK(d.relations[0].relation == n);
    CHECK(d.rules == std::vector<uint64_t>{last});
    REQUIRE(d.grows.size() == 1);
    CHECK(d.grows[0].relation == n);
    CHECK(d.grows[0].less);
    REQUIRE(d.way.nodes.size() > 2);
    CHECK(d.way.nodes[0].relation == n);
    CHECK(d.way.nodes[0].rule == last);
    // What was given waits.
    CHECK(b.rows("s") == Lines{"1", "8"});
    CHECK(b.rows("t") == Lines{"3 3", "9 9"});
    CHECK(m.time() == 1);
    REQUIRE(m.take_back());
    CHECK(b.rows("s") == Lines{"1"});
    CHECK(b.rows("t") == Lines{"3 3"});
    CHECK(b.rows("n") == Lines{"1"});
    CHECK(m.waiting() == waits);
    CHECK(m.rule(2));
    CHECK_FALSE(m.rule(last));
    // Nothing is left of it to be done: a question is answered without a step.
    const Word one[] = {flow::word_of_int(1)};
    const auto why = m.why(s, one);
    CHECK(why);
    CHECK(m.why(n, one));
    // The rule that went and came has its number, and its rows neither went nor came.
    b.step(2, "raise(2).");
    CHECK(b.actions() == Lines{"say: 1", "say: 2"});
    CHECK(b.rows("sys_fired") == Lines{"one 1 1 1", "two 2 1 0", "two 3 1 1"});
    b.step(3);
    CHECK(b.actions() == Lines{"say: -3"});
    // A new rule has the number that the one taken back had first.
    CHECK(b.rule(".phase two n(x) :- s(x), x > 5.") == "");
    CHECK(m.last() == last - 1);
    // Mended rather than taken back.
    CHECK(b.rule(".phase two n(x + 1) :- n(x).") == "");
    REQUIRE_FALSE(m.step(4));
    CHECK(b.rule(".phase two n(x + 1) :- n(x).", -1) == "");
    b.step(4, "raise(6).");
    CHECK(b.rows("n") == Lines{"1", "2", "6"});
}

TEST_CASE("a machine: the texts that a step makes are work", "[machine][limits]")
{
    // A row a level, that takes twice what the one before did; and all in one row.
    for (const std::string rules: {"n(cat(x, x)) :- n(x).\n", "n(c) :- n(x), a = cat(x, x, x, x, x, x, x, x), b = cat(a, a, a, a, a, a, a, a), c = cat(b, b, b, b, b, b, b, b), strlen(x) > 1000.\n"
                                                                "n(cat(x, x)) :- n(x), strlen(x) < 2000.\n"}) {
        Body b(".decl first(x: symbol) input\n.decl n(x: symbol)\nn(x) :- first(x).\n" + rules);
        Machine& m = b.m;
        m.set_limits({.levels = 1000, .work = 100'000});
        CHECK(b.rule("first(\"0123456789\").") == "");
        const size_t before = m.symbols().text_bytes();
        const auto st = m.step(1);
        REQUIRE_FALSE(st);
        CHECK_THAT(std::string(st.error().message()), ContainsSubstring("a step's work went over 100000 rows"));
        REQUIRE(m.diagnosis());
        CHECK(m.diagnosis()->limit == circuit::Diagnosis::work);
        CHECK(m.symbols().text_bytes() - before < 128 << 20);       // the step's, and what its diagnosis looks at within a limit of its own
        REQUIRE(m.take_back());
        b.step(2);
        CHECK(b.rows("n").empty());
        // With the limit it is no more than it was.
        m.set_limits({.levels = 5, .work = 100'000});
        CHECK(b.rule("first(\"x\").") == "");
        CHECK_THAT(std::string(m.step(3).error().message()), ContainsSubstring("levels"));
    }
}

TEST_CASE("a machine: refused wherever a step stops, and a fact taken back leaves nothing", "[machine][limits]")
{
    {
        // At each row that the steps put out, what is asked about the phases too.
        Body b(".decl e(x: number) event\n.decl s(x: number) state\n.decl d(x: number)\n.decl a(p: symbol, x: number) action\n.phase one\n"
               "d(x) :- e(x).\nd(x + 1) :- d(x), x < 5.\n+s(x) :- d(x).\n.phase two\na(p, r) :- sys_fired(p, r, _, _), e(_).\n"
               "a(p, r) :- sys_rounds(p, _, r), e(_).\n");
        CHECK(b.rule("e(1).") == "");
        size_t refused = 0;
        for (uint64_t work = 0;; work++) {
            b.m.set_limits({.levels = {}, .work = work});
            if (b.m.step(1)) {
                break;
            }
            INFO("work " << work);
            REQUIRE(b.m.diagnosis());
            CHECK(b.m.diagnosis()->limit == circuit::Diagnosis::work);
            refused++;
        }
        CHECK(refused > 50);
        CHECK(b.rows("d") == Lines{"1", "2", "3", "4", "5"});
    }
    {
        // A relation that had one fact, taken back, is not one that has some.
        Body b(".decl p(x: number)\n.decl a(x: number) action\n");
        b.m.set_limits({.levels = 9, .work = {}});
        CHECK(b.rule("p(1).") == "");
        const Word one[] = {flow::word_of_int(1)};
        REQUIRE(b.m.take_back());
        REQUIRE(b.m.change(size_t(b.m.declared().find_rel("p")), one, 1));
        CHECK_THAT(b.rule("a(x) :- p(x)."), ContainsSubstring("nothing in the rule says when"));
        REQUIRE(b.m.take_back());
        CHECK(b.rule("a(x) :- p(x).") == "");
    }
}

TEST_CASE("a machine: an event's rows are there though a rule that came made a version", "[machine]")
{
    Body b(".decl e(x: number) event\n.decl d(x: number)\n.phase one\n.phase two\nd(x) :- e(x).\n");
    b.step(1, "e(1).");
    CHECK(b.rows("e") == Lines{"1"});
    CHECK(b.rule(".phase one +e(x + 1) :- e(x), x < 3.") == "");
    CHECK(b.rows("e") == Lines{"1"});
    b.step(2, "e(1).");
    CHECK(b.rows("e") == Lines{"1", "2"});
}

TEST_CASE("a machine equals its interpreter (E1-E4)", "[machine]")
{
    size_t taken = 0, refused = 0, acted = 0, later = 0, looked = 0, whys = 0, nots = 0, stopped = 0, endless = 0, again = 0;
    for (const uint64_t seed: seeds(150)) {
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
        declare({"endless"}, "");
        for (size_t p = 0; p < want.phases; p++) decls += ".phase " + PHASES[p] + "\n";
        const auto made = [&] {
            auto m = std::make_unique<Machine>();
            REQUIRE(m->declare(read(decls)));
            return m;
        };
        const auto rule = [&](const RandomRule& r) { return read(".phase " + PHASES[r.phase] + "\n" + r.text(false)).rules[0]; };
        auto m = made();
        // The first rules of every other two are a type's, and the machine is one of it (docs/datalog-memory-design.md, T1).
        if (seed / 2 % 2) {
            for (size_t i = 5 + dice(6); i-- > 0;) {
                const RandomRule r = random_rule(dice, want.phases);
                const auto a = m->add(rule(r), "t.dl");
                if (a) {
                    want.rules.push_back(r);
                    want.rules.back().number = m->last();
                    taken++;
                    later += r.phase > 0;
                }
                if (a || std::string(a.error().message()).contains("circle")) want.asks(r);
            }
            auto type = circuit::MachineType::make(std::move(m));
            if (!type) FAIL(type.error().message());
            m = std::make_unique<Machine>(std::move(*type));
        }
        const auto id = [&](const std::string& n) { return size_t(m->declared().find_rel(n)); };
        const auto give = [&](const std::string& n, const Row& row, int w) {
            const Word words[] = {flow::word_of_int(row[0]), flow::word_of_int(row[1])};
            auto r = m->change(id(n), words, w);
            if (!r) FAIL(r.error().message());
        };
        std::vector<RandomRule> no;
        int64_t time = 0;
        // Of every other machine some steps are refused, and what was given for them is taken back (W5).
        Dice other{std::mt19937_64(~seed)};
        const bool limited = seed % 2;
        const auto all = [&] {
            std::map<std::string, Lines> rows;
            for (size_t n = 0; n < m->declared().rels.size(); n++) {
                Lines& l = rows[m->declared().rels[n].name];
                m->rows(n, [&](auto row) {
                    l.emplace_back();
                    for (const Word w: row) l.back() += std::to_string(w) + " ";
                });
                std::ranges::sort(l);
            }
            rows["wake"] = {std::to_string(m->wake().value_or(-1)), std::to_string(m->waiting())};
            return rows;
        };
        const auto never = [&] {
            // First a rule that asks for the rest, so that all is there to be asked before.
            std::vector<RandomRule> more;
            for (size_t i = 1 + other(4); i-- > 0;) more.push_back(random_rule(other, want.phases));
            for (const auto& r: more) {
                if (auto a = m->add(rule(r), "t.dl"); a || std::string(a.error().message()).contains("circle")) {
                    want.asks(r);
                    if (a) REQUIRE(m->take_back());
                }
            }
            REQUIRE(m->take_back());
            const auto before = all();
            for (const auto& r: more) (void)m->add(rule(r), "t.dl");
            for (size_t i = other(3); i-- > 0 && !want.rules.empty();) {
                (void)m->remove(rule(want.rules[other(want.rules.size())]), "t.dl");        // may be gone by now
                if (other(2)) (void)m->add(rule(want.rules[other(want.rules.size())]), "t.dl");
            }
            const std::string phase = ".phase " + PHASES[other(want.phases)] + "\n";
            REQUIRE(m->add(read(phase + "endless(x + 1, y) :- endless(x, y).").rules[0], "t.dl"));
            REQUIRE(m->add(read(phase + "endless(x, y) :- now(x), y = 1.").rules[0], "t.dl"));
            for (size_t i = other(8); i-- > 0;) {
                const auto* names = std::array{&STATES, &EVENTS, &TIMERS, &INPUTS}[other(4)];
                give(other.of(*names), Row{time + int64_t(other(4)), int64_t(other(4))}, other(3) ? 1 : -1);
            }
            for (int i = 0; i < 2; i++) {
                other(3) ? m->set_limits({.levels = {}, .work = other(size_t{1} << other(13))}) : m->set_limits({.levels = other(40), .work = {}});
                const auto st = m->step(time + int64_t(other(3)));
                REQUIRE_FALSE(st);
                REQUIRE(error_code(st.error()) == ErrorCode::REFUSED);
                REQUIRE(m->diagnosis());
                endless += !m->diagnosis()->grows.empty();
                stopped++;
            }
            REQUIRE(m->take_back());
            const auto after = all();
            for (const auto& [n, rows]: before) {
                INFO(n);
                REQUIRE(after.at(n) == rows);
            }
        };
        if (limited) m->set_limits({.levels = {}, .work = 1'000'000'000});
        for (int step = 0; step < 12; step++) {
            if (limited && other(2)) never();
            // Rules in and out, most at the beginning.
            for (size_t i = step ? dice(3) : 10; i-- > 0;) {
                const RandomRule r = random_rule(dice, want.phases);
                const auto a = m->add(rule(r), "t.dl");
                if (a) {
                    want.rules.push_back(r);
                    want.rules.back().number = m->last();
                    want.asks(r);
                    taken++;
                    looked += std::ranges::any_of(r.body, [](const auto& a) { return a.rel.starts_with("sys_"); });
                    later += r.phase > 0;
                }
                else {
                    INFO(r.text(false) << "  " << a.error().message());
                    REQUIRE(error_code(a.error()) == ErrorCode::INVALID_ARGUMENT);
                    // Refused by the circuit, the last to be asked: what it asks about is kept already.
                    if (std::string(a.error().message()).contains("circle")) want.asks(r);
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
            for (size_t i = limited ? other(3) : 0; i-- > 0;) {
                m->set_limits({.levels = {}, .work = other(size_t{1} << other(10))});
                if (m->step(time)) goto made;
                again++;
            }
            if (limited) m->set_limits({.levels = {}, .work = 1'000'000'000});
            if (auto r = m->step(time); !r) FAIL(r.error().message());
        made:
            REQUIRE(rows_of(*m, "a") == want.actions);
            for (const auto& n: STATES) REQUIRE(rows_of(*m, n) == want.state[n]);
            for (const auto& n: DERIVED) REQUIRE(rows_of(*m, n) == want.derived[n]);
            REQUIRE(rows_of(*m, "t") == want.timers);
            std::vector<std::pair<size_t, std::vector<Word>>> there;
            for (const auto* names: {&STATES, &DERIVED, &ACTIONS, &TIMERS, &EVENTS}) {
                for (const auto& n: *names) m->rows(id(n), [&](auto row) { there.emplace_back(id(n), std::vector<Word>(row.begin(), row.end())); });
            }
            for (const auto& [n, row]: there) whys += explained(*m, n, row);
            for (const auto* names: {&STATES, &DERIVED, &ACTIONS, &TIMERS, &EVENTS}) {
                for (const auto& n: *names) {
                    std::vector<std::optional<Word>> cells(2);
                    for (auto& c: cells) {
                        if (dice(4)) c = flow::word_of_int(int64_t(dice(4)));
                    }
                    const bool is = std::ranges::any_of(there, [&](const auto& t) {
                        return t.first == id(n) && std::ranges::equal(cells, t.second, [](const auto& c, Word w) { return !c || *c == w; });
                    });
                    if (is) continue;
                    std::set<uint64_t> could;
                    for (const auto& r: want.rules) {
                        if (r.head.rel == n && r.head.sign != '-') could.insert(r.number);
                    }
                    size_t gone = 0;
                    for (size_t p = 0; p < want.phases; p++) {
                        gone += std::ranges::any_of(want.wished[PHASES[p] + "-" + n], [&](const Row& row) {
                            return (!cells[0] || row[0] == flow::int_of_word(*cells[0])) && (!cells[1] || row[1] == flow::int_of_word(*cells[1]));
                        });
                    }
                    nots += explained_not(*m, id(n), cells, could, gone);
                }
            }
            for (const auto& [n, phases]: want.says) {
                std::set<std::string> now, all;
                for (const auto& f: phases) all.insert(f.begin(), f.end());
                m->rows(id(n), [&](auto row) {
                    now.insert(std::format("{}(\"{}\", {}, {}, {})", n, m->symbols().text(row[0]),
                                           n == "sys_fired" ? std::to_string(flow::int_of_word(row[1])) : "\"" + std::string(m->symbols().text(row[1])) + "\"",
                                           flow::int_of_word(row[2]), flow::int_of_word(row[3])));
                });
                REQUIRE(now == all);
            }
            REQUIRE(m->wake() == (want.timers.empty() ? std::nullopt : std::optional((*want.timers.begin())[0])));
            acted += !want.actions.empty();
        }
        // The rules in another order are taken all the same, and what was refused is refused.
        auto fresh = made();
        auto rules = want.rules;
        std::ranges::shuffle(rules, dice.rnd);
        for (const auto& r: rules) {
            auto a = fresh->add(rule(r), "t.dl");
            INFO(r.text(false) << (a ? "" : a.error().message()));
            REQUIRE(a);
        }
        for (const auto& r: no) {
            INFO(r.text(false));
            REQUIRE_FALSE(fresh->add(rule(r), "t.dl"));
        }
    }
    INFO(taken << " rules taken, " << refused << " refused, " << acted << " steps with actions");
    CHECK(taken > 1500);
    CHECK(refused > 200);
    CHECK(acted > 300);
    CHECK(later > 500);
    CHECK(looked > 300);
    CHECK(whys > 3000);
    CHECK(nots > 3000);
    CHECK(stopped > 500);
    CHECK(endless > 100);
    CHECK(again > 200);
}

TEST_CASE("what a machine says of its rules is in the user's terms", "[machine]")
{
    const auto texts = [](const std::vector<circuit::Note>& notes) {
        Lines out;
        for (const auto& n: notes) out.push_back(n.text);
        return out;
    };
    Body b(".decl s(x: number, y: number) state\n.decl i(x: number) input\n.decl name(t: symbol)\n.decl d(x: number) demand\n.decl k(x: number)\n"
           ".decl e(x: number) event\n.decl never(x: number)\n.phase one\n+s(x, x) :- e(x).\n.phase two\n");
    auto& m = b.m;
    const auto add = [&](const std::string& text) {
        const auto p = read(text);
        auto notes = m.add(p.rules[0], "t.dl");
        REQUIRE(notes);
        return *notes;
    };
    // A state read in a later phase is a relation of another name inside.
    CHECK(texts(add(".phase two d(x) :- s(x, _), s(_, y), y > 1.")) == Lines{"t.dl:1:12: nothing joins s(x, _) with s(_, y): each match of the one meets each of the other"});
    const auto unread = add(".phase two k(x) :- d(x), never(x).");
    CHECK(texts(unread) == Lines{"t.dl:1:12: nothing fills 'never': no rule, no fact, and it is no input", "t.dl:1:12: no rule reads 'k', and it is no output"});
    CHECK((m.holds(unread[0]) && m.holds(unread[1])));
    CHECK(m.notes().size() == 3);
    add(".phase two never(x) :- i(x).");
    CHECK_FALSE(m.holds(unread[0]));
    CHECK(m.holds(unread[1]));
    CHECK(m.notes().size() == 2);
    const uint64_t twice = m.newest();
    CHECK(texts(add(".phase two never(x) :- i(x).")) == Lines{"t.dl:1:12: the rule is there already (t.dl:1:12)"});
    CHECK(m.rule(twice)->times == 2);
    CHECK(m.newest() == twice);
    // A circle is told by the relations there are for the user.
    CHECK(b.rule(".phase two d(x) :- i(x), !k(x).") == "t.dl:1:12: the rule closes a circle through a negation:\n"
                                                      "  d reads k, negated (t.dl:1:12)\n"
                                                      "  k reads d (t.dl:1:12)");
    // The rules of a relation; one is taken by its number, as many times as it came.
    const auto rel = [&](const char* name) { return size_t(m.declared().find_rel(name)); };
    CHECK(m.rules_of(rel("never")) == std::set<uint64_t>{3, 4});
    CHECK(m.rules_of(rel("s")) == std::set<uint64_t>{1, 2});
    CHECK(m.rule(3)->head == rel("k"));
    CHECK(m.rule(3)->reads == std::set<size_t>{rel("d"), rel("never")});
    REQUIRE(m.remove(4));
    CHECK(m.rule(4)->times == 1);
    REQUIRE(m.remove(4));
    CHECK_FALSE(m.rule(4));
    CHECK(std::string(m.remove(4).error().message()) == "there is no rule 4");
    CHECK(m.holds(unread[0]));
    // An input's fact is of no phase, and any fact has a text.
    add(".phase two i(1).");
    CHECK(m.rule(m.newest())->phase == 0);
    CHECK(b.rule("i(2).") == "");
    CHECK(b.rule("+s(x, 0) :- i(x), e(x).") == "");
    CHECK(b.rule("i(1).", -1) == "");
    add(".phase two name(\"a b\").");
    CHECK(m.rule(m.newest())->text == "name(\"a b\").");
    b.step(1);
    CHECK(b.rows("i") == Lines{"2"});
    // A diagnosis is of the last step or question, and of no other error.
    add(".phase two k(x) :- k(y), x = y + 1.");
    add(".phase two k(1).");
    m.set_limits({.levels = 10, .work = {}});
    REQUIRE_FALSE(m.step(2));
    CHECK(m.diagnosis());
    REQUIRE_FALSE(m.step(0));
    CHECK_FALSE(m.diagnosis());
    REQUIRE_FALSE(m.step(2));
    const std::optional<Word> any[] = {std::nullopt};
    REQUIRE_FALSE(m.ask(rel("d"), any, [](auto) {}));
    CHECK_FALSE(m.diagnosis());
}

TEST_CASE("relations on demand: what is derived, what is refused", "[machine][demand]")
{
    const auto asked = [](Body& b, const std::string& rel, std::vector<std::optional<int64_t>> cells) {
        std::vector<std::optional<Word>> words;
        for (const auto& c: cells) words.push_back(c ? std::optional(flow::word_of_int(*c)) : std::nullopt);
        const auto r = size_t(b.m.declared().find_rel(rel));
        Lines out;
        const auto st = b.m.ask(r, words, [&](auto row) { out.push_back(b.text(r, row)); });
        if (!st) return Lines{std::string(st.error().message())};
        std::ranges::sort(out);
        return out;
    };
    const std::string decls = ".decl link(x: number, y: number) event\n.decl edge(x: number, y: number) state\n.decl look(x: number, y: number) event\n"
                              ".decl path(x: number, y: number) demand\n.decl yes(x: number, y: number) action\n.phase one\n+edge(x, y) :- link(x, y).\n.phase two\n";
    {
        // A chain of 1000: all paths are half a million, and a question needs a few rows.
        Body b(decls + "path(x, y) :- edge(x, y).\npath(x, z) :- edge(x, y), path(y, z).\nyes(x, y) :- look(x, y), path(x, y).\n");
        std::string chain;
        for (int i = 0; i < 1000; i++) chain += std::format("link({}, {}). ", i, i + 1);
        b.step(1, chain);
        CHECK(b.rows("path").empty());
        b.m.set_limits({.levels = {}, .work = 5000});
        CHECK(asked(b, "path", {990, {}}).size() == 10);
        CHECK(asked(b, "path", {990, 995}) == Lines{"990 995"});
        CHECK(asked(b, "path", {990, 990}).empty());
        CHECK_THAT(asked(b, "path", {{}, {}})[0], ContainsSubstring("a step's work went over 5000 rows"));
        REQUIRE(b.m.diagnosis());
        CHECK(b.rows("path").empty());
        b.m.set_limits({});
        b.step(2, "look(980, 985). look(985, 980).");
        CHECK(b.actions() == Lines{"yes: 980 985"});
        CHECK(b.rows("path") == Lines{"980 985", "981 985", "982 985", "983 985", "984 985"});
        b.step(3);
        CHECK(b.rows("path").empty());
        // A question between steps is no change; a rule that came is one.
        CHECK(b.rule("look(1, 2).") == "");
        CHECK(asked(b, "path", {999, {}}) == Lines{"999 1000"});
        CHECK(b.rule(".phase two path(x, x) :- edge(x, _).") == "");
        CHECK(asked(b, "path", {999, {}}) == Lines{"something was given or a rule changed since the last step: a step first"});
        b.step(4);
        CHECK(asked(b, "path", {999, {}}) == Lines{"999 1000", "999 999"});
    }
    {
        // A question that asks on and on is refused, and says so.
        Body b(".decl edge(y: number, x: number) input\n.decl path(z: number, x: number) demand\n"
               "path(y, x) :- edge(y, x).\npath(z, x) :- edge(y, x), path(z, y).\n");
        std::string chain;
        for (int i = 0; i < 100; i++) chain += std::format("edge({}, {}). ", i + 1, i);
        b.step(1, chain);
        b.m.set_limits({.levels = 20, .work = {}});
        CHECK_THAT(asked(b, "path", {100, 0})[0], ContainsSubstring("more than 20 levels"));
        const auto& d = b.m.diagnosis();
        REQUIRE(d);
        REQUIRE(d->relations.size() == 1);
        CHECK(d->relations[0].change == '?');
        CHECK(d->relations[0].rows > 15);
        CHECK(d->rules == std::vector<uint64_t>{2});
        REQUIRE(d->grows.size() == 1);
        CHECK(d->grows[0].column == 1);                 // of path's columns
        b.m.set_limits({});
        b.m.set_limits({.levels = 20, .work = {}});
        CHECK_THAT(asked(b, "path", {{}, 0})[0], ContainsSubstring("more than 20 levels"));
        REQUIRE(b.m.diagnosis());
        REQUIRE(b.m.diagnosis()->grows.size() >= 1);
        CHECK(b.m.diagnosis()->grows[0].column == 1);   // the only one known, path's second
        b.m.set_limits({});
        CHECK(asked(b, "path", {100, 0}) == Lines{"100 0"});
        CHECK(asked(b, "path", {100, 101}).empty());
    }
    {
        // What is asked by would close a circle through the negation, that the program has not. The negation comes last, and goes again.
        Body b(".decl base(x: number) input\n.decl r(x: number) demand\n.decl q(x: number) demand\n.decl t(x: number) demand\n"
               ".decl p(x: number) demand\nr(x) :- base(x), x > 2.\nq(x) :- base(x).\nt(x) :- r(y), x = y - 1.\np(x) :- q(x), t(x).\nbase(1). base(2). base(3).\n");
        b.step(1);
        CHECK(asked(b, "p", {{}}) == Lines{"2"});
        CHECK(b.rule("q(x) :- base(x), !r(x).") == "");
        CHECK(b.rule("q(x) :- base(x).", -1) == "");
        b.step(2);
        CHECK(asked(b, "q", {{}}) == Lines{"1", "2"});
        CHECK(asked(b, "p", {{}}) == Lines{"2"});
        CHECK(asked(b, "p", {2}) == Lines{"2"});
        // One that the program would have is refused though nobody asks.
        CHECK_THAT(b.rule("r(x) :- p(x)."), ContainsSubstring("the rule closes a circle through a negation"));
        b.step(3);
        CHECK(asked(b, "p", {{}}) == Lines{"2"});
        CHECK(b.rule("q(x) :- base(x), !r(x).", -1) == "");
        CHECK(b.rule("r(x) :- p(x).") == "");
        b.step(4);
        CHECK(asked(b, "r", {{}}) == Lines{"3"});
    }
    {
        // The first relation on demand comes when there are rules.
        Body b(".decl s(x: number) input\n.decl k(x: number)\nk(x) :- s(x), !s(x + 1).\ns(1). s(2). s(5).\n");
        REQUIRE(b.m.declare(read(".decl d(x: number) demand\n.decl m(x: number)\n")));
        CHECK(b.rule("d(x) :- k(x). m(x) :- s(x), d(y), y = x + 1.") == "");
        b.step(1);
        CHECK(b.rows("k") == Lines{"2", "5"});
        CHECK(b.rows("m") == Lines{"1"});
        CHECK(b.rows("d") == Lines{"2"});
        CHECK(asked(b, "k", {{}}) == Lines{"2", "5"});
        CHECK(b.rule("d(x) :- m(x), !k(x).") == "");
        CHECK(b.rule("k(x) :- d(x).").contains("circle"));
    }
    CHECK_THAT(Body::refused(".decl d(x: number) demand input\n"), ContainsSubstring("'d' is an input: only a relation that rules derive is on demand"));
    CHECK_THAT(Body::refused(".decl d(x: number) demand state\n"), ContainsSubstring("'d' is a state: only a relation"));
    CHECK_THAT(Body::refused(".decl d(x: number) demand\n.budget d 5\n"), ContainsSubstring("'d' is on demand: what is asked of it is asked whole"));
    CHECK_THAT(Body::refused(".decl d(x: number) demand\n.decl a(x: number) action\na(x) :- +d(x).\n"), ContainsSubstring("'d' is on demand: what comes and goes"));
    Body b(".decl d(x: number) demand\n");
    {
        // Without a question a rule has no matches, whatever its body begins with; and a condition with a value known waits for a kept one.
        Body c(decls + "path(x, y) :- edge(x, y), edge(_, 1).\nyes(x, y) :- look(x, y), path(_, 1).\n");
        Body kept(decls + "yes(x, y) :- look(x, y), edge(x, y).\n");     // reads edge in the same phase, and matches nothing either
        for (Body* one: {&c, &kept}) {
            one->step(1, "link(0, 1). link(1, 2). link(2, 3). link(3, 4).");
            one->step(2);
        }
        CHECK(c.m.circuit().sizes().tokens == kept.m.circuit().sizes().tokens);
        CHECK(c.rows("path").empty());
        c.step(4, "look(7, 7).");
        CHECK(c.actions() == Lines{"yes: 7 7"});
        CHECK(c.rows("path") == Lines{"0 1"});
    }
    {
        // What rests on a negation of something on demand binds nothing, and binds again when that is gone.
        Body c(decls + ".decl odd(x: number) demand\nodd(x) :- edge(x, x).\npath(x, y) :- edge(x, y).\npath(x, z) :- path(x, y), edge(y, z).\n"
                       ".decl far(x: number, y: number) demand\nfar(x, y) :- path(x, z), path(z, y).\n");
        std::string chain;
        for (int i = 0; i < 60; i++) chain += std::format("link({}, {}). ", i, i + 1);
        c.step(1, chain);
        c.m.set_limits({.levels = {}, .work = 3000});
        CHECK(asked(c, "far", {55, {}}).size() == 4);
        CHECK(c.rule(".phase two path(x, y) :- edge(x, y), !odd(x).") == "");
        c.m.set_limits({});
        c.step(2);
        c.m.set_limits({.levels = {}, .work = 3000});
        CHECK_THAT(asked(c, "far", {55, {}})[0], ContainsSubstring("a step's work went over"));
        CHECK(c.rule(".phase two path(x, y) :- edge(x, y), !odd(x).", -1) == "");
        c.m.set_limits({});
        c.step(3);
        c.m.set_limits({.levels = {}, .work = 3000});
        CHECK(asked(c, "far", {55, {}}).size() == 4);
    }
    {
        // Kept relations of before the first on demand carry its mark on: what is asked by q would close a circle.
        Body c(".decl base(x: number) input\n.decl a(x: number)\n.decl k(x: number)\na(x) :- base(x), x > 7.\nk(x) :- a(x).\nbase(1). base(2).\n");
        REQUIRE(c.m.declare(read(".decl r(x: number) demand\n.decl q(x: number) demand\n.decl t(x: number) demand\n.decl p(x: number) demand\n")));
        CHECK(c.rule("r(x) :- base(x), x > 1.") == "");
        CHECK(c.rule("q(x) :- base(x), !k(x).") == "");
        CHECK(c.rule("t(x) :- base(x), r(_).") == "");
        CHECK(c.rule("p(x) :- q(x), t(x).") == "");
        CHECK(c.rule("a(x) :- r(x).") == "");
        c.step(1);
        CHECK(asked(c, "p", {{}}) == Lines{"1"});
        CHECK(asked(c, "p", {1}) == Lines{"1"});
        CHECK(asked(c, "p", {2}).empty());
    }
    {
        // A rule given twice is there until it is taken twice, in the forms made since too.
        Body c(decls + "path(x, y) :- edge(x, y).\npath(x, y) :- edge(x, y).\n");
        c.step(1, "link(1, 2). link(2, 3).");
        CHECK(asked(c, "path", {1, {}}) == Lines{"1 2"});
        CHECK(c.rule(".phase two path(x, y) :- edge(x, y).", -1) == "");
        c.step(2);
        CHECK(asked(c, "path", {1, {}}) == Lines{"1 2"});
        CHECK(c.rule(".phase two path(x, y) :- edge(x, y).", -1) == "");
        c.step(3);
        CHECK(asked(c, "path", {1, {}}).empty());
        CHECK_THAT(c.rule(".phase two path(x, y) :- edge(x, y).", -1), ContainsSubstring("there is no such rule"));
    }
    {
        // An event that only something on demand matched was answered by nobody.
        Body c(decls + ".decl lost(x: number, y: number) action\npath(x, y) :- look(x, y).\nyes(x, y) :- edge(x, y), path(x, y).\n"
                       ".phase three\nlost(x, y) :- sys_unanswered_look(x, y).\n");
        c.step(1, "link(1, 2).");
        c.step(2, "look(1, 2).");
        CHECK(c.actions() == Lines{"lost: 1 2", "yes: 1 2"});
    }
    {
        // Derived in one phase, then in a later one, with a rule of the phase between that reads what it reads.
        Body c(".decl s(x: number) state\n.decl d(x: number) demand\n.decl f(x: number) demand\n.decl k(x: number)\n.phase one\n.phase two\n");
        CHECK(c.rule(".phase one d(x) :- s(x).") == "");
        CHECK(c.rule(".phase one d(x) :- s(x).", -1) == "");
        CHECK(c.rule(".phase two d(x) :- f(x). f(x) :- s(x).") == "");
        CHECK(c.rule(".phase one +s(x + 1) :- k(x), !k(x + 1), s(x). k(x) :- s(x), x < 3.") == "");
        c.step(1, "s(1).");
        CHECK(asked(c, "d", {{}}) == Lines{"1", "2"});
    }
    const Word one[] = {flow::word_of_int(1)};
    CHECK_THAT(std::string(b.m.change(size_t(b.m.declared().find_rel("d")), one, 1).error().message()), ContainsSubstring("none from outside"));
    CHECK_THAT(b.rule("d(x) :- d(x), x = 1.", -1), ContainsSubstring("there is no such rule"));
}

TEST_CASE("what is asked is what there is when the relation is kept (W4)", "[machine][demand]")
{
    size_t taken = 0, refused = 0, asked = 0, found = 0, whys = 0, nots = 0, on = 0, back = 0;
    for (const uint64_t seed: seeds(150)) {
        Dice dice{std::mt19937_64(seed)};
        const size_t phases = 1 + dice(3);
        std::string decls = ".decl e(x: number, y: number) event\n.decl s(x: number, y: number) state\n.decl i(x: number, y: number) input\n"
                            ".decl a(x: number, y: number) action\n", with = decls;
        std::vector<std::string> demanded, kept;
        for (int d = 0; d < 5; d++) {
            const std::string is = "d" + std::to_string(d);
            decls += ".decl " + is + "(x: number, y: number)\n";
            const bool demand = dice(3) != 0;
            with += ".decl " + is + "(x: number, y: number)" + (demand ? " demand" : "") + "\n";
            (demand ? demanded : kept).push_back(is);
        }
        for (size_t p = 0; p < phases; p++) {
            decls += ".phase " + PHASES[p] + "\n";
            with += ".phase " + PHASES[p] + "\n";
        }
        Machine all, some;
        REQUIRE(all.declare(read(decls)));
        REQUIRE(some.declare(read(with)));
        const bool limited = dice(2);
        if (limited) some.set_limits({.levels = {}, .work = 1'000'000'000});
        const auto id = [&](const std::string& n) { return size_t(all.declared().find_rel(n)); };
        std::vector<std::string> rules;
        const auto text = [&] {
            std::string t = with;
            for (const auto& r: rules) t += r + "\n";
            return t;
        };
        const auto add = [&](const std::string& r) {
            INFO("seed " << seed << "\n" << text() << "and\n" << r);
            const auto in = all.add(read(r).rules[0], "t.dl"), too = some.add(read(r).rules[0], "t.dl");
            INFO((in ? "taken" : in.error().message()) << "\n" << (too ? "taken" : too.error().message()));
            REQUIRE(bool(in) == bool(too));
            if (in) rules.push_back(r);
            in ? taken++ : refused++;
        };
        const auto rubbish = [&] {
            // Given and taken back.
            for (size_t i = 1 + dice(3); i-- > 0;) (void)some.add(read(some_rule(dice, phases)).rules[0], "t.dl");
            if (!rules.empty()) REQUIRE(some.remove(read(rules[dice(rules.size())]).rules[0], "t.dl"));
            if (dice(2)) {
                some.set_limits({.levels = {}, .work = dice(30)});
                some.set_history(1);
                if (some.step(0)) REQUIRE(some.back());         // there was nearly nothing to do
                some.set_history(0);
                some.set_limits({.levels = {}, .work = 1'000'000'000});
            }
            REQUIRE(some.take_back());
            back++;
        };
        for (int step = 0; step < 8; step++) {
            if (limited && step && dice(3) == 0) rubbish();
            for (int d = 0; !step && d < 5; d++) {
                // Most have something to begin with.
                if (dice(4)) add(".phase " + PHASES[dice(phases)] + "\nd" + std::to_string(d) + "(x, y) :- " + std::array{"e", "s", "i"}[dice(3)] + "(x, y).");
            }
            for (size_t i = step ? dice(3) : 7; i-- > 0;) add(some_rule(dice, phases));
            if (step && !rules.empty() && dice(2)) {
                const size_t i = dice(rules.size());
                INFO("seed " << seed << "\n" << text() << "without\n" << rules[i]);
                REQUIRE(all.remove(read(rules[i]).rules[0], "t.dl"));
                const auto gone = some.remove(read(rules[i]).rules[0], "t.dl");
                INFO((gone ? "" : gone.error().message()));
                REQUIRE(gone);
                rules.erase(rules.begin() + ptrdiff_t(i));
            }
            std::set<Row> given;
            for (size_t i = (step ? 3 : 12) + dice(5); i-- > 0;) {
                const Row values{int64_t(dice(4)), int64_t(dice(4))};
                const Word row[] = {flow::word_of_int(values[0]), flow::word_of_int(values[1])};
                const std::string rel = std::array{"e", "s", "i"}[dice(3)];
                const int w = rel == "i" ? (rows_of(all, "i").contains(values) ? -1 : 1) : dice(4) ? 1 : -1;
                if (rel == "i" && !given.insert(values).second) continue;       // it is counted
                REQUIRE(all.change(id(rel), row, w));
                REQUIRE(some.change(id(rel), row, w));
            }
            INFO("seed " << seed << ", step " << step << "\n" << text());
            REQUIRE(all.step(step));
            if (auto st = some.step(step); !st) FAIL(st.error().message());
            const auto same = [&] {
                for (const auto& n: kept) REQUIRE(rows_of(some, n) == rows_of(all, n));
                for (const auto* n: {"a", "s", "e", "i"}) REQUIRE(rows_of(some, n) == rows_of(all, n));
            };
            same();
            const auto sizes = some.circuit().sizes();
            for (const auto& n: demanded) {
                const Set want = rows_of(all, n);
                for (const auto& row: rows_of(some, n)) REQUIRE(want.contains(row));
                on += rows_of(some, n).size();
                for (int q = 0; q < 2; q++) {
                    std::vector<std::optional<Word>> cells(2);
                    for (auto& c: cells) {
                        if (dice(3)) c = flow::word_of_int(int64_t(dice(4)));
                    }
                    Set is, should;
                    for (const auto& row: want) {
                        if ((!cells[0] || flow::int_of_word(*cells[0]) == row[0]) && (!cells[1] || flow::int_of_word(*cells[1]) == row[1])) should.insert(row);
                    }
                    const auto st = some.ask(id(n), cells, [&](auto row) { is.insert(Row{flow::int_of_word(row[0]), flow::int_of_word(row[1])}); });
                    INFO("? " << n << "(" << (cells[0] ? std::to_string(flow::int_of_word(*cells[0])) : "_") << ", "
                              << (cells[1] ? std::to_string(flow::int_of_word(*cells[1])) : "_") << ") " << (st ? "" : st.error().message()));
                    REQUIRE(st);
                    REQUIRE(is == should);
                    asked++;
                    found += is.size();
                    if (is.empty()) {
                        const auto e = some.why_not(id(n), cells);
                        REQUIRE(e);
                        REQUIRE(e->nodes[0].kind == circuit::Reason::missing);
                        nots++;
                    }
                    else {
                        const Row& r = *is.begin();
                        const Word row[] = {flow::word_of_int(r[0]), flow::word_of_int(r[1])};
                        const auto e = some.why(id(n), row);
                        REQUIRE(e);
                        REQUIRE(e->nodes[0].kind == circuit::Reason::derived);
                        if (std::ranges::none_of(e->nodes, [](const auto& n) { return n.kind == circuit::Reason::aggregate; })) {
                            whys += explained(some, id(n), row);
                        }
                        REQUIRE_FALSE(some.why_not(id(n), cells)->nodes[0].kind == circuit::Reason::missing);
                    }
                }
            }
            same();
            // A question leaves nothing, but for its form's rules once a step has taken them.
            REQUIRE(some.circuit().sizes().tokens == sizes.tokens);
            REQUIRE(some.circuit().sizes().facts == sizes.facts);
        }
    }
    INFO(taken << " rules taken, " << refused << " refused, " << asked << " questions, " << found << " rows, " << whys << " whys, " << nots << " why nots, "
               << on << " rows asked for by rules, " << back << " times taken back");
    CHECK(taken > 1500);
    CHECK(refused > 100);
    CHECK(found > 3000);
    CHECK(whys > 1000);
    CHECK(nots > 500);
    CHECK(on > 1000);
    CHECK(back > 50);
}

TEST_CASE("a machine goes back over its steps, and on from there as if they never were (O2)", "[machine][history]")
{
    size_t whys = 0, backs = 0, again = 0, refused = 0, steps = 0, acted = 0, compared = 0, cut = 0;
    for (const uint64_t seed: seeds(200, {298553})) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        const std::string& decls = story.decls;
        const auto some = [&](int64_t after) { return story.some(after, false); };
        std::vector<Given> path;
        const auto first = story.made();
        Machine& m = *first;
        m.set_history(1000);
        const bool limited = dice(2);
        const circuit::Limits enough{.levels = {}, .work = 1'000'000'000};
        if (limited) m.set_limits(enough);
        std::vector<std::map<std::string, Lines>> is{told(m, true)};
        const auto text = [&] {
            std::string t = decls;
            for (const auto& g: path) {
                for (const auto& [r, w]: g.rules) t += (w > 0 ? "  + " : "  - ") + r + "\n";
                for (const auto& [r, row, w]: g.facts) t += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
                for (const auto& [n, text, w]: g.programs) t += std::format("  {}program {}: {}\n", w > 0 ? "+" : "-", n, text);
                for (const auto& [rel, levels, w]: g.budgets) t += std::format("  {}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
                t += std::format("step {}\n", g.time);
            }
            return t;
        };
        const auto step = [&] {
            path.push_back(story.some(path.empty() ? 0 : path.back().time, path.empty()));
            INFO(text());
            give(m, path.back());
            if (limited && dice(3) == 0) {
                m.set_limits({.levels = {}, .work = dice(100)});
                refused += !m.step(path.back().time);
                m.set_limits(enough);
                if (m.history().size() == path.size()) goto made;
            }
            if (auto st = m.step(path.back().time); !st) FAIL(st.error().message());
        made:
            is.push_back(told(m, true));
            acted += !is.back().at("a").empty();
            steps++;
        };
        // The form of a question that a step brought stays when the step is taken back. In a recursion it may take a level more, and a budget then cuts what is
        // asked now where it did not before. What is kept is as it was.
        const auto as_then = [&] {
            const auto now = told(m, true);
            auto then = is.back();
            if (story.demand && text().contains("budget") && !m.circuit().finished()) {
                cut += std::erase_if(then, [&](const auto& l) { return l.first.starts_with("? ") && now.at(l.first) != l.second; });
            }
            same(now, then);
        };
        for (int move = 0; move < 12; move++) {
            if (path.size() < 2 || dice(3)) {
                step();
                continue;
            }
            const size_t n = 1 + dice(path.size());
            INFO(text() << "and " << n << " back");
            for (size_t i = 0; i < n; i++) {
                if (dice(4) == 0) give(m, some(path.back().time));              // it goes too
                if (auto st = m.back(); !st) FAIL(st.error().message());
                backs++;
                if (dice(3) == 0) {
                    // What was given waits: the same step once more, or two of them.
                    if (auto st = m.step(path.back().time); !st) FAIL(st.error().message());
                    as_then();
                    again++;
                    REQUIRE(m.back());
                }
                path.pop_back();
                is.pop_back();
                if (dice(2)) {
                    REQUIRE(m.take_back());
                    as_then();
                }
            }
            REQUIRE(m.take_back());
            as_then();
            // What is there is there by the rules of then.
            for (const std::string rel: {"d0", "d", "g", "h", "s", "a"}) {
                const int id = m.declared().find_rel(rel);
                if (id < 0 || m.declared().rels[size_t(id)].demand) continue;
                std::vector<std::vector<Word>> rows;
                m.rows(size_t(id), [&](auto row) { rows.emplace_back(row.begin(), row.end()); });
                for (const auto& row: rows) {
                    INFO(rel << " " << flow::int_of_word(row[0]) << " " << flow::int_of_word(row[1]));
                    const auto e = m.why(size_t(id), row);
                    if (!e) FAIL(e.error().message());
                    if (std::ranges::none_of(e->nodes, [](const auto& n) { return n.kind == circuit::Reason::aggregate; })) whys += explained(m, size_t(id), row);
                }
            }
        }
        INFO(text());
        REQUIRE(m.history().size() == path.size());
        const auto second = story.made();
        Machine& twin = *second;
        for (size_t i = 0; i < path.size(); i++) {
            INFO("the twin's step " << i);
            give(twin, path[i]);
            if (auto st = twin.step(path[i].time); !st) FAIL(st.error().message());
            const auto then = told(twin, true);
            // The forms of questions stay when a step is taken back. They are in the recursion of what is on demand, and its budget cuts it elsewhere.
            if (story.demand && text().contains("budget") && (is[i + 1].at("the rest")[1] == "1" || then.at("the rest")[1] == "1")) break;
            same(is[i + 1], then);
            compared++;
        }
    }
    INFO(steps << " steps, " << backs << " back, " << again << " again, " << refused << " refused, " << acted << " with actions, " << whys << " whys, " << compared << " compared, " << cut << " cut elsewhere");
    CHECK(cut < 1 + backs / 100);
    CHECK(compared > 450);
    CHECK(steps > 1000);
    CHECK(backs > 500);
    CHECK(again > 150);
    CHECK(refused > 100);
    CHECK(acted > 150);
    CHECK(whys > 200);
}

TEST_CASE("a rule taken back leaves nothing of what it brought", "[machine][history]")
{
    {
        // The rule makes a version of s, which the rule of phase two reads then; what came to s in the last step is asked before another.
        Body b(".decl s(x: number) state\n.decl d(x: number) demand\n.decl k(x: number)\n.phase one\n.phase two\nd(x) :- +s(x).\nk(x) :- s(x).\n");
        b.m.set_limits({.levels = {}, .work = 1'000'000});
        b.step(1, "s(1). s(2).");
        b.step(2, "s(3).");
        const auto asked = [&] {
            Lines out;
            const std::optional<Word> any[] = {std::nullopt};
            REQUIRE(b.m.ask(size_t(b.m.declared().find_rel("d")), any, [&](auto row) { out.push_back(std::to_string(flow::int_of_word(row[0]))); }));
            return out;
        };
        CHECK(asked() == Lines{"3"});
        const std::string wish = ".phase one +s(x + 10) :- s(x), x < 3.";
        CHECK(b.rule(wish) == "");
        REQUIRE(b.m.take_back());
        CHECK(asked() == Lines{"3"});
        REQUIRE(b.m.check(read(".phase one\n+s(x + 10) :- s(x), x < 3.").rules[0], "t.dl"));
        CHECK(asked() == Lines{"3"});
        CHECK(b.rule(".phase one +s(x) :- k(x).").contains("phase"));       // k is of a later one
        CHECK(asked() == Lines{"3"});
        const auto last = b.m.newest();
        CHECK(b.rule(wish) == "");
        CHECK(b.m.newest() == last + 1);
        b.step(3);
        CHECK(b.rows("s") == Lines{"1", "11", "12", "2", "3"});
        CHECK(asked() == Lines{"11", "12"});
    }
    {
        // A rule that is not there, of a recursion, with a negation that no rule has.
        Body b(".decl i(x: number, y: number) input\n.decl p(x: number, y: number)\np(x, y) :- i(x, y).\np(x, z) :- p(x, y), i(y, z).\n");
        CHECK(b.rule("p(x, y) :- p(y, x), !i(x, 7).", -1).contains("there is no such rule"));
    }
    {
        // An event that a phase raised is told whether a later phase reads it or not; the last phase's is the next step's.
        Body b(".decl e(x: number) event\n.decl f(x: number) event\n.phase one\n+f(x) :- e(x).\n.phase two\n+e(x + 1) :- e(x), x < 2.\n");
        b.step(1, "e(1).");
        CHECK(b.rows("f") == Lines{"1"});
        CHECK(b.rows("e") == Lines{"1"});
        const Word one[] = {flow::word_of_int(1)};
        const auto why = b.m.why(size_t(b.m.declared().find_rel("f")), one);
        REQUIRE(why);
        CHECK(why->nodes[0].kind == circuit::Reason::derived);
        b.step(2);
        CHECK(b.rows("e") == Lines{"2"});
    }
}

TEST_CASE("a history: its bounds, and what is in it", "[machine][history]")
{
    Body b(".decl e(x: number, t: symbol) event\n.decl s(x: number, t: symbol) state\n.decl p(x: number) input\n.decl t(at: number) timer\n"
           ".phase one\n+s(x, t) :- e(x, t).\n+t(n + 5) :- e(_, _), now(n).\n.phase two\n");
    Machine& m = b.m;
    CHECK_THAT(std::string(m.back().error().message()), ContainsSubstring("no history is kept"));
    b.step(1, "e(1, \"a\").");
    m.set_history(3);
    CHECK_THAT(std::string(m.back().error().message()), ContainsSubstring("none was made since the history is kept"));
    for (int i = 2; i < 7; i++) b.step(i, std::format("e({}, \"b\"). p({}).", i, i));
    REQUIRE(m.history().size() == 3);
    CHECK(m.history()[0].time == 4);
    CHECK(m.history()[2].time == 6);
    CHECK(m.history()[2].given >= 2);
    CHECK(m.history()[2].bytes > 500);
    CHECK(m.history()[2].bytes < 20'000);
    // A rule that came since goes, and what was given for the step waits.
    CHECK(b.rule("s2(x) :- s(x, _).").contains("s2"));
    REQUIRE(m.back());
    CHECK(m.time() == 5);
    CHECK(b.rows("p") == Lines{"2", "3", "4", "5"});
    REQUIRE(m.take_back());
    CHECK(b.rows("s") == Lines{"1 a", "2 b", "3 b", "4 b", "5 b"});
    CHECK(m.wake() == 6);
    // Another future, that begins earlier than the first one went on.
    b.step(5, "e(9, \"c\").");
    CHECK(b.rows("s") == Lines{"1 a", "2 b", "3 b", "4 b", "5 b", "9 c"});
    REQUIRE(m.back());
    REQUIRE(m.back());
    REQUIRE(m.back());
    CHECK_THAT(std::string(m.back().error().message()), ContainsSubstring("too long ago"));
    REQUIRE(m.take_back());
    CHECK(b.rows("s") == Lines{"1 a", "2 b", "3 b"});
    // By bytes.
    m.set_history(100, 3 * 4'000);
    for (int i = 4; i < 40; i++) b.step(i, std::format("e({}, \"b\").", i));
    size_t bytes = 0;
    for (const auto& s: m.history()) bytes += s.bytes;
    CHECK(bytes <= 12'000);
    CHECK(m.history().size() >= 2);
    CHECK(m.circuit().history() == m.history().size());
    // A supposition with more steps than are kept takes none of the history, once it is dropped.
    m.set_history(3);
    const auto times = [&] {
        std::vector<int64_t> out;
        for (const auto& s: m.history()) out.push_back(s.time);
        return out;
    };
    REQUIRE(times() == std::vector<int64_t>{37, 38, 39});
    REQUIRE(m.suppose());
    CHECK(m.behind() == 0);
    for (int i = 40; i < 50; i++) b.step(i, std::format("e({}, \"b\").", i));
    CHECK(m.history().size() == 13);
    CHECK(m.behind() == 10);
    REQUIRE(m.drop());
    CHECK(times() == std::vector<int64_t>{37, 38, 39});
    CHECK(m.circuit().history() == 3);
    CHECK(m.behind() == 3);
    REQUIRE(m.back());
    CHECK(m.time() == 38);
    REQUIRE(m.forward());
    REQUIRE(m.suppose());
    for (int i = 40; i < 50; i++) b.step(i, std::format("e({}, \"b\").", i));
    REQUIRE(m.keep());
    CHECK(times() == std::vector<int64_t>{47, 48, 49});
    CHECK(m.circuit().history() == 3);
    m.set_history(0);
    CHECK(m.history().empty());
    CHECK(m.circuit().history() == 0);
}

TEST_CASE("symbols that only a history holds are not swept", "[machine][history]")
{
    Body b(".decl e(t: symbol) event\n.decl s(t: symbol) state\n.decl a(p: symbol) action\n.phase one\n+s(t) :- e(t).\na(p) :- sys_fired(p, _, _, _).\n");
    b.m.set_history(1000);
    const auto name = [](int step, int i) { return std::format("text {} of {}", i, step); };
    std::vector<Lines> was;
    for (int step = 0; step < 6; step++) {
        std::string facts, gone;
        for (int i = 0; i < 2000; i++) {
            facts += std::format("e(\"{}\"). ", name(step, i));
            if (step) facts += std::format("-s(\"{}\"). ", name(step - 1, i));
        }
        for (const auto& l: step ? b.rows("s") : Lines{}) gone += std::format("s(\"{}\"). ", l);
        std::string given;
        for (int i = 0; i < 2000; i++) given += std::format("e(\"{}\"). ", name(step, i));
        b.step(step, given, gone);
        was.push_back(b.rows("s"));
        REQUIRE(was.back().size() == 2000);
        CHECK(b.rows("sys_fired")[0].starts_with("one "));
    }
    for (int step = 5; step > 0; step--) {
        REQUIRE(b.m.back());
        REQUIRE(b.m.take_back());
        CHECK(b.rows("s") == was[size_t(step) - 1]);
        CHECK(b.rows("sys_fired")[0].starts_with("one "));
    }
}

TEST_CASE("what is supposed and dropped never was, and what differs is told (O1, O2, O3)", "[machine][history][suppose]")
{
    size_t supposed = 0, dropped = 0, kept = 0, differed = 0, nested = 0, went_back = 0, steps = 0;
    for (const uint64_t seed: seeds(200, {76335, 330655})) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        const auto first = story.made(), second = story.made();
        Machine &m = *first, &twin = *second;
        const size_t history = std::array{0, 0, 2, 1000}[dice(4)];
        m.set_history(history);
        if (dice(2)) m.set_limits({.levels = {}, .work = 1'000'000'000});
        std::string log = story.decls + std::format("history {}\n", history);
        const auto write = [&](const Given& g) {
            for (const auto& [r, w]: g.rules) log += (w > 0 ? "  + " : "  - ") + r + "\n";
            for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
            for (const auto& [n, text, w]: g.programs) log += std::format("  {}program {}: {}\n", w > 0 ? "+" : "-", n, text);
            for (const auto& [rel, levels, w]: g.budgets) log += std::format("  {}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
        };
        int64_t time = 0;
        const auto step = [&](Machine& of, int64_t at) {
            if (auto st = of.step(at); !st) FAIL(st.error().message());
        };
        const auto differences = [&](std::map<std::string, Lines> before) {
            const auto now = told(m, false);
            std::set<std::string> want, is;
            for (const auto& r: m.declared().rels) {
                if (r.demand || r.is == ee::RelKind::event || r.is == ee::RelKind::action || (r.name.starts_with("sys_") && r.name != "sys_over" && r.name != "sys_program" && r.name != "sys_budget") || r.name.starts_with("by ") || ee::is_dates(r.name) || r.name == "now") continue;
                for (const auto& row: now.at(r.name)) if (!std::ranges::contains(before[r.name], row)) want.insert("+" + r.name + " " + row);
                for (const auto& row: before[r.name]) if (!std::ranges::contains(now.at(r.name), row)) want.insert("-" + r.name + " " + row);
            }
            REQUIRE(m.differs({}, [&](size_t r, auto row, bool there) {
                std::string s = (there ? "+" : "-") + m.declared().rels[r].name + " ";
                for (size_t i = 0; i < row.size(); i++) {
                    s += (m.declared().rels[r].attrs[i].kind == ee::Kind::symbol ? std::string(m.symbols().text(row[i])) : std::to_string(flow::int_of_word(row[i]))) + " ";
                }
                is.insert(std::move(s));
            }));
            REQUIRE(is == want);
            differed += is.size();
        };
        const auto what_if = [&](this const auto& self, int depth) -> void {
            const auto before = told(m, false);
            const auto sizes = m.circuit().sizes();
            const int64_t began = time;
            log += "suppose\n";
            REQUIRE(m.suppose());
            supposed++;
            size_t made = 0;
            for (size_t i = dice(4); i-- > 0;) {
                const Given g = story.some(time, false);
                write(g);
                give(m, g);
                INFO(log);
                if (dice(5) == 0) differences(before);
                if (dice(5) == 0) {
                    log += "take_back\n";
                    REQUIRE(m.take_back());
                }
                if (dice(4) == 0 && depth < 2) {
                    nested++;
                    self(depth + 1);
                }
                if (dice(6) == 0 && made) {
                    log += "back\n";
                    if (auto st = m.back(); !st) FAIL(st.error().message());
                    time = *m.time();
                    made--;
                    went_back++;
                }
                time = std::max(time, g.time);
                log += std::format("step {}\n", time);
                step(m, time);
                made++;
                steps++;
                if (dice(2)) differences(before);
                (void)told(m, true);
            }
            INFO(log);
            differences(before);
            if (depth && dice(4) == 0) {
                log += "keep\n";
                REQUIRE(m.keep());
                kept++;
                return;
            }
            log += "drop\n";
            if (auto st = m.drop(); !st) FAIL(st.error().message());
            time = began;
            dropped++;
            same(told(m, false), before);
            const auto now = m.circuit().sizes();
            REQUIRE(now.tokens == sizes.tokens);
            REQUIRE(now.waiting == sizes.waiting);
            REQUIRE(now.facts == sizes.facts);
            REQUIRE(now.groups == sizes.groups);
        };
        for (int i = 0; i < 6; i++) {
            const Given g = story.some(time, i == 0);
            const bool early = dice(2);
            if (early) what_if(0);
            write(g);
            give(m, g);
            give(twin, g);
            if (dice(2)) what_if(0);                // what waits is of the supposition's first step too, and waits again after it
            time = g.time;
            log += std::format("step {}\n", time);
            INFO(log);
            step(m, time);
            step(twin, time);
            // The form of a question stays when what asked it is dropped. In a recursion it may take a level more, and a budget then cuts one of the two.
            if (story.decls.contains(" demand") && story.decls.contains(".budget") && m.circuit().finished() != twin.circuit().finished()) break;
            same(told(m, true), told(twin, true));
            REQUIRE(m.suppositions() == 0);
            REQUIRE(m.history().size() <= history);
        }
    }
    INFO(supposed << " supposed, " << dropped << " dropped, " << kept << " kept, " << nested << " in another, " << went_back << " steps back, " << steps
                  << " steps, " << differed << " rows that differ");
    CHECK(dropped > 1000);
    CHECK(kept > 30);
    CHECK(nested > 200);
    CHECK(went_back > 80);
    CHECK(differed > 3000);
}

TEST_CASE("a machine: what if, one in another, and what is said when nothing is supposed", "[machine][history][suppose]")
{
    Body b(ORDERS);
    Machine& m = b.m;
    const auto rel = [&](const char* name) { return size_t(m.declared().find_rel(name)); };
    const auto differs = [&](std::optional<size_t> of = {}) {
        Lines out;
        const auto st = m.differs(of, [&](size_t r, auto row, bool there) { out.push_back((there ? "+" : "-") + m.declared().rels[r].name + " " + b.text(r, row)); });
        return st ? out : Lines{std::string(st.error().message())};
    };
    const auto message = [](const Expected<void>& st) { return st ? std::string("done") : std::string(st.error().message()); };
    CHECK(message(m.drop()) == "nothing is supposed");
    CHECK(message(m.keep()) == "nothing is supposed");
    CHECK(differs() == Lines{"nothing is supposed"});

    b.step(0, "order(1, 50). order(2, 70).");
    CHECK(b.rows("open") == Lines{"1 50", "2 70"});
    // It waits, and is of the supposition's first step too.
    CHECK(b.rule("order(3, 90).") == "");
    REQUIRE(m.suppose());
    CHECK(m.suppositions() == 1);
    CHECK(differs().empty());
    CHECK_THAT(message(m.back()), ContainsSubstring("there is no step of the supposition to go back over"));
    b.step(10, "paid(1).");
    CHECK(b.actions() == Lines{"send: 1 closed", "send: 3 thanks"});
    CHECK(differs() == Lines{"-open 1 50", "+open 3 90", "+remind 70 3"});
    CHECK(differs(rel("open")) == Lines{"-open 1 50", "+open 3 90"});
    CHECK_THAT(differs(rel("paid")).at(0), ContainsSubstring("the rows of 'paid' are of one step"));
    CHECK_THAT(differs(1000).at(0), ContainsSubstring("there is no relation 1000"));

    // Another in it: a rule, and a step that is refused, which is refused alone.
    REQUIRE(m.suppose());
    CHECK(b.rule(".phase act\nsend(id, \"dear\") :- now(_), open(id, s), s > 80.") == "");
    b.step(20);
    CHECK(b.actions() == Lines{"send: 3 dear"});
    CHECK(differs().empty());
    m.set_limits({.levels = {}, .work = 1});
    CHECK(b.rule("paid(2). paid(3).") == "");
    CHECK_FALSE(m.step(30));
    m.set_limits({});
    b.step(30);
    CHECK(differs() == Lines{"-open 2 70", "-open 3 90"});
    REQUIRE(m.drop());
    CHECK(*m.time() == 10);
    CHECK(differs() == Lines{"-open 1 50", "+open 3 90", "+remind 70 3"});

    // What is kept is the outer one's.
    REQUIRE(m.suppose());
    b.step(12, "paid(2).");
    REQUIRE(m.keep());
    CHECK(m.suppositions() == 1);
    CHECK(differs() == Lines{"-open 1 50", "-open 2 70", "+open 3 90", "+remind 70 3"});
    REQUIRE(m.drop());

    CHECK(m.suppositions() == 0);
    CHECK(*m.time() == 0);
    CHECK(b.rows("open") == Lines{"1 50", "2 70"});
    CHECK(m.history().empty());
    b.step(5);
    CHECK(b.actions() == Lines{"send: 3 thanks"});
    CHECK(b.rows("open") == Lines{"1 50", "2 70", "3 90"});
}

TEST_CASE("steps gone back over are made again as they were (O4)", "[machine][history][forward]")
{
    size_t backs = 0, forwards = 0, supposed = 0, others = 0, refused = 0, waited = 0, cut = 0;
    for (const uint64_t seed: seeds(200, {301271})) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        const auto first = story.made();
        Machine& m = *first;
        m.set_history(1000);
        const bool limited = dice(3) == 0;
        const circuit::Limits enough{.levels = {}, .work = 1'000'000'000};
        if (limited) m.set_limits(enough);
        std::string log = story.decls;
        // After each step, and with what was given for the next one waiting.
        std::vector<std::pair<int64_t, std::map<std::string, Lines>>> made, waits;
        std::vector<size_t> histories;
        const auto give_some = [&](Machine& to, bool begins) {
            const Given g = story.some(to.time().value_or(0), begins);
            for (const auto& [r, w]: g.rules) log += (w > 0 ? "  + " : "  - ") + r + "\n";
            for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
            for (const auto& [n, text, w]: g.programs) log += std::format("  {}program {}: {}\n", w > 0 ? "+" : "-", n, text);
            for (const auto& [rel, levels, w]: g.budgets) log += std::format("  {}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
            give(to, g);
            return g.time;
        };
        // A step made again meets the forms of the questions that later steps brought. In a recursion with a budget they have their share of its levels, and
        // it may be cut where it was not.
        const auto elsewhere = [&](const std::map<std::string, Lines>& then) {
            const bool is = story.demand && log.contains("budget") && (then.at("the rest")[1] == "1") != m.waiting();
            cut += is;
            return is;
        };
        // On from where it is.
        const auto more = [&](size_t steps) {
            for (size_t i = 0; i < steps; i++) {
                const int64_t at = give_some(m, made.empty());
                waits.emplace_back(at, told(m, false));
                log += std::format("step {}\n", at);
                INFO(log);
                if (auto st = m.step(at); !st) FAIL(st.error().message());
                REQUIRE(m.ahead() == 0);
                made.emplace_back(at, told(m, false));
            }
            if (dice(2)) {
                give_some(m, false);
                waited++;
            }
            waits.emplace_back(0, told(m, false));
        };
        more(3 + dice(4));
        for (int round = 0, over = 0; round < 3 && !over; round++) {
            size_t at = made.size();                    // steps made: waits[at] is what there is
            for (size_t move = 0; move < 10 && !over; move++) {
                INFO(log << "at " << at << " of " << made.size());
                REQUIRE(m.ahead() == made.size() - at);
                if (at > 1 && (at == made.size() || dice(2))) {
                    log += "back\n";
                    if (auto st = m.back(); !st) FAIL(st.error().message());
                    backs++;
                    at--;
                }
                else if (at < made.size()) {
                    if (limited && dice(3) == 0) {
                        // Refused, it may be made with other limits.
                        m.set_limits({.levels = {}, .work = 0});
                        const bool one = bool(m.forward());
                        m.set_limits(enough);
                        refused += !one;
                        if (one) at++;
                    }
                    else {
                        log += "forward\n";
                        if (auto st = m.forward(); !st) FAIL(st.error().message());
                        at++;
                    }
                    forwards++;
                    if (elsewhere(waits[at].second)) {
                        over = 1;
                        break;
                    }
                }
                same(told(m, false), waits[at].second);
                if (dice(6) == 0) {
                    // What is supposed has steps of its own to come, and leaves those there are.
                    log += "suppose\n";
                    REQUIRE(m.suppose());
                    REQUIRE(m.ahead() == 0);
                    size_t steps = 0;
                    for (size_t i = dice(3); i-- > 0; steps++) {
                        const int64_t t = give_some(m, false);
                        log += std::format("step {}\n", t);
                        if (auto st = m.step(t); !st) FAIL(st.error().message());
                    }
                    if (steps) {
                        const auto now = told(m, false);
                        REQUIRE(m.back());
                        REQUIRE(m.forward());
                        same(told(m, false), now);
                    }
                    log += "drop\n";
                    if (auto st = m.drop(); !st) FAIL(st.error().message());
                    same(told(m, false), waits[at].second);
                    supposed++;
                }
            }
            if (over) break;
            // Another future, or the steps there were to the last, each handing out what it did.
            INFO(log << "at " << at << " of " << made.size());
            if (dice(2) && at < made.size()) {
                log += "other\n";
                made.resize(at);
                waits.resize(at);
                REQUIRE(m.take_back());
                if (at) same(told(m, false), made[at - 1].second);
                more(1 + dice(3));
                others++;
                continue;
            }
            while (at < made.size()) {
                log += "forward\n";
                if (auto st = m.forward(); !st) FAIL(st.error().message());
                forwards++;
                if (elsewhere(waits[++at].second)) {
                    over = 1;
                    break;
                }
                same(told(m, false), waits[at].second);
            }
            if (!over) REQUIRE_FALSE(m.forward());
        }
    }
    INFO(backs << " back, " << forwards << " forward, " << refused << " refused, " << supposed << " supposed, " << others << " other futures, " << waited << " waited, " << cut << " cut elsewhere");
    CHECK(cut <= 1 + forwards / 1000);
    CHECK(backs > 1000);
    CHECK(forwards > 1000);
    CHECK(refused > 50);
    CHECK(supposed > 300);
    CHECK(others > 100);
    CHECK(waited > 200);
}

TEST_CASE("a machine: a step made again, and what makes another future", "[machine][history][forward]")
{
    Body b(ORDERS);
    Machine& m = b.m;
    const auto message = [](const Expected<void>& st) { return st ? std::string("done") : std::string(st.error().message()); };
    const std::string none = "there is no step to make again: none was gone back over, or something else was given since";
    m.set_history(10);
    CHECK(message(m.forward()) == none);
    b.step(0, "order(1, 50).");
    b.step(10, "order(2, 70).");
    b.step(20, "paid(1).");
    CHECK(b.actions() == Lines{"send: 1 closed"});
    CHECK(b.rule("paid(2).") == "");                    // for the step after these
    REQUIRE(m.back());
    REQUIRE(m.back());
    CHECK(m.ahead() == 2);
    CHECK(*m.time() == 0);
    // Of the step that comes: why, and the relations as they were.
    CHECK(message(m.forward()) == "done");
    CHECK(*m.time() == 10);
    CHECK(b.actions() == Lines{"send: 2 thanks"});
    CHECK(b.rows("open") == Lines{"1 50", "2 70"});
    CHECK(message(m.forward()) == "done");
    CHECK(b.actions() == Lines{"send: 1 closed"});
    CHECK(m.ahead() == 0);
    CHECK(message(m.forward()) == none);
    b.step(30);
    CHECK(b.actions() == Lines{"send: 2 closed"});      // it waited again

    // With another rule it goes otherwise, and there is no way to what was.
    REQUIRE(m.back());
    REQUIRE(m.back());
    CHECK(m.ahead() == 2);
    CHECK(b.rule(".phase act\nsend(id, \"sorry\") :- -open(id, _).") == "");
    CHECK(m.ahead() == 0);
    CHECK(message(m.forward()) == none);
    b.step(20);
    CHECK(b.actions() == Lines{"send: 1 closed", "send: 1 sorry"});
    // Checking a rule gives nothing.
    REQUIRE(m.back());
    REQUIRE(m.check(read(".phase act\nsend(id, \"well\") :- -open(id, _).").rules[0], "t.dl"));
    CHECK(message(m.forward()) == "done");
    CHECK(b.actions() == Lines{"send: 1 closed", "send: 1 sorry"});
}

TEST_CASE("machines of a type are as those that stand alone (T1)", "[machine][typed]")
{
    size_t steps = 0, backs = 0, supposed = 0, stopped = 0, whys = 0, theirs = 0, gone = 0, declared = 0;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        std::string log = story.decls;
        // What was done, for another machine of the type to do in the end.
        std::vector<std::function<void(Machine&)>> done;
        size_t refused = 0;
        Machine alone;
        auto of = std::make_unique<Machine>();
        story.rules_of_all(alone);
        story.rules_of_all(*of);
        Given first = story.some(0, true);
        for (size_t i = 0; i < first.rules.size(); i++) {
            const auto rule = read(first.rules[i].first).rules[0];
            const bool in_type = i < 5;
            log += (in_type ? "  type " : "  + ") + first.rules[i].first + "\n";
            const bool a = bool(alone.add(rule, "t.dl"));
            if (in_type) REQUIRE(bool(of->add(rule, "t.dl")) == a);
            refused += !a;
            theirs += in_type && a;
        }
        const auto type = [&] {
            auto t = circuit::MachineType::make(std::move(of));
            if (!t) FAIL(t.error().message());
            return *t;
        }();
        Machine m(type), other(type);
        const auto both = [&](std::function<void(Machine&)> fn) {
            INFO(log);
            fn(alone);
            fn(m);
            done.push_back(std::move(fn));
        };
        // Both answer the same, an error too.
        const auto say = [&](const std::function<Expected<void>(Machine&)>& fn) {
            INFO(log);
            const auto a = fn(alone), b = fn(m);
            REQUIRE((a ? "done" : std::string(a.error().message())) == (b ? "done" : std::string(b.error().message())));
            done.push_back([fn](Machine& to) { (void)fn(to); });
            return bool(a);
        };
        const auto its_own = [first](Machine& to) {
            to.set_history(1000);
            for (size_t i = 5; i < first.rules.size(); i++) (void)to.add(read(first.rules[i].first).rules[0], "t.dl");
            Given facts = first;
            facts.rules.clear();
            give(to, facts);
        };
        alone.set_history(1000);
        its_own(m);
        give(alone, Given{0, {}, first.facts, first.programs, first.budgets});
        // Before the first step all that was given is taken back, and of the type's nothing is.
        {
            Machine fresh(type), back(type);
            its_own(back);
            REQUIRE(back.take_back());
            same_now(fresh, back, false, true);
        }
        say([](Machine& to) { return to.step(0); });
        size_t marks = 0;
        int relations = 0;
        for (int move = 0; move < 30; move++) {
            const size_t what = dice(12);
            if (what < 6) {
                const Given g = story.some(m.time().value_or(0), false);
                for (const auto& [r, w]: g.rules) log += (w > 0 ? "  + " : "  - ") + r + "\n";
                for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
                for (const auto& [n, text, w]: g.programs) log += std::format("  {}program {}: {}\n", w > 0 ? "+" : "-", n, text);
                for (const auto& [rel, levels, w]: g.budgets) log += std::format("  {}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
                both([g, &refused](Machine& to) { refused += give(to, g); });
                if (dice(6)) {
                    log += std::format("step {}\n", g.time);
                    steps += say([at = g.time](Machine& to) { return to.step(at); });
                }
            }
            else if (what < 7) {
                if (!m.time()) continue;                    // before the first step it is of all rules, and the type's are not the machine's to take back
                log += "take_back\n";
                say([](Machine& to) { return to.take_back(); });
            }
            else if (what < 8) {
                for (size_t n = 1 + dice(3); n-- > 0;) {
                    log += "back\n";
                    backs += say([](Machine& to) { return to.back(); });
                }
                if (dice(3) == 0) {
                    log += "forward\n";
                    say([](Machine& to) { return to.forward(); });
                }
            }
            else if (what < 9) {
                const size_t k = marks ? dice(3) : 0;
                log += k == 0 ? "suppose\n" : k == 1 ? "drop\n" : "keep\n";
                say([k](Machine& to) { return k == 0 ? to.suppose() : k == 1 ? to.drop() : to.keep(); });
                k == 0 ? marks++ : marks--;
                supposed += k == 0;
            }
            else if (what < 10 && relations < 4) {
                const std::string n = std::format("n{}", relations++);
                const std::string text = std::format(".decl {0}(x: number, y: number) {1}\n.phase one\n{0}(x, y) :- i(x, y), !{2}(y, x).\n", n,
                                                     dice(2) ? "demand" : "", dice(2) ? "i" : "s");
                log += text;
                say([text](Machine& to) -> Expected<void> {
                    const auto p = read(text);
                    LOGOS_TRY_VOID(to.declare(p));
                    LOGOS_TRY_VOID(to.add(p.rules[0], "n.dl"));
                    return {};
                });
                declared++;
            }
            else if (what < 11 && !marks && m.time()) {
                const size_t work = dice(size_t{1} << dice(11));
                const int64_t at = m.time().value_or(0) + 1;
                log += std::format("step {} within {}\n", at, work);
                both([work, at, &stopped](Machine& to) {
                    to.set_limits({.levels = {}, .work = work});
                    const auto st = to.step(at);
                    to.set_limits({});
                    stopped += !st;
                    REQUIRE((st ? to.back() : Expected<void>{}));
                    REQUIRE(to.take_back());
                });
            }
            else {
                const auto ns = m.numbers(0);
                if (ns.empty()) continue;
                const uint64_t n = ns[dice(ns.size())];
                log += std::format("  - {}\n", n);
                gone += say([n](Machine& to) { return to.remove(n); });
            }
            INFO(log);
            same_now(alone, m, !story.demand && !refused, refused);
            const auto texts = [](const Machine& of) {
                std::vector<std::string> out;
                for (const auto& n: of.notes()) out.push_back(n.text);
                std::ranges::sort(out);
                return out;
            };
            REQUIRE(texts(m) == texts(alone));
        }
        while (marks-- > 0) say([](Machine& to) { return to.drop(); });
        INFO(log);
        std::string refusal;
        const bool stepped = say([at = m.time().value_or(0), &refusal](Machine& to) {
            auto st = to.step(at);
            if (!st) refusal = std::string(st.error().message());
            return st;
        });
        INFO(refusal);
        REQUIRE(stepped);
        same_now(alone, m, !story.demand && !refused, refused);
        for (const std::string rel: {"d0", "d", "g", "h", "s", "a"}) {
            const int id = m.declared().find_rel(rel);
            if (id < 0 || m.declared().rels[size_t(id)].demand) continue;
            std::vector<std::vector<Word>> rows;
            m.rows(size_t(id), [&](auto row) { rows.emplace_back(row.begin(), row.end()); });
            for (const auto& row: rows) {
                const auto e = m.why(size_t(id), row);
                if (!e) FAIL(e.error().message());
                if (std::ranges::none_of(e->nodes, [](const auto& n) { return n.kind == circuit::Reason::aggregate; })) whys += explained(m, size_t(id), row);
            }
        }
        // The type is what it was: another machine that does the same is the same.
        its_own(other);
        for (const auto& fn: done) fn(other);
        same_now(alone, other, !story.demand && !refused, refused);
    }
    INFO(steps << " steps, " << backs << " back, " << supposed << " supposed, " << stopped << " limited, " << whys << " whys, " << theirs << " rules of types, " << gone
               << " removed, " << declared << " declared");
    CHECK(steps > 2000);
    CHECK(backs > 300);
    CHECK(supposed > 300);
    CHECK(stopped > 200);
    CHECK(whys > 100);
    CHECK(theirs > 1000);
    CHECK(gone > 300);
    CHECK(declared > 300);
}

TEST_CASE("a machine that begins with another's states dates them by its beginning", "[machine][begins][dated]")
{
    Body b(".decl s(x: number) state dated\n.decl e(x: number) event\n+s(x) :- e(x).\n");
    const Word one[] = {flow::word_of_int(1)}, two[] = {flow::word_of_int(2)};
    REQUIRE(b.m.change(size_t(b.m.declared().find_rel("s")), one, 1));
    REQUIRE(b.m.begin(7));
    CHECK(b.rows("dated s") == Lines{"1 7 world"});
    REQUIRE(b.m.change(size_t(b.m.declared().find_rel("e")), two, 1));
    b.step(8);
    b.step(9);
    CHECK(b.rows("dated s") == Lines{"1 7 world", "2 8 self"});
}

TEST_CASE("a wish that somebody takes back before the step, and gives again", "[machine][dated]")
{
    Body b(".decl s(x: number) state dated\n.decl e(x: number) event\n+s(x) :- e(x).\n");
    const Word two[] = {flow::word_of_int(2)};
    const auto s = size_t(b.m.declared().find_rel("s"));
    b.step(1, "e(2).");
    CHECK(b.m.waiting());
    REQUIRE(b.m.change(s, two, -1));
    CHECK_FALSE(b.m.waiting());
    REQUIRE(b.m.change(s, two, 1));
    CHECK(b.m.waiting());
    b.step(3);
    CHECK(b.rows("dated s") == Lines{"2 1 self"});
    CHECK(std::string(b.m.change(size_t(b.m.declared().find_rel("dated s")), std::array{two[0], two[0], two[0]}, 1).error().message()) ==
          "'dated s' has no rows from outside");
    // Taken back for good; the next that comes is another one.
    REQUIRE(b.m.change(s, two, -1));
    b.step(4, "e(2).");
    REQUIRE(b.m.change(s, two, -1));
    b.step(5);
    CHECK(b.rows("dated s").empty());
    REQUIRE(b.m.change(s, two, 1));
    b.step(6);
    CHECK(b.rows("dated s") == Lines{"2 6 world"});
}

TEST_CASE("a machine that begins with another's states goes on as that one", "[machine][begins]")
{
    size_t begun = 0, had = 0, steps = 0, orders = 0, more = 0;
    for (const uint64_t seed: seeds(440)) {
        INFO("seed " << seed);
        Story story(seed);
        story.undate();
        Dice& dice = story.dice;
        Machine was;
        REQUIRE(was.declare(read(story.decls)));
        story.texts_of_rules(was);
        std::string log = story.decls;
        std::vector<ee::Rule> rules;
        Given inputs;
        int64_t time = 0;
        // What the phases did is no state, and a rule that asks for it is told nothing of the machine before.
        const auto some = [&](bool first) {
            Given g = story.some(time, first);
            std::erase_if(g.rules, [&](const auto& r) { return !first || r.first.contains("sys_"); });
            story.no_wishes_of_budgets(g);
            for (const auto& [text, w]: g.rules) log += "  + " + text + "\n";
            for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
            for (const auto& [n, text, w]: g.programs) log += std::format("  {}program {}: {}\n", w > 0 ? "+" : "-", n, text);
            for (const auto& [rel, levels, w]: g.budgets) log += std::format("  {}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
            return g;
        };
        const auto step = [&](Machine& m, int64_t at) {
            if (auto st = m.step(at); !st) FAIL(st.error().message());
        };
        for (int i = 0; i < 4; i++) {
            const Given g = some(i == 0);
            for (const auto& [text, w]: g.rules) rules.push_back(read(text).rules[0]);
            for (const auto& f: g.facts) {
                if (std::get<0>(f) == "i") inputs.facts.push_back(f);
            }
            give(was, g);
            time = g.time;
            log += std::format("step {}\n", time);
            step(was, time);
        }
        // A step with nothing given: `-d` of a derived one is true a step after its rows were there, and that is no state either.
        for (int i = 0; i < 20 && (i == 0 || was.waiting()); i++) step(was, time);
        if (was.waiting()) continue;
        // Rules that it has and the former one had not: what they wish of the states is done, as of rules that come to a machine.
        // Not beside texts, which come to it after all of them.
        for (size_t i = story.programmed ? 0 : dice(4); i-- > 0;) {
            const std::string text = story.rule();
            const auto rule = read(text).rules[0];
            const int to = was.declared().find_rel(rule.head.rel);
            if (text.contains("sys_") || !rule.head.change || to < 0 || was.declared().rels[size_t(to)].is != ee::RelKind::state) continue;
            if (!was.add(rule, "t.dl")) continue;
            log += "  + " + text + "\n";
            rules.push_back(rule);
            more++;
        }
        std::unique_ptr<Machine> is;
        const auto fill = [&](Machine& m) {
            REQUIRE(m.declare(read(story.decls)));
            for (const auto& r: rules) (void)m.add(r, "t.dl");
            story.texts_of_rules(m);
        };
        if (dice(2)) {
            auto of = std::make_unique<Machine>();
            fill(*of);
            auto t = circuit::MachineType::make(std::move(of));
            if (!t) FAIL(t.error().message());
            is = std::make_unique<Machine>(*t);
        }
        else {
            is = std::make_unique<Machine>();
            fill(*is);
        }
        give(*is, inputs);
        for (size_t r = 0; r < was.declared().rels.size(); r++) {
            const auto& of = was.declared().rels[r];
            if (of.is != ee::RelKind::state && of.is != ee::RelKind::timer) continue;
            was.rows(r, [&](auto row) {
                REQUIRE(is->change(size_t(is->declared().find_rel(of.name)), in_words_of(*is, was, of, row), 1));
                had++;
            });
        }
        time += int64_t(dice(2));
        log += std::format("begin {}\n", time);
        INFO(log);
        step(was, time);
        if (auto st = is->begin(time); !st) FAIL(st.error().message());
        CHECK_FALSE(is->begin(time));
        const auto same_as = [&] {
            const auto what = [](Machine& m) {
                auto all = told(m, true);
                std::erase_if(all, [](const auto& x) { return (x.first.starts_with("sys_") && x.first != "sys_program" && x.first != "sys_budget") || x.first == "dated sys_program" || x.first == "dated sys_budget" || (x.first.starts_with("of_") && x.second.empty()); });
                all["the rest"].resize(3);              // how many rules came, with those of texts that have gone, is no state
                return all;
            };
            same(what(*is), what(was));
        };
        same_as();
        begun++;
        for (int i = 0; i < 5; i++) {
            const Given g = some(false);
            time = g.time;
            log += std::format("step {}\n", time);
            INFO(log);
            for (Machine* const m: {&was, is.get()}) {
                give(*m, g);
                step(*m, time);
            }
            same_as();
            steps++;
            is->actions([&](size_t, auto) { orders++; });
        }
    }
    INFO(begun << " begun with " << had << " rows, " << steps << " steps after it, " << orders << " actions, " << more << " rules more");
    CHECK(more > 100);
    CHECK(begun > 200);
    CHECK(had > 500);
    CHECK(orders > 100);
}

TEST_CASE("a type of machines: what is refused", "[machine][typed]")
{
    const auto p = read(".decl e(x: number) event\n.decl s(x: number) state\n.decl d(x: number)\n+s(x) :- e(x).\nd(x) :- s(x), x > 1.\n");
    const auto refused = [&](const std::function<void(Machine&)>& does) {
        auto m = std::make_unique<Machine>();
        REQUIRE(m->declare(p));
        for (const auto& r: p.rules) REQUIRE(m->add(r, "t.dl"));
        does(*m);
        const auto t = circuit::MachineType::make(std::move(m));
        return t ? "taken" : std::string(t.error().message());
    };
    const auto fact = [](Machine& m) { REQUIRE(m.add(read(".decl e(x: number) event\ne(1).").rules[0], "t.dl")); };
    CHECK(refused([](Machine&) {}) == "taken");
    CHECK(refused([](Machine& m) { REQUIRE(m.step(0)); }) == "a type is made of a machine that has made no step");
    CHECK(refused(fact) == "a type has rules, and no rows from outside: they are for its machines");
    CHECK(refused([](Machine& m) { REQUIRE(m.suppose()); }) == "a type is made of a machine that has made no step");
    const auto type = type_of(p);
    auto of = std::make_unique<Machine>(type);
    const auto twice = circuit::MachineType::make(std::move(of));
    REQUIRE_FALSE(twice);
    CHECK(twice.error().message() == "a type is made of a machine that is of none itself");
}

// docs/deem-sides-design.md, 2 and 5: one machine with a budget, one without, the same facts and rules. What the first does is what the second does too,
// and what it holds for possible takes in all that the second does (B4, B5).
TEST_CASE("a machine: a cut recursion, what is certain and what may be (B4, B5)", "[machine][sides]")
{
    const auto one_of = [](std::mt19937_64& rng, std::initializer_list<const char*> of) { return std::string(std::data(of)[rng() % of.size()]); };
    size_t cut = 0, withheld = 0, told_while_cut = 0, gaps = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        const std::string decls = ".decl e(x: number, y: number) state\n.decl m(x: number) state\n.decl q(x: number, y: number) event\n"
                                  ".decl p(x: number, y: number)\n.decl o(x: number, y: number)\n.decl a(x: number, y: number)\n.decl b(x: number, y: number)\n"
                                  ".decl n(x: number, c: number)\n.decl act(what: symbol, x: number, y: number) action\n.phase one\n.phase two\n";
        const std::string budget = std::format(".budget p {}\n", 1 + rng() % 2) + (rng() % 2 ? ".budget o 1\n" : "");
        // The recursion, alone or with another, linear or not, and what stands on it, in one phase or in two.
        std::vector<std::string> rules{"p(x, y) :- e(x, y)."};
        rules.push_back("p(x, z) :- " + one_of(rng, {"p(x, y), e(y, z).", "e(x, y), p(y, z).", "p(x, y), p(y, z).", "o(x, y), e(y, z).", "p(x, y), e(y, z), !m(z)."}));
        rules.push_back("o(x, y) :- " + one_of(rng, {"p(x, y), m(x).", "p(y, x).", "p(x, y), x != 2."}));
        if (rng() % 2) rules.push_back("o(x, z) :- o(x, y), e(z, y).");
        rules.push_back("a(x, y) :- " + one_of(rng, {"m(x), m(y), !p(x, y).", "p(x, y), !o(x, y).", "p(x, y), m(y)."}));
        rules.push_back("b(x, y) :- " + one_of(rng, {"a(x, y), p(y, _).", "m(x), m(y), !a(x, y).", "o(x, y), a(y, x)."}));
        rules.push_back("n(x, c) :- m(x), c = count : { " + one_of(rng, {"p(x, _) }.", "b(_, x) }.", "o(x, z), p(z, _) }."}));
        const std::string acts = one_of(rng, {".phase one\n", ".phase two\n"});
        std::vector<std::string> asks;
        for (const std::string r: {"p", "o", "a", "b", "n"}) {
            asks.push_back(std::format("act(\"{0}\", x, y) :- q(x, y), {0}(x, y).", r));
            asks.push_back(std::format("act(\"no {0}\", x, y) :- q(x, y), !{0}(x, y).", r));
            asks.push_back(std::format("act(\"may {0}\", x, y) :- q(x, y), may {0}(x, y).", r));
            asks.push_back(std::format("act(\"gap {0}\", x, y) :- q(x, y), gap {0}(x, y).", r));
        }
        asks.push_back("act(\"both\", x, y) :- q(x, y), p(x, y), !b(y, x).");
        asks.push_back("act(\"may both\", x, y) :- q(x, y), may p(x, y), may o(y, x).");
        asks.push_back("act(\"full may both\", x, y) :- q(x, y), p(x, y), o(y, x).");
        asks.push_back("act(\"count\", x, c) :- q(x, _), c = count : { p(x, _) }.");
        std::ranges::shuffle(asks, rng);
        std::string text = ".phase one\n";
        for (const auto& r: rules) text += r + "\n";
        text += acts;
        for (const auto& r: asks) text += r + "\n";
        INFO(budget << text);
        Body few(decls + budget + text), all(decls + text);
        std::set<std::string> there;
        std::string every;                      // each pair is asked about
        for (int x = 0; x < 6; x++) {
            for (int y = 0; y < 6; y++) every += std::format("q({}, {}). ", x, y);
        }
        for (int step = 0; step < 24; step++) {
            std::string more, gone;
            // Bursts, with steps between in which the recursion goes on.
            for (uint64_t i = step % 6 == 0 ? 5 : rng() % 3 == 0 ? 1 : 0; i > 0; i--) {
                const std::string f = rng() % 4 ? std::format("e({}, {}). ", rng() % 6, rng() % 6) : std::format("m({}). ", rng() % 6);
                if (step >= 6 && !there.empty() && rng() % 2) {
                    const auto it = std::next(there.begin(), long(rng() % there.size()));
                    gone += *it;
                    there.erase(it);
                }
                else if (!there.contains(f) && !gone.contains(f) && !more.contains(f)) {
                    more += f;
                    there.insert(f);
                }
            }
            INFO("step " << step << ": + " << more << " - " << gone);
            few.step(step, more + every, gone);
            all.step(step, more + every, gone);
            const auto of = [](Body& b) {
                std::map<std::string, std::set<std::string>> out;
                for (const auto& l: b.actions()) {
                    const std::string s = l.substr(5);          // "act: "
                    const size_t at = s.find_first_of("0123456789");
                    out[s.substr(0, at - 1)].insert(s.substr(at));
                }
                return out;
            };
            auto got = of(few), want = of(all);
            const bool finished = few.m.circuit().finished();
            cut += !finished;
            for (const std::string r: {"p", "o", "a", "b", "n"}) {
                INFO(r);
                CHECK(std::ranges::includes(want[r], got[r]));
                CHECK(std::ranges::includes(want["no " + r], got["no " + r]));
                CHECK(std::ranges::includes(got["may " + r], want[r]));
                CHECK(std::ranges::includes(got["may " + r], got[r]));
                // `gap` is what `may` has more, and nothing is certain that is said to be not so.
                std::set<std::string> gap;
                std::ranges::set_difference(got["may " + r], got[r], std::inserter(gap, gap.end()));
                CHECK(got["gap " + r] == gap);
                for (const auto& x: got["no " + r]) CHECK_FALSE(got["may " + r].contains(x));
                CHECK(want["gap " + r].empty());
                CHECK(want["may " + r] == want[r]);
                gaps += gap.size();
                withheld += want[r].size() - got[r].size();
                told_while_cut += finished ? 0 : got[r].size() + got["no " + r].size();
            }
            CHECK(std::ranges::includes(want["both"], got["both"]));
            CHECK(std::ranges::includes(want["count"], got["count"]));
            CHECK(std::ranges::includes(got["may both"], want["full may both"]));
            if (finished) {
                for (const auto& [what, rows]: want) {
                    INFO(what);
                    CHECK(got[what] == rows);
                }
            }
        }
    }
    INFO(cut << " steps with a cut, " << withheld << " held back, " << told_while_cut << " told, " << gaps << " in the gap");
    CHECK((seeds(150).size() < 150 || (cut > 500 && withheld > 1000 && told_while_cut > 1000 && gaps > 1000)));
}

// docs/deem-sides-design.md, 3 and 5, B1 and B10: whatever way the open facts turn out, what the rules without open states derive lies between `must` and
// `may`. The machine's rules come and go; it is the same as one that has them all from the start.
TEST_CASE("a machine: open states, what is certain and what may be (B1, B10)", "[machine][sides][open]")
{
    constexpr int N = 3;
    const auto one_of = [](std::mt19937_64& rng, std::initializer_list<const char*> of) { return std::string(std::data(of)[rng() % of.size()]); };
    size_t ways = 0, open_rows = 0, certain = 0, taken = 0, cuts = 0;
    for (const uint64_t seed: seeds(120)) {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        // `o` and `u` are open, within `bo` and `bu`; `c` is not.
        const auto decls = [](const char* open) {
            std::string s = ".decl n(x: number) state\n.decl c(x: number) state\n.decl bo(x: number) state\n.decl bu(x: number) state\n.decl e(x: number, y: number) state\n";
            for (const char* o: {"o", "u"}) s += std::format(".decl {0}(x: number) state{1}\n.decl yes_{0}(x: number) event\n.decl no_{0}(x: number) event\n.decl back_{0}(x: number) event\n", o, open);
            for (int i = 0; i < 4; i++) s += std::format(".decl p{}(x: number)\n", i);
            return s + ".decl k(x: number) demand\n.decl q(x: number) event\n.decl act(what: symbol, x: number) action\n.phase hear\n.phase think\n.phase do\n";
        };
        // A rule of p<i> asks for others below it, for itself or one beside it only by what it has.
        const auto rule_of = [&](int i) {
            if (rng() % 8 == 0) return std::format("p{}(x) :- bu(x), k(x).", i);
            std::string s = std::format("p{}(x) :- n(x)", i);
            for (uint64_t k = 1 + rng() % 2; k > 0; k--) {
                switch (rng() % 6) {
                    case 0: s += one_of(rng, {", o(x)", ", !o(x)", ", u(x)", ", !u(x)"}); break;
                    case 1: s += one_of(rng, {", c(x)", ", !c(x)"}); break;
                    case 2: s += std::format(", e(x, y{0}), p{1}(y{0})", k, rng() % uint64_t(i + 1)); break;
                    case 3: s += one_of(rng, {", e(x, y), o(y)", ", e(y, x), u(y), !o(y)"}); break;
                    default: s += i ? std::format(", {}p{}(x)", rng() % 2 ? "!" : "", rng() % uint64_t(i)) : ", o(x)";
                }
            }
            return s + ".";
        };
        std::string acts = ".phase do\n";
        for (const std::string r: {"p0", "p1", "p2", "p3", "o", "u"}) {
            acts += std::format("act(\"{0}\", x) :- q(x), {0}(x).\nact(\"no {0}\", x) :- q(x), !{0}(x).\nact(\"count {0}\", y) :- q(0), y = count : {0}(_).\n"
                                "act(\"least {0}\", y) :- q(0), y = min x : {{ {0}(x), n(x) }}.\n", r);
        }
        std::string asks;
        for (const std::string r: {"p0", "p1", "p2", "p3", "o", "u"}) {
            asks += std::format("act(\"may {0}\", x) :- q(x), may {0}(x).\nact(\"gap {0}\", x) :- q(x), gap {0}(x).\n", r);
        }
        const std::string bounds = ".phase hear\nmay o(x) :- n(x), bo(x).\nmay u(x) :- bu(x).\n";
        std::string hears;
        for (const char* o: {"o", "u"}) hears += std::format("+{0}(x) :- yes_{0}(x).\n+!{0}(x) :- no_{0}(x).\n-{0}(x) :- back_{0}(x).\n", o);
        std::vector<std::string> rules;
        for (int i = 0; i < 4; i++) {
            for (uint64_t k = 1 + rng() % 2; k > 0; k--) rules.push_back(rule_of(i));
        }
        const auto thinks = [&] {
            std::string s = ".phase think\nk(x) :- n(x), e(x, _).\n";
            for (const auto& r: rules) s += r + "\n";
            return s;
        };
        const std::string phases = ".phase hear\n.phase think\n.phase do\n";
        Body b(decls(" open") + bounds + hears + acts + asks + thinks());
        // One whose recursions are cut after a level.
        const std::string budgets = ".budget p0 1\n.budget p1 1\n.budget p2 1\n.budget p3 1\n";
        Body cut(decls(" open") + budgets + bounds + hears + acts + asks + thinks());
        // Rows by a pattern of numbers.
        const auto numbers = [](const Lines& of) {
            std::set<int> s;
            for (const auto& l: of) s.insert(std::stoi(l));
            return s;
        };
        const auto gap_of = [&](Body& of, const std::string& rel) {
            const auto r = size_t(of.m.declared().find_rel(rel));
            std::set<int> s;
            of.m.gap(r, [&](auto row) { s.insert(int(flow::int_of_word(row[0]))); });
            return s;
        };
        std::set<std::string> there;
        std::map<std::string, std::map<int, bool>> known{{"o", {}}, {"u", {}}};
        for (int step = 0; step < 10; step++) {
            // Rules come and go.
            if (step && rng() % 2) {
                if (rules.size() > 2 && rng() % 2) {
                    const auto at = rules.begin() + long(rng() % rules.size());
                    INFO("goes: " << *at);
                    CHECK(b.rule(phases + ".phase think\n" + *at, -1) == "");
                    CHECK(cut.rule(phases + ".phase think\n" + *at, -1) == "");
                    rules.erase(at);
                }
                else {
                    rules.push_back(rule_of(int(rng() % 4)));
                    INFO("comes: " << rules.back());
                    CHECK(b.rule(phases + ".phase think\n" + rules.back()) == "");
                    CHECK(cut.rule(phases + ".phase think\n" + rules.back()) == "");
                }
                taken++;
            }
            std::string more, gone, events;
            for (int k = step ? int(rng() % 4) : 12; k > 0; k--) {
                const auto x = int(rng() % N);
                const std::string f = one_of(rng, {"n", "c", "bo", "bu", "n", "bo"}) + std::format("({}). ", x), e = std::format("e({}, {}). ", x, rng() % N);
                const std::string& g = rng() % 3 ? f : e;
                if (there.contains(g) && step && !gone.contains(g) && !more.contains(g)) gone += g, there.erase(g);
                else if (!there.contains(g) && !gone.contains(g)) more += g, there.insert(g);
            }
            for (const char* const o: {"o", "u"}) {
                for (int x = 0; x < N; x++) {
                    switch (rng() % 8) {
                        case 0: events += std::format("yes_{}({}). ", o, x); known[o][x] = true; break;
                        case 1: events += std::format("no_{}({}). ", o, x); known[o][x] = false; break;
                        case 2: events += std::format("back_{}({}). ", o, x); known[o].erase(x); break;
                        case 3: more += std::format("{}{}({}). ", rng() % 2 ? "" : "!", o, x); known[o][x] = !more.ends_with(std::format("!{}({}). ", o, x)); break;
                        case 4:
                            if (known[o].contains(x)) gone += std::format("{}({}). ", o, x), known[o].erase(x);
                            break;
                        default: break;
                    }
                }
            }
            std::string text = thinks();
            INFO(text << "step " << step << ": + " << more << events << " - " << gone);
            std::string every;
            for (int x = 0; x < N; x++) every += std::format("q({}). ", x);
            b.step(step, more + events + every, gone);

            // The same from the start.
            std::string facts;
            for (const auto& f: there) facts += f;
            std::string is;
            for (const auto& [o, rows]: known) {
                for (const auto& [x, on]: rows) is += std::format("{}{}({}). ", on ? "" : "!", o, x);
            }
            Body fresh(decls(" open") + bounds + hears + acts + asks + text);
            fresh.step(step, facts + is + every);
            CHECK(fresh.actions() == b.actions());

            // What acts although something was cut is what acts without that, and what may be is more.
            cut.step(step, more + events + every, gone);
            const Lines all = b.actions(), some = cut.actions();
            const auto within = [](const Lines& a, const Lines& in, const char* what) {
                for (const auto& l: a) {
                    INFO(what << " " << l);
                    if (*what ? l.starts_with(what) : !l.starts_with("act: may ") && !l.starts_with("act: gap ")) CHECK(std::ranges::binary_search(in, l));
                }
            };
            within(some, all, "");
            within(all, some, "act: may ");
            for (const auto& l: some) {
                const bool maybe = l.starts_with("act: may ");
                if (!maybe && !l.starts_with("act: gap ")) continue;
                // In the gap is what may be and is not certain.
                const std::string of = l.substr(9);
                const bool is = std::ranges::binary_search(some, "act: " + of);
                CHECK((maybe ? is != std::ranges::binary_search(some, "act: gap " + of) : !is && std::ranges::binary_search(some, "act: may " + of)));
            }
            if (cut.m.waiting()) cuts++;
            else CHECK(some == all);

            std::map<std::string, std::set<int>> must, may;
            for (const std::string r: {"p0", "p1", "p2", "p3", "o", "u"}) {
                INFO(r);
                must[r] = numbers(b.rows(r));
                const auto gap = gap_of(b, r);
                CHECK(gap == gap_of(fresh, r));
                CHECK(b.rows(r) == fresh.rows(r));
                may[r] = must[r];
                for (const int x: gap) CHECK(may[r].insert(x).second);
                open_rows += gap.size();
                certain += must[r].size();
            }
            std::map<std::string, std::set<int>> did;
            for (const auto& l: b.actions()) did[l.substr(5, l.find_last_of(' ') - 5)].insert(std::stoi(l.substr(l.find_last_of(' '))));
            for (const auto& [r, rows]: must) {
                INFO(r);
                std::set<int> asked, between;
                for (const int x: rows) asked.insert(x);
                CHECK(did[r] == asked);
                CHECK(did["may " + r] == may[r]);
                std::ranges::set_difference(may[r], must[r], std::inserter(between, between.end()));
                CHECK(did["gap " + r] == between);
                CHECK(did["count " + r].size() == between.empty());
            }

            // Every way that what is not known can turn out.
            std::vector<std::pair<std::string, int>> unknown;
            for (const char* o: {"o", "u"}) {
                for (const int x: may[o]) {
                    if (!must[o].contains(x)) unknown.emplace_back(o, x);
                }
            }
            for (uint32_t way = 0; way < 1u << unknown.size(); way++) {
                // All of a few, and some of many.
                if (unknown.size() > 3 && rng() % (1u << (unknown.size() - 3))) continue;
                ways++;
                std::string so;
                for (const char* o: {"o", "u"}) {
                    for (const int x: must[o]) so += std::format("{}({}). ", o, x);
                }
                for (size_t k = 0; k < unknown.size(); k++) {
                    if (way >> k & 1) so += std::format("{}({}). ", unknown[k].first, unknown[k].second);
                }
                INFO("if " << so);
                Body plain(decls("") + acts + text);
                plain.step(step, facts + so + every);
                for (const std::string r: {"p0", "p1", "p2", "p3"}) {
                    INFO(r);
                    const auto rows = numbers(plain.rows(r));
                    CHECK(std::ranges::includes(rows, must[r]));
                    CHECK(std::ranges::includes(may[r], rows));
                }
                const Lines done = plain.actions();
                for (const auto& l: b.actions()) {
                    if (!l.starts_with("act: may ") && !l.starts_with("act: gap ")) CHECK(std::ranges::binary_search(done, l));
                }
            }
        }
    }
    INFO(ways << " ways, " << open_rows << " rows that may be, " << certain << " certain, " << taken << " changes of rules, " << cuts << " steps cut");
    CHECK((seeds(120).size() < 120 || (ways > 2000 && open_rows > 1500 && certain > 3000 && taken > 300 && cuts > 100)));
}

// docs/deem-sides-design.md, 3: a second side follows from the rules that are there, and is not there without them.
TEST_CASE("a machine: a second side comes and goes with the rules that rest on an open state", "[machine][sides][open]")
{
    const std::string text = ".decl s(x: number) state\n.decl o(x: number) state open\n.decl q(x: number) event\n"
                             ".decl a(x: number)\n.decl b(x: number)\n.decl c(x: number)\n.decl z(x: number)\n.decl n(k: number) action\n.decl act(r: symbol, x: number) action\n"
                             "may o(x) :- s(x).\na(x) :- s(x).\nb(x) :- a(x), x > 0.\nc(x) :- b(x).\na(x) :- c(x), x > 5.\nz(x) :- s(x), may o(x).\n"
                             "act(\"b\", x) :- q(x), b(x).\nact(\"not b\", x) :- q(x), !b(x).\nact(\"gap b\", x) :- q(x), gap b(x).\n";
    Body b(text);
    Machine& m = b.m;
    const auto rel = [&](const char* r) { return size_t(m.declared().find_rel(r)); };
    const auto sides = [&] {
        std::string s;
        for (const char* r: {"s", "o", "a", "b", "c", "z"}) s += m.has_sides(rel(r)) ? r : "";
        return s;
    };
    const auto of_circuit = [&] {
        const auto n = m.circuit().sizes();
        return std::vector<uint64_t>{n.edges, n.tokens};
    };
    b.step(1, "s(1). s(2). s(3). o(1). !o(2).");
    // What asks for the possible by `may` is certain itself: that it is possible.
    CHECK(sides() == "o");
    CHECK(b.rows("z") == Lines{"1", "3"});
    const auto before = of_circuit();
    CHECK(b.rule("a(x) :- o(x), s(x), !s(x + 1).") == "");
    // `a`, `b` and `c` are a circle, and all rest on `o` by this one rule.
    CHECK(sides() == "oabc");
    CHECK(b.rule("a(x) :- o(x), s(x), !s(x + 1).", -1) == "");
    b.step(2);
    CHECK(sides() == "o");
    CHECK(of_circuit() == before);
    // Read both ways in one rule, in whichever order.
    for (const char* rule: {"a(x) :- o(x), may o(x).", "a(x) :- may o(x), o(x)."}) {
        CHECK(b.rule(rule) == "");
        CHECK(sides() == "oabc");
        CHECK(b.rule(rule, -1) == "");
        CHECK(sides() == "o");
    }
    // Another way to it stays when one goes.
    CHECK(b.rule("a(x) :- o(x), x > 1.\nb(x) :- o(x), x > 2.") == "");
    CHECK(b.rule("a(x) :- o(x), x > 1.", -1) == "");
    CHECK(sides() == "oabc");
    CHECK(b.rule("a(x) :- s(x).\nb(x) :- a(x), x > 0.", -1) == "");
    b.step(3, "q(1). q(2). q(3). q(4).");
    CHECK(b.actions() == Lines{"act: gap b 3", "act: not b 1", "act: not b 2", "act: not b 4"});
    CHECK(b.rule("b(x) :- o(x), x > 2.", -1) == "");
    CHECK(sides() == "o");
    // A rule that is refused leaves nothing: here the circuit refuses it, once its relations have two sides.
    CHECK(b.rule("a(x) :- s(x).\nb(x) :- a(x), x > 0.") == "");
    b.step(4);
    CHECK(of_circuit() == before);
    CHECK_THAT(b.rule("a(x) :- o(x), s(x), !c(x)."), ContainsSubstring("circle through a negation"));
    CHECK(sides() == "o");
    b.step(5, "q(1). q(2).");
    CHECK(b.actions() == Lines{"act: b 1", "act: b 2"});
    b.step(6);
    CHECK(of_circuit() == before);
}

// The later word takes the place of the earlier, whoever says it; both in one phase are a conflict; a fact taken back leaves what was.
TEST_CASE("a machine: what is said of an open state", "[machine][sides][open]")
{
    Body b(".decl o(x: number) state open\n.decl in(x: number) event\n.decl not_in(x: number) event\n.decl out(x: number) event\n"
           ".decl came(x: number) action\n.decl denied(x: number) action\n.decl left(x: number) action\n.decl sure(x: number) action\n"
           ".phase one\nmay o(x) :- in(x).\n+o(x) :- in(x).\n+!o(x) :- not_in(x).\n-o(x) :- out(x).\n"
           ".phase two\n+!o(x) :- in(x), x > 10.\n.phase three\ncame(x) :- +o(x).\ndenied(x) :- +!o(x).\nleft(x) :- -o(x).\nsure(x) :- in(x), o(x).\n");
    Machine& m = b.m;
    const auto o = size_t(m.declared().find_rel("o"));
    const auto gap = [&] {
        Lines s;
        m.gap(o, [&](auto row) { s.push_back(std::to_string(flow::int_of_word(row[0]))); });
        return s;
    };
    b.step(1, "in(1).");
    CHECK(b.actions() == Lines{"came: 1", "sure: 1"});
    CHECK(gap().empty());
    b.step(2, "not_in(1).");
    CHECK(b.actions() == Lines{"denied: 1", "left: 1"});
    CHECK(b.rows("not o") == Lines{"1"});
    CHECK(b.rows("o").empty());
    b.step(3, "out(1).");
    CHECK(b.rows("not o").empty());
    b.step(4, "in(1). not_in(1).");
    CHECK(b.actions() == Lines{"came: 1", "denied: 1"});
    CHECK(m.both_ways(o, std::vector<Word>{flow::word_of_int(1)}));
    CHECK(gap() == Lines{"1"});
    // A later phase has the last word.
    b.step(5, "in(11).");
    CHECK(b.actions() == Lines{"denied: 11"});
    CHECK(b.rows("not o") == Lines{"1", "11"});
    // By facts.
    b.step(6, "o(1). o(11). !o(2).");
    CHECK(b.actions() == Lines{"came: 11", "denied: 2"});
    CHECK(b.rows("o") == Lines{"1", "11"});
    CHECK(b.rows("not o") == Lines{"2"});
    CHECK(gap().empty());
}

// A step that is refused gives back what was said, of both sides.
TEST_CASE("a machine: what was said of an open state is taken back", "[machine][sides][open]")
{
    Body b(".decl o(x: number) state open\n.decl act(x: number) action\nact(x) :- +o(x).\n");
    Machine& m = b.m;
    m.set_limits({});
    m.set_history(4);
    b.step(1, "!o(1). o(2).");
    REQUIRE(m.suppose());
    CHECK(b.rule("o(1). !o(2).") == "");
    CHECK(b.rows("o") == Lines{"1"});
    CHECK(b.rows("not o") == Lines{"2"});
    REQUIRE(m.drop());
    CHECK(b.rows("o") == Lines{"2"});
    CHECK(b.rows("not o") == Lines{"1"});
    b.step(2);
    CHECK(b.actions().empty());
}

// Each side of a recursion has the budget, whether it was given before the relation had two or after.
TEST_CASE("a machine: a budget is that of both sides", "[machine][sides][open]")
{
    for (const bool before: {true, false}) {
        INFO(before);
        const std::string budget = ".budget n 1\n";
        Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state open\n.decl n(x: number)\n.decl q(x: number) event\n.decl maybe(x: number) action\n"
               + (before ? budget : "") + "may from(x) :- next(x, _), x < 2.\nn(x) :- from(x).\nn(y) :- n(x), next(x, y).\nmaybe(x) :- q(x), may n(x).\n");
        if (!before) {
            const auto p = sql::parse_datalog(budget, "t.dl", &b.m.declared());
            REQUIRE(p);
            REQUIRE(b.m.declare(*p));
        }
        std::string facts;
        for (int i = 1; i < 9; i++) facts += std::format("next({}, {}). ", i, i + 1);
        const auto possible = [&] {
            size_t n = 0;
            b.m.gap(size_t(b.m.declared().find_rel("n")), [&](auto) { n++; });
            return n;
        };
        b.step(1, facts + "q(20).");
        CHECK(b.rows("n").empty());
        CHECK(possible() < 9);
        // Everything is possible as long as that is not finished.
        CHECK(b.actions() == Lines{"maybe: 20"});
        for (int i = 2; b.m.waiting(); i++) b.step(i);
        CHECK(possible() == 9);
        b.step(20, "q(20). q(9).");
        CHECK(b.actions() == Lines{"maybe: 9"});
    }
}

// The bound of an open state is derived, and may be cut: what it does not have yet is possible.
TEST_CASE("a machine: an open state within a recursion that was cut", "[machine][sides][open]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state\n.decl n(x: number)\n.decl o(x: number) state open\n.decl q(x: number) event\n"
           ".decl no(x: number) action\n.decl maybe(x: number) action\n.decl open(x: number) action\n.budget n 1\n"
           "n(x) :- from(x).\nn(y) :- n(x), next(x, y).\nmay o(x) :- n(x).\n"
           "no(x) :- q(x), !o(x).\nmaybe(x) :- q(x), may o(x).\nopen(x) :- q(x), gap o(x).\n");
    std::string facts;
    for (int i = 1; i < 9; i++) facts += std::format("next({}, {}). ", i, i + 1);
    b.step(1, facts + "from(1). o(7). q(1). q(7). q(9). q(20).");
    CHECK_FALSE(b.m.circuit().finished());
    CHECK(b.actions() == Lines{"maybe: 1", "maybe: 20", "maybe: 7", "maybe: 9", "open: 1", "open: 20", "open: 9"});
    for (int i = 2; b.m.waiting(); i++) b.step(i);
    b.step(20, "q(1). q(7). q(9). q(20).");
    CHECK(b.actions() == Lines{"maybe: 1", "maybe: 7", "maybe: 9", "no: 20", "open: 1", "open: 9"});
}

// The two sides of a relation can be cut apart from each other. Here what is certain of `n` goes, and what is possible of it stays: so `r`, that
// asks for what is not even possible, is finished, and what may be of `r` waits. A row that is certain is not in the gap, though the other side
// does not have it yet.
TEST_CASE("a machine: one side finished and the other cut", "[machine][sides][open]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state open\n.decl bound(x: number) state\n.decl n(x: number)\n.decl base(x: number) state\n"
           ".decl r(x: number)\n.decl q(x: number) event\n.decl yes(x: number) action\n.decl maybe(x: number) action\n.decl open(x: number) action\n.budget n 1\n"
           "may from(x) :- bound(x).\nn(x) :- from(x).\nn(y) :- n(x), next(x, y).\nr(x) :- base(x), !n(x).\n"
           "yes(x) :- q(x), r(x).\nmaybe(x) :- q(x), may r(x).\nopen(x) :- q(x), gap r(x).\n");
    std::string facts;
    for (int i = 1; i < 9; i++) facts += std::format("next({}, {}). ", i, i + 1);
    b.step(1, facts + "from(1). bound(1).");
    for (int i = 2; b.m.waiting(); i++) b.step(i);
    b.step(20, "base(20). q(20).", "from(1).");
    CHECK_FALSE(b.m.circuit().finished());
    CHECK(b.actions() == Lines{"maybe: 20", "yes: 20"});
    for (int i = 21; b.m.waiting(); i++) b.step(i);
    b.step(40, "base(5). q(5). q(20).");
    CHECK(b.actions() == Lines{"maybe: 20", "maybe: 5", "open: 5", "yes: 20"});
}

// Both go on by a level a step, the lowest first. What may be has more to do lower down, so what is certain gets ahead of it for a while.
TEST_CASE("a machine: what is certain ahead of what may be", "[machine][sides][open]")
{
    Body b(".decl next(x: number, y: number) state\n.decl from(x: number) state open\n.decl bound(x: number) state\n.decl n(x: number)\n.decl q(x: number) event\n"
           ".decl yes(x: number) action\n.decl maybe(x: number) action\n.decl open(x: number) action\n.budget n 1\n"
           "may from(x) :- bound(x).\nn(x) :- from(x).\nn(y) :- n(x), next(x, y).\n"
           "yes(x) :- q(x), n(x).\nmaybe(x) :- q(x), may n(x).\nopen(x) :- q(x), gap n(x).\n");
    std::string facts;
    for (int i = 1; i < 8; i++) facts += std::format("next({}, {}). ", i, i + 1);
    b.step(1, facts + "from(1). bound(1). next(50, 51).");
    for (int i = 2; b.m.waiting(); i++) b.step(i);
    b.step(20, "next(8, 9). bound(50). q(9). q(50). q(51).");
    CHECK_FALSE(b.m.circuit().finished());
    CHECK(b.actions() == Lines{"maybe: 50", "maybe: 51", "maybe: 9", "open: 50", "open: 51", "yes: 9"});
    for (int i = 21; b.m.waiting(); i++) b.step(i);
    b.step(40, "q(9). q(51). q(60).");
    CHECK(b.actions() == Lines{"maybe: 51", "maybe: 9", "open: 51", "yes: 9"});
}


// docs/deem-exceptions-design.md, 3 and 7: B6, B1, B10. The rows of a relation with a key, and those in its gap, are what an evaluation of the
// definition gives, over sets, from the candidates: the same rules without a key, each label's into a relation of its own.
TEST_CASE("a machine: a key, labels and what is over what (B6, B1, B10)", "[machine][sides][key]")
{
    using Tuple = std::array<int, 3>;
    using Tuples = std::set<Tuple>;
    const std::vector<std::string> LABELS{"", "one", "two", "three", "four"};
    size_t conflicts = 0, won = 0, circles = 0, ways = 0, cuts = 0, explained = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        std::mt19937_64 rng(seed);
        const bool two_values = rng() % 2, open = rng() % 2, phased = rng() % 2;
        const std::string think = phased ? ".phase think\n" : "";
        const auto decls = [&](bool is_open, const std::string& more) {
            return (phased ? ".phase hear\n.phase think\n.phase act\n.phase think\n" : "") + std::string(".decl s(o: number, a: number, b: number) state\n.decl t(o: number) state\n.decl u(o: number) state") + (is_open ? " open" : "")
                   + "\n.decl bound(o: number) state\n.decl next(x: number, y: number) state\n.decl reach(x: number)\n.decl prec(a: symbol, b: symbol) state\n.decl q(o: number) event\n"
                     ".decl r(o: number, a: number, b: number) key " + (two_values ? "o" : "o, b") + "\n.decl above1(o: number)\n.decl none(o: number)\n"
                     ".decl act(what: symbol, o: number, a: number, b: number) action\n"
                   + [&] {
                         std::string c;
                         for (size_t l = 0; l < LABELS.size(); l++) c += std::format(".decl c{}(o: number, a: number, b: number)\n", l);
                         return c;
                     }()
                   + more + (is_open ? "may u(o) :- bound(o).\n" : "")
                   + "reach(x) :- t(x).\nreach(y) :- reach(x), next(x, y).\nsys_over(a, b) :- prec(a, b).\nabove1(o) :- r(o, a, _), a > 1.\nnone(o) :- t(o), !r(o, _, _).\n" + (phased ? ".phase act\n" : "")
                   + "act(\"r\", o, a, b) :- q(o), r(o, a, b).\nact(\"may r\", o, a, b) :- q(o), may r(o, a, b).\nact(\"gap r\", o, a, b) :- q(o), gap r(o, a, b).\n"
                     "act(\"none\", o, 0, 0) :- q(o), none(o).\n";
        };
        // A rule for a label: its body.
        struct Of {
            size_t label;
            std::string args, body;
        };
        const auto rule_of = [&] {
            Of x{rng() % LABELS.size(), "o, a, b", "s(o, a, b)"};
            if (rng() % 3 == 0) x = {x.label, std::format("o, {}, {}", rng() % 3, rng() % 2), "t(o)"};
            switch (rng() % 6) {
                case 0: x.body += ", u(o)"; break;
                case 1: x.body += ", !u(o)"; break;
                case 2: x.body += ", reach(o)"; break;
                case 3: x.body += x.args == "o, a, b" ? ", a > 0" : ", !reach(o)"; break;
                default: break;
            }
            return x;
        };
        const auto text_of = [&](const Of& x) {
            const std::string l = LABELS[x.label];
            return think + (l.empty() ? "" : l + ": ") + std::format("r({0}) :- {1}.\nc{2}({0}) :- {1}.\n", x.args, x.body, x.label);
        };
        std::vector<Of> rules{rule_of(), rule_of(), rule_of()};
        const auto all_rules = [&] {
            std::string s;
            for (const auto& x: rules) s += text_of(x);
            return s;
        };
        Body b(decls(open, "") + all_rules());
        Body cut(decls(open, ".budget reach 1\n") + all_rules());
        const auto rows_of = [&](Body& m, const std::string& rel, bool gap) {
            Tuples out;
            const auto r = size_t(m.m.declared().find_rel(rel));
            const auto put = [&](std::span<const Word> row) { out.insert({int(flow::int_of_word(row[0])), int(flow::int_of_word(row[1])), int(flow::int_of_word(row[2]))}); };
            if (gap) m.m.gap(r, put);
            else m.m.rows(r, put);
            return out;
        };
        std::set<std::string> there;
        std::map<int, bool> known;
        for (int step = 0; step < 10; step++) {
            if (step && rng() % 2) {
                if (rules.size() > 1 && rng() % 2) {
                    const auto at = rules.begin() + long(rng() % rules.size());
                    for (Body* m: {&b, &cut}) CHECK(m->rule(text_of(*at), -1) == "");
                    rules.erase(at);
                }
                else {
                    rules.push_back(rule_of());
                    for (Body* m: {&b, &cut}) CHECK(m->rule(text_of(rules.back())) == "");
                }
            }
            std::string more, gone;
            for (int k = step ? int(rng() % 5) : 14; k > 0; k--) {
                std::string g;
                switch (rng() % 6) {
                    case 0: g = std::format("t({}). ", rng() % 3); break;
                    case 1: g = std::format("bound({}). ", rng() % 3); break;
                    case 2: g = std::format("next({}, {}). ", rng() % 3, rng() % 3); break;
                    case 3: g = std::format("prec(\"{}\", \"{}\"). ", LABELS[1 + rng() % 4], LABELS[1 + rng() % 4]); break;
                    default: g = std::format("s({}, {}, {}). ", rng() % 3, rng() % 3, rng() % 2);
                }
                if (there.contains(g) && step && !gone.contains(g) && !more.contains(g)) gone += g, there.erase(g);
                else if (!there.contains(g) && !gone.contains(g)) more += g, there.insert(g);
            }
            if (const int o = int(rng() % 3); rng() % 2) {
                if (known.contains(o) && rng() % 2) gone += std::format("u({}). ", o), known.erase(o);
                else if (open || rng() % 2) known[o] = !open || rng() % 2, more += std::format("{}u({}). ", known[o] ? "" : "!", o);
            }
            const std::string ask = "q(0). q(1). q(2). ";
            INFO(all_rules() << (two_values ? "key o" : "key o, b") << (open ? " open" : "") << " step " << step << ": + " << more << " - " << gone);
            b.step(step, more + ask, gone);

            // By the definition.
            std::set<std::pair<std::string, std::string>> over;
            for (const auto& x: LABELS) {
                for (const auto& y: LABELS) {
                    if (there.contains(std::format("prec(\"{}\", \"{}\"). ", x, y))) over.emplace(x, y);
                }
            }
            for (const auto& via: LABELS) {
                for (const auto& x: LABELS) {
                    for (const auto& y: LABELS) {
                        if (over.contains({x, via}) && over.contains({via, y})) over.emplace(x, y);
                    }
                }
            }
            const auto above = [&](size_t x, size_t y) { return over.contains({LABELS[x], LABELS[y]}) && !over.contains({LABELS[y], LABELS[x]}); };
            for (const auto& [x, y]: over) circles += x != y && over.contains({y, x});
            std::vector<std::pair<size_t, Tuple>> certain, possible;
            for (size_t l = 0; l < LABELS.size(); l++) {
                for (const auto& t: rows_of(b, std::format("c{}", l), false)) certain.emplace_back(l, t), possible.emplace_back(l, t);
                for (const auto& t: rows_of(b, std::format("c{}", l), true)) possible.emplace_back(l, t);
            }
            const auto rivals = [&](const Tuple& x, const Tuple& y) { return x != y && x[0] == y[0] && (two_values || x[2] == y[2]); };
            Tuples must, may, gap;
            for (const auto& [l, t]: certain) {
                if (std::ranges::all_of(possible, [&](const auto& u) { return !rivals(t, u.second) || above(l, u.first); })) must.insert(t);
            }
            for (const auto& [l, t]: possible) {
                if (std::ranges::none_of(certain, [&](const auto& u) { return rivals(t, u.second) && above(u.first, l); })) may.insert(t);
            }
            std::ranges::set_difference(may, must, std::inserter(gap, gap.end()));
            CHECK(std::ranges::includes(may, must));
            CHECK(rows_of(b, "r", false) == must);
            CHECK(rows_of(b, "r", true) == gap);
            for (const auto& x: must) {
                won += std::ranges::any_of(possible, [&](const auto& u) { return rivals(x, u.second); });
                for (const auto& y: must) CHECK(!rivals(x, y));
            }
            conflicts += gap.size();
            // And what rests on it: `none` is of the rows that cannot be, `above1` of those that are.
            std::set<int> none_must, none_may, above_must, above_may, is_none, may_none, is_above, may_above;
            for (int o = 0; o < 3; o++) {
                const auto some = [&](const Tuples& of) { return std::ranges::any_of(of, [&](const Tuple& t) { return t[0] == o; }); };
                const auto high = [&](const Tuples& of) { return std::ranges::any_of(of, [&](const Tuple& t) { return t[0] == o && t[1] > 1; }); };
                const bool on = there.contains(std::format("t({}). ", o));
                if (on && !some(may)) none_must.insert(o);
                if (on && !some(must) && some(may)) none_may.insert(o);
                if (high(must)) above_must.insert(o);
                if (high(may) && !high(must)) above_may.insert(o);
            }
            const auto ones = [&](const char* rel, std::set<int>& is, std::set<int>& could) {
                const auto id = size_t(b.m.declared().find_rel(rel));
                b.m.rows(id, [&](std::span<const Word> row) { is.insert(int(flow::int_of_word(row[0]))); });
                b.m.gap(id, [&](std::span<const Word> row) { could.insert(int(flow::int_of_word(row[0]))); });
            };
            ones("none", is_none, may_none);
            ones("above1", is_above, may_above);
            CHECK(is_none == none_must);
            CHECK(may_none == none_may);
            CHECK(is_above == above_must);
            CHECK(may_above == above_may);

            // What `why` and `why not` say of it: a row that is there has nothing in its way, and every other candidate has, if it is certain.
            using Kind = circuit::Reason;
            const auto words = [&](const Tuple& t) { return std::vector<Word>{flow::word_of_int(t[0]), flow::word_of_int(t[1]), flow::word_of_int(t[2])}; };
            const auto tuple = [&](const circuit::Reason& n) {
                return Tuple{int(flow::int_of_word(*n.cells[0])), int(flow::int_of_word(*n.cells[1])), int(flow::int_of_word(*n.cells[2]))};
            };
            const auto r = size_t(b.m.declared().find_rel("r"));
            const auto label = [&](const std::string& name) { return size_t(std::ranges::find(LABELS, name) - LABELS.begin()); };
            for (const auto& t: seed % 3 ? Tuples{} : may) {
                const auto told = b.m.why(r, words(t));
                REQUIRE(told);
                const auto& e = *told;
                REQUIRE(e.nodes[0].kind == Kind::derived);
                CHECK(e.nodes[0].change == (must.contains(t) ? char{} : 'm'));
                const size_t by = label(e.nodes[0].what);
                CHECK(std::ranges::contains(possible, std::pair{by, t}));
                std::multiset<Tuple> said, are;
                for (const auto& n: e.nodes) {
                    if (n.kind != Kind::rival || n.parent) continue;
                    said.insert(tuple(n));
                    CHECK(rivals(t, tuple(n)));
                    CHECK_FALSE((n.more && must.contains(t)));
                }
                std::set<std::pair<size_t, Tuple>> once(possible.begin(), possible.end());
                for (const auto& [l, u]: once) {
                    if (rivals(t, u)) are.insert(u);
                }
                CHECK((said == are || are.size() > 8));
                explained++;
            }
            for (const auto& [l, t]: seed % 3 ? decltype(certain){} : certain) {
                if (must.contains(t)) continue;
                const std::vector<Word> w = words(t);
                const auto told = b.m.why_not(r, std::vector<std::optional<Word>>(w.begin(), w.end()));
                REQUIRE(told);
                const auto& e = *told;
                CHECK(e.nodes[0].kind == Kind::missing);
                size_t found = 0;
                for (size_t i = 1; i < e.nodes.size(); i++) {
                    const auto& n = e.nodes[i];
                    if (n.kind == Kind::candidate && n.what == LABELS[l]) found = i;
                    if (n.kind == Kind::rival) CHECK((n.more && rivals(t, tuple(n))));
                }
                CHECK(found);
                CHECK(std::ranges::any_of(e.nodes, [&](const auto& n) { return n.kind == Kind::rival && n.parent == found; }));
            }

            // The same from the start; and what a budget leaves out.
            std::string facts;
            for (const auto& f: there) facts += f;
            const auto finished = [&](Body& m) {
                std::string is;
                for (const auto& [o, on]: known) is += std::format("{}u({}). ", on ? "" : "!", o);
                m.step(step, facts + is + ask);
            };
            Body fresh(decls(open, "") + all_rules());
            finished(fresh);
            CHECK(fresh.actions() == b.actions());
            CHECK(fresh.rows("none") == b.rows("none"));
            cut.step(step, more + ask, gone);
            const Lines all = b.actions(), some = cut.actions();
            for (const auto& l: some) {
                if (l.starts_with("act: r ") || l.starts_with("act: none ")) CHECK(std::ranges::binary_search(all, l));
            }
            if (cut.m.waiting()) cuts++;
            else CHECK(some == all);

            // Every way that what is not known can turn out.
            std::vector<int> unknown;
            for (int o = 0; open && o < 3; o++) {
                if (!known.contains(o) && there.contains(std::format("bound({}). ", o))) unknown.push_back(o);
            }
            for (size_t way = 0; open && way < size_t(1) << unknown.size(); way++) {
                std::string is;
                for (const auto& [o, on]: known) is += on ? std::format("u({}). ", o) : "";
                for (size_t k = 0; k < unknown.size(); k++) is += way >> k & 1 ? std::format("u({}). ", unknown[k]) : "";
                Body plain(decls(false, "") + all_rules());
                plain.step(step, facts + is + ask);
                ways++;
                INFO("if " << is);
                const Tuples sure = rows_of(plain, "r", false);
                Tuples maybe = rows_of(plain, "r", true);
                maybe.insert(sure.begin(), sure.end());
                CHECK(std::ranges::includes(sure, must));
                CHECK(std::ranges::includes(may, maybe));
            }
        }
    }
    INFO(conflicts << " rows in the gap, " << won << " that won, " << circles << " pairs in a circle, " << ways << " ways, " << cuts << " steps cut, " << explained << " explained");
    CHECK((seeds(150).size() < 150 || (conflicts > 500 && won > 60 && circles > 100 && ways > 500 && cuts > 30 && explained > 300)));
}

TEST_CASE("a machine: rules alone fill a relation with a key", "[machine][sides][key]")
{
    Body b(".decl s(o: number) state\n.decl r(o: number, a: number) key o\none: r(o, 1) :- s(o).\n");
    const Word row[] = {flow::word_of_int(1), flow::word_of_int(1), flow::word_of_int(1)};
    const auto refused = [&](const char* relation, size_t columns) {
        return std::string(b.m.change(size_t(b.m.declared().find_rel(relation)), std::span(row, columns), 1).error().message());
    };
    CHECK(refused("r", 2) == "'r' has the rows that rules derive, and none from outside");
    CHECK(refused("by r", 3) == "'r' has the rows that rules derive, and none from outside");
    CHECK(refused("by sys_over", 2) == "'sys_over' has the rows that rules derive, and none from outside");

    // And what stands beside it has no name outside.
    const auto r = size_t(b.m.declared().find_rel("r"));
    const std::string DECLS = ".decl s(o: number) state\n.decl r(o: number, a: number) key o\n.decl p(o: number)\n";
    Machine m;
    REQUIRE(m.declare(read(DECLS)));
    std::vector<std::string> said;
    for (const auto& rule: read(DECLS + "p(o) :- r(o, _).\none: r(o, 1) :- s(o).\n.over one two\n").rules) {
        const auto notes = m.add(rule, "t.dl");
        REQUIRE(notes);
        for (const auto& n: *notes) said.push_back(n.text);
    }
    CHECK(said == Lines{"t.dl:4:1: nothing fills 'r': no rule, no fact, and it is no input", "t.dl:4:1: no rule reads 'p', and it is no output"});
    CHECK(m.rules_of(size_t(m.declared().find_rel("r"))) == std::set<uint64_t>{1, 2});
    for (const auto& [number, head, text]: {std::tuple{2, "r", "one: r(o, 1) :- s(o)."}, {3, "sys_over", "sys_over(\"one\", \"two\")."}}) {
        const auto told = m.rule(uint64_t(number));
        REQUIRE(told);
        CHECK(m.declared().rels[told->head].name == head);
        CHECK(told->text == text);
    }
    CHECK(b.m.declared().rels[r].key == std::vector<int>{0});
}

TEST_CASE("a machine: a rule taken away by a text with another phase comes back to its own", "[machine]")
{
    Machine m;
    REQUIRE(m.declare(read(".decl s(x: number) state\n.decl p(x: number)\n.phase one\n.phase two\n")));
    m.set_history(10);
    for (int i = 0; i < 2; i++) REQUIRE(m.add(read(".phase two\np(x) :- s(x).").rules[0], "t.dl"));
    REQUIRE(m.step(1));
    REQUIRE(m.remove(read(".phase one\np(x) :- s(x).").rules[0], "t.dl"));
    CHECK(m.rule(1)->times == 1);
    REQUIRE(m.take_back());
    CHECK(m.rule(1)->times == 2);
    CHECK(m.rule(1)->phase == 1);
}

TEST_CASE("a machine: which circle is told does not rest on the numbers of rules", "[machine]")
{
    const std::string decls = ".decl s(x: number) state\n.decl p(x: number)\n.decl q(x: number)\n";
    const std::string negated = "q(x) :- s(x), !p(x).", counted = "q(n) :- s(_), n = count : { p(_) }.";
    std::set<std::string> said;
    for (const auto& rules: {std::array{negated, counted}, std::array{counted, negated}}) {
        Machine m;
        REQUIRE(m.declare(read(decls)));
        for (const auto& r: rules) REQUIRE(m.add(read(r).rules[0], "t.dl"));
        said.insert(std::string(m.add(read("p(x) :- q(x).").rules[0], "t.dl").error().message()));
    }
    CHECK(said.size() == 1);
}

TEST_CASE("a machine: a supposition that moved a relation with a key to another phase leaves nothing", "[machine][sides][key]")
{
    Machine m;
    REQUIRE(m.declare(read(".decl s(x: number) state\n.decl r(x: number, y: number) key x\n.decl a(p: symbol, n: symbol) action\n.phase one\n.phase two\n.phase three\n")));
    m.set_history(10);
    const auto rule = [](const std::string& text) { return read(text).rules[0]; };
    REQUIRE(m.add(rule(".phase three\na(p, n) :- sys_changed(p, n, _, _), now(_)."), "t.dl"));
    REQUIRE(m.add(rule(".phase one\nr(x, 1) :- s(x)."), "t.dl"));
    const Word zero[] = {flow::word_of_int(0)};
    REQUIRE(m.change(size_t(m.declared().find_rel("s")), zero, 1));
    REQUIRE(m.step(1));
    REQUIRE(m.remove(rule(".phase one\nr(x, 1) :- s(x)."), "t.dl"));
    REQUIRE(m.suppose());
    REQUIRE(m.add(rule(".phase two\nr(x, 1) :- s(x)."), "t.dl"));
    const Word one[] = {flow::word_of_int(1)}, two[] = {flow::word_of_int(2)};
    const auto phases = [&] {
        Lines out;
        m.actions([&](size_t, std::span<const Word> row) { out.push_back(std::string(m.symbols().text(row[0])) + " " + std::string(m.symbols().text(row[1]))); });
        std::ranges::sort(out);
        return out;
    };
    REQUIRE(m.change(size_t(m.declared().find_rel("s")), one, 1));
    REQUIRE(m.step(2));
    CHECK(std::ranges::contains(phases(), std::string("two r")));
    REQUIRE(m.drop());
    // The row that goes was made in the first phase.
    REQUIRE(m.change(size_t(m.declared().find_rel("s")), two, 1));
    REQUIRE(m.step(2));
    CHECK(std::ranges::contains(phases(), std::string("one r")));
    CHECK_FALSE(std::ranges::contains(phases(), std::string("two r")));
}

TEST_CASE("a machine: what is over what is told in any phase", "[machine][sides][key]")
{
    Body b(".decl s(x: number) state\n.decl r(x: number, y: number) key x\n.phase one\n.phase two\n.phase one\n"
           "a: r(x, 1) :- s(x).\nb: r(x, 2) :- s(x).\nc: r(x, 3) :- s(x).\n.phase two\nsys_over(\"a\", \"b\").\n.phase one\nsys_over(\"b\", \"c\").\n");
    b.step(1, "s(1).");
    CHECK(b.rows("r") == Lines{"1 1"});
    b.step(2, "", ".phase one\nsys_over(\"a\", \"b\").");
    CHECK(b.rows("r").empty());
}
