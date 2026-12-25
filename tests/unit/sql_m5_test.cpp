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

// M5's laws over the regression inputs (docs/sql-l4-design.md, L3).

#include "../../dsl-engine/sql/lib/analyze/analyze.hpp"
#include "../../dsl-engine/sql/lib/datalog/dl_l4.hpp"
#include "plan_cache_law.hpp"
#include "plan_text.hpp"
#include "sql_corpus.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace memoria::sql;

namespace {

constexpr size_t Shards = 8;

}   // namespace

// L3: the L4 of each query the binder binds for the corpus's statements (a file in a
// database of its own, its statements in order) verifies, and a copy of it lowers to the
// same plan. A statement's own errors are the corpus's; the law's are XX000 "M5 L3: ...".
// With MEMORIA_SQL_PLANS=PREFIX each plan is written to PREFIX.<shard>, for
// scripts/sql-plans-diff.py to compare with another build's. The files are dealt to the
// shards, a test each, to run at once.
// PC1 (docs/sql-plan-cache-design.md) with it, as a run of the corpus is minutes: each SELECT
// that ran is prepared again until the session's kept plan is lent, and compared.
TEMPLATE_TEST_CASE_SIG("sql m5: L3, every query of the regression inputs is well-formed L4, its copy the same plan", "[sql][m5]",
                       ((size_t Shard), Shard), 0, 1, 2, 3, 4, 5, 6, 7)
{
    static_assert(Shard < Shards);
    struct Flag {
        Flag() { Binder::check_l4 = true; }
        ~Flag() { Binder::check_l4 = false; }
    } flag;
    std::ofstream plans;
    std::string at;   // the statement running
    struct Seen {
        ~Seen() { Binder::plan_seen = nullptr; }
    } seen;
    if (const char* to = std::getenv("MEMORIA_SQL_PLANS")) {
        plans.open(std::format("{}.{}", to, Shard));
        REQUIRE(plans);
        Binder::plan_seen = [&](const Plan& p) { plans << "== " << at << PlanText::of(p) << "\n"; };
    }
    const bool dump = plans.is_open();   // the statements' plans, once each
    PlanCacheLaw kept;
    Binder::l4_checked = 0;
    // The largest first, each to the next shard: about as much for each.
    std::vector<std::pair<uintmax_t, std::filesystem::path>> inputs;
    for (const auto& e: std::filesystem::directory_iterator(MEMORIA_PGDIFF_INPUTS)) {
        if (e.path().extension() == ".sql") inputs.emplace_back(e.file_size(), e.path());
    }
    CHECK(inputs.size() > 100);
    std::ranges::sort(inputs, std::greater{});
    size_t files = 0, run = 0;
    std::map<std::string, std::string> broken;   // the law's failure (its first line), the first statement of it
    for (size_t i = Shard; i < inputs.size(); i += Shards) {
        const auto& path = inputs[i].second;
        files++;
        std::ifstream in(path);
        std::stringstream ss;
        ss << in.rdbuf();
        auto db = Database::open();
        REQUIRE(db);
        for (const auto& st: sql_corpus::statements(ss.str())) {
            if (!parse_sql(st)) continue;
            run++;
            at = std::format("{} {}: {}", path.filename().string(), run, st.substr(0, st.find('\n')));
            auto r = db->exec(st);
            if (r) {
                if (!dump) kept.repeat(*db, st);
                continue;
            }
            const std::string m = sql_message(r.error());
            if (const size_t at = m.find("M5 L3"); at != std::string::npos) {
                const std::string first = m.substr(at, m.find('\n', at) - at);
                broken.try_emplace(first, path.filename().string() + ": " + st.substr(0, 300) + "\n" + m.substr(0, 20000));
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where);
    CHECK(broken.empty());
    CHECK(Binder::l4_checked > 1000);
    for (const auto& [what, where]: kept.broken) UNSCOPED_INFO("PC1, " << what << ": " << where);
    CHECK(kept.broken.empty());
    if (!dump) CHECK(kept.lent > 100);
    WARN(std::format("sql m5 L3: {} files, {} statements, {} queries; {} kinds broken", files, run, size_t(Binder::l4_checked), broken.size()));
}

// L5 (P6): each rule of the Datalog corpus (tests/datalog/souffle: its programs, run on
// their inputs) is an L4 document that verifies; the engine lowers it to each plan it runs.
TEST_CASE("sql m5: L5, every rule of the Datalog corpus is a well-formed L4 document", "[sql][m5]")
{
    struct Flag {
        Flag() { dl_check_l4 = true; }
        ~Flag() { dl_check_l4 = false; }
    } flag;
    size_t programs = 0, ran = 0;
    std::map<std::string, std::string> broken;   // the program, its error
    for (const auto& d: std::filesystem::directory_iterator(MEMORIA_DATALOG_CORPUS)) {
        if (!d.is_directory()) continue;
        for (const auto& f: std::filesystem::directory_iterator(d.path())) {
            if (f.path().extension() != ".dl") continue;
            programs++;
            std::ifstream in(f.path());
            std::stringstream ss;
            ss << in.rdbuf();
            auto parsed = parse_datalog(ss.str(), f.path().filename().string());
            if (!parsed) continue;
            auto a = memoria::ee::analyse(std::move(*parsed));
            if (!a) continue;
            DatalogEngine eng(std::move(*a));
            if (!eng.load_inputs(d.path().string())) continue;
            auto r = eng.run();
            if (r) {
                ran++;
                continue;
            }
            const std::string m = sql_message(r.error());
            if (m.find("L4") != std::string::npos) broken.try_emplace(f.path().filename().string(), m.substr(0, 4000));
        }
    }
    for (const auto& [what, why]: broken) UNSCOPED_INFO(what << ": " << why);
    CHECK(broken.empty());
    CHECK(programs > 100);
    WARN(std::format("sql m5 L5: {} programs, {} run, their rules verified; {} broken", programs, ran, broken.size()));
}

// K (docs/sql-plan-cache-design.md): a node's key is a hash, so equal keys are compared exactly.
TEST_CASE("sql m5: K, two nodes of one key are one node only when their texts are", "[sql][m5]")
{
    auto lit = [](Value v, TypeId t) {
        auto e = std::make_shared<BExpr>();
        e->kind = BK::constant;
        e->type = SqlType{t};
        e->val = std::move(v);
        set_key(*e);
        return e;
    };
    const auto one = lit(Value::of_int(TypeId::int4, 1), TypeId::int4), again = lit(Value::of_int(TypeId::int4, 1), TypeId::int4);
    const auto two = lit(Value::of_int(TypeId::int4, 2), TypeId::int4), wide = lit(Value::of_int(TypeId::int8, 1), TypeId::int8);
    CHECK(one->key != 0);
    CHECK(one->key == again->key);
    CHECK(same_node(*one, *again));
    CHECK(one->key != two->key);
    CHECK(one->key != wide->key);
    // A collision: the keys equal, the nodes not.
    two->key = one->key;
    CHECK(!same_node(*one, *two));
    // Equal to no other: its key has OwnKey, a hash never.
    CHECK((one->key & OwnKey) == 0);
    again->key = OwnKey | 1;
    CHECK(!same_node(*one, *again));
}

TEST_CASE("sql m5: K, a user function's call is its equal's node and no other function's", "[sql][m5]")
{
    auto db = Database::open();
    REQUIRE(db);
    REQUIRE(db->exec("CREATE TABLE t(a int); INSERT INTO t VALUES (1), (2), (3);"
                        "CREATE FUNCTION f(int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT $1 % 2';"
                        "CREATE FUNCTION g(int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT $1 % 3'"));
    CHECK(db->exec("SELECT f(a), count(*) FROM t GROUP BY f(a)"));
    auto r = db->exec("SELECT g(a), count(*) FROM t GROUP BY f(a)");
    REQUIRE(!r);
    CHECK(sqlstate(r.error()) == "42803");
}
