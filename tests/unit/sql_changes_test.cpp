// changes_of (docs/sql-changes-design.md): the rows of a relation and then its changes, commit by
// commit. W7 and C2 against the relation itself before and after each transaction, C1 by the numbers.

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/value.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace memoria;
using namespace memoria::sql;

namespace {

void exec(Database& db, const std::string& text)
{
    auto r = db.exec(text);
    if (!r) FAIL(text << ": " << to_string(r.error()));
}

// "SQLSTATE message", or "taken".
std::string refused(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) return std::string(sqlstate(st.error())) + " " + sql_message(st.error());
    auto r = st->step();
    return r ? "taken" : std::string(sqlstate(r.error())) + " " + sql_message(r.error());
}

using Lines = std::vector<std::string>;

Lines rows(Database& db, const std::string& text)
{
    auto st = db.prepare(text);
    if (!st) FAIL(text << ": " << to_string(st.error()));
    Lines r;
    while (true) {
        auto more = st->step();
        if (!more) FAIL(text << ": " << to_string(more.error()));
        if (!*more) break;
        std::string line;
        for (size_t c = 0; c < st->column_count(); c++) line += (c ? "," : "") + format(st->column(c)).value_or("NULL");
        r.push_back(line);
    }
    std::ranges::sort(r);
    return r;
}

// A session that listens.
struct Listener {
    Database db;
    std::optional<Statement> st;
    int64_t commit = -1;
    std::string error;

    Listener(Database& of, const std::string& text): db(of.session())
    {
        // Not a test's way, but the end of one that waits for what does not come.
        exec(db, "SET statement_timeout = '20s'");
        auto r = db.prepare(text);
        if (!r) FAIL(text << ": " << to_string(r.error()));
        st.emplace(std::move(*r));
    }
    struct One {
        int change{};
        int64_t commit{};
        std::string row;
    };
    std::optional<One> next()
    {
        auto more = st->step();
        if (!more) {
            error = std::string(sqlstate(more.error())) + " " + sql_message(more.error());
            return std::nullopt;
        }
        if (!*more) return std::nullopt;
        One r{int(st->column(0).i), st->column(1).i, {}};
        for (size_t c = 2; c < st->column_count(); c++) r.row += (c > 2 ? "," : "") + format(st->column(c)).value_or("NULL");
        return r;
    }
    // The rows of the beginning.
    Lines begin(size_t n)
    {
        Lines r;
        for (size_t i = 0; i < n; i++) {
            const auto x = next();
            INFO(error);
            REQUIRE(x);
            CHECK(x->change == 1);
            if (i == 0) commit = x->commit;
            CHECK(x->commit == commit);
            r.push_back(x->row);
        }
        std::ranges::sort(r);
        return r;
    }
    // One commit that made `before` into `after`: gone first, then come, and nothing else.
    void follows(const Lines& before, const Lines& after)
    {
        Lines gone, come;
        std::ranges::set_difference(before, after, std::back_inserter(gone));
        std::ranges::set_difference(after, before, std::back_inserter(come));
        if (gone.empty() && come.empty()) return;
        Lines got[2];
        int64_t number = 0;
        for (size_t i = 0; i < gone.size() + come.size(); i++) {
            const auto x = next();
            INFO(error);
            REQUIRE(x);
            if (i == 0) number = x->commit;
            CHECK(x->commit == number);
            CHECK(x->change == (i < gone.size() ? -1 : 1));
            got[x->change == 1].push_back(x->row);
        }
        CHECK(number > commit);
        commit = number;
        for (auto& g: got) std::ranges::sort(g);
        CHECK(got[0] == gone);
        CHECK(got[1] == come);
    }
};

constexpr StoreKind Kinds[] = {StoreKind::memory, StoreKind::oltp, StoreKind::swmr};
const char* name_of(StoreKind k) { return k == StoreKind::memory ? "memory" : k == StoreKind::oltp ? "oltp" : "swmr"; }

struct Store {
    std::string path;
    std::optional<Database> db;
    explicit Store(StoreKind k):
        path((std::filesystem::temp_directory_path() / std::format("memoria_changes_{}_{}.db", name_of(k), ::getpid())).string())
    {
        std::filesystem::remove(path);
        auto r = Database::open(path, k);
        if (!r) FAIL(to_string(r.error()));
        db.emplace(std::move(*r));
        db->set_fiber_sessions();
    }
    ~Store()
    {
        db.reset();
        std::filesystem::remove(path);
    }
};

}

