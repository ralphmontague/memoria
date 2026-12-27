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

// What keeping a machine in a store costs among N rules (docs/datalog-state-design.md, 10). The rules
// are those of machine_bench: an event meets MEETS of them, whatever N is.
//
//   machine_store_bench RULES [STEPS=2000] [MEETS=10] [FILE=$TMPDIR/machine_store_bench]
//
// Told: the making of the machine, in memory; the first commit, an image of all; a step and its commit;
// an open that makes the steps again; a commit that makes an image after one more rule; an open that derives the rows anew.
// The file is made and removed; one that is there is not touched.

#include <memoria/machine/stored_machine.hpp>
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
#include <filesystem>
#include <string>
#include <vector>

using namespace memoria;
using circuit::Word;

namespace {

// The thread's own instructions in user space, and the time.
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

struct Took {
    double mi, ms;
};
template<class Fn>
Took took(const Counter& counter, Fn&& fn)
{
    const auto t = std::chrono::steady_clock::now();
    const uint64_t a = counter.now();
    fn();
    return {double(counter.now() - a) / 1e6, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count()};
}

std::string rule(int i, int names)
{
    return fmt::format("act(x, {}) :- seen(x, {}, v), v > {}, on({}, {}), last({}, v).\n", i, i % names, i % 2 ? 0 : 1'000'000, i % names, i % 3, i % names);
}

}

int main(int argc, char** argv)
{
    const int n = argc > 1 ? std::atoi(argv[1]) : 0, steps = argc > 2 ? std::atoi(argv[2]) : 2000, meets = argc > 3 ? std::atoi(argv[3]) : 10;
    if (n < 1 || steps < 1 || meets < 1) {
        fmt::print(stderr, "usage: machine_store_bench RULES [STEPS=2000] [MEETS=10] [FILE]\n");
        return 1;
    }
    const std::string path = argc > 4 ? std::string(argv[4]) : (std::filesystem::temp_directory_path() / "machine_store_bench").string();
    if (std::filesystem::exists(path)) {
        fmt::print(stderr, "{} is there already\n", path);
        return 1;
    }
    const int names = std::max(1, n / meets);
    std::string text = ".decl seen(x: number, n: number, v: number) event\n.decl on(n: number, mode: number) state\n"
                       ".decl last(n: number, v: number) state\n.decl act(x: number, i: number) action\n.phase one\n"
                       "-last(n, y), +last(n, v) :- seen(_, n, v), last(n, y).\n.phase two\n";
    for (int i = 0; i < n; i++) text += rule(i, names);
    const auto program = must(sql::parse_datalog(text, "rules.dl"));
    const Counter counter;
    // No image but the first and those asked for.
    machine::StoredMachine::Settings keep;
    keep.state.part = 1e9;
    auto s = must(machine::StoredMachine::open(path, keep));
    const auto rel = [&](const char* name) { return size_t(s->machine().declared().find_rel(name)); };
    const auto made = took(counter, [&] {
        auto& m = s->machine();
        must(m.declare(program));
        for (const auto& r: program.rules) must(m.add(r, "rules.dl"));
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
    });
    const auto first = took(counter, [&] { must(s->commit()); });
    fmt::print("{} rules: made in {:.0f} M instr, {:.0f} ms; the first commit {:.0f} M, {:.0f} ms, an image of {:.1f} MB\n", n, made.mi, made.ms, first.mi,
               first.ms, double(s->stats().image) / 1e6);
    const auto open = [&](const machine::StoredMachine::Settings& with) {
        s.reset();
        const auto t = took(counter, [&] { s = must(machine::StoredMachine::open(path, with)); });
        fmt::print("  an open: {:.0f} M instr, {:.0f} ms, {} steps made again{}\n", t.mi, t.ms, s->stats().steps, s->stats().derived ? ", the rows derived again" : "");
    };
    open(keep);
    uint64_t x = 12345;
    std::vector<uint64_t> step, commit;
    double step_ms = 0, commit_ms = 0;
    const uint64_t record = s->stats().record;
    for (int i = 1; i <= steps; i++) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;
        const auto a = took(counter, [&] {
            const Word row[] = {flow::word_of_int(i), flow::word_of_int(int64_t((x >> 33) % uint64_t(names))), flow::word_of_int(i)};
            must(s->machine().change(rel("seen"), row, 1));
            must(s->machine().step(i));
            while (s->machine().waiting()) must(s->machine().step(i));
        });
        const auto b = took(counter, [&] { must(s->commit()); });
        step.push_back(uint64_t(a.mi * 1e6));
        commit.push_back(uint64_t(b.mi * 1e6));
        step_ms += a.ms;
        commit_ms += b.ms;
    }
    fmt::print("  an event: median {} instr, {:.1f} us; its commit {} instr, {:.1f} us, {:.1f} bytes\n", median(step), step_ms * 1e3 / steps, median(commit),
               commit_ms * 1e3 / steps, double(s->stats().record - record) / steps);
    open(keep);
    // An image now, with one more rule in it.
    machine::StoredMachine::Settings image;
    image.state.part = 0;
    image.state.least = 0;
    open(image);
    const auto one = must(sql::parse_datalog(text.substr(0, text.find(".phase one")) + ".phase one\n.phase two\n" + rule(n, names), "one.dl"));
    must(s->machine().add(one.rules.back(), "one.dl"));
    must(s->machine().step(steps + 1));
    const auto again = took(counter, [&] { must(s->commit()); });
    fmt::print("  a commit with an image, one more rule: {:.0f} M instr, {:.0f} ms, {} image\n", again.mi, again.ms, s->stats().images);
    open(keep);
    // Rules whose texts are in the file only, and then the same, given again, with the texts in memory.
    std::vector<uint64_t> numbers;
    for (size_t i = 0; const uint64_t r: s->machine().numbers()) {
        if (i++ % (size_t(n) / 1000 + 1) == 0) numbers.push_back(r);
    }
    for (const char* where: {"in the file", "in memory"}) {
        auto& m = s->machine();
        std::vector<uint64_t> told, gone;
        std::vector<std::string> texts;
        for (const uint64_t r: numbers) told.push_back(uint64_t(took(counter, [&] { texts.push_back(must(m.rule(r)).text); }).mi * 1e6));
        for (const uint64_t r: numbers) gone.push_back(uint64_t(took(counter, [&] { must(m.remove(r)); }).mi * 1e6));
        fmt::print("  {} rules with their texts {}: median {} instr to tell one, {} to take it away\n", numbers.size(), where, median(told), median(gone));
        for (size_t i = 0; i < numbers.size(); i++) {
            const auto again = must(sql::parse_datalog(text.substr(0, text.find("-last(")) + ".phase two\n" + texts[i] + "\n", "rules.dl"));
            must(m.add(again.rules[0], "rules.dl"));
            numbers[i] = m.last();
        }
    }
    const auto file = std::filesystem::file_size(path);
    keep.state.derive = true;
    open(keep);
    s.reset();
    fmt::print("  the file has {:.1f} MB\n", double(file) / 1e6);
    std::filesystem::remove(path);
    return 0;
}
