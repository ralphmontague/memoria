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

// Many rules (docs/datalog-reasoning-design.md, K0): what a set of N rules costs
// to load and what one event costs among them. A rule is
//
//   out<h>(x, "r<i>") :- f<a>(x, "c<n>"), f<b>(x, "c<m>")[, ...].
//
// of one of SHAPES shapes (the relations of its body, 2 to 4 literals); the
// constants are drawn so that a constant of a relation is named by about MEETS
// rules, whatever N is. `rules` is the engine's default, which folds them into
// their shapes; `unfolded` runs each by itself; `table` is the same rules
// written by hand as rows of a parameter relation a shape.
//
//   rules_bench RULES [rules|unfolded|table|circuit] [SHAPES=1] [MEETS=10] [EVENTS=200]
//
// "circuit" is the engine of docs/datalog-circuit-design.md on the same rules.
// The instructions are the thread's own in user space (perf_event_open).

#include <memoria/circuit/circuit.hpp>
#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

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
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace memoria;

namespace {

constexpr int RELATIONS = 16;
constexpr int HEADS = 8;
constexpr int PEOPLE = 1000;
constexpr int FACTS_EACH = 4;   // per person and relation

struct Rng {
    uint64_t x;
    uint64_t next()
    {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        return x >> 33;
    }
    int below(int n) { return int(next() % uint64_t(n)); }
};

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

size_t rss_mb()
{
    std::ifstream f("/proc/self/statm");
    size_t total = 0, resident = 0;
    f >> total >> resident;
    return resident * size_t(sysconf(_SC_PAGESIZE)) >> 20;
}

struct Stage {
    const Counter& c;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    uint64_t i0 = c.now();
    void done(const char* name) const
    {
        const uint64_t i = c.now() - i0;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        fmt::print("  {:<8} {:>12.1f} ms {:>18} instr  rss {:>6} MB\n", name, ms, i, rss_mb());
        std::fflush(stdout);
    }
};

struct Shape {
    std::vector<int> rels;
    int head{};
};

struct Rule {
    int shape{};
    std::vector<int> consts;
};

template <typename T>
T must(Expected<T> v)
{
    if (!v) {
        fmt::print(stderr, "{}\n", to_string(v.error()));
        std::exit(1);
    }
    return std::move(*v);
}

void must(Expected<void> v)
{
    if (!v) {
        fmt::print(stderr, "{}\n", to_string(v.error()));
        std::exit(1);
    }
}

std::string declarations(const std::vector<Shape>& shapes, bool table)
{
    std::string s;
    for (int r = 0; r < RELATIONS; r++) s += fmt::format(".decl f{}(x: number, c: symbol)\n.input f{}\n", r, r);
    for (int h = 0; h < HEADS; h++) s += fmt::format(".decl out{}(x: number, r: symbol)\n", h);
    if (!table) return s;
    for (size_t i = 0; i < shapes.size(); i++) {
        std::string cols, args, body;
        for (size_t k = 0; k < shapes[i].rels.size(); k++) {
            cols += fmt::format("c{}: symbol, ", k);
            args += fmt::format("c{}, ", k);
            body += fmt::format(", f{}(x, c{})", shapes[i].rels[k], k);
        }
        s += fmt::format(".decl p{}({}r: symbol)\n.input p{}\n", i, cols, i);
        s += fmt::format("out{}(x, r) :- p{}({}r){}.\n", shapes[i].head, i, args, body);
    }
    return s;
}

std::string rule_text(const std::vector<Shape>& shapes, const std::vector<Rule>& rules)
{
    std::string s;
    for (size_t i = 0; i < rules.size(); i++) {
        const Shape& sh = shapes[size_t(rules[i].shape)];
        s += fmt::format("out{}(x, \"r{}\") :- ", sh.head, i);
        for (size_t k = 0; k < sh.rels.size(); k++) {
            s += fmt::format("{}f{}(x, \"c{}\")", k ? ", " : "", sh.rels[k], rules[i].consts[k]);
        }
        s += ".\n";
    }
    return s;
}

sql::Value num(int64_t v) { return sql::Value::of_int(sql::TypeId::int8, v); }
sql::Value sym(std::string_view s) { return sql::Value::of_text(sql::TypeId::text, s); }

}