TEST_CASE("sql changes_of: W7, C1, C2, random transactions of a table and views over it", "[sql][changes]")
{
    for (const StoreKind kind: Kinds) {
        for (unsigned seed = 1; seed <= 6; seed++) {
            INFO(name_of(kind) << ", seed " << seed);
            Store store(kind);
            Database& db = *store.db;
            const bool clustered = seed % 2;
            exec(db, std::format("CREATE TABLE t(k int {}, g int NOT NULL, s text, n numeric)", clustered ? "PRIMARY KEY" : "NOT NULL"));
            exec(db, "CREATE INDEX ON t(g)");
            exec(db, "INSERT INTO t SELECT x, x % 3, 's' || x, x / 4.0 FROM generate_series(1, 20) x");
            exec(db, "CREATE MATERIALIZED VIEW sums WITH (incremental = true) AS SELECT g, count(*) AS c, sum(n) AS n FROM t GROUP BY g");
            exec(db, "CREATE MATERIALIZED VIEW pairs WITH (incremental = true) AS DATALOG $$ .table t(k, g) .decl p(a: number, b: number) .output p "
                     "p(a, b) :- t(a, g), t(b, g), a < b, b < 8. $$");
            const std::vector<std::string> relations = {"t", "sums", "pairs"};
            std::vector<Lines> had;
            std::vector<std::unique_ptr<Listener>> all;
            for (const auto& r: relations) {
                had.push_back(rows(db, "SELECT * FROM " + r));
                all.push_back(std::make_unique<Listener>(db, "SELECT * FROM changes_of('" + r + "')"));
                CHECK(all.back()->begin(had.back().size()) == had.back());
            }
            std::mt19937 gen(seed);
            const auto upto = [&](int n) { return int(gen() % unsigned(n)); };
            int key = 100, past_undo = 0;
            const auto change = [&]() -> std::string {
                const int k = upto(30), g = upto(4);
                switch (upto(8)) {
                    case 0: case 1: return std::format("INSERT INTO t VALUES ({}, {}, {}, 1.5)", key++, g, upto(3) ? "'new'" : "NULL");
                    case 2: return std::format("DELETE FROM t WHERE k = {}", k);
                    case 3: return std::format("DELETE FROM t WHERE k > 100 AND g = {}", g);
                    case 4: return std::format("UPDATE t SET g = {} WHERE k = {}", g, k);
                    case 5: return std::format("UPDATE t SET s = s, n = n + {} WHERE g = {}", upto(2), g);   // sometimes the same
                    case 6: return std::format("INSERT INTO t SELECT x, {}, repeat('l', 5000), NULL FROM generate_series({}, {}) x", g, key, key + 2);
                    default: return clustered ? std::format("UPDATE t SET k = {} WHERE k = {}", key++, k) : std::format("UPDATE t SET k = k + 1 WHERE k = {}", k);
                }
            };
            for (int step = 0; step < 40; step++) {
                std::string text;
                if (upto(3) == 0) text = change();
                else {
                    text = "BEGIN; ";
                    int savepoints = 0;
                    for (int i = 0, n = 1 + upto(6); i < n; i++) {
                        if (upto(4) == 0) { text += std::format("SAVEPOINT p{}; ", savepoints++); }
                        text += change() + "; ";
                        key += 3;
                        if (savepoints && upto(3) == 0) text += std::format("ROLLBACK TO p{}; ", savepoints - 1);
                    }
                    text += upto(5) ? "COMMIT" : "ROLLBACK";
                }
                if (step == 25) text = "TRUNCATE t";
                key += 3;
                INFO(text);
                if (auto r = db.exec(text); !r) {
                    // OLTP and SWMR do not go back over what they wrote past their undo log: nothing is changed then, and nothing told.
                    if (sqlstate(r.error()) != "0A000") FAIL(to_string(r.error()));
                    exec(db, "ROLLBACK");
                    past_undo++;
                }
                for (size_t i = 0; i < relations.size(); i++) {
                    INFO(relations[i]);
                    auto now = rows(db, "SELECT * FROM " + relations[i]);
                    all[i]->follows(had[i], now);
                    had[i] = std::move(now);
                }
            }
            CHECK(past_undo < 20);
        }
    }
}

