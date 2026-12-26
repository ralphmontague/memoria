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

// A machine on a shelf, that can be closed.
struct Kept {
    MapShelf shelf;
    MachineState::Settings settings{};
    std::unique_ptr<Machine> m{};
    std::unique_ptr<MachineState> state{};
    bool settled{true};                 // the image that there is

    bool open()
    {
        shelf.now = shelf.kept;
        m = std::make_unique<Machine>();
        state = std::make_unique<MachineState>(settings);
        const auto there = state->open(shelf, *m);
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
        if (state->stats().images > images) settled = state->stats().settled;
        shelf.left = ~size_t{0};
        return bool(st);
    }
};

// Both say the same, and with `sizes` hold as much. `refused`: rules were, of which a record says nothing; what one asked of a phase is told from then on
// where it was refused.
void same_now(Machine& m, Machine& twin, bool sizes, bool refused)
{
    REQUIRE(twin.declared().rels.size() == m.declared().rels.size());
    const auto is = told(twin, true), want = told(m, true);
    for (const auto& [n, l]: want) {
        INFO(n);
        if (refused && n.starts_with("sys_unanswered") && is.at(n).empty()) continue;
        REQUIRE(is.at(n) == l);
    }
    REQUIRE(twin.numbers(0) == m.numbers(0));
    for (const uint64_t n: m.numbers(0)) {
        const auto a = *m.rule(n), b = *twin.rule(n);
        REQUIRE(std::tie(b.place, b.text, b.phase, b.head, b.reads, b.times) == std::tie(a.place, a.text, a.phase, a.head, a.reads, a.times));
    }
    if (sizes) {
        const auto a = m.circuit().sizes(), b = twin.circuit().sizes();
        REQUIRE(b.tokens == a.tokens);
        REQUIRE(b.facts == a.facts);
    }
}

}

