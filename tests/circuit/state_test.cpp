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

// The laws of docs/datalog-state-design.md, section 9, on a shelf in memory.

#include <memoria/circuit/machine_state.hpp>
#include <memoria/machine/stored_machine.hpp>

#include <catch2/matchers/catch_matchers_string.hpp>

#include "seeds.hpp"
#include "stories.hpp"

#include <filesystem>
#include <fstream>
#include <functional>
#include <ranges>

#include <unistd.h>

using Catch::Matchers::ContainsSubstring;
using circuit::MachineState;
using circuit::Shelf;

namespace {

// Values in memory, and those of the last commit. After `left` more calls that write, one says that it cannot.
class MapShelf: public Shelf {
public:
    std::map<int64_t, std::vector<uint8_t>> now, kept;
    size_t left{~size_t{0}};
    uint64_t written{};

    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        for (auto it = now.lower_bound(from); it != now.end() && it->first < to; ++it) {
            LOGOS_TRY(const bool more, fn(it->first, it->second));
            if (!more) break;
        }
        return {};
    }
    Expected<void> put(int64_t number, std::span<const uint8_t> value) override
    {
        LOGOS_TRY_VOID(count());
        REQUIRE_FALSE(value.empty());
        written += value.size();
        now[number].assign(value.begin(), value.end());
        return {};
    }
    Expected<void> drop(int64_t from, int64_t to) override
    {
        LOGOS_TRY_VOID(count());
        now.erase(now.lower_bound(from), now.lower_bound(to));
        return {};
    }

private:
    Expected<void> count()
    {
        if (left == 0) return make_error(ErrorCode::IO, "the shelf is full");
        left--;
        return {};
    }
};

// The last commit, for reading. After `left` more values one says that it cannot.
class LastShelf: public Shelf {
public:
    explicit LastShelf(const MapShelf& s): of(s) {}
    size_t reads{}, left{~size_t{0}};
    bool failed{};

    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        reads++;
        failed = left == 0;
        if (failed) return make_error(ErrorCode::IO, "the shelf fell down");
        left--;
        for (auto it = of.kept.lower_bound(from); it != of.kept.end() && it->first < to; ++it) {
            LOGOS_TRY(const bool more, fn(it->first, it->second));
            if (!more) break;
        }
        return {};
    }
    Expected<void> put(int64_t, std::span<const uint8_t>) override { return make_error(ErrorCode::INTERNAL, "a reader writes"); }
    Expected<void> drop(int64_t, int64_t) override { return make_error(ErrorCode::INTERNAL, "a reader writes"); }

private:
    const MapShelf& of;
};

// A machine on a shelf, that can be closed.
struct Kept {
    MapShelf shelf;
    LastShelf last{shelf};
    bool apart{};                       // the texts of its rules stay on the shelf
    MachineState::Settings settings{};
    std::shared_ptr<const circuit::MachineType> type{};
    std::unique_ptr<Machine> m{};
    std::unique_ptr<MachineState> state{};
    bool settled{true}, stepped{};      // the image that there is

    bool open()
    {
        shelf.now = shelf.kept;
        m = type ? std::make_unique<Machine>(type) : std::make_unique<Machine>();
        m->set_reader(deem::reader());
        state = std::make_unique<MachineState>(settings);
        const auto there = state->open(shelf, *m, apart ? [this] { return Expected<Shelf*>(&last); } : MachineState::Between());
        if (!there) FAIL(there.error().message());
        m->set_history(1000);
        return *there;
    }
    // False: the shelf could not.
    bool commit()
    {
        shelf.written = 0;
        const auto st = state->write(shelf, *m);
        if (!st && shelf.left > 0) FAIL(st.error().message());
        if (st) shelf.kept = shelf.now;
        else shelf.now = shelf.kept;
        const auto images = state->stats().images;
        state->done(*m, bool(st));
        if (state->stats().images > images) std::tie(settled, stepped) = std::pair{state->stats().settled, m->time().has_value()};
        shelf.left = ~size_t{0};
        return bool(st);
    }
};

}

TEST_CASE("a rule that makes a group of circular relations reads the texts of that group alone", "[state][machine][circular]")
{
    Kept k;
    k.apart = true;
    REQUIRE_FALSE(k.open());
    const auto give = [&](const std::string& text) {
        const auto p = sql::parse_datalog(text, "t.dl", &k.m->declared());
        REQUIRE(p);
        REQUIRE(k.m->declare(*p));
        for (const auto& r: p->rules) REQUIRE(k.m->add(r, "t.dl"));
    };
    std::string text = ".decl m(x: number, y: number) state\n.decl w(x: number) circular\n.decl u(x: number) circular\n.decl v(x: number) circular\nu(x) :- v(x), m(x, _), !u(x).\n";
    for (int i = 0; i < 50; i++) text += std::format("w(x) :- m(x, y), !w(y), x > {}.\n", i);
    give(text);
    REQUIRE(k.m->step(1));
    REQUIRE(k.commit());
    REQUIRE(k.open());
    const size_t before = k.last.reads;
    give("v(x) :- u(x).");
    REQUIRE(k.m->step(2));
    CHECK(k.last.reads - before < 10);
}

TEST_CASE("the budget of a circular relation is there after a machine was closed", "[state][machine][circular]")
{
    Kept k;
    REQUIRE_FALSE(k.open());
    const auto give = [&](const std::string& text) {
        const auto p = sql::parse_datalog(text, "t.dl", &k.m->declared());
        REQUIRE(p);
        REQUIRE(k.m->declare(*p));
        for (const auto& r: p->rules) REQUIRE(k.m->add(r, "t.dl"));
    };
    const auto budget = [&](const char* of) { return k.m->budget(size_t(k.m->declared().find_rel(of))); };
    give(".decl m(x: number, y: number) state\n.decl w(x: number) circular\n.decl u(x: number) circular\n.budget w 6\nw(x) :- m(x, y), !w(y).\nw(x) :- m(x, x), u(x).\n");
    REQUIRE(k.m->step(1));
    REQUIRE(k.commit());
    REQUIRE(k.open());
    CHECK(budget("w") == 6);
    CHECK(budget("u") == 4);
    // The rounds are made again by what each relation was given.
    give("u(x) :- m(x, y), w(y).");
    REQUIRE(k.m->step(2));
    CHECK(budget("w") == 6);
    CHECK(budget("u") == 6);
    give(".budget u 3");
    REQUIRE(k.m->step(3));
    CHECK(budget("w") == 3);
}

