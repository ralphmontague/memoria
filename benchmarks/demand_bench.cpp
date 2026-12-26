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

// A closure that is kept, or derived when it is asked for (docs/datalog-why-design.md, 6), in instructions: to load the graph,
// an edge out and in again, a question from outside, one that an event asks.
//
//   demand_bench [keep|demand] [GRAPH=tree|random] [NODES=3000] [EDGES=6000] [STEPS=100] [right|left]
//
// tree: each node's edge from an earlier one, EDGES unused. random: any edges. right: path(x, z) :- edge(x, y), path(y, z), which
// asks on from each node; left: path(x, z) :- path(x, y), edge(y, z), which asks nothing more.

#include <memoria/circuit/machine.hpp>
#include <memoria/sql/datalog.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

using namespace memoria;

namespace {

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
        if (fd < 0 || read(fd, &v, sizeof(v)) != sizeof(v)) return 0;
        return v;
    }
};

template<class T>
T must(Expected<T> r)
{
    if (!r) {
        fmt::print(stderr, "{}\n", r.error().message());
        std::exit(1);
    }
    return std::move(*r);
}
void must(Expected<void> r)
{
    if (!r) {
        fmt::print(stderr, "{}\n", r.error().message());
        std::exit(1);
    }
}

}

int main(int argc, char** argv)
{
    const auto arg = [&](int i, const char* or_) { return std::string(argc > i ? argv[i] : or_); };
    const bool demand = arg(1, "demand") == "demand";
    const std::string graph = arg(2, "tree");
    const int nodes = std::atoi(arg(3, "3000").c_str()), count = std::atoi(arg(4, "6000").c_str()), steps = std::max(1, std::atoi(arg(5, "100").c_str()));
    const bool left = arg(6, "right") == "left";
    std::mt19937_64 rnd(1);
    const auto below = [&](int n) { return int(rnd() % uint64_t(n)); };
    std::set<std::pair<int, int>> edges;
    while (graph == "random" && int(edges.size()) < count) edges.emplace(below(nodes), below(nodes));
    for (int i = 1; graph == "tree" && i < nodes; i++) edges.emplace(below(i), i);
    const std::vector<std::pair<int, int>> list(edges.begin(), edges.end());

    const auto program = must(sql::parse_datalog(std::string(".decl edge(x: number, y: number) input\n.decl look(x: number) event\n"
                                                             ".decl path(x: number, y: number)") + (demand ? " demand" : "") +
                                                 "\n.decl seen(x: number, y: number) action\n"
                                                 "path(x, y) :- edge(x, y).\n" +
                                                 (left ? "path(x, z) :- path(x, y), edge(y, z)." : "path(x, z) :- edge(x, y), path(y, z).") + "\nseen(x, y) :- look(x), path(x, y).\n"));
    Counter counter;
    circuit::Machine m;
    must(m.declare(program));
    for (const auto& r: program.rules) must(m.add(r, "bench"));
    const auto rel = [&](const char* name) { return size_t(m.declared().find_rel(name)); };
    const size_t edge = rel("edge"), look = rel("look"), path = rel("path");
    int64_t time = 0;
    const auto step = [&](size_t of, std::vector<int> row, int w) {
        std::vector<circuit::Word> words;
        for (const int v: row) words.push_back(flow::word_of_int(v));
        const uint64_t from = counter.now();
        must(m.change(of, words, w));
        must(m.step(++time));
        return counter.now() - from;
    };
    const uint64_t t0 = counter.now();
    for (const auto& [x, y]: list) {
        const circuit::Word row[] = {flow::word_of_int(x), flow::word_of_int(y)};
        must(m.change(edge, row, 1));
    }
    must(m.step(++time));
    fmt::print("{} {} of {} nodes, {} edges: loaded in {} instr\n", demand ? "on demand" : "kept", graph, nodes, list.size(), counter.now() - t0);
    std::vector<uint64_t> out, in, ask, event;
    uint64_t rows = 0;
    const auto question = [&] {
        const std::optional<circuit::Word> cells[] = {flow::word_of_int(below(nodes)), std::nullopt};
        const uint64_t from = counter.now();
        must(m.ask(path, cells, [&](auto) { rows++; }));
        return counter.now() - from;
    };
    const uint64_t first = question();
    rows = 0;
    must(m.step(++time));
    for (int i = 0; i < steps; i++) {
        const auto [x, y] = list[size_t(below(int(list.size())))];
        out.push_back(step(edge, {x, y}, -1));
        in.push_back(step(edge, {x, y}, 1));
        ask.push_back(question());
        event.push_back(step(look, {below(nodes)}, 1));
        must(m.step(++time));
    }
    const auto told = [&](const char* what, std::vector<uint64_t>& v) {
        std::ranges::sort(v);
        fmt::print("  {}: median {} instr, 90% {}, most {}\n", what, v[v.size() / 2], v[v.size() * 9 / 10], v.back());
    };
    told("an edge out", out);
    told("an edge in", in);
    fmt::print("  the first question {} instr\n", first);
    told("a question", ask);
    fmt::print("    {:.1f} rows each\n", double(rows) / steps);
    told("an event that asks", event);
    return 0;
}
