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

#include <linux/perf_event.h>
#include <malloc.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <span>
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

// The thread's own instructions in user space, of what `fn` does.
uint64_t instructions(const std::function<void()>& fn)
{
    perf_event_attr a{};
    a.type = PERF_TYPE_HARDWARE;
    a.size = sizeof(a);
    a.config = PERF_COUNT_HW_INSTRUCTIONS;
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    a.disabled = 1;
    const int fd = int(syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
    if (fd >= 0) ioctl(fd, PERF_EVENT_IOC_ENABLE, 0);
    fn();
    uint64_t n = 0;
    if (fd < 0 || read(fd, &n, sizeof(n)) != ssize_t(sizeof(n))) n = 0;
    if (fd >= 0) close(fd);
    return n;
}

// Values in memory: what the machine's own part of a commit and an open is.
class MapShelf: public circuit::Shelf {
public:
    std::map<int64_t, std::vector<uint8_t>> values;

    size_t bytes() const
    {
        size_t n = 0;
        for (const auto& [at, v]: values) n += v.size();
        return n;
    }
    Expected<void> each(int64_t from, int64_t to, const std::function<Expected<bool>(int64_t, std::span<const uint8_t>)>& fn) override
    {
        for (auto it = values.lower_bound(from); it != values.end() && it->first < to; ++it) {
            LOGOS_TRY(const bool more, fn(it->first, it->second));
            if (!more) break;
        }
        return {};
    }
    Expected<void> put(int64_t number, std::span<const uint8_t> value) override
    {
        values[number].assign(value.begin(), value.end());
        return {};
    }
    Expected<void> drop(int64_t from, int64_t to) override
    {
        values.erase(values.lower_bound(from), values.lower_bound(to));
        return {};
    }
};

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
    all.clear();

    // One that is kept, and opened.
    const auto fresh = [&] { return typed ? std::make_unique<Machine>(type) : std::make_unique<Machine>(); };
    const auto open = [](MapShelf& shelf, Machine& m, circuit::MachineState& state) { must(state.open(shelf, m)); };
    MapShelf shelf;
    uint64_t commit = 0;
    for (int i = 0; i < 2; i++) {                               // the first has what is made once for all of the type
        shelf.values.clear();
        auto m = fresh();
        circuit::MachineState state;
        open(shelf, *m, state);
        if (!typed) add_rules(*m, rules, names);
        begin(*m, names);
        events(*m, names, 20);
        commit = instructions([&] { must(state.write(shelf, *m)); });
        state.done(*m, true);
        auto again = fresh();
        circuit::MachineState s;
        open(shelf, *again, s);
        const auto rows = [](const Machine& of) { return of.circuit().sizes(); };
        if (rows(*m).facts != rows(*again).facts || rows(*m).tokens != rows(*again).tokens) fmt::print("  NOT THE SAME\n");
        if (i) fmt::print("  its rows: {} facts, {} tokens\n", rows(*m).facts, rows(*m).tokens);
    }
    const double before = live();
    auto again = fresh();
    circuit::MachineState s;
    const uint64_t opened = instructions([&] { open(shelf, *again, s); });
    fmt::print("  kept: {:.1f} KB on the shelf, {} instructions to write; opened with {} instructions, {:.1f} KB\n", double(shelf.bytes()) / 1024, commit, opened,
               (live() - before) / 1024);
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