TEST_CASE("a machine that was closed goes on as one that was not (S1, S2, S3)", "[machine][state]")
{
    size_t opens = 0, crashes = 0, images = 0, derived = 0, full = 0, steps = 0, backs = 0, supposed = 0, again = 0, whys = 0, later = 0, unsettled = 0, typed = 0, reads = 0;
    for (const uint64_t seed: seeds(600, {330151})) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        Kept k;
        // The one that is closed may be of a type; the other stands alone with all the rules (docs/datalog-memory-design.md, T1).
        Given of_type{0, {}, {}};
        if (seed / 2 % 2) {
            k.type = story.type(of_type);
            typed++;
        }
        k.apart = seed / 4 % 2;                         // C2 of the memory's design
        bool begins = true;
        // Whether the rows are derived again, as after another build; a recursion that was cut is then not where it was.
        k.settings.derive = !story.decls.contains(".budget") && dice(3) == 0;
        std::tie(k.settings.part, k.settings.least) = std::array{std::pair{0.0, uint64_t{0}}, std::pair{1e9, uint64_t{0}}, std::pair{0.5, uint64_t{300}},
                                                                 std::pair{3.0, uint64_t{0}}}[dice(4)];
        // What was asked for leaves its form's rules in the machine that was asked, and another build may have other tables.
        const bool sizes = !story.demand && !k.settings.derive;
        Machine m;
        m.set_history(1000);
        story.rules_of_all(m);
        const size_t in_type = give(m, of_type);
        REQUIRE(m.step(0));
        REQUIRE_FALSE(k.open());
        // What was done since the last commit, to be done again after a crash.
        struct Done {
            std::function<void(Machine&)> fn;
            int steps;                                  // made, or gone back over
            char is{};                                  // (, ) or -: a supposition begins, is kept or dropped; >: a step forward
        };
        std::vector<Done> since;
        size_t firm = 0;                                // of those, before the first supposition that there is
        std::string log = story.decls + std::format("part {} least {} derive {}\n", k.settings.part, k.settings.least, k.settings.derive);
        for (const auto& [text, weight]: of_type.rules) log += "  type " + text + "\n";
        const auto both = [&](std::function<void(Machine&)> fn, int made = 0, char is = 0) {
            INFO(log);
            fn(m);
            fn(*k.m);
            since.push_back({std::move(fn), made, is});
        };
        // What goes back over a step that is older than the last commit, or forward after a back that is, cannot be done again after a crash: an open
        // begins a history.
        const auto past = [&] {
            int n = 0, ahead = 0;
            std::vector<std::pair<int, int>> before;
            return std::ranges::any_of(since, [&](const Done& d) {
                n += d.steps;
                ahead = d.is == '>' ? ahead - 1 : d.steps < 0 ? ahead + 1 : d.steps > 0 ? 0 : ahead;
                if (d.is == '(') before.emplace_back(n, std::exchange(ahead, 0));
                if (d.is == ')' || d.is == '-') {
                    if (d.is == '-') std::tie(n, ahead) = before.back();
                    before.pop_back();
                }
                return n < 0 || ahead < 0;
            });
        };
        // As Story::made does.
        {
            const auto made = [&](Machine& to) {
                if (!k.type) story.rules_of_all(to);
                REQUIRE(to.step(0));
            };
            made(*k.m);
            since.push_back({made, 1});
        }
        size_t marks = 0, refused = in_type;
        bool lost = false;                              // some rule was taken back
        int relations = 0;
        const auto close = [&](bool crash) {
            INFO(log);
            if (!crash) {
                log += "commit\n";
                if (dice(6) == 0) k.shelf.left = dice(40);
                if (!k.commit()) {
                    log += "  full\n";
                    full++;
                    same_now(m, *k.m, sizes && !refused, refused, lost);
                    REQUIRE(k.commit());
                }
                // What is supposed waits, and so does all if there has to be an image.
                if (!k.state->unsaved(*k.m)) {
                    since.erase(since.begin(), marks ? since.begin() + ptrdiff_t(firm) : since.end());
                    firm = 0;
                }
                same_now(m, *k.m, sizes && !refused, refused, lost);
                if (dice(2) || past()) return;
            }
            images += k.state->stats().images;
            log += crash ? "crash\n" : "open\n";
            const bool there = k.open();
            opens++;
            crashes += crash;
            if (there) {
                if (k.stepped) REQUIRE(k.state->stats().derived == (k.settings.derive || !k.settled));      // before the first step there are no rows
                unsettled += !k.settled;
                again += k.state->stats().steps;
                derived += k.settings.derive;
            }
            for (const auto& d: since) d.fn(*k.m);
            same_now(m, *k.m, sizes && !refused, refused, lost);
        };
        for (int move = 0; move < 30; move++) {
            const size_t what = dice(12);
            if (what < 5) {
                const Given g = story.some(m.time().value_or(0), std::exchange(begins, false));
                for (const auto& [r, w]: g.rules) log += (w > 0 ? "  + " : "  - ") + r + "\n";
                for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
                for (const auto& [n, text, w]: g.programs) log += std::format("  {}program {}: {}\n", w > 0 ? "+" : "-", n, text);
                for (const auto& [rel, levels, w]: g.budgets) log += std::format("  {}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
                both([g, &refused](Machine& to) { refused += give(to, g); });
                if (dice(6)) {
                    log += std::format("step {}\n", g.time);
                    const size_t before = k.last.reads;
                    both([at = g.time](Machine& to) {
                        if (auto st = to.step(at); !st) FAIL(st.error().message());
                    }, 1);
                    if (!story.programmed && !(story.budgeted && story.circled)) REQUIRE(k.last.reads == before);      // C3; a step that changes the program, or how many rounds there are, looks at rules
                    steps++;
                }
            }
            else if (what < 6) {
                if (k.type && !m.time()) continue;          // before the first step it is of all rules, and the type's are not the machine's to take back
                log += "take_back\n";
                both([](Machine& to) { REQUIRE(to.take_back()); });
                lost = true;
            }
            else if (what < 7) {
                // The closed one has no steps to go back over that are older than its open.
                for (size_t n = 1 + dice(3); n-- > 0;) {
                    INFO(log);
                    const auto st = k.m->back();
                    if (!st) {
                        CHECK_THAT(std::string(st.error().message()), ContainsSubstring("too long ago") || ContainsSubstring("no step"));
                        break;
                    }
                    log += "back\n";
                    if (auto st = m.back(); !st) FAIL(st.error().message());
                    since.push_back({[](Machine& to) {
                        if (auto st = to.back(); !st) FAIL(st.error().message());
                    }, -1});
                    backs++;
                    lost = true;
                }
                if (dice(3) == 0 && k.m->ahead()) {
                    log += "forward\n";
                    both([](Machine& to) {
                        if (auto st = to.forward(); !st) FAIL(st.error().message());
                    }, 1, '>');
                }
            }
            else if (what < 8) {
                const size_t k_ = dice(3);
                if (k_ == 0 || marks == 0) {
                    log += "suppose\n";
                    if (marks == 0) firm = since.size();
                    both([](Machine& to) { REQUIRE(to.suppose()); }, 0, '(');
                    marks++;
                    supposed++;
                }
                else {
                    log += k_ == 1 ? "drop\n" : "keep\n";
                    both([k_](Machine& to) {
                        if (auto st = k_ == 1 ? to.drop() : to.keep(); !st) FAIL(st.error().message());
                    }, 0, k_ == 1 ? '-' : ')');
                    marks--;
                    lost = lost || k_ == 1;
                }
            }
            else if (what < 9 && relations < 4) {
                // More is declared, and rules over it.
                const std::string n = std::format("n{}", relations++);
                const std::string text = std::format(".decl {0}(x: number, y: number) {1}\n.phase one\n{0}(x, y) :- i(x, y), !{2}(y, x).\n", n,
                                                     dice(2) ? "demand" : "", dice(2) ? "i" : "s");
                log += text;
                both([text](Machine& to) {
                    const auto p = read(text);
                    if (auto st = to.declare(p); !st) FAIL(st.error().message());
                    if (auto st = to.add(p.rules[0], "n.dl"); !st) FAIL(st.error().message());
                });
                later++;
            }
            else {
                const bool crash = dice(3) == 0;
                close(crash && !past());
            }
        }
        while (marks-- > 0) both([](Machine& to) { REQUIRE(to.drop()); }, 0, '-');
        marks = 0;
        both([at = m.time().value_or(0)](Machine& to) {
            if (auto st = to.step(at); !st) FAIL(st.error().message());
        });
        close(false);
        INFO(log);
        for (const std::string rel: {"d0", "d", "g", "h", "s", "a"}) {
            const int id = m.declared().find_rel(rel);
            if (id < 0 || m.declared().rels[size_t(id)].demand) continue;
            std::vector<std::vector<Word>> rows;
            k.m->rows(size_t(id), [&](auto row) { rows.emplace_back(row.begin(), row.end()); });
            for (const auto& row: rows) {
                const auto e = k.m->why(size_t(id), row), was = m.why(size_t(id), row);
                REQUIRE((e ? "why" : std::string(e.error().message())) == (was ? "why" : std::string(was.error().message())));
                if (!e) {
                    // One that a recursion is still about to take away.
                    CHECK(story.decls.contains(".budget"));
                    continue;
                }
                if (std::ranges::none_of(e->nodes, [](const auto& n) { return n.kind == circuit::Reason::aggregate; })) whys += explained(*k.m, size_t(id), row);
            }
        }
        images += k.state->stats().images;
        reads += k.last.reads;
    }
    INFO(reads << " texts read, " << opens << " opens, " << crashes << " crashes, " << images << " images, " << derived << " derived again, " << full << " times full, " << steps << " steps, "
               << again << " made again, " << backs << " back, " << supposed << " supposed, " << whys << " whys, " << later << " declared later, " << unsettled << " opens of what was not settled");
    CHECK((seeds(600).size() < 600 || typed * 2 >= seeds(600).size()));
    CHECK(unsettled * 100 < opens);
    CHECK(opens > 1000);
    CHECK(reads > 10'000);
    CHECK(crashes > 300);
    CHECK(images > 500);
    CHECK(derived > 100);
    CHECK(full > 30);
    CHECK(again > 500);
    CHECK(backs > 100);
    CHECK(supposed > 200);
    CHECK(whys > 100);
}

namespace {

std::string message(const Expected<void>& st) { return st ? "done" : std::string(st.error().message()); }

void give(Machine& m, const std::string& text)
{
    for (const auto& r: read(text).rules) {
        if (const auto st = m.add(r, "t.dl"); !st) FAIL(st.error().message());
    }
}

// Rules that an event of one key meets few of.
std::string many_rules(size_t from, size_t to)
{
    std::string s;
    for (size_t i = from; i < to; i++) s += std::format("a(x, {}) :- e(x, {}), s({}, y), y > {}.\n", i, i / 10, i % 7, i % 3);
    return s;
}

const std::string MANY = ".decl e(x: number, n: number) event\n.decl s(x: number, y: number) state\n.decl a(x: number, y: number) action\n";

}

TEST_CASE("a machine's commit costs by what was given, not by its rules (S4)", "[machine][state]")
{
    std::vector<uint64_t> commits, one_more;
    for (const size_t rules: {size_t{100}, size_t{10'000}}) {
        Kept k;
        k.settings.least = 1 << 20;
        k.open();
        REQUIRE(k.m->declare(read(MANY)));
        give(*k.m, many_rules(0, rules));
        give(*k.m, "s(1, 5). s(2, 5). s(3, 5).");
        REQUIRE(k.m->step(1));
        k.commit();
        CHECK(k.state->stats().images == 1);
        for (int i = 0; i < 10; i++) {
            give(*k.m, "e(1, 3).");
            REQUIRE(k.m->step(2 + i));
            k.commit();
            CHECK(k.state->stats().images == (i == 0));             // the first one's
            commits.push_back(k.shelf.written);
            k.open();                       // the bytes are the same after it
        }
        // An image after one more rule has that one, and pieces of what it is among.
        k.settings.least = 0;
        k.settings.part = 0;
        k.open();
        give(*k.m, many_rules(rules, rules + 1));
        REQUIRE(k.m->step(20));
        k.commit();
        CHECK(k.state->stats().images == 1);
        one_more.push_back(k.shelf.written);
        k.open();
        CHECK(k.m->rules() == rules + 1);
    }
    CHECK(std::ranges::max(commits) == std::ranges::min(commits));
    CHECK(commits[0] < 64);
    INFO(one_more[0] << " bytes with a hundred rules, " << one_more[1] << " with ten thousand");
    CHECK(one_more[1] < one_more[0] + 32'768);
}

TEST_CASE("what a fact is of is told a machine's record once", "[machine][state][facts]")
{
    Kept k;
    k.settings.least = 1 << 20;
    k.open();
    REQUIRE(k.m->declare(read(".decl r(a_column_with_a_long_name: number, another_one_with_a_long_name: number) input\n.decl kept(f: fact) state\n")));
    REQUIRE(k.m->step(1));
    k.commit();                         // the image
    std::vector<uint64_t> commits;
    for (int i = 0; i < 4; i++) {
        const auto fact = sql::parse_datalog(std::format("kept(fact r({}, 1)).", i), "t.dl", &k.m->declared());
        REQUIRE(fact);
        REQUIRE(k.m->add(fact->rules[0], "t.dl"));
        REQUIRE(k.m->step(2 + i));
        k.commit();
        commits.push_back(k.shelf.written);
        k.open();
    }
    CHECK(commits[0] > commits[1] + 50);
    CHECK(commits[1] == commits[3]);
    size_t rows = 0;
    k.m->rows(size_t(k.m->declared().find_rel("kept")), [&](auto) { rows++; });
    CHECK(rows == 4);
}

TEST_CASE("a machine's record counts what a step asked to suppose with its work, and says nothing of it", "[machine][state][supposed]")
{
    const std::string plain = ".decl e(x: number) event\n.decl s(x: number) event\n.decl i(x: number) input\n.decl square(x: number, y: number)\n.output square\n";
    const auto begin = [&](Kept& k, bool asks) {
        REQUIRE(k.m->declare(read(plain)));
        give(*k.m, "square(x, y) :- i(x), i(y), s(_).");
        if (asks) {
            REQUIRE(k.m->declare(read(Story::ASKS)));
            const auto ask = sql::parse_datalog("+sys_suppose(fact e(x), fact s(x), 100000) :- e(x).", "t.dl", &k.m->declared());
            REQUIRE(ask);
            REQUIRE(k.m->add(ask->rules[0], "t.dl"));
        }
        for (int x = 0; x < 100; x++) give(*k.m, std::format("i({}).", x));
        REQUIRE(k.m->step(0));
        k.commit();
    };
    // The least limit with which a step is made is its work.
    Kept one;
    one.settings.least = 1 << 30;
    one.open();
    begin(one, true);
    uint64_t work = 0;
    for (uint64_t by = uint64_t{1} << 20; by > 0; by /= 2) {
        REQUIRE(one.m->suppose());
        one.m->set_limits({.levels = {}, .work = work + by - 1});
        give(*one.m, "e(1).");
        if (!one.m->step(1)) work += by;
        REQUIRE(one.m->drop());
    }
    one.m->set_limits({});
    CHECK(work > 10'000);
    // An image is made once it takes more to make the steps again than `least`, 16 for a row.
    for (const auto& [least, image]: {std::pair{work * 16 - 1000, true}, std::pair{work * 16 + 1000, false}}) {
        Kept k;
        k.settings.least = 1 << 30;
        k.open();
        begin(k, true);
        REQUIRE(k.m->step(0));
        k.commit();
        k.settings.least = least;
        k.settings.part = 0;
        k.open();
        const auto images = k.state->stats().images;
        give(*k.m, "e(1).");
        REQUIRE(k.m->step(1));
        k.commit();
        CHECK(k.state->stats().images == images + image);
    }
    // The record has the step and what was given for it.
    std::vector<uint64_t> written;
    for (const bool asks: {false, true}) {
        Kept k;
        k.settings.least = 1 << 30;
        k.open();
        begin(k, asks);
        for (int i = 1; i < 3; i++) {
            give(*k.m, "e(1).");
            REQUIRE(k.m->step(i));
            k.commit();
        }
        written.push_back(k.shelf.written);
    }
    CHECK(written[0] == written[1]);
    lent().reset();
}

TEST_CASE("a machine's state: what is refused, and what is not kept", "[machine][state]")
{
    Kept k;
    const auto opened = [&](Machine& m) {
        MachineState s;
        const auto st = s.open(k.shelf, m);
        return st ? std::string(*st ? "there" : "none") : std::string(st.error().message());
    };
    CHECK_FALSE(k.open());
    CHECK(k.state->unsaved(*k.m));
    k.commit();
    CHECK_FALSE(k.state->unsaved(*k.m));
    CHECK(k.open());
    REQUIRE(k.m->declare(read(MANY)));
    give(*k.m, many_rules(0, 5) + "s(0, 5). e(1, 0).");
    REQUIRE(k.m->step(1));
    k.commit();

    // Into a machine that has something, and twice into one.
    Machine other;
    REQUIRE(other.declare(read(".decl x(a: number)\n")));
    CHECK_THAT(opened(other), ContainsSubstring("it goes into one that has nothing yet"));
    Machine twice;
    CHECK(opened(twice) == "there");
    CHECK_THAT(opened(twice), ContainsSubstring("once, and before anything is supposed"));
    // Not opened, not kept.
    MachineState none;
    CHECK_THAT(message(none.write(k.shelf, other)), ContainsSubstring("it was not opened"));

    // What is supposed is not kept till it is.
    REQUIRE(k.m->suppose());
    give(*k.m, "s(6, 6).");
    REQUIRE(k.m->step(2));
    CHECK_FALSE(k.state->unsaved(*k.m));
    k.commit();
    k.open();
    CHECK(k.m->suppositions() == 0);
    CHECK(*k.m->time() == 1);
    REQUIRE(k.m->suppose());
    give(*k.m, "s(6, 6).");
    REQUIRE(k.m->step(2));
    REQUIRE(k.m->keep());
    k.commit();
    k.open();
    CHECK(*k.m->time() == 2);
    CHECK(rows_of(*k.m, "s").contains(Row{6, 6}));

    // A refused budget leaves nothing of its text.
    CHECK_THAT(message(k.m->declare(read(".decl n(x: number, y: number)\n.budget e 3\n"))), ContainsSubstring("a budget is for a relation that rules derive"));
    CHECK(k.m->declared().find_rel("n") < 0);

    // Another format, and what is no state.
    circuit::SealedShelf sealed(k.shelf);
    const auto was = circuit::bytes_of(sealed, 0);
    REQUIRE(was);
    auto directory = *was;
    directory[0]++;
    REQUIRE(sealed.put(0, directory));
    Machine next;
    CHECK_THAT(opened(next), ContainsSubstring("the machine was kept in format 5, and this version of the program knows 4"));
    directory[0]--;
    directory.pop_back();
    REQUIRE(sealed.put(0, directory));
    Machine broken;
    CHECK_THAT(opened(broken), ContainsSubstring("the machine that was kept cannot be read: its directory"));
    k.shelf.now[0][0] ^= 1;
    Machine damaged;
    CHECK_THAT(opened(damaged), ContainsSubstring("value 0 of kind 0 is damaged"));
}

TEST_CASE("a machine in a file: a copy at any commit is that commit (S2)", "[machine][state][store]")
{
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / std::format("memoria-machine-{}", ::getpid());
    fs::remove_all(dir);
    fs::create_directories(dir);
    size_t opens = 0;
    for (const uint64_t seed: seeds(12)) {
        INFO("seed " << seed);
        Story story(seed);
        machine::StoredMachine::Settings settings;
        settings.state.least = seed % 3 ? 2000 : 0;
        settings.state.part = seed % 2 ? 0.5 : 5;
        settings.reader = deem::reader();
        const std::string path = dir / "machine", copy = dir / "copy";
        const auto open = [&](const std::string& p) {
            auto s = machine::StoredMachine::open(p, settings);
            if (!s) FAIL(s.error().message());
            opens++;
            return std::move(*s);
        };
        auto stored = open(path);
        CHECK(stored->is_new());
        story.begin(stored->machine());
        const auto commit = [&] {
            const auto st = stored->commit();
            if (!st) FAIL(st.error().message());
        };
        commit();
        size_t refused = 0;
        for (int i = 0; i < 12; i++) {
            const Given g = story.some(stored->machine().time().value_or(0), i == 0);
            refused += give(stored->machine(), g);
            if (story.dice(5)) REQUIRE(stored->machine().step(g.time));
            commit();
            fs::copy_file(path, copy, fs::copy_options::overwrite_existing);
            {
                const auto other = open(copy);
                CHECK_FALSE(other->is_new());
                same_now(stored->machine(), other->machine(), false, refused);
            }
            if (story.dice(3) == 0) {
                stored.reset();
                stored = open(path);
            }
        }
        stored.reset();
        fs::remove(path);
    }
    // What is not a machine's.
    const auto refused = [&](const std::string& p) {
        const auto s = machine::StoredMachine::open(p);
        return s ? std::string("opened") : std::string(s.error().message());
    };
    std::ofstream(dir / "text") << "not a store";
    CHECK_THAT(refused(dir / "text"), ContainsSubstring("is not a store of a machine"));
    // A type that is kept as a machine with rules: each open of the file gives the same, and a machine of it in another file is found by its name.
    {
        const auto message = [](const auto& t) { return t ? std::string("a type") : std::string(t.error().message()); };
        const std::string rules = dir / "type", machine = dir / "typed";
        CHECK_THAT(message(machine::StoredMachine::type(rules)), ContainsSubstring("there is no such file, and a type is read of one"));
        {
            const auto of = machine::StoredMachine::open(rules);
            REQUIRE(of);
            REQUIRE((*of)->machine().declare(read(MANY)));
            give((*of)->machine(), many_rules(0, 50));
            REQUIRE((*of)->commit());
        }
        for (int64_t t = 1; t < 4; t++) {
            const auto type = machine::StoredMachine::type(rules);
            REQUIRE(type);
            const auto of = machine::StoredMachine::open(machine, {}, *type);
            REQUIRE(of);
            CHECK((*of)->is_new() == (t == 1));
            CHECK((*of)->machine().rules() == 50);
            give((*of)->machine(), "s(1, 5). e(2, 1).");
            REQUIRE((*of)->machine().step(t));
            CHECK(rows_of((*of)->machine(), "s") == std::set<Row>{{1, 5}});
            CHECK((*of)->machine().time() == t);
            REQUIRE((*of)->commit());
        }
        CHECK_THAT(message(machine::StoredMachine::type(machine)), ContainsSubstring("and was opened without one"));
        const auto of = machine::StoredMachine::open(rules);
        REQUIRE(of);
        REQUIRE((*of)->machine().step(1));
        REQUIRE((*of)->commit());
    }
    CHECK_THAT(([&] {
        const auto t = machine::StoredMachine::type(dir / "type");
        return t ? std::string("a type") : std::string(t.error().message());
    })(), ContainsSubstring("a type is made of a machine that has made no step"));
    const auto one = machine::StoredMachine::open(dir / "one");
    REQUIRE(one);
    CHECK(refused(dir / "one") != "opened");
    CHECK(refused(dir / "nowhere" / "one") != "opened");
    CHECK(opens > 150);
    fs::remove_all(dir);
}

TEST_CASE("a machine's state with bytes that are not its own is refused, or is a machine", "[machine][state]")
{
    size_t refused = 0, opened = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        Kept k;
        k.settings.part = 1e9;
        Given of_type{0, {}, {}};
        if (seed / 2 % 2) k.type = story.type(of_type);
        k.open();
        if (k.type) REQUIRE(k.m->step(0));
        else story.begin(*k.m);
        for (int i = 0; i < 6; i++) {
            const Given g = story.some(k.m->time().value_or(0), i == 0);
            give(*k.m, g);
            if (auto st = k.m->step(g.time); !st) FAIL(st.error().message());
            if (i == 2 || i == 5) k.commit();
        }
        const auto whole = k.shelf.kept;
        k.open();
        const auto was = told(*k.m, true);
        for (int n = 0; n < 40; n++) {
            MapShelf shelf;
            shelf.now = whole;
            bool last = false;                  // without the last of the record it is that of a commit before
            for (size_t i = 1 + dice(2); i-- > 0 && !shelf.now.empty();) {
                auto it = std::next(shelf.now.begin(), ptrdiff_t(dice(shelf.now.size())));
                auto& v = it->second;
                switch (dice(6)) {
                    case 0: v[dice(v.size())] = uint8_t(dice(256)); break;
                    case 1: v[dice(v.size())] ^= uint8_t(1 << dice(8)); break;
                    case 2: v.resize(1 + dice(v.size())); break;
                    case 3: v.insert(v.begin() + ptrdiff_t(dice(v.size())), uint8_t(dice(2) ? 0xff : 0)); break;
                    case 4:
                        last = last || std::next(it) == shelf.now.end();
                        shelf.now.erase(it);
                        break;
                    default: std::swap(v, std::next(shelf.now.begin(), ptrdiff_t(dice(shelf.now.size())))->second);
                }
            }
            const auto one = k.type ? std::make_unique<Machine>(k.type) : std::make_unique<Machine>();
            Machine& m = *one;
            m.set_reader(deem::reader());
            MachineState state(k.settings);
            const auto st = state.open(shelf, m);
            if (!st) {
                refused++;
                continue;
            }
            opened++;
            if (last) continue;
            // A value that was put in its own place, or one that can be done without. A recursion that was cut is not where it was, if its rows are
            // derived again.
            if (state.stats().derived && story.decls.contains(".budget")) continue;
            const auto is = told(m, true);
            for (const auto& [name, lines]: was) {
                INFO(name);
                REQUIRE(is.at(name) == lines);
            }
            const Given g = story.some(m.time().value_or(0), false);
            for (const auto& [text, weight]: g.rules) (void)m.add(read(text).rules[0], "t.dl");
            (void)m.step(m.time().value_or(0));
            (void)state.write(shelf, m);
            state.done(m, true);
        }
    }
    INFO(refused << " refused, " << opened << " opened");
    CHECK(refused > opened * 10);
}

TEST_CASE("a machine that began with another's states is kept as one that did not (S1)", "[machine][state][begins]")
{
    size_t reopened = 0, had = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        const auto step = [&](Machine& m, int64_t at) {
            if (auto st = m.step(at); !st) FAIL(st.error().message());
        };
        Given of_type;
        const auto type = story.type(of_type);
        Machine was(type);
        int64_t time = 0;
        for (int i = 0; i < 4; i++) {
            Given g = story.some(time, i == 0);
            g.rules.clear();
            give(was, g);
            step(was, time = g.time);
        }
        // Two of the same rows, one of them on a shelf from the first on.
        Kept k;
        k.type = type;
        CHECK_FALSE(k.open());
        k.m->set_history(0);
        Machine twin(type);
        for (Machine* const m: {k.m.get(), &twin}) {
            for (size_t r = 0; r < was.declared().rels.size(); r++) {
                const auto& of = was.declared().rels[r];
                if (of.is != ee::RelKind::state && of.is != ee::RelKind::timer) continue;
                was.rows(r, [&](auto row) {
                    REQUIRE(m->change(size_t(m->declared().find_rel(of.name)), in_words_of(*m, was, of, row), 1));
                    had++;
                });
            }
            if (auto st = m->begin(time); !st) FAIL(st.error().message());
        }
        for (int i = 0; i < 6; i++) {
            const Given given = [&] {
                Given g = story.some(time, false);
                g.rules.clear();
                return g;
            }();
            // What is given after the last step is kept too.
            if (dice(2)) {
                give(*k.m, given);
                REQUIRE(k.commit());
            }
            else {
                if (i == 0 && dice(3) == 0) {               // a commit that fails, and the next one
                    k.shelf.left = dice(3);
                    (void)k.commit();
                }
                REQUIRE(k.commit());
                give(*k.m, given);
            }
            if (dice(2) && k.shelf.kept.size()) {
                REQUIRE(k.commit());
                CHECK(k.open());
                reopened++;
            }
            give(twin, given);
            time = given.time;
            step(*k.m, time);
            step(twin, time);
            same_now(*k.m, twin, false, false);
        }
    }
    INFO(reopened << " times opened, " << had << " rows to begin with");
    CHECK(reopened > 200);
    CHECK(had > 500);
}

TEST_CASE("a machine of a type is kept without the type's rules, and with the type's name", "[machine][state][typed]")
{
    const std::string rules = MANY + many_rules(0, 5) + "+s(x, n) :- e(x, n).\n";
    const auto type = type_of(read(rules)), again = type_of(read(rules)), other = type_of(read(rules + "a(x, 77) :- e(x, 7).\n"));
    CHECK(type->name() == again->name());
    CHECK(type->name() != other->name());
    Kept k;
    k.type = type;
    CHECK_FALSE(k.open());
    give(*k.m, "s(0, 5). e(1, 0).");
    REQUIRE(k.m->step(1));
    REQUIRE(k.commit());
    const auto opened = [&](std::shared_ptr<const circuit::MachineType> of) {
        Machine m = of ? Machine(std::move(of)) : Machine();
        MachineState s;
        const auto st = s.open(k.shelf, m);
        return st ? std::string(*st ? "there" : "none") : std::string(st.error().message());
    };
    const auto is = [](const auto& t) { return t->name().to_string().substr(0, 8); };
    CHECK(opened(type) == "there");
    CHECK(opened(again) == "there");
    CHECK(opened(other) == std::format("the machine is of the type {}, and was opened with the type {}", is(type), is(other)));
    CHECK(opened(nullptr) == std::format("the machine is of the type {}, and was opened without one", is(type)));
    const auto kept_of = MachineState::type_of(k.shelf);
    REQUIRE(kept_of);
    CHECK(*kept_of == std::optional(type->name()));
    // Of the rules' texts there is nothing on the shelf, but for those of its own.
    const auto rules_there = [&] { return std::ranges::count_if(k.shelf.kept, [](const auto& v) { return v.first >> 56 == 5; }); };
    CHECK(rules_there() == 0);
    k.settings.least = 0;
    k.settings.part = 0;
    REQUIRE(k.open());
    give(*k.m, "a(x, 78) :- e(x, 8).");
    REQUIRE(k.m->remove(1));                        // and one of the type's is not in this machine
    REQUIRE(k.m->step(2));
    REQUIRE(k.commit());
    CHECK(rules_there() == 1);
    REQUIRE(k.open());
    CHECK_FALSE(k.m->rule(1));
    CHECK(k.m->rules() == type->machine().rules());
    CHECK(Machine(type).rule(1));
    // One without a type.
    Kept alone;
    alone.open();
    give(*alone.m, "");
    REQUIRE(alone.commit());
    Machine m(type);
    MachineState s;
    const auto st = s.open(alone.shelf, m);
    REQUIRE_FALSE(st);
    CHECK(st.error().message() == std::format("the machine is of no type, and was opened with the type {}", is(type)));
    const auto none = MachineState::type_of(alone.shelf);
    REQUIRE(none);
    CHECK_FALSE(*none);
}

// The type's rules for `r` are certain; one of the machine's own rests on an open state, so what fills `r` reads another relation here than there
// (docs/deem-exceptions-design.md, 4).
TEST_CASE("a machine of a type is kept with a second side for a relation with a key that the type has", "[machine][state][typed][key]")
{
    const std::string decls = ".decl s(x: number) state\n.decl u(x: number) state open\n.decl r(x: number, y: number) key x\n.decl v(x: number, y: number) key x\n";
    const std::string rules = decls + "may u(x) :- s(x).\none: r(x, 1) :- s(x).\none: v(x, 1) :- s(x).\n";
    Kept k;
    k.type = type_of(read(rules));
    k.settings.least = 0;
    k.settings.part = 0;
    k.open();
    Machine alone;
    REQUIRE(alone.declare(read(rules)));
    for (const auto& r: read(rules).rules) REQUIRE(alone.add(r, "t.dl"));
    const auto both = [&](const std::string& text, int64_t time) {
        for (Machine* const m: {&alone, k.m.get()}) {
            for (const auto& r: read(decls + text).rules) REQUIRE(m->add(r, "t.dl"));
            REQUIRE(m->step(time));
        }
        same_now(alone, *k.m, false, false);
        REQUIRE(k.commit());
        REQUIRE(k.open());
        same_now(alone, *k.m, false, false);
    };
    both("s(1). s(2).", 1);
    both("two: r(x, 2) :- s(x), u(x).", 2);
    CHECK(k.m->has_sides(size_t(k.m->declared().find_rel("r"))));
    both("s(3). s(4). u(3).", 3);
    both("!u(4). u(1).", 4);
    both("s(5).", 5);
    CHECK(rows_of(*k.m, "r") == Set{Row{4, 1}});
    CHECK(rows_of(*k.m, "v").size() == 5);
}

TEST_CASE("what a machine of a type has on the shelf is by its rows, whatever rules there are (T3)", "[machine][state][typed]")
{
    std::vector<uint64_t> image, commit;
    for (const size_t rules: {size_t{100}, size_t{10'000}}) {
        Kept k;
        k.settings.least = 1 << 20;
        k.type = type_of(read(MANY + many_rules(0, rules)));
        k.open();
        give(*k.m, "s(1, 5). s(2, 5). s(3, 5). e(1, 3).");
        REQUIRE(k.m->step(1));
        k.commit();
        image.push_back(k.shelf.written);
        REQUIRE(k.open());
        give(*k.m, "e(1, 3).");
        REQUIRE(k.m->step(2));
        k.commit();
        commit.push_back(k.shelf.written);
        CHECK(k.state->stats().images == 0);
        REQUIRE(k.open());
        CHECK(k.state->stats().steps == 1);
        CHECK_FALSE(k.state->stats().derived);
    }
    INFO(image[0] << " and " << image[1] << " bytes an image, " << commit[0] << " and " << commit[1] << " a commit");
    CHECK(image[1] < image[0] + 200);
    CHECK(image[0] < 4096);
    CHECK(commit[0] == commit[1]);
}

TEST_CASE("a text that cannot be read: the machine is as it was, or says that it is of no use (C4)", "[machine][state]")
{
    size_t failed = 0, as_was = 0, of_no_use = 0;
    for (const uint64_t seed: seeds(300, {40663, 40867, 91645, 342097})) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        Kept k;
        k.apart = true;
        k.settings = {.part = 0, .least = 0};           // each commit is an image: only what came since has its text in memory
        Given of_type{0, {}, {}};
        if (seed / 2 % 2) k.type = story.type(of_type);
        Machine m;
        m.set_history(1000);
        story.rules_of_all(m);
        size_t refused = give(m, of_type);
        REQUIRE(m.step(0));
        k.open();
        if (!k.type) story.rules_of_all(*k.m);
        REQUIRE(k.m->step(0));
        REQUIRE(k.commit());
        std::vector<std::function<Expected<void>(Machine&)>> since;     // the last commit
        int steps = 0;
        bool begins = true;
        std::string log = story.decls;
        // As the lone machine does, and at times the shelf fails first.
        const auto both = [&](const std::string& what, std::function<Expected<void>(Machine&)> fn) {
            log += what + "\n";
            INFO(log);
            for (bool again = dice(2); again;) {
                again = false;
                k.last.left = dice(3);
                k.last.failed = false;
                const auto st = fn(*k.m);
                k.last.left = ~size_t{0};
                if (!k.last.failed) {
                    // It is done, or is refused for what it is, and the other says so too.
                    const auto its = fn(m);
                    REQUIRE((st ? "" : std::string(st.error().message())) == (its ? "" : std::string(its.error().message())));
                    since.push_back(std::move(fn));
                    return bool(st);
                }
                failed++;
                REQUIRE_FALSE(st);
                CHECK_THAT(std::string(st.error().message()), ContainsSubstring("the shelf fell down"));
                if (k.m->usable()) {
                    as_was++;
                    log += "  not read, as it was\n";
                }
                else {
                    of_no_use++;
                    log += "  not read, of no use\n";
                    const auto step = k.m->step(1000);
                    REQUIRE_FALSE(step);
                    CHECK(error_code(step.error()) == ErrorCode::CONFLICT);
                    REQUIRE_FALSE(k.state->write(k.shelf, *k.m));
                    REQUIRE(k.open());
                    for (const auto& f: since) (void)f(*k.m);
                }
                INFO(log);
                same_now(m, *k.m, false, refused, true);
            }
            const auto st = fn(*k.m), its = fn(m);
            REQUIRE((st ? "" : std::string(st.error().message())) == (its ? "" : std::string(its.error().message())));
            since.push_back(std::move(fn));
            return bool(st);
        };
        for (int move = 0; move < 25; move++) {
            const size_t what = dice(10);
            if (what < 6) {
                const Given g = story.some(m.time().value_or(0), std::exchange(begins, false));
                for (const auto& [text, w]: g.rules) {
                    refused += !both((w > 0 ? "  + " : "  - ") + text, [text, w](Machine& to) -> Expected<void> {
                        if (w < 0) return to.remove(read(text).rules[0], "t.dl");
                        LOGOS_TRY(const auto notes, to.add(read(text).rules[0], "t.dl"));
                        (void)notes;
                        return {};
                    }) && w > 0;
                }
                for (const auto& [n, text, w]: g.programs) log += std::format("  {}program {}: {}\n", w > 0 ? "+" : "-", n, text);
                for (const auto& [rel, levels, w]: g.budgets) log += std::format("  {}budget {} {}\n", w > 0 ? "+" : "-", rel, levels);
                for (Machine* const to: {&m, k.m.get()}) give(*to, Given{0, {}, g.facts, g.programs, g.budgets});
                since.push_back([facts = Given{0, {}, g.facts, g.programs, g.budgets}](Machine& to) -> Expected<void> {
                    give(to, facts);
                    return {};
                });
                // One that changes the program looks at rules.
                both(std::format("step {}", g.time), [at = g.time](Machine& to) { return to.step(at); });
                steps++;
            }
            else if (what < 7) both("take_back", [](Machine& to) { return to.take_back(); });
            else if (what < 8 && steps > 0) {
                both("back", [](Machine& to) { return to.back(); });
                steps--;
            }
            else if (what < 9) {
                const auto numbers = m.numbers();
                if (numbers.empty()) continue;
                const uint64_t n = numbers[dice(numbers.size())];
                both(std::format("remove {}", n), [n](Machine& to) { return to.remove(n); });
            }
            else {
                log += "commit\n";
                REQUIRE(k.commit());
                if (!k.state->unsaved(*k.m)) {
                    since.clear();
                    steps = 0;
                }
            }
            INFO(log);
            same_now(m, *k.m, false, refused, true);
        }
        // What only looks is not of no use after it.
        REQUIRE(k.commit());
        for (const uint64_t n: k.m->numbers()) {
            k.last.left = 0;
            k.last.failed = false;
            const auto told = k.m->rule(n);
            CHECK(bool(told) == !k.last.failed);
            CHECK(k.m->place_of(n));
            CHECK(k.m->usable());
            k.last.left = ~size_t{0};
        }
    }
    INFO(failed << " times a text could not be read, " << as_was << " machines were as before, " << of_no_use << " of no use");
    CHECK((seeds(300).size() < 300 || (as_was > 100 && of_no_use > 0)));
}

TEST_CASE("why a text closes a circle: only the rules on it are read", "[machine][state]")
{
    const auto read = [](const std::string& text) {
        auto p = sql::parse_datalog(text, "t.dl");
        if (!p) FAIL(p.error().message());
        return std::move(*p);
    };
    Kept k;
    k.apart = true;
    k.settings = {.part = 0, .least = 0};
    k.open();
    const auto p = read(".decl i(x: number)\n.input i\n.decl j(x: number)\n.decl h(x: number)\n.decl g(x: number)\n.decl f(x: number) demand\n.decl over(x: number)\n"
                        ".decl why(w: symbol) state\n+why(w) :- sys_refused(_, w).\n"
                        "j(x) :- i(x).\nh(x) :- j(x).\ng(x) :- h(x).\nf(x) :- g(x).\nover(x) :- h(x).\nover(x) :- i(x).\n");
    REQUIRE(k.m->declare(p));
    for (const auto& r: p.rules) REQUIRE(k.m->add(r, "t.dl"));
    REQUIRE(k.m->step(0));
    REQUIRE(k.commit());
    REQUIRE(k.open());
    const auto rel = [&](const char* name) { return size_t(k.m->declared().find_rel(name)); };
    const Word cells[] = {k.m->symbols().intern("p"), k.m->symbols().intern("h(x) :- i(x), !g(x).")};
    REQUIRE(k.m->change(rel("sys_program"), cells, 1));
    // Those of h and of g; j is below them, and over above.
    k.last.left = 2;
    k.last.failed = false;
    const auto st = k.m->step(1);
    CHECK_FALSE(k.last.failed);
    k.last.left = ~size_t{0};
    if (!st) FAIL(st.error().message());
    REQUIRE(k.m->step(2));
    std::string why;
    k.m->rows(rel("why"), [&](auto row) { why += k.m->symbols().text(row[0]); });
    CHECK(why == "{p}:1:1: the rule closes a circle through a negation:\n  h reads g, negated ({p}:1:1)\n  g reads h (t.dl:12:1)" + IF_MEANT);
}

TEST_CASE("what a text declared in a step that was taken back is declared in the machine that is opened again", "[machine][state][program]")
{
    const auto read = [](const std::string& text) {
        auto p = sql::parse_datalog(text, "t.dl");
        if (!p) FAIL(p.error().message());
        return std::move(*p);
    };
    for (const std::string how: {"back", "supposed", "refused"}) {
        INFO(how);
        Kept k;
        k.settings = {.part = 1e9, .least = 1 << 20};   // no image: the record says it all
        k.open();
        const auto p = read(".decl i(x: number)\n.input i\n.decl n(x: number)\n.decl t(x: number) state\n+t(x) :- sys_program(_, _), i(x).\nn(x) :- i(x).\nn(x + 1) :- n(x), x < 100.\n");
        REQUIRE(k.m->declare(p));
        for (const auto& r: p.rules) REQUIRE(k.m->add(r, "t.dl"));
        REQUIRE(k.m->step(0));
        REQUIRE(k.commit());
        const auto rel = [&](const std::string& name) { return size_t(k.m->declared().find_rel(name)); };
        const Word cells[] = {k.m->symbols().intern("p"), k.m->symbols().intern(".decl mine(x: number) state n(x) :- mine(x).")};
        const Word one[] = {1};
        if (how == "supposed") REQUIRE(k.m->suppose());
        REQUIRE(k.m->change(rel("sys_program"), cells, 1));
        if (how == "refused") {
            REQUIRE(k.m->change(rel("i"), one, 1));
            k.m->set_limits({.levels = {}, .work = 20});
            REQUIRE_FALSE(k.m->step(1));
            k.m->set_limits({});
            REQUIRE(k.m->take_back());
        }
        else REQUIRE(k.m->step(1));
        if (how == "back") {
            REQUIRE(k.m->back());
            REQUIRE(k.m->take_back());
        }
        if (how == "supposed") REQUIRE(k.m->drop());
        const size_t mine = rel("mine");
        REQUIRE(mine < k.m->declared().rels.size());
        const Word two[] = {2};
        REQUIRE(k.m->change(mine, two, 1));
        REQUIRE(k.m->step(2));
        REQUIRE(k.commit());
        REQUIRE(k.open());
        CHECK(rel("mine") == mine);
        size_t rows = 0;
        k.m->rows(mine, [&](auto row) { rows += row[0] == 2; });
        CHECK(rows == 1);
        CHECK(k.m->rules() == 3);
    }
}

TEST_CASE("a machine whose budgets are all gone has its rows when it is opened again", "[machine][state][program][budget]")
{
    const auto p = sql::parse_datalog(".decl i(x: number)\n.input i\n.decl n(x: number)\n.decl a(x: number) action\n.decl b(x: number) state\n+b(x) :- sys_budget(_, x).\nn(x) :- i(x).\nn(x + 1) :- n(x), x < 9.\n"
                                      "a(x) :- now(_), i(x), !n(x).\n", "t.dl");
    REQUIRE(p);
    Kept k;
    k.open();
    REQUIRE(k.m->declare(*p));
    for (const auto& r: p->rules) {
        if (const auto st = k.m->add(r, "t.dl"); !st) FAIL(st.error().message());
    }
    const auto budget = [&](int weight) {
        const Word row[] = {k.m->symbols().intern("n"), flow::word_of_int(3)};
        REQUIRE(k.m->change(size_t(k.m->declared().find_rel("sys_budget")), row, weight));
    };
    budget(1);
    REQUIRE(k.m->step(1));
    budget(-1);
    REQUIRE(k.m->step(2));
    REQUIRE(k.commit());
    REQUIRE(k.open());
    CHECK_FALSE(k.state->stats().derived);
}

TEST_CASE("a budget from a row goes, and the program's own holds again, though the machine was closed between", "[machine][state][program][budget]")
{
    Kept k;
    k.settings = {.part = 0, .least = 0};
    k.open();
    const std::string decls = ".decl i(x: number)\n.input i\n.decl n(x: number)\n.decl w(x: number)\n.budget n 3\n";
    const auto put = [&](const std::string& text) {
        const auto p = sql::parse_datalog(text, "t.dl", &k.m->declared());
        REQUIRE(p);
        REQUIRE(k.m->declare(*p));
        for (const auto& r: p->rules) {
            if (const auto st = k.m->add(r, "t.dl"); !st) FAIL(st.error().message());
        }
    };
    int64_t time = 0;
    const auto again = [&] {
        REQUIRE(k.m->step(++time));
        REQUIRE(k.commit());
        REQUIRE(k.open());
    };
    const auto row = [&](const std::string& of, int weight) {
        const Word row[] = {k.m->symbols().intern(of), flow::word_of_int(5)};
        REQUIRE(k.m->change(size_t(k.m->declared().find_rel("sys_budget")), row, weight));
    };
    const auto budget = [&](const std::string& of) { return k.m->budget(size_t(k.m->declared().find_rel(of))); };
    put(decls + "n(x) :- i(x).\nn(x + 1) :- n(x), x < 9.\nw(x) :- n(x).\nw(x + 1) :- w(x), x < 9.\n");
    again();
    // Named by nobody till now.
    put(".decl a(x: number) action\na(x) :- now(_), sys_budget(_, x).\n");
    row("n", 1);
    row("w", 1);
    again();
    CHECK(budget("n") == 5);
    CHECK(budget("w") == 5);
    row("n", -1);
    row("w", -1);
    again();
    CHECK(budget("n") == 3);
    CHECK(budget("w") == std::nullopt);
}

TEST_CASE("the first budget in a machine is of a relation that its type does not have", "[machine][state][typed][budget]")
{
    const std::string decls = ".decl i(x: number)\n.input i\n.decl n(x: number)\n.decl a(x: number) action\n";
    Kept k;
    k.settings = {.part = 0, .least = 0};
    k.type = type_of(read(decls + "n(x) :- i(x), x > 3.\nn(x + 1) :- n(x), x < 9.\na(x) :- now(_), i(x), !n(x).\n"));
    k.open();
    const auto p = sql::parse_datalog(".decl w(x: number)\n.budget w 2\nw(x) :- i(x).\nw(x + 1) :- w(x), x < 9.\n", "o.dl", &k.m->declared());
    REQUIRE(p);
    REQUIRE(k.m->declare(*p));
    for (const auto& r: p->rules) REQUIRE(k.m->add(r, "o.dl"));
    const Word row[] = {flow::word_of_int(1)};
    REQUIRE(k.m->change(size_t(k.m->declared().find_rel("i")), row, 1));
    REQUIRE(k.m->step(1));
    const auto was = told(*k.m, false);
    REQUIRE(k.commit());
    REQUIRE(k.open());
    CHECK_FALSE(k.state->stats().derived);
    CHECK(told(*k.m, false) == was);
}

TEST_CASE("a rule of a type that somebody else has too keeps both places", "[machine][state][typed][program]")
{
    const std::string rules = ".decl i(x: number)\n.input i\n.decl n(x: number)\nn(x) :- i(x).\n";
    Kept k;
    k.settings = {.part = 0, .least = 0};
    k.type = type_of(read(rules));
    k.open();
    const auto rule = read(rules).rules[0];
    const uint64_t number = k.m->numbers()[0];
    REQUIRE(k.m->add(rule, "own.dl"));
    REQUIRE(k.m->step(1));
    REQUIRE(k.commit());
    REQUIRE(k.open());
    REQUIRE(k.m->rule(number));
    CHECK(k.m->rule(number)->times == 2);
    REQUIRE(k.m->remove(rule, "t.dl"));
    CHECK(k.m->rule(number)->place == "own.dl:4:1");
}

TEST_CASE("a rule that stays since its text cannot be read is no change: the machine can be asked", "[machine][state]")
{
    const auto p = read(".decl i(x: number)\n.input i\n.decl n(x: number)\n.decl d(x: number) demand\nn(x) :- i(x).\nd(x) :- i(x), x > 1.\n");
    Kept k;
    k.apart = true;
    k.settings = {.part = 0, .least = 0};
    k.open();
    REQUIRE(k.m->declare(p));
    for (const auto& r: p.rules) REQUIRE(k.m->add(r, "t.dl"));
    REQUIRE(k.m->step(1));
    REQUIRE(k.commit());
    REQUIRE(k.open());
    const auto asks = [&] {
        const std::optional<Word> any[] = {std::nullopt};
        return bool(k.m->ask(size_t(k.m->declared().find_rel("d")), any, [](auto) {}));
    };
    CHECK(asks());
    k.last.left = 0;
    const auto st = k.m->remove(p.rules[0], "t.dl");
    k.last.left = ~size_t{0};
    REQUIRE_FALSE(st);
    CHECK_THAT(std::string(st.error().message()), ContainsSubstring("the shelf fell down"));
    REQUIRE(k.m->usable());
    CHECK(asks());
    REQUIRE(k.m->remove(p.rules[0], "t.dl"));
    CHECK_FALSE(asks());
}

TEST_CASE("a relation that is in no recursion any more loses its rows at once, whatever its budget", "[machine][state][budget]")
{
    const auto p = sql::parse_datalog(".decl i(x: number)\n.input i\n.decl n(x: number)\n.budget n 2\nn(x) :- i(x).\nn(x + 1) :- n(x), x < 9.\n", "t.dl");
    REQUIRE(p);
    Kept k;
    k.open();
    REQUIRE(k.m->declare(*p));
    for (const auto& r: p->rules) {
        if (const auto st = k.m->add(r, "t.dl"); !st) FAIL(st.error().message());
    }
    const Word row[] = {flow::word_of_int(1)};
    REQUIRE(k.m->change(size_t(k.m->declared().find_rel("i")), row, 1));
    for (int t = 1; t < 9; t++) REQUIRE(k.m->step(t));
    CHECK(told(*k.m, false)["n"].size() == 9);
    REQUIRE(k.m->remove(p->rules[1], "t.dl"));
    REQUIRE(k.m->step(9));
    CHECK(told(*k.m, false)["n"].size() == 1);
    CHECK(told(*k.m, false)["sys_unfinished"].empty());
    REQUIRE(k.commit());
    REQUIRE(k.open());
    CHECK_FALSE(k.state->stats().derived);
    CHECK(told(*k.m, false)["n"].size() == 1);
}

TEST_CASE("machines that have made no step are kept as they are", "[machine][state][typed]")
{
    size_t opens = 0;
    for (const uint64_t seed: seeds(200)) {
        INFO("seed " << seed);
        Story story(seed);
        Kept k;
        k.settings.derive = !story.decls.contains(".budget") && seed / 4 % 2;
        k.settings.least = seed / 8 % 2 ? 0 : 1 << 20;
        Machine alone;
        story.rules_of_all(alone);
        Given of_type{0, {}, {}};
        if (seed / 2 % 2) k.type = story.type(of_type);
        k.open();
        if (!k.type) story.rules_of_all(*k.m);
        size_t refused = give(alone, of_type);
        for (int i = 0; i < 4; i++) {
            const Given g = story.some(0, i == 0);
            refused += give(alone, g);
            give(*k.m, g);
            REQUIRE(k.commit());
            if (story.dice(3)) {
                REQUIRE(k.open());
                CHECK_FALSE(k.m->time());
                opens++;
            }
        }
        for (int i = 0; i < 4; i++) {
            const Given g = story.some(i, false);
            for (Machine* const m: {&alone, k.m.get()}) {
                refused += give(*m, g);
                if (auto st = m->step(g.time + i); !st) FAIL(st.error().message());
            }
            same_now(alone, *k.m, false, refused);
            REQUIRE(k.commit());
            if (story.dice(2)) REQUIRE(k.open());
            same_now(alone, *k.m, false, refused);
        }
    }
    CHECK((seeds(200).size() < 200 || opens > 300));
}

namespace {

const std::string OLD = R"(
.type Item = [name: symbol, n: number]
.decl come(who: symbol, what: Item) event
.decl has(who: symbol, what: Item) state
.decl edge(x: number, y: number) state
.decl path(x: number, y: number)
.decl far(x: number) demand
.decl ring(at: number, who: symbol) timer
.decl i(x: number) input
.decl tell(who: symbol, n: number) action
.decl did(phase: symbol, came: number) action
.decl lost(who: symbol) action
.phase take
.phase answer
.phase look
.budget path 2
.phase take
+has(w, i) :- come(w, i), i = [_, n], n > 1.
+ring(t + 2, w) :- come(w, _), now(t).
+edge(n, n + 1) :- come(_, [_, n]).
.phase answer
tell(w, n) :- +has(w, [_, n]), !i(n).
tell(cat(w, "!"), x) :- ring(_, w), far(x).
far(y) :- path(x, y), i(x).
path(x, y) :- edge(x, y).
path(x, z) :- edge(x, y), path(y, z).
-has(w, i) :- ring(_, w), has(w, i).
.phase look
did(p, c) :- sys_fired(p, _, c, _), c > 1.
lost(w) :- sys_unanswered_come(w, _).
i(3).
)";

// What it has done; `kept`: after the first part, for an image, and after the second, for a record.
void did_then(Machine& m, const std::function<void()>& kept)
{
    const auto p = read(OLD);
    REQUIRE(m.declare(p));
    for (const auto& r: p.rules) REQUIRE(m.add(r, "old.dl"));
    const auto step = [&](int64_t at, const std::string& facts) {
        for (const auto& r: read(OLD + facts).rules | std::views::drop(p.rules.size())) REQUIRE(m.add(r, "t.dl"));
        REQUIRE(m.step(at));
    };
    step(0, "edge(3, 4). edge(4, 5). i(2).");
    step(1, "come(\"ann\", [\"hat\", 3]). come(\"bob\", [\"box\", 1]).");
    step(2, "come(\"cat\", [\"pen\", 5]).");
    kept();
    step(3, "come(\"ann\", [\"new one\", 7]). i(7).");
    step(4, "edge(9, 3).");
    kept();
}

}

// The file is one of the build before `now`: MEMORIA_TEST_WRITE_OLD=1 writes one as this build does.
TEST_CASE("a machine that was kept in an older format is opened", "[machine][state]")
{
    for (const int format: {1, 2, 3}) {
        INFO("format " << format);
        const auto name = std::filesystem::path(MEMORIA_CIRCUIT_STEPS) / std::format("../old/format{}.txt", format);
        Machine alone;
        if (std::getenv("MEMORIA_TEST_WRITE_OLD")) {
            Kept k;
            k.settings.least = 1 << 20;
            k.open();
            did_then(*k.m, [&] { REQUIRE(k.commit()); });
            std::ofstream out(name);
            for (const auto& [number, value]: k.shelf.kept) {
                out << number << " ";
                for (const uint8_t b: value) out << std::format("{:02x}", b);
                out << "\n";
            }
        }
        did_then(alone, [] {});
        alone.set_history(1000);
        Kept k;
        k.settings.least = 1 << 20;
        std::ifstream in(name);
        REQUIRE(in);
        for (std::string number, hex; in >> number >> hex;) {
            auto& v = k.shelf.kept[std::stoll(number)];
            for (size_t i = 0; i < hex.size(); i += 2) v.push_back(uint8_t(std::stoul(hex.substr(i, 2), nullptr, 16)));
        }
        REQUIRE(k.open());
        CHECK(k.state->stats().steps == 2);
        CHECK_FALSE(k.state->stats().derived);
        // The first two had no conditions for recursions that are cut: rules that act have got them, and the rows of these come with the next step.
        same_now(alone, *k.m, false, false);
        // It goes on as the other does, is kept as this build keeps it, and opened again.
        for (int64_t t = 5; t < 9; t++) {
            for (Machine* const m: {&alone, k.m.get()}) {
                for (const auto& r: read(OLD + (t == 5 ? "come(\"dan\", [\"x\", 4])." : t == 6 ? "edge(5, 6)." : "come(\"bob\", [\"hat\", 9]).")).rules | std::views::drop(read(OLD).rules.size())) {
                    REQUIRE(m->add(r, "t.dl"));
                }
                REQUIRE(m->step(t));
            }
            same_now(alone, *k.m, true, false);
            if (t == 6) {
                k.settings.least = 0;
                k.settings.part = 0;
            }
            REQUIRE(k.commit());
            REQUIRE(k.open());
            same_now(alone, *k.m, true, false);
        }
    }
}
