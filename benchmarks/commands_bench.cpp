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

// What a database's transactions as commands cost (docs/replication-ddl-design.md, sections 3 and 4): a writer that tells
// nobody and one that tells a sink, the bytes that a transaction comes to, and a follower that applies them. In
// instructions of the program.
//
//   commands_bench [N=2000]
//   commands_bench read [N=2000]     a SELECT by key: in a database alone, and in one led with a proof (docs/replica-reads-design.md)
//
// An OLTP store in TMPDIR. `one` rows are statements of their own, `many` one statement of N rows.

#include "../dsl-engine/sql/lib/storage/follower.hpp"
#include "../dsl-engine/sql/lib/session/internal.hpp"

#include <fmt/format.h>

#include <cstdlib>
#include <ctime>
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

Storage& storage(const Database& db) { return *DatabaseAccess::engine(db).st; }

using Raw = std::vector<uint8_t>;

struct KeepsAll final: CommandSink {
    Raw now;
    std::vector<Raw>* ended;
    explicit KeepsAll(std::vector<Raw>* to): ended(to) {}
    Expected<void> piece(Storage&, std::span<const uint8_t> bytes, bool) override
    {
        now.insert(now.end(), bytes.begin(), bytes.end());
        return {};
    }
    void committed() noexcept override { ended->push_back(std::exchange(now, {})); }
    void dropped() noexcept override { now.clear(); }
    size_t piece_bytes() const noexcept override { return 1 << 20; }
};

struct Step {
    const char* name;
    const char* sql;    // with $1, run N times; or once, when `many`
    bool many;
};
constexpr Step steps[] = {
    {"insert, one", "INSERT INTO t VALUES ($1::int, $1::int % 100, 'some text of a row')", false},
    {"update, one", "UPDATE t SET s = 'another text of it' WHERE k = $1::int", false},
    {"update of the index, one", "UPDATE t SET g = g + 1 WHERE k = $1::int", false},
    {"delete, one", "DELETE FROM t WHERE k = $1::int", false},
    {"insert, many", "INSERT INTO t SELECT x, x % 100, 'some text of a row' FROM generate_series({0} + 1, 2 * {0}) x", true},
    {"update, many", "UPDATE t SET s = 'another text of it' WHERE k > {0}", true},
    {"delete, many", "DELETE FROM t WHERE k > {0}", true},
    {"wide: insert, many", "INSERT INTO w SELECT x, x, x, x / 7.0, 'some text of a row', 'and another one', now(), x % 2 = 0 FROM generate_series(1, {0}) x", true},
    {"wide: update, one", "UPDATE w SET b = b + 1 WHERE k = $1::int", false},
    {"wide: update, many", "UPDATE w SET b = b + 1", true},
    {"wide: ADD COLUMN .. DEFAULT 1", "ALTER TABLE w ADD COLUMN n int DEFAULT 1", true},
    {"wide: ALTER COLUMN .. TYPE", "ALTER TABLE w ALTER COLUMN b TYPE text", true},
    {"wide: DROP COLUMN", "ALTER TABLE w DROP COLUMN n", true},
};

// As replication::Proof says it of a server with a lease.
struct Leads final: LeadProof {
    uint64_t now() const noexcept override
    {
        timespec t{};
        ::clock_gettime(CLOCK_BOOTTIME, &t);
        return uint64_t(t.tv_sec) * 1'000'000'000 + uint64_t(t.tv_nsec);
    }
    std::atomic<uint64_t> term{1}, proved{1}, until{~uint64_t{0}};
    bool holds(uint64_t t, uint64_t at) const noexcept override
    {
        const uint64_t u = until.load(), p = proved.load();
        return term.load() == t && (at < u || at <= p);
    }
};

int read_bench(int n)
{
    const Counter c;
    const std::string path = (std::filesystem::temp_directory_path() / fmt::format("commands_bench_{}.db", ::getpid())).string();
    std::filesystem::remove(path);
    {
        Database db = must(Database::open(path, StoreKind::oltp), path);
        exec(db, fmt::format("CREATE TABLE t(k int PRIMARY KEY, g int, s text); INSERT INTO t SELECT x, x, 'some text of a row' FROM generate_series(1, {}) x", n));
    }
    for (const bool led: {false, true}) {
        Database db = must(led ? DatabaseAccess::open_copied(path) : Database::open(path, StoreKind::oltp), path);
        if (led) {
            if (storage(db).doubt()) must(storage(db).settle_doubt(true), "the last commit");
            must(storage(db).lead(1, std::make_shared<Leads>()), "the lead");
        }
        const auto run = [&](Database& s) {
            auto st = must(s.prepare("SELECT s FROM t WHERE k = $1::int"), "the query");
            double cost = 0;
            for (const int times: {100, n}) {       // the first ones fill the cache
                const uint64_t from = c.now();
                for (int i = 1; i <= times; i++) {
                    st.reset();
                    must(st.bind(1, Value::of_int(TypeId::int4, i)), "bind");
                    if (!must(st.step(), "a read")) std::exit(1);
                    must(st.step(), "the end");
                }
                cost = double(c.now() - from) / times;
            }
            return cost;
        };
        fmt::print("a row by its key, {}: {:.0f} instructions\n", led ? "led with a proof" : "alone", run(db));
    }
    std::filesystem::remove(path);
    return 0;
}

}

