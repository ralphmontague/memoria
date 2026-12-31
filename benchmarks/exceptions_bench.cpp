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

// What a relation with a key costs a step (docs/deem-exceptions-design.md, 7): an order comes, and three rules say when it goes, two of them exceptions
// to the first.
//
//   exceptions_bench hand|key|circle|open [KEPT=1000] [STEPS=1000]
//
// hand: each rule excludes by its own conditions what the others are for. key: the relation has a key, and labels say who wins. circle: and is circular. open: that, and one
// condition is an open state, which is told of every order. KEPT: orders there from before.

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
    const int kept = argc > 2 ? std::atoi(argv[2]) : 1000, steps = argc > 3 ? std::atoi(argv[3]) : 1000;
    const bool hand = way == "hand", open = way == "open", circle = way == "circle";
    if ((!hand && !open && !circle && way != "key") || kept < 0 || steps < 1) {
        fmt::print(stderr, "usage: exceptions_bench hand|key|circle|open [KEPT=1000] [STEPS=1000]\n");
        return 1;
    }
    std::string text = ".decl paid(o: number) state\n.decl abroad(o: number) state\n.decl order(o: number) event\n.decl act(o: number, d: symbol) action\n";
    text += open ? ".decl heavy(o: number) state open\nmay heavy(o) :- paid(o).\n" : ".decl heavy(o: number) state\n";
    text += hand ? ".decl ship(o: number, d: symbol)\n"
                   "ship(o, \"today\") :- paid(o), !heavy(o), !abroad(o).\nship(o, \"tomorrow\") :- paid(o), heavy(o), !abroad(o).\n"
                   "ship(o, \"week\") :- paid(o), abroad(o), !heavy(o).\n"
                 : std::string(".decl ship(o: number, d: symbol) key o") + (circle ? " circular" : "") + "\n.over heavy std\n.over abroad std\n"
                   "std: ship(o, \"today\") :- paid(o).\nheavy: ship(o, \"tomorrow\") :- paid(o), heavy(o).\nabroad: ship(o, \"week\") :- paid(o), abroad(o).\n";
    text += "act(o, d) :- order(o), ship(o, d).\n";
    const auto program = must(sql::parse_datalog(text, "ship.dl"));
    Counter counter;
    circuit::Machine m;
    must(m.declare(program));
    for (const auto& r: program.rules) {
        if (r.body.empty()) must(m.add(r, "ship.dl"));
    }
    const uint64_t i0 = counter.now();
    int rules = 0;
    for (const auto& r: program.rules) {
        if (!r.body.empty()) must(m.add(r, "ship.dl")), rules++;
    }
    fmt::print("{}: {} instr to add one of {} rules\n", way, (counter.now() - i0) / uint64_t(rules), rules);
    const auto change = [&](const char* relation, int64_t o) {
        const Word row[] = {flow::word_of_int(o)};
        must(m.change(size_t(m.declared().find_rel(relation)), row, 1));
    };
    // Every second order is heavy, every third one goes abroad.
    const auto order = [&](int64_t o) {
        change("paid", o);
        if (o % 2) change("heavy", o);
        else if (open) change("not heavy", o);
        if (o % 3 == 0) change("abroad", o);
    };
    for (int o = 0; o < kept; o++) order(o);
    must(m.step(0));
    must(m.step(0));
    std::vector<uint64_t> of;
    uint64_t acted = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int s = 1; s <= steps; s++) {
        const uint64_t a = counter.now();
        order(kept + s);
        change("order", kept + s);
        must(m.step(s));
        m.actions([&](size_t, auto) { acted++; });
        while (m.waiting()) must(m.step(s));
        of.push_back(counter.now() - a);
    }
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / steps;
    fmt::print("  an order: median {} instr, {:.1f} us; {} acts\n", median(of), us, acted);
    return 0;
}
