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

// M3 (docs/sql-stored-queries-design.md): stored queries as resolved trees.

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"
#include "sql_corpus.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>

using namespace memoria::sql;


// Q1 (Q-D1), the record's law: each query of the corpus bound (a statement's, a view's,
// a subquery's) has each name the binder resolved in the binder's record. The corpus's
// statements run in order, a file in a database of its own; a statement's own errors
// are the corpus's; the law's are XX000 "M3 Q1: ...".
TEST_CASE("sql m3: Q1, the binder's record holds each name it resolved", "[sql][m3]")
{
    struct Flag {
        Flag() { Binder::check_resolutions = true; }
        ~Flag() { Binder::check_resolutions = false; }
    } flag;
    size_t files = 0, run = 0, ok = 0;
    std::map<std::string, std::string> misses;   // the miss: the first statement of it
    for (const auto& e: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (e.path().extension() != ".sql") continue;
        files++;
        std::ifstream in(e.path());
        std::stringstream ss;
        ss << in.rdbuf();
        auto db = Database::open();
        REQUIRE(db);
        for (const auto& st: sql_corpus::statements(ss.str())) {
            if (!parse_sql(st)) continue;
            run++;
            auto r = db->exec(st);
            if (r) {
                ok++;
                continue;
            }
            const std::string m = sql_message(r.error());
            if (!m.starts_with("M3 Q1:")) continue;
            const std::string what = m.substr(m.find("misses ") + 7);
            misses.try_emplace(what.substr(0, what.rfind(" at ")), e.path().filename().string() + ": " + st);
        }
    }
    for (const auto& [what, where]: misses) UNSCOPED_INFO(what << "\n    " << where.substr(0, 300));
    CHECK(misses.empty());
    CHECK(files > 100);
    WARN(std::format("sql m3 Q1: {} files, {} statements run, {} without error; {} names missed", files, run, ok, misses.size()));
}

// Q1: the record's entries: a column's level and FROM item (an outer level's for a
// correlated one), a relation's RID, a user function's RID, an output column's ordinal,
// a `*`'s columns (USING's merged one the join's), a whole row's.
TEST_CASE("sql m3: Q1, the record's entries", "[sql][m3]")
{
    using K = Binder::Resolution::K;
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t (a int, b int); CREATE TABLE u (a int, c int); "
                     "CREATE FUNCTION f(x int) RETURNS int LANGUAGE sql AS 'SELECT x + 1'"));
    // The ASTs are the binder's while it binds: the checks run in the hook, before they go.
    std::vector<std::string> failed;
    auto check = [&](bool ok, std::string what) {
        if (!ok) failed.push_back(std::move(what));
    };
    Binder::check_resolutions = true;
    int seen = 0;
    Binder::resolutions_seen = [&](const ast::Query& q, const Binder::Resolutions& rec) {
        auto get = [&](const void* n) -> const Binder::Resolution* {
            auto it = rec.nodes.find(n);
            return it == rec.nodes.end() ? nullptr : &it->second;
        };
        if (q.items.size() == 3 && q.from.size() == 1 && q.from[0]->name == "t") {
            seen++;
            const ast::TableRef* tr = q.from[0].get();
            auto rt = get(tr);
            check(rt && rt->kind == K::relation && rt->rid != 0, "FROM t: its RID");
            auto tb = get(q.items[0].expr.get());
            check(tb && tb->kind == K::column && tb->col == 1 && tb->level == &q && tb->range == tr, "t.b: t's column 1");
            const ast::Query& sq = *q.items[1].expr->query;
            const ast::Expr& eq = *sq.where;
            auto ua = get(eq.args[0].get());
            check(ua && ua->kind == K::column && ua->col == 0 && ua->level == &sq && ua->range == sq.from[0].get(), "u.a: u's column 0");
            auto ta = get(eq.args[1].get());
            check(ta && ta->kind == K::column && ta->col == 0 && ta->level == &q && ta->range == tr, "t.a: the outer level's t's column 0");
            auto c = get(sq.items[0].expr.get());
            check(c && c->col == 1 && c->level == &sq, "c: u's column 1");
            auto f = get(q.items[2].expr.get());
            check(f && f->kind == K::function && f->rid != 0, "f(b): f's RID");
            auto b = get(q.items[2].expr->args[0].get());
            check(b && b->col == 1 && b->range == tr, "f's argument b: t's column 1");
            auto o = get(q.order[0].expr.get());
            check(o && o->kind == K::output && o->col == 0 && o->level == &q, "ORDER BY b: the output column 0");
        }
        if (q.items.size() == 1 && q.items[0].star && q.from.size() == 1 && q.from[0]->kind == ast::TableRef::K::join) {
            seen++;
            const ast::TableRef* j = q.from[0].get();
            auto it = rec.stars.find(&q.items[0]);
            check(it != rec.stars.end() && it->second.size() == 3, "*: three columns");
            if (it != rec.stars.end() && it->second.size() == 3) {
                const auto& v = it->second;
                check(v[0].range == j && v[0].col == 0, "*: USING's a, the join's");
                check(v[1].range == j->left.get() && v[1].col == 1, "*: t.b");
                check(v[2].range == j->right.get() && v[2].col == 1, "*: u.c");
            }
            check(get(j->left.get()) && get(j->right.get()), "the join's tables");
        }
        if (q.items.size() == 1 && !q.items[0].star && q.from.size() == 1 && q.from[0]->name == "u") {
            seen++;
            auto w = get(q.items[0].expr.get());
            check(w && w->kind == K::column && w->col == -1 && w->range == q.from[0].get(), "u: its whole row");
        }
    };
    auto r1 = db->exec("SELECT t.b, (SELECT c FROM u WHERE u.a = t.a), f(b) FROM t ORDER BY b");
    auto r2 = db->exec("SELECT * FROM t FULL JOIN u USING (a)");
    auto r3 = db->exec("SELECT u FROM u");
    Binder::resolutions_seen = nullptr;
    Binder::check_resolutions = false;
    CHECK(r1);
    CHECK(r2);
    CHECK(r3);
    CHECK(seen == 3);
    for (const auto& f: failed) UNSCOPED_INFO(f);
    CHECK(failed.empty());
}

// Q1: a named window no OVER uses is bound, as PostgreSQL's transformWindowDefinitions
// binds each: an unknown column in it is an error (it was ignored), a known one is read.
TEST_CASE("sql m3: Q1, an unused named window is bound", "[sql][m3]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE w (g int, v int); INSERT INTO w VALUES (1, 10), (2, 20)"));
    auto bad = db->exec("SELECT g FROM w WINDOW unused AS (PARTITION BY nosuch)");
    REQUIRE(!bad);
    CHECK(sqlstate(bad.error()) == "42703");
    CHECK(sql_message(bad.error()) == "column \"nosuch\" does not exist");
    auto bad2 = db->exec("SELECT g FROM w WINDOW unused AS (ORDER BY rank() OVER ())");
    REQUIRE(!bad2);
    CHECK(sql_message(bad2.error()) == "window functions are not allowed in window definitions");
    auto ok = db->exec("SELECT g, sum(v) OVER w FROM w WINDOW w AS (ORDER BY g), unused AS (PARTITION BY v) ORDER BY g");
    REQUIRE(ok);
}