int main(int argc, char** argv)
{
    if (argc > 1 && std::string_view(argv[1]) == "read") return read_bench(argc > 2 ? std::atoi(argv[2]) : 2000);
    const int n = argc > 1 ? std::atoi(argv[1]) : 2000;
    const Counter c;
    const auto file = [](int i) { return (std::filesystem::temp_directory_path() / fmt::format("commands_bench_{}_{}.db", ::getpid(), i)).string(); };
    const std::string path[] = {file(0), file(1), file(2)};
    const auto remove = [&] { for (const auto& p: path) std::filesystem::remove(p); };
    remove();
    {
        Database db = must(Database::open(path[0], StoreKind::oltp), path[0]);
        exec(db, "CREATE TABLE t(k int PRIMARY KEY, g int, s text); CREATE INDEX ON t(g); INSERT INTO t VALUES (0, 0, '');"
                 "CREATE TABLE w(k int PRIMARY KEY, a int, b int, c numeric, d text, e text, f timestamptz, g boolean)");
    }
    for (int i: {1, 2}) std::filesystem::copy_file(path[0], path[i]);
    {
        // One tells nobody, the second a sink, the third follows the second.
        std::vector<Database> dbs;
        for (const auto& p: path) dbs.push_back(must(Database::open(p, StoreKind::oltp), p));
        std::vector<Raw> ended;
        storage(dbs[1]).tell(std::make_unique<KeepsAll>(&ended));
        Follower follower(storage(dbs[2]));
        fmt::print("K instructions a row    {:>27} {:>9} {:>9} {:>9} {:>12}\n", "alone", "telling", "more, %", "following", "bytes a row");
        for (const Step& s: steps) {
            double cost[3]{};
            for (int w: {0, 1}) {
                if (s.many) {
                    const std::string text = fmt::format(fmt::runtime(s.sql), n);
                    const uint64_t from = c.now();
                    exec(dbs[w], text);
                    cost[w] = double(c.now() - from) / n / 1000;
                    continue;
                }
                auto st = must(dbs[w].prepare(s.sql), s.sql);
                const uint64_t from = c.now();
                for (int i = 1; i <= n; i++) {
                    st.reset();
                    must(st.bind(1, Value::of_int(TypeId::int4, i)), "bind");
                    must(st.step(), "a write");
                }
                cost[w] = double(c.now() - from) / n / 1000;
            }
            size_t bytes = 0;
            const uint64_t from = c.now();
            for (const Raw& t: ended) {
                bytes += t.size();
                must(follower.piece(t, true), "a piece");
                must(follower.commit(), "a commit");
            }
            cost[2] = double(c.now() - from) / n / 1000;
            ended.clear();
            fmt::print("{:<30} {:>20.2f} {:>9.2f} {:>9.1f} {:>9.2f} {:>12.1f}\n", s.name, cost[0], cost[1], (cost[1] / cost[0] - 1) * 100, cost[2], double(bytes) / n);
        }
        // Statements that change the catalog, of a database with many tables.
        for (const int tables: {100, 1000}) {
            const int more = 30;
            for (int i = tables == 100 ? 0 : 100; i < tables; i++) {
                for (int w: {0, 1}) exec(dbs[w], fmt::format("CREATE TABLE c{0}(k int PRIMARY KEY, a text, b int); CREATE INDEX ON c{0}(b)", i));
            }
            const auto follow = [&] {
                for (const Raw& t: std::exchange(ended, {})) {
                    must(follower.piece(t, true), "a piece");
                    must(follower.commit(), "a commit");
                }
            };
            follow();
            for (const char* sql: {"CREATE TABLE m{0}_{1}(k int PRIMARY KEY, a text)", "ALTER TABLE m{0}_{1} ADD COLUMN b int", "DROP TABLE m{0}_{1}"}) {
                double cost[3]{};
                for (int w: {0, 1}) {
                    const uint64_t from = c.now();
                    for (int i = 0; i < more; i++) exec(dbs[w], fmt::format(fmt::runtime(sql), tables, i));
                    cost[w] = double(c.now() - from) / more / 1000;
                }
                size_t bytes = 0;
                for (const Raw& t: ended) bytes += t.size();
                const uint64_t from = c.now();
                follow();
                cost[2] = double(c.now() - from) / more / 1000;
                fmt::print("{:<30} {:>20.1f} {:>9.1f} {:>9.1f} {:>9.1f} {:>12.1f}\n", fmt::format("{} tables: {}", tables, std::string_view(sql).substr(0, 12)), cost[0],
                           cost[1], (cost[1] / cost[0] - 1) * 100, cost[2], double(bytes) / more);
            }
        }
        const std::string d = must(Follower::difference(storage(dbs[1]), storage(dbs[2])), "the difference");
        if (!d.empty()) fmt::print("THEY DIFFER: {}\n", d);
        storage(dbs[1]).tell(nullptr);
    }
    remove();
}
