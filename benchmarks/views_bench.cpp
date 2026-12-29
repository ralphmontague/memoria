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

// A Datalog program or an SQL query as a view, in each way there is (docs/sql-datalog-views-design.md, 12 to 14): computed
// in the query, materialized and filled by REFRESH, kept by the circuit. What each costs, in
// instructions, and what the last one adds to a write of the tables under it.
//
//   views_bench [STORE=memory] [ROWS=100000] [STEPS=1000] [PROGRAM...]
//   views_bench STORE ROWS ask                 what it costs to ask a computed view by a column's value
//   views_bench STORE ROWS time                what now() in a view costs (docs/sql-views-time-design.md), and the clock's steps
//
// STORE: memory, oltp or swmr (a file in TMPDIR). Programs:
//   join   orders over 90 with their customers' cities: a row in 10 of ROWS orders, ROWS / 10 customers
//   count  the number and the sum of each customer's orders
//   reach  the closure of ROWS roads in circles of ten: ten rows a road
//   absent customers without an order
//   sql-join   `join` as an SQL query
//   sql-filter orders over 90, with a sum computed and a text that may be NULL
//   sql-count  `count` as an SQL query
//   sql-whole  one group of all orders: their number, their sum, the greatest amount
//   sql-left   the customers with their orders over 90, those without any too
//   sql-absent `absent` as an SQL query
//   sql-each   the customers with the number of their orders, by a subquery
//
// A step is a statement of its own that changes one row, by turns an INSERT, an UPDATE and a DELETE.
// `bulk` is one INSERT of a tenth of the rows.
// `reopened` is the first write after an open; `stored/r` the bytes of the circuit's runs in the store a row, `journal` those of its journal.

#include <memoria/sql/database.hpp>
#include <memoria/sql/value.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <linux/perf_event.h>
#include <malloc.h>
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

const std::map<std::string, std::string> SQL_TEXTS = {
    {"sql-join", "SELECT o.id AS o, c.city FROM orders o JOIN customers c ON c.id = o.customer WHERE o.amount > 90"},
    {"sql-filter", "SELECT id, amount * 2 + 1 AS twice, note FROM orders WHERE amount > 90"},
    {"sql-count", "SELECT customer, count(*) AS n, sum(amount) AS total FROM orders GROUP BY customer"},
    {"sql-whole", "SELECT count(*) AS n, sum(amount) AS total, max(amount) AS most FROM orders"},
    {"sql-left", "SELECT c.id, o.id AS o, o.amount FROM customers c LEFT JOIN orders o ON o.customer = c.id AND o.amount > 90"},
    {"sql-absent", "SELECT id FROM customers c WHERE NOT EXISTS (SELECT 1 FROM orders o WHERE o.customer = c.id)"},
    {"sql-each", "SELECT id, (SELECT count(*) FROM orders o WHERE o.customer = c.id) AS n FROM customers c"},
};
const std::map<std::string, std::string> TEXTS = {
    {"join", ".table orders(id, customer, amount) .table customers(id, city) .decl big(o: number, city: symbol) .output big "
             "big(o, city) :- orders(o, c, a), a > 90, customers(c, city)."},
    {"count", ".table orders(id, customer, amount) .decl n(c: number, n: number, total: number) .output n "
              "n(c, n, t) :- orders(_, c, _), n = count : { orders(_, c, _) }, t = sum a : { orders(_, c, a) }."},
    {"reach", ".table roads(a, b) .decl r(a: number, b: number) .output r r(a, b) :- roads(a, b). r(a, c) :- r(a, b), roads(b, c)."},
    {"absent", ".table orders(customer) .table customers(id) .decl w(c: number) .output w w(c) :- customers(c), !orders(c)."},
};

void exec(Database& db, const std::string& text)
{
    if (auto r = db.exec(text); !r) {
        fmt::print(stderr, "{}: {}\n", text.substr(0, 200), to_string(r.error()));
        std::exit(1);
    }
}

int64_t number(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st || !st->step().value_or(false)) {
        fmt::print(stderr, "{}: no row\n", text);
        std::exit(1);
    }
    return st->column(0).i;
}

std::string big(uint64_t n) { return n < 10'000'000 ? fmt::format("{:.0f} K", double(n) / 1e3) : fmt::format("{:.0f} M", double(n) / 1e6); }

}