TEST_CASE("sql changes_of: conditions, computed columns, LIMIT, the end", "[sql][changes]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        Store store(kind);
        Database& db = *store.db;
        exec(db, "CREATE TABLE t(k int PRIMARY KEY, g int); INSERT INTO t VALUES (1, 1), (2, 2), (3, 1)");
        Listener some(db, "SELECT change, commit, k * 10 FROM changes_of('t') WHERE g = 1");
        CHECK(some.begin(2) == Lines{"10", "30"});
        Listener end(db, "SELECT * FROM changes_of('public.t', start => 'end') LIMIT 2");
        // It begins to listen with its first step, which waits for a row: a commit of another thread's would be one. Here the row comes first.
        exec(db, "UPDATE t SET g = 1 WHERE k = 2");
        auto x = some.next();
        REQUIRE(x);
        CHECK(x->change == 1);
        CHECK(x->row == "20");
        exec(db, "UPDATE t SET g = 5 WHERE k = 1; INSERT INTO t VALUES (4, 7), (5, 1)");
        x = some.next();
        REQUIRE(x);
        CHECK((x->change == -1 && x->row == "10"));
        x = some.next();
        REQUIRE(x);
        CHECK((x->change == 1 && x->row == "50"));
        CHECK(rows(db, "SELECT change, k FROM changes_of('t') LIMIT 3").size() == 3);
        CHECK(rows(db, "SELECT x.k FROM (SELECT * FROM changes_of('t')) x WHERE x.k = 4 LIMIT 1") == Lines{"4"});
        CHECK(rows(db, "SELECT a, d FROM changes_of('t') AS c(a, b, d) WHERE d = 4 LIMIT 1") == Lines{"1,4"});
    }
}

TEST_CASE("sql changes_of: when the relation is another", "[sql][changes]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        Store store(kind);
        Database& db = *store.db;
        exec(db, "CREATE TABLE t(k int PRIMARY KEY, g int); INSERT INTO t VALUES (1, 1)");
        const auto end = [&](const std::string& ddl) {
            INFO(ddl);
            Listener l(db, "SELECT * FROM changes_of('t')");
            l.begin(rows(db, "SELECT * FROM t").size());
            exec(db, "INSERT INTO t(k) SELECT max(k) + 1 FROM t");
            exec(db, ddl);
            CHECK(l.next());          // the commit before it is told first
            CHECK_FALSE(l.next());
            return l.error;
        };
        CHECK(end("ALTER TABLE t ADD COLUMN x int") == "55000 the columns or the values of \"t\" are others now");
        CHECK(end("ALTER TABLE t DROP COLUMN x") == "55000 the columns or the values of \"t\" are others now");
        CHECK(end("ALTER TABLE t ALTER COLUMN g TYPE bigint") == "55000 the columns or the values of \"t\" are others now");
        CHECK(end("ALTER TABLE t RENAME COLUMN g TO h") == "55000 the columns or the values of \"t\" are others now");
        // Nothing to it.
        Listener l(db, "SELECT * FROM changes_of('t')");
        l.begin(rows(db, "SELECT * FROM t").size());
        exec(db, "CREATE INDEX ON t(h); CREATE TABLE other(a int); ALTER TABLE t ALTER COLUMN h SET DEFAULT 5; INSERT INTO t VALUES (77)");
        const auto x = l.next();
        INFO(l.error);
        REQUIRE(x);
        CHECK(x->row == "77,5");
        CHECK(end("DROP TABLE t") == "42P01 \"t\" was dropped");
        // A view that is filled anew: what is other in it.
        exec(db, "CREATE TABLE u(a int); INSERT INTO u VALUES (1), (2); CREATE MATERIALIZED VIEW m AS SELECT a FROM u");
        Listener v(db, "SELECT * FROM changes_of('m')");
        CHECK(v.begin(2) == Lines{"1", "2"});
        exec(db, "DELETE FROM u WHERE a = 1; INSERT INTO u VALUES (3); REFRESH MATERIALIZED VIEW m");
        v.follows({"1", "2"}, {"2", "3"});
    }
}

