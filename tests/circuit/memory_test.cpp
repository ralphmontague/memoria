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

// What machines take, and that they may go from thread to thread (docs/datalog-memory-design.md).

#include <memoria/circuit/machine.hpp>
#include <memoria/flow/spare.hpp>
#include <memoria/sql/datalog.hpp>

#include <catch2/catch_test_macros.hpp>

#include "seeds.hpp"
#include "stories.hpp"

#include <malloc.h>

#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

// What malloc has given out; 0 if it is not glibc's (the sanitizers').
size_t live()
{
    const auto m = mallinfo2();
    return m.uordblks + m.hblkhd;
}

const std::string SEEN = R"(
.decl seen(n: number, v: number) event
.decl last(n: number, v: number) state
.decl act(n: number, v: number) action
+last(n, v) :- seen(n, v), !last(n, _).
act(n, v) :- seen(n, v), last(n, _), v < 3.
)";

}

TEST_CASE("a machine takes what its rules and its rows do, and nothing for a step (N1)", "[machine][memory]")
{
    if (live() == 0) SKIP("this malloc tells nothing");
    const auto program = read(SEEN);
    const auto made = [&] {
        auto m = std::make_unique<Machine>();
        REQUIRE(m->declare(program));
        for (const auto& r: program.rules) REQUIRE(m->add(r, "t.dl"));
        REQUIRE(m->step(0));
        return m;
    };
    const auto event = [&](Machine& m, int64_t time, int rows) {
        for (int i = 0; i < rows; i++) {
            const Word row[] = {flow::word_of_int(i % 5), flow::word_of_int(i)};
            REQUIRE(m.change(size_t(m.declared().find_rel("seen")), row, 1));
        }
        REQUIRE(m.step(time));
        while (m.waiting()) REQUIRE(m.step(time));
    };
    {
        auto first = made();            // what the process has once
        event(*first, 1, 5);
    }
    flow::drop_spare();
    constexpr size_t N = 16;
    std::vector<std::unique_ptr<Machine>> all;
    all.reserve(N);
    const size_t none = live();
    for (size_t i = 0; i < N; i++) {
        all.push_back(made());
        event(*all.back(), 1, 5);
    }
    flow::drop_spare();
    const size_t each = (live() - none) / N;
    INFO(each << " bytes a machine");
    CHECK(each < 256 << 10);
    // After many rows that are gone again it is what it was. The step after them takes them away, and what the
    // last step changed is kept: one more.
    for (auto& m: all) event(*m, 2, 20'000);
    for (auto& m: all) event(*m, 3, 1);
    for (auto& m: all) event(*m, 4, 1);
    flow::drop_spare();
    const size_t after = (live() - none) / N;
    INFO(after << " bytes after an event of many rows");
    CHECK(after < each + (64 << 10));
}

namespace {

// Machines in threads, each step in another one, beside such that stay where they are. `typed`: those in the threads are of types, four of each.
void go_around(bool typed)
{
    constexpr size_t THREADS = 4, MACHINES = 12, STEPS = 10;
    size_t steps = 0;
    for (const uint64_t seed: seeds(8)) {
        INFO("seed " << seed);
        struct Ready {
            int64_t time;
            std::vector<std::pair<ee::Rule, int>> rules;
            std::vector<std::tuple<size_t, std::array<Word, 2>, int>> facts;
        };
        struct Pair {
            std::unique_ptr<Machine> here, there;
            std::vector<Ready> steps;
        };
        const auto play = [](Machine& m, const Ready& r) {
            for (const auto& [rule, w]: r.rules) {
                if (w > 0) (void)m.add(rule, "t.dl");
                else (void)m.remove(rule, "t.dl");
            }
            for (const auto& [rel, row, w]: r.facts) (void)m.change(rel, row, w);
            (void)m.step(r.time);
        };
        std::vector<Pair> all;
        std::shared_ptr<const circuit::MachineType> type;
        for (size_t i = 0; i < MACHINES; i++) {
            Story story(seed * 1000 + (typed ? i / 4 : i));
            Pair p;
            if (typed) {
                const auto made = [&, texts = story.some(0, true).rules] {
                    auto m = std::make_unique<Machine>();
                    story.rules_of_all(*m);
                    for (const auto& [text, w]: texts) (void)m->add(read(text).rules[0], "t.dl");
                    return m;
                };
                if (i % 4 == 0) {
                    auto t = circuit::MachineType::make(made());
                    if (!t) FAIL(t.error().message());
                    type = std::move(*t);
                }
                p = {made(), std::make_unique<Machine>(type), {}};
                story.dice.rnd.seed(seed * 1000 + i);
            }
            else {
                p = {story.made(), story.made(), {}};
            }
            int64_t time = 0;
            for (size_t s = 0; s < STEPS; s++) {
                const Given g = story.some(time, s == 0);
                Ready r{time = g.time, {}, {}};
                for (const auto& [text, w]: g.rules) r.rules.emplace_back(read(text).rules[0], w);
                for (const auto& [rel, row, w]: g.facts) {
                    r.facts.emplace_back(size_t(p.here->declared().find_rel(rel)), std::array{flow::word_of_int(row[0]), flow::word_of_int(row[1])}, w);
                }
                p.steps.push_back(std::move(r));
            }
            all.push_back(std::move(p));
        }
        for (size_t s = 0; s < STEPS; s++) {
            std::vector<std::thread> threads;
            for (size_t t = 0; t < THREADS; t++) {
                threads.emplace_back([&, t] {
                    for (size_t i = 0; i < MACHINES; i++) {
                        if ((i + s) % THREADS == t) play(*all[i].there, all[i].steps[s]);
                    }
                });
            }
            for (auto& t: threads) t.join();
            for (auto& p: all) {
                play(*p.here, p.steps[s]);
                same(told(*p.there, false), told(*p.here, false));
                steps++;
            }
        }
    }
    CHECK(steps >= MACHINES * STEPS);
}

}

TEST_CASE("machines go from thread to thread between steps (N2)", "[machine][memory]") { go_around(false); }

TEST_CASE("machines of a type do not meet in their threads (T2)", "[machine][memory][typed][threads]") { go_around(true); }

TEST_CASE("one more machine of a type takes what its rows do, whatever rules there are (T3)", "[machine][memory][typed]")
{
    if (live() == 0) SKIP("this malloc tells nothing");
    const auto each = [](size_t rules) {
        std::string text = ".decl e(x: number, n: number) event\n.decl s(n: number, y: number) state\n.decl a(x: number, i: number) action\n"
                           "+s(n, x) :- e(x, n), !s(n, _).\n";
        for (size_t i = 0; i < rules; i++) text += std::format("a(x, {}) :- e(x, {}), s({}, y), y > {}.\n", i, i / 10, i / 10, i % 3);
        const auto type = type_of(read(text));
        const auto made = [&] {
            auto m = std::make_unique<Machine>(type);
            for (int64_t t = 1; t < 8; t++) {
                const Word row[] = {flow::word_of_int(t), flow::word_of_int(t % 5)};
                REQUIRE(m->change(size_t(m->declared().find_rel("e")), row, 1));
                REQUIRE(m->step(t));
            }
            return m;
        };
        (void)made();                   // what the type has for its machines' steps
        flow::drop_spare();
        constexpr size_t N = 16;
        std::vector<std::unique_ptr<Machine>> all;
        all.reserve(N);
        const size_t none = live();
        for (size_t i = 0; i < N; i++) all.push_back(made());
        flow::drop_spare();
        return (live() - none) / N;
    };
    const size_t few = each(100), many = each(10'000);
    INFO(few << " bytes a machine with 100 rules in the type, " << many << " with 10,000");
    CHECK(many < few + few / 10);
    CHECK(few < 64 << 10);
}
