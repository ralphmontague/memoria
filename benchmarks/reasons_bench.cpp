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

// What a question that a rule asks costs a step (docs/deem-traces-design.md, 6): an order comes with its lines, rules say how it goes, and one asks
// for the reasons, or what would be if the order went abroad.
//
//   reasons_bench none|trace|suppose|outside|dated|leaves|dated_leaves [KEPT=1000] [LINES=4] [STEPS=1000]
//
// none: nothing is asked. trace: the reasons of the decision, `sys_trace`. suppose: a rule asks what if, `sys_suppose`. outside: the caller does, by
// `suppose`, `step`, `drop`. dated: the state `paid`, of which a row comes with each order, is one. leaves, dated_leaves: a row of it goes as well. KEPT: orders there from before; LINES: of an order, each a fact among the
// reasons.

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
#include <string_view>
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
    const std::string_view way = argc > 1 ? argv[1] : "";
    const int kept = argc > 2 ? std::atoi(argv[2]) : 1000, lines = argc > 3 ? std::atoi(argv[3]) : 4, steps = argc > 4 ? std::atoi(argv[4]) : 1000;
    if ((way != "none" && way != "trace" && way != "suppose" && way != "outside" && way != "dated" && way != "leaves" && way != "dated_leaves") || kept < 0 || lines < 1 || steps < 1) {
        fmt::print(stderr, "usage: reasons_bench none|trace|suppose|outside|dated|leaves|dated_leaves [KEPT=1000] [LINES=4] [STEPS=1000]\n");
        return 1;
    }
    std::string text = ".decl line(o: number, k: number, price: number) input\n.decl paid(o: number, s: number) state\n.decl abroad(o: number) state\n"
                       ".decl order(o: number) event\n.decl act(o: number, d: symbol) action\n.decl total(o: number, s: number)\n"
                       ".decl settled(o: number)\n.decl ship(o: number, d: symbol)\n"
                       "total(o, s) :- line(o, _, _), s = sum p : line(o, _, p).\n"
                       "settled(o) :- total(o, s), paid(o, p), s <= p.\n"
                       "ship(o, \"today\") :- settled(o), !abroad(o).\nship(o, \"week\") :- settled(o), abroad(o).\n"
                       "act(o, d) :- order(o), ship(o, d).\n";
    if (way == "trace") text += "+sys_trace(fact ship(o, d), 100000) :- order(o), ship(o, d).\n";
    if (way == "suppose") {
        text += "+sys_suppose(fact order(o), fact abroad(o), 100000) :- order(o).\n"
                "+sys_would(fact order(o), fact ship(o, d)) :- sys_supposing(fact order(o)), ship(o, d).\n";
    }
    if (way == "outside") text += ".decl supposing(o: number) event\n.decl would(o: number, d: symbol) action\nwould(o, d) :- supposing(o), ship(o, d).\n";
    if (way.starts_with("dated")) text.insert(text.find("paid(o: number, s: number) state") + 32, " dated");
    const auto program = must(sql::parse_datalog(text, "ship.dl"));
    Counter counter;
    circuit::Machine m;
    must(m.declare(program));
    for (const auto& r: program.rules) must(m.add(r, "ship.dl"));
    const auto change = [&](const char* relation, std::initializer_list<int64_t> cells, int weight = 1) {
        std::vector<Word> row;
        for (const int64_t c: cells) row.push_back(flow::word_of_int(c));
        must(m.change(size_t(m.declared().find_rel(relation)), row, weight));
    };
    // Every third order goes abroad.
    const auto order = [&](int64_t o) {
        for (int k = 0; k < lines; k++) change("line", {o, k, 10 + k});
        change("paid", {o, 20 * lines + lines * lines});
        if (o % 3 == 0) change("abroad", {o});
    };
    for (int o = 0; o < kept; o++) order(o);
    must(m.step(0));
    must(m.step(0));
    std::vector<uint64_t> of;
    uint64_t acted = 0, reasons = 0;
    const int step = m.declared().find_rel(way == "suppose" ? "sys_would" : "sys_step");
    const auto t0 = std::chrono::steady_clock::now();
    for (int s = 1; s <= steps; s++) {
        const uint64_t a = counter.now();
        order(kept + s);
        if (way.ends_with("leaves")) change("paid", {s, 20 * lines + lines * lines}, -1);
        change("order", {kept + s});
        must(m.step(s));
        m.actions([&](size_t, auto) { acted++; });
        if (way == "outside") {
            must(m.suppose());
            change("abroad", {kept + s});
            change("supposing", {kept + s});
            must(m.step(s));
            m.actions([&](size_t, auto) { reasons++; });
            must(m.drop());
        }
        must(m.step(s));                            // the event goes, and the reasons come
        of.push_back(counter.now() - a);
        if (step >= 0) m.rows(size_t(step), [&](auto) { reasons++; });
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / steps;
    fmt::print("{}: an order: median {} instr, {:.1f} us; {} acts, {} rows of answers\n", way, median(of), us, acted, reasons);
    return 0;
}