TEST_CASE("sql changes_of: one that is too slow, and a transaction that is too large", "[sql][changes]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        Store store(kind);
        Database& db = *store.db;
        exec(db, "CREATE TABLE t(k int, s text); INSERT INTO t VALUES (0, '')");
        const auto small = [&] {
            auto l = std::make_unique<Listener>(db, "SELECT 1, 1, 1");
            exec(l->db, "SET changes_work_mem = '64kB'");
            auto st = l->db.prepare("SELECT * FROM changes_of('t') WHERE k >= 0");
            REQUIRE(st);
            l->st.emplace(std::move(*st));
            return l;
        };
        auto slow = small(), large = small();
        Listener fine(db, "SELECT change, commit, k FROM changes_of('t')");
        slow->begin(1);
        fine.begin(1);
        for (int i = 1; i <= 40; i++) exec(db, std::format("INSERT INTO t SELECT {}, repeat('x', 1000) FROM generate_series(1, 5)", i));
        CHECK_FALSE(slow->next());
        CHECK(slow->error.starts_with("53400 "));
        CHECK(slow->error.ends_with("changes of \"t\" did not wait for this statement"));
        for (int i = 1; i <= 200; i++) REQUIRE(fine.next());
        large->begin(1 + 200);
        // Its writer notices nothing, and one with room gets it all.
        exec(db, "INSERT INTO t SELECT 100, repeat('y', 1000) FROM generate_series(1, 500)");
        for (int i = 1; i <= 500; i++) REQUIRE(fine.next());
        CHECK_FALSE(large->next());
        CHECK(large->error == "53400 500 changes of \"t\" did not wait for this statement");
        // Rolled back to before it was too large.
        auto again = small();
        again->begin(1 + 200 + 500);
        exec(db, "BEGIN; INSERT INTO t VALUES (7, 'a'); SAVEPOINT p; INSERT INTO t SELECT 100, repeat('y', 1000) FROM generate_series(1, 500); "
                 "ROLLBACK TO p; INSERT INTO t VALUES (8, 'b'); COMMIT");
        again->follows({}, {"7,a", "8,b"});
    }
}

