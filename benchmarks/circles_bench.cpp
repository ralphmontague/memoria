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

// What a circle through a negation costs a step (docs/deem-circles-design.md, 5).
//
//   circles_bench win [KEPT=1000] [ROUNDS=4] [STEPS=200]
//
// win: a game in which who cannot move loses. KEPT positions, in chains of six moves, every tenth of which goes round; a chain gets one move more at its
// end, so all of it is decided otherwise, and loses it. ROUNDS: `.budget`.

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
    const int kept = argc > 2 ? std::atoi(argv[2]) : 1000, rounds = argc > 3 ? std::atoi(argv[3]) : 4, steps = argc > 4 ? std::atoi(argv[4]) : 200;
    if (way != "win" || kept < 70 || rounds < 2 || steps < 1) {
        fmt::print(stderr, "usage: circles_bench win [KEPT=1000] [ROUNDS=4] [STEPS=200]\n");
        return 1;
    }
    const auto program = must(sql::parse_datalog(fmt::format(".decl move(p: number, q: number) state\n.decl win(p: number) circular\n.budget win {}\n"
                                                             "win(p) :- move(p, q), !win(q).\n", rounds), "win.dl"));
    Counter counter;
    circuit::Machine m;
    must(m.declare(program));
    const uint64_t i0 = counter.now();
    for (const auto& r: program.rules) must(m.add(r, "win.dl"));
    fmt::print("win, {} rounds: {} instr to add its rule\n", rounds, counter.now() - i0);
    const auto move = [&](int64_t p, int64_t q, int64_t weight) {
        const Word row[] = {flow::word_of_int(p), flow::word_of_int(q)};
        must(m.change(size_t(m.declared().find_rel("move")), row, weight));
    };
    const int chains = kept / 7;
    for (int c = 0; c < chains; c++) {
        for (int p = 0; p < 6; p++) move(c * 10 + p, c * 10 + p + 1, 1);
        if (c % 10 == 0) move(c * 10 + 6, c * 10, 1);
    }
    must(m.step(0));
    must(m.step(0));
    std::vector<uint64_t> in, out;
    for (int s = 1; s <= steps; s++) {
        const int64_t end = (s * 7 % chains / 10 * 10 + 1) % chains * 10 + 6;
        for (const int weight: {1, -1}) {
            const uint64_t a = counter.now();
            move(end, end + 1, weight);
            must(m.step(s));
            (weight > 0 ? in : out).push_back(counter.now() - a);
        }
    }
    fmt::print("  a move at the end of six: median {} instr; and it goes: {}\n", median(in), median(out));
    return 0;
}
