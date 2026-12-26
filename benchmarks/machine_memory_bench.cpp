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

// The memory of machines (docs/datalog-memory-design.md). The rules are those of machine_store_bench.
//
//   machine_memory_bench many RULES [MACHINES=64]      as many machines of the same rules in the process: KB a machine
//   machine_memory_bench typed RULES [MACHINES=64]     the same, machines of one type
//   machine_memory_bench big RULES [FILE]              one machine: bytes a rule; with a file, in a store too, and opened from it
//
// Told are the bytes that malloc has given out and not got back (mallinfo2): a program that was parsed is not among them,
// it is read a piece at a time and let go. What an allocation costs beside its bytes is among them.

#include <memoria/machine/stored_machine.hpp>
#include <memoria/sql/datalog.hpp>

#include <fmt/format.h>

#include <malloc.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace memoria;
using circuit::Machine;
using circuit::Word;

namespace {

template<class T>
T must(Expected<T> v)
{
    if (!v) {
        fmt::print(stderr, "{}\n", to_string(v.error()));
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*v);
}

double live()
{
    const auto m = mallinfo2();
    return double(m.uordblks + m.hblkhd);
}

double resident()
{
    size_t all = 0, there = 0;
    std::ifstream("/proc/self/statm") >> all >> there;
    return double(there) * double(sysconf(_SC_PAGESIZE));
}

constexpr const char* DECLARED = ".decl seen(x: number, n: number, v: number) event\n.decl on(n: number, mode: number) state\n"
                                 ".decl last(n: number, v: number) state\n.decl act(x: number, i: number) action\n.phase one\n";
constexpr const char* KEEPS = "-last(n, y), +last(n, v) :- seen(_, n, v), last(n, y).\n";

std::string rule(int i, int names)
{
    return fmt::format("act(x, {}) :- seen(x, {}, v), v > {}, on({}, {}), last({}, v).\n", i, i % names, i % 2 ? 0 : 1'000'000, i % names, i % 3, i % names);
}

// The rules, a thousand of them parsed at a time.
void add_rules(Machine& m, int rules, int names)
{
    must(m.declare(must(sql::parse_datalog(std::string(DECLARED) + KEEPS + ".phase two\n", "rules.dl"))));
    for (int from = -1; from < rules;) {
        std::string text = DECLARED;
        if (from < 0) {
            text += KEEPS;
            from = 0;
        }
        text += ".phase two\n";
        for (int i = 0; i < 1000 && from < rules; i++) text += rule(from++, names);
        const auto program = must(sql::parse_datalog(text, "rules.dl"));
        for (const auto& r: program.rules) must(m.add(r, "rules.dl"));
        if (from >= rules) break;
    }
}

// Its rows, and the first steps.
void begin(Machine& m, int names)
{
    const auto rel = [&](const char* name) { return size_t(m.declared().find_rel(name)); };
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
}

void load(Machine& m, int rules, int names)
{
    add_rules(m, rules, names);
    begin(m, names);
}

void events(Machine& m, int names, int n)
{
    const size_t seen = size_t(m.declared().find_rel("seen"));
    const int64_t from = m.time().value_or(0);
    for (int i = 1; i <= n; i++) {
        const Word row[] = {flow::word_of_int(from + i), flow::word_of_int((from + i) * 7 % names), flow::word_of_int(from + i)};
        must(m.change(seen, row, 1));
        must(m.step(from + i));
        while (m.waiting()) must(m.step(from + i));
    }
}

void many(int rules, int machines, bool typed)
{
    // Those of a type have as many rows, whatever its rules are.
    const int names = typed ? 10 : std::max(1, rules / 10);
    std::shared_ptr<const circuit::MachineType> type;
    if (typed) {
        const double none = live();
        auto of = std::make_unique<Machine>();
        add_rules(*of, rules, std::max(names, rules / 10));
        type = must(circuit::MachineType::make(std::move(of)));
        fmt::print("the type: {:.1f} KB\n", (live() - none) / 1024);
    }
    const auto made = [&] {
        auto m = typed ? std::make_unique<Machine>(type) : std::make_unique<Machine>();
        if (!typed) add_rules(*m, rules, names);
        begin(*m, names);
        return m;
    };
    {
        // What a process has once, whatever machines there are.
        const auto warm = made();
        events(*warm, names, 20);
    }
    malloc_trim(0);
    const double none = live(), pages = resident();
    std::vector<std::unique_ptr<Machine>> all;
    for (int i = 0; i < machines; i++) all.push_back(made());
    const double loaded = live();
    for (auto& m: all) events(*m, names, 20);
    const double ran = live(), rss = resident();
    fmt::print("{} machines of {} rules: {:.1f} KB each, after 20 events {:.1f} KB; {:.1f} KB of pages\n", machines, rules, (loaded - none) / machines / 1024,
               (ran - none) / machines / 1024, (rss - pages) / machines / 1024);
}

void big(int rules, const char* file)
{
    const int names = std::max(1, rules / 10);
    const auto told = [&](const char* what, double bytes) { fmt::print("  {}: {:.2f} GB, {:.0f} bytes a rule\n", what, bytes / 1e9, bytes / rules); };
    fmt::print("one machine of {} rules\n", rules);
    double none = live();
    {
        auto m = std::make_unique<Machine>();
        load(*m, rules, names);
        told("made", live() - none);
        events(*m, names, 20);
        told("after 20 events", live() - none);
    }
    told("left when it is gone", live() - none);
    {
        std::string text = DECLARED;
        text += ".phase two\n";
        const int n = std::min(rules, 100'000);
        for (int i = 0; i < n; i++) text += rule(i, names);
        const double before = live();
        const auto program = must(sql::parse_datalog(text, "rules.dl"));
        fmt::print("  such rules as parsed: {:.0f} bytes a rule\n", (live() - before) / n);
    }
    if (!file) return;
    if (std::filesystem::exists(file)) {
        fmt::print(stderr, "{} is there already\n", file);
        std::exit(1);
    }
    malloc_trim(0);
    none = live();
    auto s = must(machine::StoredMachine::open(file, {}));
    load(s->machine(), rules, names);
    must(s->commit());
    told("in a store, made", live() - none);
    s.reset();
    malloc_trim(0);
    none = live();
    s = must(machine::StoredMachine::open(file, {}));
    told("opened", live() - none);
    events(s->machine(), names, 20);
    must(s->commit());
    told("after 20 events", live() - none);
    s.reset();
    fmt::print("  the file has {:.1f} MB\n", double(std::filesystem::file_size(file)) / 1e6);
    std::filesystem::remove(file);
}

}

int main(int argc, char** argv)
{
    const std::string what = argc > 1 ? argv[1] : "";
    const int rules = argc > 2 ? std::atoi(argv[2]) : 0;
    if ((what == "many" || what == "typed") && rules > 0) {
        many(rules, argc > 3 ? std::max(1, std::atoi(argv[3])) : 64, what == "typed");
    }
    else if (what == "big" && rules > 0) {
        big(rules, argc > 3 ? argv[3] : nullptr);
    }
    else {
        fmt::print(stderr, "usage: machine_memory_bench many | typed RULES [MACHINES=64] | big RULES [FILE]\n");
        return 1;
    }
    return 0;
}
