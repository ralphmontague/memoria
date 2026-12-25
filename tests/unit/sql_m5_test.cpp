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
#include "sql_corpus.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

using namespace memoria::sql;

// L3a: each plan the binder makes for the corpus's statements (a file in a database of its
// own, its statements in order), lifted to L4, verified and lowered back, is the same plan.
// L3b: lifted unplanned (the planner's blocks and joins as given to it) and lowered (planned
// again), the same plan. A statement's own errors are the corpus's; the laws' are XX000
// "M5 L3a: ...", "M5 L3b: ...".
TEST_CASE("sql m5: L3a and L3b, every plan of the regression inputs lifted to L4 and lowered back is itself", "[sql][m5]")
{
    struct Flag {
        Flag() { Binder::check_l4 = true; }
        ~Flag() { Binder::check_l4 = false; }
    } flag;
    Binder::l4_checked = 0;
    Binder::l4_replanned = 0;
    size_t files = 0, run = 0;
    std::map<std::string, std::string> broken;   // the law's failure (its first line), the first statement of it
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
            if (r) continue;
            const std::string m = sql_message(r.error());
            if (const size_t at = m.find("M5 L3"); at != std::string::npos) {
                const std::string first = m.substr(at, m.find('\n', at) - at);
                broken.try_emplace(first, e.path().filename().string() + ": " + st.substr(0, 300) + "\n" + m.substr(0, 20000));
            }
        }
    }
    for (const auto& [what, where]: broken) UNSCOPED_INFO(what << "\n    " << where);
    CHECK(broken.empty());
    CHECK(files > 100);
    WARN(std::format("sql m5 L3: {} files, {} statements, {} plans lifted and lowered back, {} of them planned again; {} kinds broken",
                     files, run, size_t(Binder::l4_checked), size_t(Binder::l4_replanned), broken.size()));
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