int main(int argc, char** argv)
{
    if (argc < 2) {
        fmt::print(stderr, "usage: rules_bench RULES [rules|unfolded|table|circuit] [SHAPES=1] [MEETS=10] [EVENTS=200]\n");
        return 1;
    }
    const int n = std::atoi(argv[1]);
    const std::string_view mode = argc > 2 ? argv[2] : "rules";
    const bool table = mode == "table";
    const int nshapes = std::min(n, argc > 3 ? std::atoi(argv[3]) : 1);
    const int meets = argc > 4 ? std::atoi(argv[4]) : 10;
    const int events = argc > 5 ? std::atoi(argv[5]) : 200;
    if (n < 1 || nshapes < 1 || meets < 1 || events < 1) return 1;

    Rng rng{12345};
    std::vector<Shape> shapes;
    std::set<std::vector<int>> seen;
    while (int(shapes.size()) < nshapes) {
        Shape sh;
        const int len = nshapes == 1 ? 2 : 2 + rng.below(3);
        for (int k = 0; k < len; k++) sh.rels.push_back(rng.below(RELATIONS));
        sh.head = rng.below(HEADS);
        std::vector<int> key = sh.rels;
        key.push_back(-1 - sh.head);
        if (seen.insert(key).second) shapes.push_back(std::move(sh));
    }
    // The literals over a relation, all rules together, over MEETS: its constants.
    std::vector<int64_t> uses(RELATIONS);
    std::vector<Rule> rules(static_cast<size_t>(n));
    for (int i = 0; i < n; i++) {
        rules[size_t(i)].shape = i % nshapes;
        for (int r: shapes[size_t(i % nshapes)].rels) uses[size_t(r)]++;
    }
    auto domain = [&](int rel) { return int(std::max<int64_t>(2, uses[size_t(rel)] / meets)); };
    for (auto& r: rules) {
        for (int rel: shapes[size_t(r.shape)].rels) r.consts.push_back(rng.below(domain(rel)));
    }
    std::vector<int> used;
    for (int r = 0; r < RELATIONS; r++) {
        if (uses[size_t(r)]) used.push_back(r);
    }

    fmt::print("{} rules as {}, {} shapes, an event meets about {}\n", n, mode, nshapes, meets);
    Counter counter;
    std::string text = declarations(shapes, table);
    if (!table) text += rule_text(shapes, rules);

    Stage parse{counter};
    auto program = must(sql::parse_datalog(text, "rules.dl"));
    parse.done("parse");
    Stage an{counter};
    auto analysed = must(ee::analyse(std::move(program)));
    an.done("analyse");

    Stage load{counter};
    sql::DatalogOptions options;
    if (mode == "unfolded") options.fold_from = 0;
    std::optional<circuit::Circuit> circ;
    std::vector<size_t> outs;
    if (mode == "circuit") {
        std::vector<circuit::Relation> rels;
        for (const auto& d: analysed.program.rels) {
            if (d.name.starts_with("out")) outs.push_back(rels.size());
            rels.push_back({d.name, {}});
            for (const auto& a: d.attrs) rels.back().kinds.push_back(a.kind);
        }
        circ.emplace(std::move(rels));
        for (const auto& r: analysed.program.rules) must(circ->change_rule(r, 1));
        analysed = must(ee::analyse(must(sql::parse_datalog(declarations(shapes, true), "rules.dl"))));
    }
    // The relations f0.. are the program's first, in this order.
    auto fact = [&](int rel, int x, std::string_view c, int w) {
        const circuit::Word t[] = {flow::word_of_int(x), circ->symbols().intern(c)};
        must(circ->change(size_t(rel), t, w));
    };
    sql::DatalogEngine en(std::move(analysed), options);
    if (table) {
        for (int i = 0; i < n; i++) {
            const Rule& r = rules[size_t(i)];
            std::vector<std::string> cells;
            for (int c: r.consts) cells.push_back(fmt::format("c{}", c));
            cells.push_back(fmt::format("r{}", i));
            std::vector<sql::Value> t;
            for (const auto& c: cells) t.push_back(sym(c));
            must(en.add_tuple(fmt::format("p{}", r.shape), t));
        }
    }
    for (int r: used) {
        const std::string rel = fmt::format("f{}", r);
        for (int x = 0; x < PEOPLE; x++) {
            for (int k = 0; k < FACTS_EACH; k++) {
                const std::string c = fmt::format("c{}", rng.below(domain(r)));
                if (circ) {
                    fact(r, x, c, 1);
                    continue;
                }
                const sql::Value t[] = {num(x), sym(c)};
                must(en.add_tuple(rel, t));
            }
        }
    }
    load.done("load");
    Stage run{counter};
    must(circ ? circ->step() : en.run());
    run.done("run");

    // An event completes a rule's match for a new person, and the next step takes
    // it back: both are counted. The match's other facts go in before, and out
    // after, uncounted. The first step makes the engine's counts and is apart.
    using Facts = std::vector<std::pair<std::string, std::string>>;
    auto step = [&](const Facts& facts, int x, int w) -> uint64_t {
        if (circ) {
            for (const auto& [rel, c]: facts) fact(std::atoi(rel.c_str() + 1), x, c, w);
            must(circ->step());
            uint64_t n = 0;
            for (const size_t o: outs) circ->changes(o, [&](auto, int64_t) { n++; });
            return n;
        }
        std::vector<sql::DatalogChange> ch;
        for (const auto& [rel, c]: facts) ch.push_back({rel, {num(x), sym(c)}, w});
        uint64_t n = 0;
        for (const auto& d: must(en.step(ch))) n += d.rel.starts_with("out");
        return n;
    };
    Stage first{counter};
    step({{fmt::format("f{}", used[0]), "c0"}}, PEOPLE, 1);
    first.done("step 1");

    std::vector<uint64_t> cost;
    uint64_t out = 0;
    double secs = 0;
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    for (int e = 0; e < events && elapsed() < 20; e++) {
        const Rule& r = rules[size_t(rng.below(n))];
        const Shape& sh = shapes[size_t(r.shape)];
        Facts before;
        for (size_t k = 0; k < r.consts.size(); k++) {
            before.emplace_back(fmt::format("f{}", sh.rels[k]), fmt::format("c{}", r.consts[k]));
        }
        std::sort(before.begin(), before.end());
        before.erase(std::unique(before.begin(), before.end()), before.end());
        const size_t at = size_t(rng.below(int(before.size())));
        const Facts event{before[at]};
        before.erase(before.begin() + long(at));
        const int x = PEOPLE + 1 + e;
        if (!before.empty()) step(before, x, 1);
        for (int w: {1, -1}) {
            const auto s0 = std::chrono::steady_clock::now();
            const uint64_t i0 = counter.now();
            const uint64_t d = step(event, x, w);
            cost.push_back(counter.now() - i0);
            secs += std::chrono::duration<double>(std::chrono::steady_clock::now() - s0).count();
            out += d;
        }
        if (!before.empty()) step(before, x, -1);
    }
    const size_t steps = cost.size();
    if (circ) {
        std::vector<uint64_t> rule_step;
        for (int e = 0; e < 100; e++) {
            const std::string rule = rule_text(shapes, {rules[size_t(rng.below(n))]});
            const auto a = must(ee::analyse(must(sql::parse_datalog(declarations(shapes, false) + rule))));
            for (int w: {1, -1}) {
                const uint64_t i0 = counter.now();
                must(circ->change_rule(a.program.rules.at(0), w));
                must(circ->step());
                rule_step.push_back(counter.now() - i0);
            }
        }
        std::sort(rule_step.begin(), rule_step.end());
        fmt::print("  a rule in or out, its tree given: median {} instr\n", rule_step[rule_step.size() / 2]);
        const auto s = circ->sizes();
        fmt::print("  {} patterns, {} edges, {} kids, {} tokens, {} waiting, {} facts; the last event's step: {} rows\n", s.patterns,
                   s.edges, s.kids, s.tokens, s.waiting, s.facts, circ->stats().rows);
    }
    else if (en.stats().folded == uint64_t(n)) {
        // A rule comes and goes: its text read, and the step.
        std::vector<uint64_t> read, rule_step;
        for (int e = 0; e < 100; e++) {
            Rule r = rules[size_t(rng.below(n))];
            const std::string rule = rule_text(shapes, {r});   // "r0": another rule than the set's
            for (int w: {1, -1}) {
                const uint64_t i0 = counter.now();
                const auto ch = must(en.rule_changes(rule, w));
                const uint64_t i1 = counter.now();
                must(en.step(ch));
                rule_step.push_back(counter.now() - i1);
                read.push_back(i1 - i0);
            }
        }
        std::sort(read.begin(), read.end());
        std::sort(rule_step.begin(), rule_step.end());
        fmt::print("  a rule in or out: median {} instr to read it, {} the step\n", read[read.size() / 2],
                   rule_step[rule_step.size() / 2]);
    }
    std::sort(cost.begin(), cost.end());
    fmt::print("  a step: median {} instr, 90% {}, {:.1f} us; {} steps, {} rows out, rss {} MB\n", cost[steps / 2],
               cost[steps * 9 / 10], secs * 1e6 / double(steps), steps, out, rss_mb());
    return 0;
}
