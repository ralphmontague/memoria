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


// Recursion step by step (docs/datalog-recursion-design.md): the closure of a graph, then edges
// that go and come again one a step, in instructions; the engine of today or the circuit.
//
//   recursion_bench [engine|circuit] [GRAPH=random] [NODES=300] [EDGES=600] [STEPS=100] [BUDGET=0] [LIMITS=0|1]
//
// BUDGET: levels a step (docs/datalog-events-design.md, 6): what loading costs in steps that are cut.
// LIMITS 1: steps have limits (docs/datalog-why-design.md, 7), which they never come to.
//
// random: any edges, most nodes on circles. tree: each node's edge from an earlier one, EDGES unused.
// chain: 0 -> 1 -> ..

#include <memoria/circuit/program.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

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
    const bool circuit = arg(1, "circuit") == "circuit";
    const std::string graph = arg(2, "random");
    const int nodes = std::atoi(arg(3, "300").c_str()), count = std::atoi(arg(4, "600").c_str()), steps = std::max(1, std::atoi(arg(5, "100").c_str()));
    const int budget = std::atoi(arg(6, "0").c_str());
    std::mt19937_64 rnd(1);
    const auto below = [&](int n) { return int(rnd() % uint64_t(n)); };
    std::set<std::pair<int, int>> edges;
    if (graph == "random") {
        while (int(edges.size()) < count) edges.emplace(below(nodes), below(nodes));
    }
    for (int i = 1; graph != "random" && i < nodes; i++) edges.emplace(graph == "tree" ? below(i) : i - 1, i);
    std::vector<std::pair<int, int>> list(edges.begin(), edges.end());
    std::ranges::shuffle(list, rnd);

    const std::string decls = ".decl edge(x: number, y: number)\n.input edge\n.decl path(x: number, y: number)\n";
    const std::string rules = "path(x, y) :- edge(x, y).\npath(x, z) :- path(x, y), edge(y, z).\n";
    Counter counter;
    circuit::Program program;
    std::optional<sql::DatalogEngine> engine;
    if (circuit) {
        must(program.declare(must(sql::parse_datalog(decls))));
        for (const auto& r: must(sql::parse_datalog(rules)).rules) (void)must(program.add(r, "rules"));
        if (budget > 0) must(program.circuit().set_budget(1, size_t(budget)));
        if (arg(7, "0") == "1") program.circuit().set_limits({.levels = 1'000'000, .work = uint64_t{1} << 60});
    }
    else {
        engine.emplace(must(ee::analyse(must(sql::parse_datalog(decls + rules)))));
    }
    const auto num = [](int i) { return sql::Value::of_int(sql::TypeId::int8, i); };
    uint64_t changed = 0;
    // One edge in or out, and all that follows: instructions.
    const auto step = [&](std::pair<int, int> e, int w) {
        const uint64_t from = counter.now();
        if (circuit) {
            const circuit::Word row[] = {flow::word_of_int(e.first), flow::word_of_int(e.second)};
            must(program.circuit().change(0, row, w));
            must(program.step());
        }
        else {
            const std::vector<sql::DatalogChange> ch{{"edge", {num(e.first), num(e.second)}, w}};
            for (const auto& d: must(engine->step(ch))) changed += d.rel == "path";
        }
        const uint64_t n = counter.now() - from;
        if (circuit) program.circuit().changes(1, [&](auto, int64_t) { changed++; });
        return n;
    };
    const uint64_t t0 = counter.now();
    for (const auto& e: list) {
        if (circuit) {
            const circuit::Word row[] = {flow::word_of_int(e.first), flow::word_of_int(e.second)};
            must(program.circuit().change(0, row, 1));
        }
        else {
            const sql::Value row[] = {num(e.first), num(e.second)};
            must(engine->add_tuple("edge", row));
        }
    }
    uint64_t cuts = 0, most = 0;
    must(circuit ? program.step() : engine->run());
    for (uint64_t from = counter.now(); circuit && !program.circuit().finished(); cuts++) {
        must(program.step());
        most = std::max(most, counter.now() - from);
        from = counter.now();
    }
    const uint64_t all = counter.now() - t0;
    fmt::print("{} {} of {} nodes, {} edges: {} paths, {} instr\n", circuit ? "circuit" : "engine", graph, nodes, list.size(),
               circuit ? program.circuit().size(1) : engine->size("path"), all);
    if (circuit) {
        const auto& st = program.circuit().stats();
        fmt::print("  in it: {} levels, {} partial matches, {} rows from the nodes\n", st.rounds, st.tokens, st.rows);
    }
    if (budget > 0) {
        fmt::print("  in {} steps, the dearest after the first {} instr\n", cuts + 1, most);
        return 0;
    }
    step(list[0], -1);          // the engine makes its counts in the first step
    step(list[0], 1);
    std::vector<uint64_t> out, in;
    changed = 0;
    for (int i = 0; i < steps; i++) {
        const auto e = list[size_t(below(int(list.size())))];
        out.push_back(step(e, -1));
        in.push_back(step(e, 1));
    }
    const auto told = [&](const char* what, std::vector<uint64_t>& v) {
        std::ranges::sort(v);
        fmt::print("  an edge {}: median {} instr, 90% {}, most {}\n", what, v[v.size() / 2], v[v.size() * 9 / 10], v.back());
    };
    told("out", out);
    told("in", in);
    fmt::print("  {} rows changed a step\n", changed / (2 * uint64_t(steps)));
}
