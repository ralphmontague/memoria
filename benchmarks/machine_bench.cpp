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

// What a step of a machine costs among N rules (docs/datalog-events-design.md, E7). A rule is
//
//   act(x, <i>) :- seen(x, <n>, v), v > <limit>, on(<n>, <mode>).      an event, a state
//
// and about MEETS of them name one n, whatever N is; half of them are true of an event. Two rules
// more keep what was seen last, a state that each event changes:
//
//   -last(n, y), +last(n, v) :- seen(_, n, v), last(n, y).
//
//   machine_bench RULES [PHASES=1|2] [MEETS=10] [STEPS=2000] [LOOKS=0|1|2] [BUDGETS=0|1] [LIMITS=0|1] [HISTORY=0|1] [DERIVED=0|1]
//
// LOOKS: rules that ask what the phases did, 1 by sys_fired and sys_changed, 2 by sys_unanswered too.
// BUDGETS 1: a recursion with one is declared, so negations keep copies of what they ask.
// LIMITS 1: steps have limits (docs/datalog-why-design.md, 7), which they never come to.
// DERIVED 1: the rules for actions read on(..) through a relation that a rule derives; with a budget too they ask whether it is finished.
// HISTORY 1: the steps are kept, and at the end gone back over and made again (docs/datalog-overlays-design.md, 3, 5).
// With two phases the rules for actions are in the second and read `last` too.

#include <memoria/circuit/machine.hpp>
#include <memoria/sql/datalog.hpp>

#include <fmt/format.h>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace memoria;
using circuit::Word;

namespace {

// The thread's own instructions in user space.
struct Counter {
    int fd{-1};
    Counter()
    {
        perf_event_attr a{};
        a.type = PERF_TYPE_HARDWARE;
        a.size = sizeof(a);
        a.config = PERF_COUNT_HW_INSTRUCTIONS;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        fd = int(syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
    }
    uint64_t now() const
    {
        uint64_t v = 0;
        return fd >= 0 && read(fd, &v, sizeof(v)) == sizeof(v) ? v : 0;
    }
};

template<class T>
T must(Expected<T> v)
{
    if (!v) {
        fmt::print(stderr, "{}\n", to_string(v.error()));
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

uint64_t median(std::vector<uint64_t> v)
{
    std::ranges::sort(v);
    return v[v.size() / 2];
}

}

int main(int argc, char** argv)
{
    const int n = argc > 1 ? std::atoi(argv[1]) : 0;
    const int phases = argc > 2 ? std::atoi(argv[2]) : 1;
    const int meets = argc > 3 ? std::atoi(argv[3]) : 10;
    const int steps = argc > 4 ? std::atoi(argv[4]) : 2000;
    const int looks = argc > 5 ? std::atoi(argv[5]) : 0;
    const bool budgets = argc > 6 && std::atoi(argv[6]) != 0, limits = argc > 7 && std::atoi(argv[7]) != 0,
               history = argc > 8 && std::atoi(argv[8]) != 0, derived = argc > 9 && std::atoi(argv[9]) != 0;
    if (n < 1 || phases < 1 || phases > 2 || meets < 1 || steps < 1) {
        fmt::print(stderr, "usage: machine_bench RULES [PHASES=1|2] [MEETS=10] [STEPS=2000] [LOOKS=0|1|2] [BUDGETS=0|1] [LIMITS=0|1] [HISTORY=0|1] [DERIVED=0|1]\n");
        return 1;
    }
    const int names = std::max(1, n / meets);
    std::string text = ".decl seen(x: number, n: number, v: number) event\n.decl on(n: number, mode: number) state\n"
                       ".decl last(n: number, v: number) state\n.decl act(x: number, i: number) action\n.phase one\n"
                       "-last(n, y), +last(n, v) :- seen(_, n, v), last(n, y).\n";
    if (derived) text += ".decl is_on(n: number, mode: number)\nis_on(n, m) :- on(n, m).\n";
    if (phases == 2) text += ".phase two\n";
    for (int i = 0; i < n; i++) {
        text += fmt::format("act(x, {}) :- seen(x, {}, v), v > {}, {}({}, {}){}.\n", i, i % names, i % 2 ? 0 : 1'000'000, derived ? "is_on" : "on", i % names, i % 3,
                            phases == 2 ? fmt::format(", last({}, v)", i % names) : "");
    }
    if (looks) {
        text += ".decl busy(rule: number, came: number) action\n.decl much(what: symbol, came: number) action\n.phase three\n"
                "busy(r, c) :- sys_fired(\"two\", r, c, _), c > 100.\nmuch(w, c) :- sys_changed(_, w, c, _), c > 100.\n";
    }
    if (looks > 1) text += "act(x, -1) :- sys_unanswered_seen(x, _, _).\n";
    if (budgets) text += ".decl near(n: number, m: number)\n.budget near 100\nnear(n, m) :- last(n, _), last(m, _), n = m + 1, n < 0.\n";
    const auto program = must(sql::parse_datalog(text, "rules.dl"));
    Counter counter;
    circuit::Machine m;
    if (limits) m.set_limits({.levels = 1'000'000, .work = uint64_t{1} << 60});
    must(m.declare(program));
    const auto rel = [&](const char* name) { return size_t(m.declared().find_rel(name)); };
    const uint64_t i0 = counter.now();
    for (const auto& r: program.rules) must(m.add(r, "rules.dl"));
    fmt::print("{} rules in {} phases: {} instr to add one\n", n, phases, (counter.now() - i0) / uint64_t(n + 2));
    for (int i = 0; i < names; i++) {
        for (int mode = 0; mode < 3; mode++) {
            const Word row[] = {flow::word_of_int(i), flow::word_of_int(mode)};
            must(m.change(rel("on"), row, 1));
        }
        const Word row[] = {flow::word_of_int(i), flow::word_of_int(0)};
        must(m.change(rel("last"), row, 1));
    }
    must(m.step(0));
    must(m.step(0));
    if (history) m.set_history(size_t(steps) * 10);
    uint64_t x = 12345, acted = 0;
    std::vector<uint64_t> with, after;
    const auto t0 = std::chrono::steady_clock::now();
    for (int s = 1; s <= steps; s++) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        const uint64_t a = counter.now();
        const Word row[] = {flow::word_of_int(s), flow::word_of_int(int64_t((x >> 33) % uint64_t(names))), flow::word_of_int(s)};
        must(m.change(rel("seen"), row, 1));
        must(m.step(s));
        m.actions([&](size_t, auto) { acted++; });
        const uint64_t b = counter.now();
        with.push_back(b - a);
        // What its wishes leave to do.
        while (m.waiting()) must(m.step(s));
        after.push_back(counter.now() - b);
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / steps;
    fmt::print("  an event's step: median {} instr, the steps after it {}; {:.1f} us in all; {:.1f} actions an event\n", median(with),
               median(after), us, double(acted) / steps);
    if (history) {
        const auto kept = m.history();
        size_t bytes = 0;
        for (const auto& s: kept) bytes += s.bytes;
        std::vector<uint64_t> back, forward;
        while (!m.history().empty()) must(m.back());
        while (m.ahead()) {
            const uint64_t a = counter.now();
            must(m.forward());
            forward.push_back(counter.now() - a);
        }
        while (!m.history().empty()) {
            const uint64_t a = counter.now();
            must(m.back());
            must(m.take_back());
            back.push_back(counter.now() - a);
        }
        fmt::print("  {} steps kept, {} bytes each; back over one: median {} instr, forward: {}\n", kept.size(), bytes / kept.size(), median(back),
                   median(forward));
    }
    return 0;
}