TEST_CASE("sql changes_of: what it may not stand in", "[sql][changes]")
{
    auto opened = Database::open();
    REQUIRE(opened);
    Database& db = *opened;
    exec(db, "CREATE TABLE t(k int PRIMARY KEY, g int); INSERT INTO t VALUES (1, 1); CREATE VIEW w AS SELECT * FROM t; "
             "CREATE MATERIALIZED VIEW e AS SELECT * FROM t WITH NO DATA; CREATE TABLE p(a int) PARTITION BY LIST (a); CREATE TEMP TABLE tmp(a int)");
    for (const std::string text: {"SELECT * FROM changes_of('t') ORDER BY k", "SELECT count(*) FROM changes_of('t')", "SELECT DISTINCT k FROM changes_of('t')",
                                  "SELECT * FROM changes_of('t') c JOIN t USING (k)", "SELECT * FROM changes_of('t') UNION ALL SELECT 1, 1, 1, 1",
                                  "SELECT * FROM changes_of('t') WHERE k IN (SELECT g FROM t)", "SELECT *, (SELECT max(k) FROM t) FROM changes_of('t')",
                                  "SELECT sum(k) OVER () FROM changes_of('t')", "SELECT 1 WHERE EXISTS (SELECT 1 FROM changes_of('t'))",
                                  "INSERT INTO t SELECT k, k FROM changes_of('t')", "CREATE TABLE x AS SELECT * FROM changes_of('t')",
                                  "CREATE VIEW x AS SELECT * FROM changes_of('t')", "EXPLAIN SELECT * FROM changes_of('t') ORDER BY k",
                                  "CREATE FUNCTION f() RETURNS bigint LANGUAGE sql BEGIN ATOMIC SELECT commit FROM changes_of('t'); END"}) {
        INFO(text);
        CHECK(refused(db, text).starts_with("0A000 changes_of does not end, "));
    }
    exec(db, "SET check_function_bodies = off; CREATE FUNCTION g() RETURNS bigint LANGUAGE sql AS 'SELECT commit FROM changes_of(''t'')'");
    CHECK(refused(db, "SELECT g()") == "0A000 changes_of does not end, so it can only be in a SELECT that is sent to its client");
    exec(db, "CREATE FUNCTION h() RETURNS int LANGUAGE plpgsql AS $$ DECLARE r record; BEGIN FOR r IN SELECT * FROM changes_of('t') LOOP RETURN r.k; END LOOP; END $$");
    CHECK(refused(db, "SELECT h()") == "0A000 changes_of does not end, so it can only be in a SELECT that is sent to its client");
    CHECK(refused(db, "SELECT * FROM changes_of('w')") == "42809 \"w\" is a view: it has no rows of its own that change");
    CHECK(refused(db, "SELECT * FROM changes_of('pg_class')") == "42809 \"pg_class\" is a relation of the system: nobody is told of its changes");
    CHECK(refused(db, "SELECT * FROM changes_of('nobody')") == "42P01 relation \"nobody\" does not exist");
    CHECK(refused(db, "SELECT * FROM changes_of('e')") == "55000 materialized view \"e\" has not been populated");
    CHECK(refused(db, "SELECT * FROM changes_of('p')") == "0A000 changes_of a partitioned table is not supported: \"p\"");
    CHECK(refused(db, "SELECT * FROM changes_of('tmp')") == "0A000 changes_of a temporary table is not supported");
    CHECK(refused(db, "SELECT * FROM changes_of('t', start => 'now')") == "22023 changes_of cannot start with \"now\"");
    CHECK(refused(db, "SELECT * FROM changes_of('t', first => 'end')").starts_with("42883 "));
    exec(db, "BEGIN");
    CHECK(refused(db, "SELECT * FROM changes_of('t')") == "25001 changes_of cannot run inside a transaction block");
    exec(db, "ROLLBACK");
    exec(db, "BEGIN");
    CHECK(refused(db, "DECLARE c CURSOR FOR SELECT * FROM changes_of('t')").starts_with("0A000 changes_of does not end, "));
    exec(db, "ROLLBACK");
    const auto plan = rows(db, "EXPLAIN SELECT * FROM changes_of('t') WHERE k = 1");
    CHECK(std::ranges::any_of(plan, [](const std::string& l) { return l.contains("Changes"); }));
}

TEST_CASE("sql changes_of: rights, and one that is ended by its session", "[sql][changes]")
{
    for (const StoreKind kind: Kinds) {
        INFO(name_of(kind));
        Store store(kind);
        Database& db = *store.db;
        exec(db, "CREATE TABLE t(k int PRIMARY KEY); INSERT INTO t VALUES (1); CREATE ROLE reader; CREATE ROLE other; GRANT SELECT ON t TO reader");
        {
            Listener l(db, "SELECT 1");
            exec(l.db, "SET ROLE other");
            CHECK(refused(l.db, "SELECT * FROM changes_of('t')") == "42501 permission denied for table t");
        }
        Listener l(db, "SELECT 1, 1, 1");
        exec(l.db, "SET ROLE reader");
        auto st = l.db.prepare("SELECT * FROM changes_of('t')");
        REQUIRE(st);
        l.st.emplace(std::move(*st));
        l.begin(1);
        exec(db, "INSERT INTO t VALUES (2)");
        REQUIRE(l.next());
        exec(db, "REVOKE SELECT ON t FROM reader; INSERT INTO t VALUES (3)");
        CHECK_FALSE(l.next());
        CHECK(l.error == "42501 permission denied for table t");
        exec(db, "GRANT SELECT ON t TO reader; ALTER TABLE t ENABLE ROW LEVEL SECURITY; CREATE POLICY q ON t USING (k > 1)");
        CHECK(refused(l.db, "SELECT * FROM changes_of('t')") == "0A000 changes_of \"t\" is not possible under its row security");

        Listener m(db, "SELECT * FROM changes_of('t')");
        m.begin(3);
        CHECK(rows(m.db, "SELECT count(*) FROM t") == Lines{"3"});
        CHECK_FALSE(m.next());
        CHECK(m.error == "55000 changes_of ended: its session ran another statement");
        // Nobody listens any more, and writers go on.
        l.st.reset();
        m.st.reset();
        exec(db, "INSERT INTO t VALUES (4)");
        CHECK(rows(db, "SELECT count(*) FROM t") == Lines{"4"});
    }
}
