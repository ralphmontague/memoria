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

// What changes_of costs (docs/sql-changes-design.md, 10): a writer with nobody that listens, and with
// 1 and 10 who do; and a listener, for each change that it is told of. In instructions of the program.
//
//   changes_bench [STORE=memory] [STATEMENTS=2000]
//
// STORE: memory, oltp or swmr (a file in TMPDIR). `one` is an INSERT of a row as a statement of its own, `other` the same
// into a table that nobody listens to, `bulk` one INSERT of as many rows as STATEMENTS.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <fmt/format.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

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
            fmt::print(stderr, "no instruction counter (perf_event_paranoid)\n");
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

template <typename T> T must(Expected<T> r, std::string_view what)
{
    if (!r) {
        fmt::print(stderr, "{}: {}\n", what, to_string(r.error()));
        std::exit(1);
    }
    if constexpr (!std::is_void_v<T>) return std::move(*r);
}
void exec(Database& db, const std::string& text) { must(db.exec(text), text.substr(0, 100)); }

struct Listener {
    Database db;
    std::optional<Statement> st;
    explicit Listener(Database& of): db(of.session())
    {
        st.emplace(must(db.prepare("SELECT * FROM changes_of('t')"), "prepare"));
        next();                       // the row that is there: it listens
    }
    void next()
    {
        if (!must(st->step(), "a listener")) std::exit(1);
    }
};

}

int main(int argc, char** argv)
{
    const std::string store = argc > 1 ? argv[1] : "memory";
    const int n = argc > 2 ? std::atoi(argv[2]) : 2000;
    const StoreKind kind = store == "memory" ? StoreKind::memory : store == "oltp" ? StoreKind::oltp : StoreKind::swmr;
    const Counter c;
    const auto per = [&](uint64_t from) { return double(c.now() - from) / n / 1000; };
    fmt::print("{:<8} {:>9} {:>9} {:>9} {:>9} {:>14}   K instructions a row\n", store, "listeners", "one", "other", "bulk", "told, a row");
    for (const int listeners: {0, 1, 10}) {
        const auto path = (std::filesystem::temp_directory_path() / fmt::format("changes_bench_{}.db", ::getpid())).string();
        std::filesystem::remove(path);
        {
            Database db = must(Database::open(path, kind), path);
            db.set_fiber_sessions();
            exec(db, "CREATE TABLE t(k int PRIMARY KEY, g int, s text); CREATE TABLE u(k int PRIMARY KEY, g int, s text); INSERT INTO t VALUES (0, 0, '')");
            std::vector<std::unique_ptr<Listener>> all;
            for (int i = 0; i < listeners; i++) all.push_back(std::make_unique<Listener>(db));
            auto one = must(db.prepare("INSERT INTO t VALUES ($1::int, 1, 'some text of a row')"), "one");
            auto other = must(db.prepare("INSERT INTO u VALUES ($1::int, 1, 'some text of a row')"), "other");
            const auto run = [&](Statement& st) {
                const uint64_t from = c.now();
                for (int i = 1; i <= n; i++) {
                    st.reset();
                    must(st.bind(1, Value::of_int(TypeId::int4, i)), "bind");
                    must(st.step(), "a write");
                }
                return per(from);
            };
            const double a = run(one), b = run(other);
            const uint64_t from = c.now();
            exec(db, fmt::format("INSERT INTO t SELECT x, 1, 'some text of a row' FROM generate_series({}, {}) x", n + 1, 2 * n));
            const double bulk = per(from);
            const uint64_t reading = c.now();
            for (auto& l: all) {
                for (int i = 0; i < 2 * n; i++) l->next();
            }
            const double told = listeners ? per(reading) / 2 / listeners : 0;
            fmt::print("{:<8} {:>9} {:>9.1f} {:>9.1f} {:>9.2f} {:>14.2f}\n", "", listeners, a, b, bulk, told);
        }
        std::filesystem::remove(path);
    }
}