// What it costs to ask a computed view by its first column (docs/sql-datalog-views-design.md, 16): all its rows; one value, then
// another by the same prepared statement; a hundred by a join; each value there is, by a correlated subquery.
int asks(StoreKind kind, const std::string& path, const Counter& counter, int64_t rows)
{
    fmt::print("{:10} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9}\n", "", "all rows", "one", "prepare", "again", "hundred", "each");
    std::map<std::string, std::string> texts;
    for (const auto& [name, text]: TEXTS) texts.emplace(name, fmt::format("DATALOG $${}$$", text));
    for (const char* name: {"sql-join", "sql-filter", "sql-count", "sql-left"}) texts.emplace(name, SQL_TEXTS.at(name));
    for (const auto& [name, text]: texts) {
        std::filesystem::remove(path);
        auto db = Database::open(path, kind);
        if (!db) return 1;
        const auto cost = [&](const std::string& q) {
            const uint64_t from = counter.now();
            exec(*db, q);
            return big(counter.now() - from);
        };
        exec(*db, "CREATE TABLE orders(id int PRIMARY KEY, customer int NOT NULL, amount int NOT NULL, note text)");
        exec(*db, "CREATE TABLE customers(id int PRIMARY KEY, city text NOT NULL)");
        exec(*db, "CREATE TABLE roads(a int NOT NULL, b int NOT NULL)");
        exec(*db, fmt::format("INSERT INTO roads SELECT g, g / 10 * 10 + (g + 1) % 10 FROM generate_series(0, {}) g", rows - 1));
        exec(*db, fmt::format("INSERT INTO orders SELECT g, g * 7 % {}, g * 13 % 100, 'note ' || g FROM generate_series(0, {}) g", rows / 10, rows - 1));
        exec(*db, fmt::format("INSERT INTO customers SELECT g, 'city ' || g % 1000 FROM generate_series(0, {}) g", rows / 10 + 99));
        exec(*db, "CREATE INDEX ON roads(a); CREATE INDEX ON orders(customer)");
        exec(*db, fmt::format("CREATE VIEW computed AS {}", text));
        const auto [column, values] = [&] {
            auto st = db->prepare("SELECT * FROM computed LIMIT 0");
            return std::pair(st->column_name(0), rows / 10 - 1);
        }();
        const std::string by = fmt::format("SELECT count(*) FROM computed WHERE {} = ", column);
        const std::string all = cost("SELECT count(*) FROM computed");
        cost(by + "3");
        const std::string one = cost(by + "17");
        const std::string prepare = cost(fmt::format("PREPARE ask(bigint) AS {}$1", by));
        for (int i = 4; i < 10; i++) cost(fmt::format("EXECUTE ask({})", i));       // its second run compiles it
        const std::string again = cost("EXECUTE ask(18)");
        const std::string hundred = cost(fmt::format("SELECT count(*) FROM (VALUES {}) v(x) JOIN computed ON {} = x", [] {
            std::string v;
            for (int i = 0; i < 100; i++) v += fmt::format("{}({})", i ? ", " : "", i * 13);
            return v;
        }(), column));
        const std::string each = cost(fmt::format("SELECT sum(({}g)) FROM generate_series(0, {}) g", by, values));
        fmt::print("{:10} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9}\n", name, all, one, prepare, again, hundred, each);
        std::fflush(stdout);
    }
    std::filesystem::remove(path);
    return 0;
}