TEST_CASE("a machine that was closed goes on as one that was not (S1, S2, S3)", "[machine][state]")
{
    size_t opens = 0, crashes = 0, images = 0, derived = 0, full = 0, steps = 0, backs = 0, supposed = 0, again = 0, whys = 0, later = 0, unsettled = 0;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Story story(seed);
        Dice& dice = story.dice;
        Kept k;
        // Whether the rows are derived again, as after another build; a recursion that was cut is then not where it was.
        k.settings.derive = !story.decls.contains(".budget") && dice(3) == 0;
        std::tie(k.settings.part, k.settings.least) = std::array{std::pair{0.0, uint64_t{0}}, std::pair{1e9, uint64_t{0}}, std::pair{0.5, uint64_t{300}},
                                                                 std::pair{3.0, uint64_t{0}}}[dice(4)];
        // What was asked for leaves its form's rules in the machine that was asked, and another build may have other tables.
        const bool sizes = !story.demand && !k.settings.derive;
        Machine m;
        m.set_history(1000);
        story.begin(m);
        REQUIRE_FALSE(k.open());
        // What was done since the last commit, to be done again after a crash.
        struct Done {
            std::function<void(Machine&)> fn;
            int steps;                                  // made, or gone back over
            char is{};                                  // (, ) or -: a supposition begins, is kept or dropped
        };
        std::vector<Done> since;
        size_t firm = 0;                                // of those, before the first supposition that there is
        std::string log = story.decls + std::format("part {} least {} derive {}\n", k.settings.part, k.settings.least, k.settings.derive);
        const auto both = [&](std::function<void(Machine&)> fn, int made = 0, char is = 0) {
            INFO(log);
            fn(m);
            fn(*k.m);
            since.push_back({std::move(fn), made, is});
        };
        // What goes back over a step that is older than the last commit cannot be done again after a crash: an open begins a history.
        const auto past = [&] {
            int n = 0;
            std::vector<int> before;
            return std::ranges::any_of(since, [&](const Done& d) {
                n += d.steps;
                if (d.is == '(') before.push_back(n);
                if (d.is == ')' || d.is == '-') {
                    if (d.is == '-') n = before.back();
                    before.pop_back();
                }
                return n < 0;
            });
        };
        // As Story::made does.
        {
            const auto made = [&](Machine& to) { story.begin(to); };
            made(*k.m);
            since.push_back({made, 1});
        }
        size_t marks = 0, refused = 0;
        int relations = 0;
        const auto close = [&](bool crash) {
            INFO(log);
            if (!crash) {
                log += "commit\n";
                if (dice(6) == 0) k.shelf.left = dice(40);
                if (!k.commit()) {
                    log += "  full\n";
                    full++;
                    same_now(m, *k.m, sizes && !refused, refused);
                    REQUIRE(k.commit());
                }
                // What is supposed waits, and so does all if there has to be an image.
                if (!k.state->unsaved(*k.m)) {
                    since.erase(since.begin(), marks ? since.begin() + ptrdiff_t(firm) : since.end());
                    firm = 0;
                }
                same_now(m, *k.m, sizes && !refused, refused);
                if (dice(2) || past()) return;
            }
            images += k.state->stats().images;
            log += crash ? "crash\n" : "open\n";
            const bool there = k.open();
            opens++;
            crashes += crash;
            if (there) {
                REQUIRE(k.state->stats().derived == (k.settings.derive || !k.settled));
                unsettled += !k.settled;
                again += k.state->stats().steps;
                derived += k.settings.derive;
            }
            for (const auto& d: since) d.fn(*k.m);
            same_now(m, *k.m, sizes && !refused, refused);
        };
        for (int move = 0; move < 30; move++) {
            const size_t what = dice(12);
            if (what < 5) {
                const Given g = story.some(m.time().value_or(0), story.texts.empty());
                for (const auto& [r, w]: g.rules) log += (w > 0 ? "  + " : "  - ") + r + "\n";
                for (const auto& [r, row, w]: g.facts) log += std::format("  {}{}({}, {})\n", w > 0 ? "+" : "-", r, row[0], row[1]);
                both([g, &refused](Machine& to) { refused += give(to, g); });
                if (dice(6)) {
                    log += std::format("step {}\n", g.time);
                    both([at = g.time](Machine& to) {
                        if (auto st = to.step(at); !st) FAIL(st.error().message());
                    }, 1);
                    steps++;
                }
            }
            else if (what < 6) {
                log += "take_back\n";
                both([](Machine& to) { REQUIRE(to.take_back()); });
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
                }
                if (dice(3) == 0 && k.m->ahead()) {
                    log += "forward\n";
                    both([](Machine& to) {
                        if (auto st = to.forward(); !st) FAIL(st.error().message());
                    }, 1);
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
                const auto e = k.m->why(size_t(id), row);
                if (!e) FAIL(e.error().message());
                if (std::ranges::none_of(e->nodes, [](const auto& n) { return n.kind == circuit::Reason::aggregate; })) whys += explained(*k.m, size_t(id), row);
            }
        }
        images += k.state->stats().images;
    }
    INFO(opens << " opens, " << crashes << " crashes, " << images << " images, " << derived << " derived again, " << full << " times full, " << steps << " steps, "
               << again << " made again, " << backs << " back, " << supposed << " supposed, " << whys << " whys, " << later << " declared later, " << unsettled << " opens of what was not settled");
    CHECK(unsettled * 100 < opens);
    CHECK(opens > 1000);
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
    CHECK_THAT(opened(next), ContainsSubstring("the machine was kept in format 2, and this version of the program knows 1"));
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
        k.open();
        story.begin(*k.m);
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
            Machine m;
            MachineState state(k.settings);
            const auto st = state.open(shelf, m);
            if (!st) {
                refused++;
                continue;
            }
            opened++;
            if (last) continue;
            // A value that was put in its own place, or one that can be done without.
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
