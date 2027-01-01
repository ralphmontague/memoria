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

// What the rules of a module of Reeve's cost, one call (docs/deem-reeve-design.md, 7): by the batch engine, and by a machine made for
// the call. The same rules for both: a relation with a key that nothing comes into, and it is the machine.
//
// usage: reeve_rules_bench [rows] [calls]

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>

#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <format>
#include <print>
#include <string>

using namespace memoria;
using namespace memoria::sql;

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
        if (fd < 0) {
            std::println(stderr, "no instruction counter (perf_event_paranoid)");
            std::exit(1);
        }
    }
    ~Counter() { ::close(fd); }
    Counter(const Counter&) = delete;
    Counter& operator=(const Counter&) = delete;
    uint64_t now() const
    {
        uint64_t v = 0;
        return ::read(fd, &v, sizeof(v)) == sizeof(v) ? v : 0;
    }
};

// `roads`: as many towns as roads; `cities`: one town of ten is large.
constexpr std::string_view Rules = R"(
    .decl to(a: number, b: number)
    to(a, c) :- roads(a, b), roads(b, c), a < 1000.
    .decl reach(a: number, b: number)
    reach(a, b) :- roads(a, b), a < 10.
    reach(a, c) :- reach(a, b), roads(b, c).
    .decl big(a: number, n: number)
    big(a, n) :- towns(a, name), name = "large", n = count : { roads(a, _) }.
)";

void exec(Database& db, const std::string& text)
{
    if (auto r = db.exec(text); !r) {
        std::println(stderr, "{}: {}", text.substr(0, 300), to_string(r.error()));
        std::exit(1);
    }
}

}

int main(int argc, char** argv)
{
    const int rows = argc > 1 ? std::atoi(argv[1]) : 1000, calls = argc > 2 ? std::atoi(argv[2]) : 20;
    const Counter counter;
    auto opened = Database::open();
    if (!opened) return 1;
    Database& db = *opened;
    exec(db, "create table road(a bigint, b bigint); create table town(a bigint, name text)");
    exec(db, std::format("insert into road select i, (i * 7919 + 13) % {0} from generate_series(0, {0} - 1) i", rows));
    exec(db, std::format("insert into town select i, case when i % 10 = 0 then 'large' else 'small' end from generate_series(0, {} - 1) i", rows));
    std::string text = "module m;\n";
    for (const bool machine: {false, true}) {
        const char* const r = machine ? "machine" : "batch";
        text += std::format("rules {}(roads: relation, towns: relation) {{{}{}}}\n", r, Rules,
                            machine ? "    .decl none(x: number, y: number) key x\n    none(a, b) :- roads(a, b), a < 0.\n" : "");
        for (const char* const of: {"to", "reach", "big"}) {
            text += std::format("pub fn {0}_{1}(n: int) {{ let all = 0; for i in 0..n {{ let r = {0}(sql {{ select a, b from road }}, sql {{ select a, name from town }}); all = all + count(r.{1}); }} return all; }}\n", r, of);
        }
    }
    exec(db, "create module as $reeve$" + text + "$reeve$");
    std::println("{:>7} {:>8} {:>12} {:>12} {:>10} {:>9}", "rows", "rules", "engine", "instructions", "us", "first");
    for (const char* const of: {"to", "reach", "big"}) {
        for (const char* const r: {"batch", "machine"}) {
            const auto run = [&](int n) {
                const auto t = std::chrono::steady_clock::now();
                const uint64_t at = counter.now();
                exec(db, std::format("select m.{}_{}({})", r, of, n));
                return std::pair{counter.now() - at, std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count()};
            };
            const auto first = run(1), one = run(1), many = run(calls + 1);
            std::println("{:>7} {:>8} {:>12} {:>12.0f} {:>10.1f} {:>9.1f}", rows, of, r, double(many.first - one.first) / calls, (many.second - one.second) / calls, first.second);
        }
    }
}
