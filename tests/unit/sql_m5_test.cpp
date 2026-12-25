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
#include "../../dsl-engine/sql/lib/analyze/l4_row.hpp"
#include "../../dsl-engine/sql/lib/datalog/dl_l4.hpp"
#include "sql_corpus.hpp"

#include <memoria/sql/database.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/errors.hpp>
#include <memoria/sql/parser.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

using namespace memoria::sql;

namespace {

// What L4's text of a plan does not show, for L3c: each expression's collation, places, key
// and name, each relation's origins and marks, and which nodes are one (^n, the n-th met).
struct Rest {
    std::string out;
    std::map<const void*, size_t> met;

    bool again(const void* n)
    {
        auto [it, fresh] = met.try_emplace(n, met.size());
        if (!fresh) out += std::format("^{} ", it->second);
        return !fresh;
    }
    void expr(const BExprP& e)
    {
        if (!e || again(e.get())) return;
        out += std::format("(k{} f{} i{} n{} g{} t{}.{}.{}.{} h{} s{} c{}.{}.{} p{}.{} '{}' \"{}\" ", int(e->kind), int(e->fn), e->index,
                           int(e->negated), int(e->flag), int(e->type.id), int(e->type.elem), e->type.mod, e->type.coll,
                           int(e->coll_how), int(e->coll_set), e->coll, e->coll_a, e->coll_b, e->coll_pos, e->coll_pos2, e->key, e->name);
        for (const auto& a: e->args) expr(a);
        expr(e->else_);
        expr(e->lhs);
        for (const auto& a: e->items) expr(a);
        if (e->sub) plan(e->sub);
        out += ")";
    }
    void exprs(const std::vector<BExprP>& xs)
    {
        out += "[";
        for (const auto& x: xs) expr(x);
        out += "]";
    }
    void agg(const AggSpec& a)
    {
        expr(a.arg), expr(a.arg2), exprs(a.order), expr(a.filter), expr(a.raw), expr(a.raw2), exprs(a.witnesses), exprs(a.direct);
    }
    void plan(const PlanP& p)
    {
        if (!p || again(p.get())) return;
        out += std::format("\n{{P{} cte{} pattern{} index{} rows{} ", int(p->kind), p->cte, p->pattern, p->index, int(p->count_rows));
        for (const auto& n: p->names) out += n + ",";
        for (const auto& o: p->origins) out += std::format(" o{}.{}", o.table_oid, o.column);
        for (bool b: p->coll_explicit) out += b ? 'E' : 'e';
        if (p->cols_used) {
            out += " used ";
            for (uint8_t u: *p->cols_used) out += u ? '1' : '0';
        }
        for (const auto& r: p->rows) exprs(r);
        for (const auto& x: {p->pred, p->limit, p->offset, p->lo, p->hi}) expr(x);
        for (const auto* xs: {&p->exprs, &p->exprs2, &p->in_items}) exprs(*xs);
        for (const auto& a: p->aggs) agg(a);
        for (const auto& w: p->wins) exprs(w.args), agg(w.agg), exprs(w.partition), exprs(w.order), expr(w.start.n), expr(w.end.n);
        for (const auto& c: p->srfs) {
            exprs(c.args);
            if (c.jtable) exprs(c.jtable->cols);
        }
        for (const auto& in: p->get_inputs()) plan(in);
        out += "}";
    }
};

}   // namespace

// L3a: each plan the binder makes for the corpus's statements (a file in a database of its
// own, its statements in order), lifted to L4, verified and lowered back, is the same plan.
// L3b: lifted unplanned (the planner's blocks and joins as given to it) and lowered (planned
// again), the same plan.
// L3c: with MEMORIA_SQL_PLANS=FILE each plan is written there as L4's text, for
// scripts/sql-plans-diff.py to compare a build whose binder makes L4 (MEMORIA_SQL_BIND_L4)
// with one whose binder makes the row engine's nodes. A statement's own errors are the corpus's; the laws' are XX000
// "M5 L3a: ...", "M5 L3b: ...".
TEST_CASE("sql m5: L3a and L3b, every plan of the regression inputs lifted to L4 and lowered back is itself", "[sql][m5]")
{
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
        plans.open(to);
        REQUIRE(plans);
        Binder::plan_seen = [&](const Plan& p) {
            RowEnv env;
            auto doc = lift(p, env);
            plans << "== " << at << "\n" << (doc ? l4_text(*doc, env) : sql_message(doc.error())) << "\n";
            Rest r;
            r.plan(PlanP(const_cast<Plan*>(&p), [](Plan*) {}));
            plans << r.out << "\n";
        };
    }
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
            at = std::format("{} {}: {}", e.path().filename().string(), run, st.substr(0, st.find('\n')));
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