// Rows by the time, one a millisecond: a view of all, one of those of the last hour, and the time that goes on.
int times(StoreKind kind, const std::string& path, const Counter& counter, int64_t rows)
{
    constexpr int64_t START = int64_t(36525) * 86400 * 1'000'000, HOUR = int64_t(3600) * 1'000'000;     // 2100-01-01
    fmt::print("{:10} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9}\n", "", "bytes/row", "a row", "0 due", "1", "10", "100", "1000", "10000");
    const std::pair<const char*, const char*> views[] = {
        {"none", ""},
        {"rows", "SELECT id, v FROM measured"},
        {"rows-hour", "SELECT id, v FROM measured WHERE at > now() - interval '1 hour'"},
        {"groups", "SELECT sensor, count(*) AS n, sum(v) AS v FROM measured GROUP BY sensor"},
        {"grps-hour", "SELECT sensor, count(*) AS n, sum(v) AS v FROM measured WHERE at > now() - interval '1 hour' GROUP BY sensor"},
    };
    for (const auto& [name, text]: views) {
        std::filesystem::remove(path);
        auto db = Database::open(path, kind);
        if (!db) return 1;
        const auto cost = [&](const std::function<void()>& fn) {
            const uint64_t from = counter.now();
            fn();
            return counter.now() - from;
        };
        const auto tick = [&](int64_t t) {
            if (auto r = db->tick(t); !r) {
                fmt::print(stderr, "tick: {}\n", to_string(r.error()));
                std::exit(1);
            }
        };
        exec(*db, "CREATE TABLE measured(id int PRIMARY KEY, sensor int NOT NULL, at timestamptz NOT NULL, v int NOT NULL)");
        const auto more = [](int64_t from, int64_t to) {
            return fmt::format("INSERT INTO measured SELECT g, g % 1000, '2100-01-01 00:00Z'::timestamptz + g * interval '1 millisecond', g % 77 "
                               "FROM generate_series({}, {}) g", from, to);
        };
        exec(*db, more(0, rows - 1));
        ::malloc_trim(0);
        const size_t before = ::mallinfo2().uordblks + ::mallinfo2().hblkhd;
        if (*text) exec(*db, fmt::format("CREATE MATERIALIZED VIEW kept WITH (incremental = true) AS {}", text));
        const size_t bytes = ::mallinfo2().uordblks + ::mallinfo2().hblkhd - before;
        int64_t now = START + HOUR - 1;
        tick(now);
        int64_t next = rows;
        const auto step = [&] {
            exec(*db, more(next, next));
            next++;
        };
        for (int i = 0; i < 100; i++) step();
        const uint64_t row = cost([&] { for (int i = 0; i < 300; i++) step(); }) / 300;
        std::string ticks;
        for (const int64_t due: {0, 1, 10, 100, 1000, 10000}) {
            // Those that are due go in one step.
            uint64_t n = 0;
            const int times = due <= 100 ? 10 : 1;
            for (int i = 0; i < times; i++) {
                now += due * 1000;
                n += cost([&] { tick(now); });
            }
            ticks += fmt::format(" {:>9}", big(n / uint64_t(times)));
        }
        fmt::print("{:10} {:>9} {:>9}{}\n", name, bytes / size_t(rows), big(row), ticks);
        std::fflush(stdout);
    }
    std::filesystem::remove(path);
    return 0;
}

int main(int argc, char** argv)
{
    const std::string store = argc > 1 ? argv[1] : "memory";
    const int64_t rows = argc > 2 ? std::atoll(argv[2]) : 100'000;
    const int64_t steps = (argc > 3 ? std::atoll(argv[3]) + 2 : 1000) / 3 * 3;        // rounds of three
    std::vector<std::string> names(argv + std::min(argc, 4), argv + argc);
    if (names.empty()) {
        for (const auto* texts: {&TEXTS, &SQL_TEXTS}) {
            for (const auto& [name, text]: *texts) {
                names.push_back(name);
            }
        }
    }
    const StoreKind kind = store == "oltp" ? StoreKind::oltp : store == "swmr" ? StoreKind::swmr : StoreKind::memory;
    const auto path = (std::filesystem::temp_directory_path() / fmt::format("views_bench_{}.db", ::getpid())).string();
    const Counter counter;
    if (argc > 3 && std::string_view(argv[3]) == "ask") {
        fmt::print("{} store, {} rows; instructions\n", store, rows);
        return asks(kind, path, counter, rows);
    }
    if (argc > 3 && std::string_view(argv[3]) == "time") {
        fmt::print("{} store, {} rows; instructions\n", store, rows);
        return times(kind, path, counter, rows);
    }
    fmt::print("{} store, {} rows, {} steps; instructions\n", store, rows, steps);
    fmt::print("{:10} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9}\n", "", "rows", "computed", "REFRESH", "fill", "step", "no view",
               "bulk", "no view", "reopened", "bytes/row", "stored/r", "journal");
    for (const auto& name: names) {
        const auto program = TEXTS.find(name), query = SQL_TEXTS.find(name);
        if (program == TEXTS.end() && query == SQL_TEXTS.end()) {
            fmt::print(stderr, "no program {}\n", name);
            return 1;
        }
        const std::string text = query != SQL_TEXTS.end() ? query->second : fmt::format("DATALOG $${}$$", program->second);
        std::filesystem::remove(path);
        std::optional<Database> db;
        const auto open = [&] {
            db.reset();
            auto o = Database::open(path, kind);
            if (!o) {
                fmt::print(stderr, "{}: {}\n", path, to_string(o.error()));
                std::exit(1);
            }
            db.emplace(std::move(*o));
        };
        open();
        const auto cost = [&](const std::function<void()>& fn) {
            const uint64_t from = counter.now();
            fn();
            return counter.now() - from;
        };
        const bool roads = name == "reach";
        exec(*db, "CREATE TABLE orders(id int PRIMARY KEY, customer int NOT NULL, amount int NOT NULL, note text)");
        exec(*db, "CREATE TABLE customers(id int PRIMARY KEY, city text NOT NULL)");
        exec(*db, "CREATE TABLE roads(a int NOT NULL, b int NOT NULL)");
        if (roads) {
            exec(*db, fmt::format("INSERT INTO roads SELECT g, g / 10 * 10 + (g + 1) % 10 FROM generate_series(0, {}) g", rows - 1));
        }
        else {
            exec(*db, fmt::format("INSERT INTO orders SELECT g, g * 7 % {}, g * 13 % 100, 'note ' || g FROM generate_series(0, {}) g", rows / 10, rows - 1));
            exec(*db, fmt::format("INSERT INTO customers SELECT g, 'city ' || g % 1000 FROM generate_series(0, {}) g", rows / 10 + 99));
        }
        // One row more, changed, gone; a road is out of a circle and into another.
        const auto step = [&](int64_t i) {
            const int64_t k = rows * 2 + i / 3;
            switch (i % 3) {
                case 0: exec(*db, roads ? fmt::format("INSERT INTO roads VALUES ({}, {})", k * 7 % rows, k)
                                        : fmt::format("INSERT INTO orders VALUES ({}, {}, 95, 'more')", k, k * 31 % (rows / 10 + 100))); break;
                case 1: exec(*db, roads ? fmt::format("UPDATE roads SET b = {} WHERE a = {} AND b = {}", k + 1, k * 7 % rows, k)
                                        : fmt::format("UPDATE orders SET customer = {} WHERE id = {}", k * 37 % (rows / 10 + 100), k)); break;
                default: exec(*db, roads ? fmt::format("DELETE FROM roads WHERE a = {} AND b = {}", k * 7 % rows, k + 1)
                                         : fmt::format("DELETE FROM orders WHERE id = {}", k));
            }
        };
        if (roads) {
            exec(*db, "CREATE INDEX ON roads(a)");
        }
        const auto all_steps = [&] {
            return cost([&] {
                       for (int64_t i = 0; i < steps; i++) step(i);
                   }) / uint64_t(steps);
        };
        const auto bulk = [&] {
            const uint64_t n = cost([&] {
                exec(*db, roads ? fmt::format("INSERT INTO roads SELECT g, g / 10 * 10 + (g + 1) % 10 FROM generate_series({}, {}) g", rows * 10, rows * 10 + rows / 10 - 1)
                                : fmt::format("INSERT INTO orders SELECT g, g * 7 % {}, g * 13 % 100, 'note ' || g FROM generate_series({}, {}) g", rows / 10,
                                              rows * 10, rows * 10 + rows / 10 - 1));
            });
            exec(*db, roads ? fmt::format("DELETE FROM roads WHERE a >= {}", rows * 10) : fmt::format("DELETE FROM orders WHERE id >= {}", rows * 10));
            return n;
        };
        all_steps();        // what the first statements make: pages, plans
        const uint64_t bare_step = all_steps(), bare_bulk = bulk();
        exec(*db, fmt::format("CREATE VIEW computed AS {}", text));
        int64_t out = 0;
        const uint64_t computed = cost([&] { out = number(*db, "SELECT count(*) FROM computed"); });
        exec(*db, fmt::format("CREATE MATERIALIZED VIEW filled AS {} WITH NO DATA", text));
        const uint64_t refresh = cost([&] { exec(*db, "REFRESH MATERIALIZED VIEW filled"); });
        exec(*db, "DROP MATERIALIZED VIEW filled");
        ::malloc_trim(0);
        const size_t before = ::mallinfo2().uordblks + ::mallinfo2().hblkhd;
        const uint64_t fill = cost([&] { exec(*db, fmt::format("CREATE MATERIALIZED VIEW kept WITH (incremental = true) AS {}", text)); });
        const size_t bytes = ::mallinfo2().uordblks + ::mallinfo2().hblkhd - before;
        const uint64_t kept_step = all_steps(), kept_bulk = bulk();
        if (number(*db, "SELECT count(*) FROM ((TABLE kept EXCEPT ALL TABLE computed) UNION ALL (TABLE computed EXCEPT ALL TABLE kept)) d") != 0) {
            fmt::print(stderr, "{}: the kept view is not the computed one\n", name);
            return 1;
        }
        open();
        const uint64_t reopened = cost([&] { step(0); });
        const int64_t stored = number(*db, "SELECT stored FROM memoria_view_circuit"), journal = number(*db, "SELECT journal FROM memoria_view_circuit");
        fmt::print("{:10} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9} {:>9}\n", name, out, big(computed), big(refresh), big(fill), big(kept_step),
                   big(bare_step), big(kept_bulk), big(bare_bulk), big(reopened), bytes / size_t(rows), stored / rows, journal);
        std::fflush(stdout);
    }
    std::filesystem::remove(path);
}
