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

// Datalog on the core (docs/sql-engine-design.md, 5.5): a rule written to L4
// (dl_l4.cpp, docs/sql-l4-design.md P6) and lowered per variant into a left-deep
// plan of the core's operators, the row engine's planner ordering its literals
// (Q2's greedy order); strata in order, a recursive one in rounds over windows
// of append-only relations.

#include "../front/dl_state.hpp"
#include "../exec/exec.hpp"
#include "../exec/relation.hpp"
#include "../exec/row_planner.hpp"
#include "asked.hpp"
#include "dl_l4.hpp"
#include "steps.hpp"

#include <memoria/sql/errors.hpp>

#include <memoria/circuit/demand.hpp>
#include <memoria/ee/shapes.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <algorithm>
#include <deque>
#include <bit>
#include <cctype>
#include <unordered_set>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <ostream>
#include <set>

namespace memoria::sql {

using namespace memoria::ee;

SqlType type_of(Kind k) noexcept
{
    switch (k) {
        case Kind::number: return SqlType{TypeId::int8};
        case Kind::unsigned_: return SqlType{TypeId::ubigint};
        case Kind::float_: return SqlType{TypeId::float8};
        case Kind::symbol: return SqlType{TypeId::text};
        case Kind::boolean: return SqlType{TypeId::boolean};
    }
    return SqlType{TypeId::int8};
}

struct DatalogEngine::Impl {
    Analysed a;
    Shapes shapes;
    TextPool rule_texts;   // the strings of rule_changes, until a step is made
    std::vector<std::unique_ptr<Relation>> rels;
    TextPool consts;      // the program's constants' strings
    TextPool run_pool;    // a rule's run's strings
    DlState dl;
    DatalogStats stats;
    std::string compile_error;
    std::vector<Value> no_params;
    Row fact_row;
    JitMode jit = jit_mode_from_env();

    Impl(Analysed an, const DatalogOptions& options): a(std::move(an)), rounds_in_a_step(options.rounds)
    {
        std::vector<ParamRow> rows;
        shapes = fold_shapes(a, options.fold_from, rows);
        stats.shapes = shapes.rel_of.size();
        stats.folded = shapes.rules;
        for (const auto& r: a.program.rels) {
            std::vector<SqlType> types;
            for (const auto& at: r.attrs) types.push_back(type_of(at.kind));
            rels.push_back(std::make_unique<Relation>(types));
        }
        for (auto& r: rels) env.relations.push_back(r.get());
        Row t;
        for (auto& row: rows) {
            if (!constants(row.values, t, a.program.file)) break;
            if (auto r = insert(row.rel, t); !r) {
                error(row.loc, to_string(r.error()));
                break;
            }
            row.values.clear();
        }
    }

    // Constants' values, their strings views into them. False: compile_error.
    bool constants(const std::vector<ExprPtr>& xs, Row& t, const std::string& file)
    {
        t.resize(xs.size());
        for (size_t i = 0; i < xs.size(); i++) {
            const Expr& x = *xs[i];
            if (x.kind == Kind::symbol) {
                t[i] = Value::of_text(TypeId::text, x.text);
            }
            else if (auto v = dl_parse(type_of(x.kind).id, x.text)) {
                t[i] = *v;
            }
            else {
                if (compile_error.empty()) {
                    compile_error = std::format("{}:{}:{}: '{}' is not a {}", file, x.loc.line, x.loc.column, x.text, to_string(x.kind));
                }
                return false;
            }
        }
        return true;
    }

    Expected<std::vector<DatalogChange>> rule_changes(std::string_view text, int weight)
    {
        const std::string file = "<rule>";
        LOGOS_TRY(auto more, parse_datalog(text, file));
        if (!more.rels.empty() || !more.records.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: only rules and facts can be added, not declarations", file);
        }
        std::vector<DatalogChange> out;
        for (Rule& r: more.rules) {
            LOGOS_TRY_VOID(check_rule(p(), r, file));
            std::vector<ExprPtr> values;
            int rel = r.head.rel_id;
            if (r.body.empty()) {
                values = r.head.args;
                for (const auto& x: values) {
                    if (x->op != ExprOp::constant) {
                        return make_error(ErrorCode::INVALID_ARGUMENT, "{}:{}:{}: a fact added in a step has constants only", file,
                                          r.loc.line, r.loc.column);
                    }
                }
            }
            else {
                auto it = shapes.rel_of.find(shape_key(r, values));
                if (it == shapes.rel_of.end()) {
                    return make_error(ErrorCode::INVALID_ARGUMENT,
                                      "{}:{}:{}: the program has no folded rules of this rule's shape: rules that differ from it "
                                      "only in constants (DatalogOptions::fold_from)", file, r.loc.line, r.loc.column);
                }
                rel = it->second;
            }
            Row t;
            if (!constants(values, t, file)) {
                std::string e;
                e.swap(compile_error);
                return make_error(ErrorCode::INVALID_ARGUMENT, "{}", e);
            }
            for (auto& v: t) {
                if (v.type == TypeId::text) v.s = rule_texts.keep(std::string(v.s));
            }
            out.push_back(DatalogChange{p().rels[size_t(rel)].name, std::vector<Value>(t.begin(), t.end()), weight});
        }
        return out;
    }

    const Program& p() const noexcept { return a.program; }

    std::string err(Loc l, const std::string& what) const
    {
        return std::format("{}:{}:{}: {}", a.program.file, l.line, l.column, what);
    }

    void error(Loc l, const std::string& what)
    {
        if (compile_error.empty()) compile_error = err(l, what);
    }

    struct Compiled {
        PlanP plan;
        int head{};
    };

    // A rule's L4 (P6), made at its first plan; each plan lowered from it, the row
    // engine's planner ordering its body.
    RowEnv env;
    std::vector<std::optional<logos::writ::WritCtr>> docs;   // per rule

    Compiled plan_rule(const Rule& r, int delta_lit)
    {
        Compiled c{nullptr, r.head.rel_id};
        auto fallback = [&] {
            c.plan = std::make_shared<Plan>();
            c.plan->kind = PK::one;
            return c;
        };
        const size_t ri = size_t(&r - p().rules.data());
        if (docs.size() < p().rules.size()) docs.resize(p().rules.size());
        if (!docs[ri]) {
            std::string e;
            docs[ri] = rule_l4(p(), r, consts, dl, env, e);
            if (!docs[ri]) {
                if (compile_error.empty()) compile_error = e;
                return fallback();
            }
            if (dl_check_l4.load(std::memory_order_relaxed)) [[unlikely]] {
                if (auto v = verify_l4(*docs[ri]); !v) {
                    if (compile_error.empty()) compile_error = sql_message(v.error()) + "\n" + l4_text(*docs[ri], env);
                    return fallback();
                }
            }
        }
        env.delta_lit = delta_lit;
        auto plan = lower(*docs[ri], env);
        if (!plan) {
            if (compile_error.empty()) compile_error = sql_message(plan.error());
            return fallback();
        }
        c.plan = std::move(*plan);
        return c;
    }

    // ---- choice-domain (V7.5)

    // The keys' values each choice relation has taken.
    std::vector<std::vector<std::unordered_set<std::string>>> chosen;

    // Whether the tuple may go in: no tuple there has its values of a key.
    // Taken, the values are the tuple's from then on.
    bool choose(int rel, RowRef t)
    {
        const auto& keys = p().rels[size_t(rel)].choice;
        if (keys.empty()) return true;
        if (chosen.size() < rels.size()) chosen.resize(rels.size());
        auto& sets = chosen[size_t(rel)];
        sets.resize(keys.size());
        std::vector<std::string> ks(keys.size());
        for (size_t k = 0; k < keys.size(); k++) {
            for (int c: keys[k]) {
                const Value& v = t[size_t(c)];
                if (v.type == TypeId::text) {
                    const uint32_t len = uint32_t(v.s.size());
                    ks[k].append(reinterpret_cast<const char*>(&len), 4);
                    ks[k] += v.s;
                }
                else {
                    const int64_t bits = v.type == TypeId::float8 ? std::bit_cast<int64_t>(v.f == 0 ? 0.0 : v.f) : v.i;
                    ks[k].append(reinterpret_cast<const char*>(&bits), 8);
                }
            }
            if (sets[k].contains(ks[k])) return false;
        }
        for (size_t k = 0; k < keys.size(); k++) sets[k].insert(std::move(ks[k]));
        return true;
    }

    // ---- evaluation

    Expected<void> run_rule(const Compiled& c)
    {
        Ctx ctx{nullptr, run_pool, no_params, {}, {}, {}};
        ctx.dl = &dl;
        struct Statement {   // the outer statement's interrupt and slice, kept over the rules
            Ctx* outer;
            Ctx& ctx;
            Statement(Ctx* o, Ctx& c): outer(o), ctx(c)
            {
                if (!outer) return;
                ctx.interrupt = outer->interrupt;
                ctx.deadline = outer->deadline;
                ctx.next_yield = outer->next_yield;
                ctx.ticks = outer->ticks;
            }
            ~Statement()
            {
                if (!outer) return;
                outer->next_yield = ctx.next_yield;
                outer->ticks = ctx.ticks;
            }
        } statement{outer, ctx};
        Relation& to = *rels[size_t(c.head)];
        auto r = sql::run(*c.plan, ctx, [&](RowRef t) -> Expected<bool> {
            if (ctx.due()) [[unlikely]] { LOGOS_TRY_VOID(ctx.poll_interrupt()); }
            for (const auto& v: t) {
                if (v.null) return true;
            }
            if (to.contains(t) || !choose(c.head, t)) return true;
            LOGOS_TRY(bool fresh, to.insert(t));
            if (fresh) stats.derived++;
            return true;
        });
        run_pool.clear();
        LOGOS_TRY_VOID(std::move(r));
        return {};
    }

    // A fact (no body, constants in the head) goes in as it is, without a
    // plan: a program of facts is a load.
    Expected<bool> insert_fact(const Rule& r)
    {
        if (!r.body.empty()) return false;
        Row& t = fact_row;
        t.resize(r.head.args.size());
        const auto& types = rels[size_t(r.head.rel_id)]->types();
        for (size_t i = 0; i < t.size(); i++) {
            const auto& x = r.head.args[i];
            if (x->op != ExprOp::constant) return false;
            if (types[i].id == TypeId::text) {
                t[i] = Value::of_text(TypeId::text, x->text);
            }
            else if (auto v = dl_parse(types[i].id, x->text)) {
                t[i] = *v;
            }
            else {
                return false;   // the compiled rule reports it
            }
        }
        Relation& to = *rels[size_t(r.head.rel_id)];
        if (!to.contains(t) && !choose(r.head.rel_id, t)) return true;
        LOGOS_TRY(bool fresh, to.insert(t));
        LOGOS_TRY(uint32_t row, to.row_of(t));
        to.set_fact(row, true);
        if (fresh) {
            stats.derived++;
            for (const auto& v: t) {
                if (v.type == TypeId::text) dl.ordinal(v.s);
            }
        }
        return true;
    }

    // The tuples a plan's lookups read (J5's measure of its work).
    static size_t reads(const Plan& p)
    {
        size_t n = p.kind == PK::lookup && p.rel ? p.rel->size() : 0;
        if (p.in) n += reads(*p.in);
        if (p.in2) n += reads(*p.in2);
        return n;
    }

    // Compiles the plans (in one module) when the mode or `worth` says so.
    void maybe_compile(std::vector<Compiled>& cs, bool worth)
    {
        if (jit == JitMode::off || !(worth || jit == JitMode::on)) return;
        std::vector<Plan*> roots;
        for (auto& c: cs) {
            if (!c.plan->jit) roots.push_back(c.plan.get());
        }
        if (!roots.empty() && jit_compile(roots)) stats.compiled += roots.size();
    }

    void open_windows()
    {
        for (auto& r: rels) r->hi = r->size();
    }
    // Those of one stratum: the others' are open since they were done.
    void open_windows(const Stratum& s)
    {
        for (int r: s.rels) rels[size_t(r)]->hi = rels[size_t(r)]->size();
    }

    // A stratum's plans: the base rules, the semi-naive variants.
    struct StratumPlans {
        std::vector<Compiled> base, deltas;
    };

    Expected<StratumPlans> compile_stratum(const Stratum& s)
    {
        const int is = a.stratum_of[size_t(s.rels.at(0))];
        StratumPlans sp;
        open_windows(s);
        for (int ri: s.rules) {
            const Rule& r = p().rules[size_t(ri)];
            LOGOS_TRY(bool fact, insert_fact(r));
            if (fact) {
                continue;
            }
            sp.base.push_back(plan_rule(r, -1));
            if (s.recursive) {
                for (int li = 0; li < int(r.body.size()); li++) {
                    const auto& l = r.body[size_t(li)];
                    if (l.kind == LitKind::atom && a.stratum_of[size_t(l.atom.rel_id)] == is) {
                        sp.deltas.push_back(plan_rule(r, li));
                    }
                }
            }
        }
        if (!compile_error.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}", compile_error);
        }
        return sp;
    }

    // The semi-naive rounds of a recursive stratum from its marks.
    Expected<void> rounds(const Stratum& s, StratumPlans& sp)
    {
        int n = 0;
        while (true) {
            if (outer) { LOGOS_TRY_VOID(outer->poll_interrupt()); }
            open_windows(s);
            bool any = false;
            for (int r: s.rels) any = any || rels[size_t(r)]->hi > rels[size_t(r)]->mark;
            if (!any) break;
            stats.iterations++;
            if (++n == 3 || jit == JitMode::on) {
                size_t total = 0;
                for (int r: s.rels) total += rels[size_t(r)]->size();
                maybe_compile(sp.deltas, total >= 4096);
            }
            for (const auto& c: sp.deltas) {
                LOGOS_TRY_VOID(run_rule(c));
            }
            for (int r: s.rels) rels[size_t(r)]->mark = rels[size_t(r)]->hi;
        }
        return {};
    }

    // A stratum in batch: the base rules over the relations as they are (the
    // rows they read are known after them, what they derive is the first
    // delta), then the rounds.
    Expected<void> run_stratum(const Stratum& s, StratumPlans& sp)
    {
        open_windows(s);
        for (int r: s.rels) rels[size_t(r)]->mark = rels[size_t(r)]->hi;
        size_t base_reads = 0;
        for (auto& c: sp.base) base_reads += reads(*c.plan);
        maybe_compile(sp.base, base_reads >= 65536);
        for (auto& c: sp.base) {
            LOGOS_TRY_VOID(run_rule(c));
        }
        if (s.recursive) {
            LOGOS_TRY_VOID(rounds(s, sp));
        }
        open_windows(s);
        return {};
    }

    bool ran{};
    Ctx* outer{};   // the SQL statement the run is a part of (V-a)

    Expected<void> run()
    {
        circuit.reset();
        for (auto& r: rels) {
            if (r->dead()) {
                LOGOS_TRY_VOID(r->compact());       // the rounds read windows of row numbers
            }
        }
        open_windows();
        for (const auto& s: a.strata) {
            LOGOS_TRY(auto sp, compile_stratum(s));
            LOGOS_TRY_VOID(run_stratum(s, sp));
        }
        ran = true;
        return {};
    }

    // ---- questions (docs/sql-datalog-views-design.md, 16)

    // A table whose rows are fetched as they are asked for, until that has cost as much as to read it.
    struct Fetched {
        int rel{};                      // the whole table's
        std::function<Expected<void>()> read_all;
        int64_t rows{};                 // that it has, about
        int64_t cost{};
        bool all{};
    };
    struct Fetch {
        size_t table{};
        // The rows for one question, given to the relation of the rule's head.
        std::function<Expected<int64_t>(RowRef question)> read;
    };
    std::map<int, Fetched> fetched;             // by the table
    std::map<int, Fetch> fetches;               // by the relation that a rule fills
    std::vector<size_t> seen;                   // a relation: its rows at the end of the last run
    std::map<std::pair<int, int>, Compiled> variants;
    std::vector<int> stratum_of;

    const Compiled& variant(int rule, int lit)
    {
        auto [at, fresh] = variants.try_emplace({rule, lit});
        if (fresh) {
            at->second = plan_rule(p().rules[size_t(rule)], lit);
        }
        return at->second;
    }

    Expected<void> run_variant(int rule, int lit)
    {
        const Rule& r = p().rules[size_t(rule)];
        if (const auto f = fetches.find(r.head.rel_id); f != fetches.end()) {
            Fetched& t = fetched.at(int(f->second.table));
            if (!t.all) {
                const Relation& asked = *rels[size_t(r.body[size_t(lit)].atom.rel_id)];
                Row question(asked.types().size());
                for (size_t row = asked.mark; row < asked.hi && t.cost <= t.rows; row++) {
                    asked.rows().decode(row, question);
                    LOGOS_TRY(const int64_t n, f->second.read(question));
                    t.cost += LOOKUP + n;
                }
                if (t.cost <= t.rows) return {};
                LOGOS_TRY_VOID(t.read_all());
                Relation& all = *rels[size_t(t.rel)];
                all.mark = all.hi = seen[size_t(t.rel)] = all.size();       // nothing new: what was asked before has its rows
                t.all = true;
            }
        }
        const Compiled& c = variant(rule, lit);
        if (!compile_error.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "{}", compile_error);
        return run_rule(c);
    }
    static constexpr int64_t LOOKUP = 8;        // of an index, in rows read by a scan (the planner's)

    // What the new rows of the relations bring, stratum by stratum. The first time all rows are new.
    Expected<void> more(Ctx& ctx)
    {
        outer = &ctx;
        struct Back { Ctx*& outer; ~Back() { outer = nullptr; } } back{outer};
        const bool first = seen.empty();
        if (first) {
            seen.assign(rels.size(), 0);
            stratum_of.assign(rels.size(), 0);
            for (size_t s = 0; s < a.strata.size(); s++) {
                for (const int r: a.strata[s].rels) stratum_of[size_t(r)] = int(s);
            }
        }
        for (size_t r = 0; r < rels.size(); r++) rels[r]->mark = seen[r];
        for (size_t si = 0; si < a.strata.size(); si++) {
            const Stratum& s = a.strata[si];
            LOGOS_TRY_VOID(ctx.poll_interrupt());
            open_windows();
            const auto inside = [&](const Literal& l) { return l.kind == LitKind::atom && stratum_of[size_t(l.atom.rel_id)] == int(si); };
            std::vector<std::pair<int, int>> run;           // rules, their literals read from what is new
            for (const int ri: s.rules) {
                const Rule& r = p().rules[size_t(ri)];
                if (first) {
                    LOGOS_TRY(const bool fact, insert_fact(r));
                    if (fact || (s.recursive && std::ranges::any_of(r.body, inside))) continue;      // the rounds begin with all rows
                    const auto asked = std::ranges::find_if(r.body, [](const Literal& l) { return l.kind == LitKind::atom && l.atom.first; });
                    run.emplace_back(ri, asked == r.body.end() ? -1 : int(asked - r.body.begin()));
                    continue;
                }
                for (int li = 0; li < int(r.body.size()); li++) {
                    const Literal& l = r.body[size_t(li)];
                    if (l.kind != LitKind::atom || (s.recursive && inside(l))) continue;
                    const Relation& rel = *rels[size_t(l.atom.rel_id)];
                    if (rel.hi > rel.mark) run.emplace_back(ri, li);
                }
            }
            if (first) {
                size_t work = 0;
                std::vector<Compiled> cs;
                for (const auto& [ri, li]: run) {
                    if (fetches.contains(p().rules[size_t(ri)].head.rel_id)) continue;
                    cs.push_back(variant(ri, li));
                    work += reads(*cs.back().plan);
                }
                if (!compile_error.empty()) return make_error(ErrorCode::INVALID_ARGUMENT, "{}", compile_error);
                maybe_compile(cs, work >= 65536);
            }
            for (const auto& [ri, li]: run) {
                LOGOS_TRY_VOID(run_variant(ri, li));
            }
            if (!s.recursive) continue;
            for (int n = 1;; n++) {
                LOGOS_TRY_VOID(ctx.poll_interrupt());
                size_t total = 0;
                bool any = false;
                for (const int r: s.rels) {
                    Relation& rel = *rels[size_t(r)];
                    rel.hi = rel.size();
                    any |= rel.hi > rel.mark;
                    total += rel.hi;
                }
                if (!any) break;
                stats.iterations++;
                std::vector<Compiled> cs;
                for (const int ri: s.rules) {
                    const Rule& r = p().rules[size_t(ri)];
                    for (int li = 0; li < int(r.body.size()); li++) {
                        if (!inside(r.body[size_t(li)])) continue;
                        const Relation& rel = *rels[size_t(r.body[size_t(li)].atom.rel_id)];
                        if (rel.hi == rel.mark) continue;
                        LOGOS_TRY_VOID(run_variant(ri, li));
                        if (n == 3 && total >= 4096) {
                            if (const auto c = variants.find({ri, li}); c != variants.end()) cs.push_back(c->second);
                        }
                    }
                }
                if (!cs.empty()) maybe_compile(cs, true);
                for (const int r: s.rels) rels[size_t(r)]->mark = rels[size_t(r)]->hi;
            }
            // To the strata above, all that came is new.
            for (const int r: s.rels) rels[size_t(r)]->mark = seen[size_t(r)];
        }
        for (size_t r = 0; r < rels.size(); r++) seen[r] = rels[r]->size();
        return {};
    }

    // ---- steps (docs/datalog-recursion-design.md, section 7)

    std::unique_ptr<Steps> circuit;     // since the first step of a change
    size_t rounds_in_a_step;
    std::map<int, std::vector<std::function<void(const DatalogDelta&)>>> subs;

    // The circuit with the facts as they are.
    Expected<void> make_circuit()
    {
        LOGOS_TRY(circuit, Steps::make(p(), dl, rounds_in_a_step));
        for (size_t r = 0; r < rels.size(); r++) {
            Row t(rels[r]->types().size());
            for (size_t row = 0; row < rels[r]->size(); row++) {
                if (rels[r]->flags(row) & Relation::FACT) {
                    rels[r]->rows().decode(row, t);
                    LOGOS_TRY_VOID(circuit->change(int(r), t, 1));
                }
            }
        }
        return {};
    }

    Expected<std::vector<DatalogDelta>> step(std::span<const DatalogChange> changes)
    {
        if (!ran) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "a step before the program's first run");
        }
        // A choice depends on the order the tuples come in: a deletion would
        // have to choose again from what the others' choices left.
        for (const auto& rel: p().rels) {
            if (!rel.choice.empty()) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' is choice-domain: it is not incremental", rel.name);
            }
        }
        // The rows that went, once they are more than those there are.
        for (auto& r: rels) {
            if (r->dead() > 1024 && r->dead() > r->live()) {
                LOGOS_TRY_VOID(r->compact());
            }
        }
        // The changes checked before anything changes: a failed step is none.
        for (const auto& ch: changes) {
            const int id = p().find_rel(ch.rel);
            if (id < 0) return make_error(ErrorCode::NOT_FOUND, "relation '{}' is not declared", ch.rel);
            LOGOS_TRY_VOID(check_tuple(id, ch.tuple));
        }
        if (changes.empty()) {
            stats.steps++;
            return std::vector<DatalogDelta>{};
        }

        // The facts that come and go: what of a row the last of its changes says.
        std::map<std::pair<int, uint32_t>, bool> facts;
        const bool first = !circuit;
        auto counted = [&]() -> Expected<void> {
            if (first) {
                LOGOS_TRY_VOID(make_circuit());
            }
            for (const auto& ch: changes) {
                const int id = p().find_rel(ch.rel);
                Relation& rel = *rels[size_t(id)];
                LOGOS_TRY(const uint32_t row, rel.row_of(ch.tuple));
                const bool on = ch.weight > 0;
                bool& there = facts.try_emplace({id, row}, bool(rel.flags(row) & Relation::FACT)).first->second;
                if (std::exchange(there, on) != on) {
                    LOGOS_TRY_VOID(circuit->change(id, ch.tuple, on ? 1 : -1));
                }
            }
            return circuit->step();
        }();
        if (!counted) {
            circuit.reset();        // the next step makes another, from what the relations have
            return Unexpected(std::move(counted).error());
        }

        // The relations follow.
        std::vector<DatalogDelta> out;
        auto followed = [&]() -> Expected<void> {
            for (const auto& [at, there]: facts) {
                rels[size_t(at.first)]->set_fact(at.second, there);
            }
            for (size_t r = 0; r < rels.size(); r++) {
                Relation& rel = *rels[r];
                std::vector<std::pair<uint32_t, int>> changed;
                auto set = [&](uint32_t row, bool on) {
                    if (rel.present(row) == on) return;
                    rel.set_present(row, on);
                    changed.emplace_back(row, on ? 1 : -1);
                };
                Expected<void> st{};
                auto row_of = [&](RowRef t) -> std::optional<uint32_t> {
                    if (!st) return std::nullopt;
                    auto row = rel.row_of(t);
                    if (!row) {
                        st = Unexpected(std::move(row).error());
                        return std::nullopt;
                    }
                    return *row;
                };
                if (!first) {
                    circuit->changes(int(r), [&](RowRef t, int64_t w) {
                        if (const auto row = row_of(t)) set(*row, w > 0);
                    });
                }
                else {
                    // All the circuit has: an aggregate's witness may be another than the run's.
                    std::vector<bool> has(rel.size());
                    circuit->rows(int(r), [&](RowRef t) {
                        if (const auto row = row_of(t)) {
                            if (has.size() <= *row) has.resize(size_t(*row) + 1);
                            has[*row] = true;
                            set(*row, true);
                        }
                    });
                    for (uint32_t row = 0; st && row < has.size(); row++) {
                        if (!has[row]) set(row, false);
                    }
                }
                LOGOS_TRY_VOID(std::move(st));
                if (r >= size_t(shapes.first_rel)) continue;       // the rules' changes are not the program's
                for (const auto& [row, w]: changed) {              // no row is added any more: the texts stay
                    DatalogDelta d;
                    d.rel = p().rels[r].name;
                    d.tuple.resize(rel.types().size());
                    rel.rows().decode(row, d.tuple);
                    d.weight = w;
                    out.push_back(std::move(d));
                }
            }
            return {};
        }();
        if (!followed) {
            circuit.reset();
            return Unexpected(std::move(followed).error());
        }
        for (const auto& d: out) {
            auto it = subs.find(p().find_rel(d.rel));
            if (it == subs.end()) continue;
            for (const auto& fn: it->second) fn(d);
        }
        stats.steps++;
        rule_texts.clear();
        return out;
    }

    Expected<void> check_tuple(int id, std::span<const Value> t) const
    {
        const auto& types = rels[size_t(id)]->types();
        const auto& rel = p().rels[size_t(id)].name;
        if (t.size() != types.size()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' has {} attributes, not {}", rel, types.size(), t.size());
        }
        for (size_t i = 0; i < t.size(); i++) {
            if (t[i].null || t[i].type != types[i].id) {
                return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}': attribute {} is a {}", rel, i + 1,
                                  type_name(types[i]));
            }
        }
        return {};
    }

    // ---- input and output

    Expected<void> insert(int rel, RowRef t)
    {
        for (const auto& v: t) {
            if (v.type == TypeId::text) dl.ordinal(v.s);
        }
        Relation& r = *rels[size_t(rel)];
        if (!r.contains(t) && !choose(rel, t)) return {};
        LOGOS_TRY(bool fresh, r.insert(t));
        (void)fresh;
        LOGOS_TRY(uint32_t row, r.row_of(t));
        r.set_fact(row, true);
        return {};
    }

    // A record's text as Soufflé writes it: `[f, ...]`, nil (V7.2); an ADT's,
    // `$B`, `$B(f, ...)` (V7.3). `quote`: its symbols quoted, `"` and `\`
    // escaped, so that parse_record reads the text back whatever the symbols
    // hold (Q-R28: `$S(x,y)` was not a T). A loop over a stack of the records
    // open: a list of 20000 overflowed the stack, recursing (Q-R28).
    std::string format_field(const std::string& rtype, const Value& v, bool quote = false) const
    {
        struct Open {
            const std::vector<Attr>* fs;
            int64_t ref;
            size_t i;      // the next field
            size_t first;  // the first field written (an ADT's tag is not)
            char close;
        };
        std::vector<Open> open;
        std::string r;
        bool ok = true;
        auto value = [&](const std::string& rt, const Value& x, bool nested) {
            if (rt.empty() || x.null) {
                if (!quote || !nested || x.null || !is_string(x.type)) {
                    r += dl_format(x);
                    return;
                }
                r += '"';
                for (char c: dl_format(x)) {
                    if (c == '"' || c == '\\') r += '\\';
                    r += c;
                }
                r += '"';
                return;
            }
            if (auto a = p().adts.find(rt); a != p().adts.end()) {
                const auto& names = a->second;
                if (p().is_enum(rt)) {
                    if (x.i >= 0 && size_t(x.i) < names.size()) r += "$" + names[size_t(x.i)];
                    else ok = false;
                    return;
                }
                auto tag = dl.field(x.i, 0);
                if (!tag || tag->i < 0 || size_t(tag->i) >= names.size()) {
                    ok = false;
                    return;
                }
                const std::string b = "$" + names[size_t(tag->i)];
                const auto& fs = p().records.at(b);
                r += b;
                if (fs.size() == 1) return;
                r += '(';
                open.push_back({&fs, x.i, 1, 1, ')'});
                return;
            }
            auto it = p().records.find(rt);
            if (it == p().records.end()) {
                r += dl_format(x);
                return;
            }
            if (x.i == 0) {
                r += "nil";
                return;
            }
            r += '[';
            open.push_back({&it->second, x.i, 0, 0, ']'});
        };
        value(rtype, v, false);
        while (ok && !open.empty()) {
            auto& o = open.back();
            if (o.i == o.fs->size()) {
                r += o.close;
                open.pop_back();
                continue;
            }
            auto f = dl.field(o.ref, o.i);
            if (!f) {
                ok = false;
                break;
            }
            if (o.i > o.first) r += ", ";
            const std::string& rt = (*o.fs)[o.i].record;
            o.i++;
            value(rt, *f, true);   // may push: `o` is not used after it
        }
        return ok ? r : dl_format(v);
    }

    // A record or an ADT's value read from its text (the facts'): its
    // reference; the text after it in `s`. A loop over a stack of the records
    // open, as format_field (Q-R28: 20000 nested `[1, ` overflowed the stack).
    std::optional<Value> parse_record(const std::string& rtype, std::string_view& s)
    {
        auto skip = [&] { while (!s.empty() && (s[0] == ' ' || s[0] == '\t')) s.remove_prefix(1); };
        struct Open {
            const std::vector<Attr>* fs;
            size_t i;   // the next field
            char close;
            std::vector<Value> vals;
        };
        std::vector<Open> open;
        // Unescaped symbols: a value views its text until pack() copies it.
        std::deque<std::string> texts;
        auto pack = [&](const std::vector<Value>& vals) { return Value::of_int(TypeId::int8, dl.pack(vals.data(), vals.size())); };
        // A value's head: the whole value (nil, an enumeration's, a branch of no
        // fields), or {} with its fields' record pushed; nullopt: not a value.
        auto head = [&](const std::string& rt) -> std::optional<std::optional<Value>> {
            skip();
            if (auto a = p().adts.find(rt); a != p().adts.end()) {
                if (s.empty() || s[0] != '$') return std::nullopt;
                size_t e = 1;
                while (e < s.size() && (std::isalnum(uint8_t(s[e])) || s[e] == '_' || s[e] == '?')) e++;
                const auto b = s.substr(1, e - 1);
                s.remove_prefix(e);
                auto tag = std::ranges::find(a->second, b);
                if (tag == a->second.end()) return std::nullopt;
                const auto t = Value::of_int(TypeId::int8, int64_t(tag - a->second.begin()));
                if (p().is_enum(rt)) return std::optional<Value>(t);
                const auto& fs = p().records.at("$" + std::string(b));
                if (fs.size() == 1) return std::optional<Value>(pack({t}));
                skip();
                if (s.empty() || s[0] != '(') return std::nullopt;
                s.remove_prefix(1);
                open.push_back({&fs, 1, ')', {t}});
                return std::optional<Value>();
            }
            if (s.starts_with("nil")) {
                s.remove_prefix(3);
                return std::optional<Value>(Value::of_int(TypeId::int8, 0));
            }
            auto it = p().records.find(rt);
            if (it == p().records.end() || s.empty() || s[0] != '[') return std::nullopt;
            s.remove_prefix(1);
            open.push_back({&it->second, 0, ']', {}});
            return std::optional<Value>();
        };
        auto h = head(rtype);
        if (!h) return std::nullopt;
        if (*h) return **h;
        std::optional<Value> got;   // the value of the top record's next field
        while (!open.empty()) {
            if (!got && open.back().i < open.back().fs->size()) {
                skip();
                const Attr& a = (*open.back().fs)[open.back().i];
                if (!a.record.empty()) {
                    auto c = head(a.record);
                    if (!c) return std::nullopt;
                    if (!*c) continue;   // its own fields first
                    got = **c;
                }
                else {
                    const char close = open.back().close;
                    std::string_view tok;
                    if (!s.empty() && s[0] == '"') {
                        auto& unescaped = texts.emplace_back();
                        // Soufflé's: a backslash takes the next character as it is
                        // (Q-R28: `["q\"r", 5]` ended at the escaped quote).
                        size_t e = 1;
                        for (; e < s.size() && s[e] != '"'; e++) {
                            if (s[e] == '\\' && e + 1 < s.size()) e++;
                            unescaped += s[e];
                        }
                        if (e >= s.size()) return std::nullopt;
                        tok = unescaped;
                        s.remove_prefix(e + 1);
                    }
                    else {
                        size_t e = 0;
                        while (e < s.size() && s[e] != ',' && s[e] != close) e++;
                        tok = s.substr(0, e);
                        s.remove_prefix(e);
                        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t')) tok.remove_suffix(1);
                    }
                    got = dl_parse(type_of(a.kind).id, tok);
                    if (!got) return std::nullopt;
                }
            }
            auto& o = open.back();
            skip();
            if (got) {
                o.vals.push_back(*got);
                got.reset();
                const char want = o.i + 1 < o.fs->size() ? ',' : o.close;
                if (s.empty() || s[0] != want) return std::nullopt;
                s.remove_prefix(1);
                if (++o.i < o.fs->size()) continue;
            }
            else {
                // A record of no fields (or a branch of only its tag): its close.
                if (s.empty() || s[0] != o.close) return std::nullopt;
                s.remove_prefix(1);
            }
            const Value done = pack(o.vals);
            open.pop_back();
            if (open.empty()) return done;
            got = done;
        }
        return std::nullopt;
    }

    std::optional<Value> parse_field(const Attr& a, TypeId t, std::string_view text)
    {
        if (a.record.empty()) return dl_parse(t, text);
        auto v = parse_record(a.record, text);
        while (v && !text.empty() && (text[0] == ' ' || text[0] == '\t')) text.remove_prefix(1);
        if (!text.empty()) return std::nullopt;
        return v;
    }

    std::vector<std::string> lines(int rel, std::string_view delim) const
    {
        const Relation& relation = *rels[size_t(rel)];
        const Rows& rows = relation.rows();
        const size_t k = rows.arity();
        std::vector<uint32_t> order;
        for (uint32_t i = 0; i < rows.size(); i++) {
            if (relation.present(i)) order.push_back(i);
        }
        std::sort(order.begin(), order.end(), [&](uint32_t x, uint32_t y) {
            for (size_t c = 0; c < k; c++) {
                const auto o = rows.order(x, y, c);
                if (o.cmp) return o.cmp < 0;
            }
            return false;
        });
        std::vector<std::string> out;
        Row row(k);
        for (uint32_t i: order) {
            rows.decode(i, row);
            std::string line = k == 0 ? "()" : "";
            for (size_t c = 0; c < k; c++) {
                if (c) line += delim;
                line += format_field(p().rels[size_t(rel)].attrs[c].record, row[c]);
            }
            out.push_back(std::move(line));
        }
        return out;
    }
};

DatalogEngine::DatalogEngine(Analysed program, const DatalogOptions& options)
    : impl_(std::make_unique<Impl>(std::move(program), options))
{}
DatalogEngine::~DatalogEngine() = default;
DatalogEngine::DatalogEngine(DatalogEngine&&) noexcept = default;
DatalogEngine& DatalogEngine::operator=(DatalogEngine&&) noexcept = default;

const Program& DatalogEngine::program() const noexcept { return impl_->p(); }
const DatalogStats& DatalogEngine::stats() const noexcept { return impl_->stats; }

Expected<void> DatalogEngine::add_tuple(std::string_view rel, std::span<const Value> t)
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        return make_error(ErrorCode::NOT_FOUND, "relation '{}' is not declared", rel);
    }
    const auto& types = impl_->rels[size_t(id)]->types();
    if (t.size() != types.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' has {} attributes, not {}", rel, types.size(), t.size());
    }
    for (size_t i = 0; i < t.size(); i++) {
        if (t[i].null || t[i].type != types[i].id) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}': attribute {} is a {}", rel, i + 1,
                              type_name(types[i]));
        }
    }
    return impl_->insert(id, t);
}

std::string DatalogEngine::field_text(std::string_view rel, size_t attr, const Value& v) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0 || attr >= impl_->p().rels[size_t(id)].attrs.size()) return dl_format(v);
    return impl_->format_field(impl_->p().rels[size_t(id)].attrs[attr].record, v, true);
}

Expected<std::vector<Value>> DatalogEngine::parse_tuple(std::string_view rel, std::span<const std::string_view> fields)
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        return make_error(ErrorCode::NOT_FOUND, "relation '{}' is not declared", rel);
    }
    const auto& attrs = impl_->p().rels[size_t(id)].attrs;
    const auto& types = impl_->rels[size_t(id)]->types();
    if (fields.size() != attrs.size()) {
        return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}' has {} attributes, not {}", rel, attrs.size(), fields.size());
    }
    std::vector<Value> t;
    for (size_t c = 0; c < fields.size(); c++) {
        auto v = impl_->parse_field(attrs[c], types[c].id, fields[c]);
        if (!v) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "relation '{}': '{}' is not a {}", rel, fields[c],
                              attrs[c].record.empty() ? std::string(to_string(attrs[c].kind)) : attrs[c].record);
        }
        t.push_back(*v);
    }
    return t;
}

Expected<void> DatalogEngine::load_inputs(const std::string& dir)
{
    const auto& p = impl_->p();
    for (size_t r = 0; r < p.rels.size(); r++) {
        const auto& rel = p.rels[r];
        if (!rel.input) {
            continue;
        }
        auto param = [&](const char* k, std::string def) {
            auto it = rel.input_params.find(k);
            return it == rel.input_params.end() ? def : it->second;
        };
        if (param("IO", "file") != "file") {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: .input IO={} is not supported", rel.name, param("IO", ""));
        }
        std::filesystem::path path = param("filename", rel.name + ".facts");
        if (path.is_relative()) {
            path = std::filesystem::path(dir) / path;
        }
        const std::string delim = param("delimiter", "\t");
        // M-R13: an empty one was found at 0 for ever (a loop until memory
        // ran out).
        if (delim.empty()) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "{}: an empty .input delimiter", rel.name);
        }
        std::ifstream in(path);
        if (!in) {
            return make_error(ErrorCode::NOT_FOUND, "{}: cannot open the facts file {}", rel.name, path.string());
        }
        const auto& types = impl_->rels[r]->types();
        std::string line;
        size_t ln = 0;
        Row t(rel.attrs.size());
        while (std::getline(in, line)) {
            ln++;
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty() && !rel.attrs.empty()) {
                continue;
            }
            std::vector<std::string_view> fields;
            std::string_view rest = line;
            while (true) {
                const size_t pos = rest.find(delim);
                fields.push_back(rest.substr(0, pos));
                if (pos == std::string_view::npos) {
                    break;
                }
                rest.remove_prefix(pos + delim.size());
            }
            if (rel.attrs.empty()) {
                fields.clear();
            }
            if (fields.size() != rel.attrs.size()) {
                return make_error(ErrorCode::PARSE_ERROR, "{}:{}: {} fields, relation '{}' has {} attributes",
                                  path.string(), ln, fields.size(), rel.name, rel.attrs.size());
            }
            for (size_t c = 0; c < fields.size(); c++) {
                auto v = impl_->parse_field(rel.attrs[c], types[c].id, fields[c]);
                if (!v) {
                    return make_error(ErrorCode::PARSE_ERROR, "{}:{}: '{}' is not a {}", path.string(), ln, fields[c],
                                      to_string(rel.attrs[c].kind));
                }
                t[c] = *v;
            }
            // The strings are views into `line`: the relation copies them.
            LOGOS_TRY_VOID(impl_->insert(int(r), t));
        }
    }
    return {};
}

Expected<void> DatalogEngine::run(Ctx& ctx)
{
    impl_->outer = &ctx;
    auto r = run();
    impl_->outer = nullptr;
    return r;
}

namespace {

// To a program -0 is 0, as it is to the circuit that keeps such a view.
Value no_minus_zero(Value v)
{
    if (v.type == TypeId::float8) v.f += 0.0;
    return v;
}

bool same_values(const std::vector<TypeId>& ts)
{
    return std::ranges::all_of(ts, [](TypeId t) { return t != TypeId::float8 && datalog_domain(t).empty(); });
}

Unexpected wrong(const DatalogError& e) { return sql_error(e.code, e.what); }   // CREATE said it with its place

// A row of a table's plan as the program has it.
struct TableRows {
    std::vector<TypeId> types;
    const DatalogTable* table;
    bool as_is;
    Row plain;
    TextPool texts;

    TableRows(const Plan& p, const DatalogTable& t): table(&t)
    {
        for (const SqlType& c: p.types) types.push_back(c.id);
        as_is = same_values(types);
    }

    Expected<RowRef> of(RowRef row)
    {
        for (size_t c = 0; c < row.size(); c++) {
            // Its binding made sure of it; a row dropped without a word is worse than an error.
            if (row[c].null) {
                return sql_error("22004", std::format("column \"{}\" of \"{}\" is NULL, and the program does not say what that means", table->columns[c].name, table->name));
            }
        }
        if (as_is) return row;
        plain.clear();
        texts.clear();
        for (size_t c = 0; c < row.size(); c++) {
            LOGOS_TRY(const Value v, to_datalog(types[c], row[c], texts));
            plain.push_back(no_minus_zero(v));
        }
        return RowRef(plain);
    }
};

Expected<DatalogView> view_of(const Plan& p)
{
    auto v = parse_datalog_view(p.program);
    if (!v) return wrong(v.error());
    if (v->tables.size() != p.inputs.size()) return sql_error("XX000", std::format("a program of {} tables over {} inputs", v->tables.size(), p.inputs.size()));
    std::vector<std::vector<TypeId>> columns;
    for (const auto& in: p.inputs) {
        auto& of = columns.emplace_back();
        for (const SqlType& t: in->types) of.push_back(t.id);
    }
    if (const auto e = set_table_types(*v, columns)) return wrong(*e);
    return std::move(*v);
}

}

Expected<std::shared_ptr<const Rows>> DatalogEngine::run_program(const Plan& p, Ctx& ctx)
{
    LOGOS_TRY(auto v, view_of(p));
    const RelDecl& shown = v.program.rels[size_t(v.output)];
    const std::string output = shown.name;
    std::vector<TypeId> ids;
    for (const auto& a: shown.attrs) ids.push_back(datalog_column(a));
    auto a = analyse(std::move(v.program));
    if (!a) return wrong(datalog_error(a.error()));
    auto engine = std::make_shared<DatalogEngine>(std::move(*a));
    Impl& m = *engine->impl_;
    for (size_t i = 0; i < p.inputs.size(); i++) {
        const int rel = m.p().find_rel(v.tables[i].rel);
        TableRows rows(*p.inputs[i], v.tables[i]);
        LOGOS_TRY(bool all, sql::run(*p.inputs[i], ctx, [&](RowRef row) -> Expected<bool> {
            LOGOS_TRY(const RowRef t, rows.of(row));
            LOGOS_TRY_VOID(m.insert(rel, t));
            return true;
        }));
        (void)all;
    }
    LOGOS_TRY_VOID(engine->run(ctx));
    const Relation& r = *m.rels[size_t(m.p().find_rel(output))];
    const bool as_is = same_values(ids);
    if (r.live() == r.size() && as_is) return std::shared_ptr<const Rows>(engine, &r.rows());   // the engine kept for them
    std::vector<SqlType> types;
    for (const TypeId t: ids) types.push_back(SqlType{t});
    auto rows = std::make_shared<Rows>(types);
    Row row(r.types().size());
    for (size_t i = 0; i < r.size(); i++) {
        if (!r.present(i)) continue;
        r.rows().decode(i, row);
        for (size_t c = 0; !as_is && c < row.size(); c++) {
            LOGOS_TRY(const Value v, from_datalog(ids[c], row[c]));
            row[c] = no_minus_zero(v);
        }
        LOGOS_TRY(uint32_t n, rows->append(row));
        (void)n;
    }
    return std::shared_ptr<const Rows>(std::move(rows));
}

// ---- V-f: a program that is asked

struct DatalogEngine::Question final: ProgramQuestion {
    AskedProgram asked;
    std::vector<DatalogTable> tables;
    std::vector<TypeId> types;          // the output's columns'

    Expected<std::shared_ptr<ProgramAnswers>> start(const Plan& p, Ctx& ctx) const override;
};

struct DatalogEngine::Answers final: ProgramAnswers {
    const Plan& plan;
    const Question& of;
    DatalogEngine engine;
    Ctx* ctx{};                         // the statement's, while it asks
    std::vector<std::unique_ptr<TableRows>> rows;   // a table's
    int question{}, answer{};
    Row asked, row;
    TextPool texts;

    static Analysed copy_of(const Analysed& a)
    {
        Analysed c = a;                 // the engine writes to its rules
        for (Rule& r: c.program.rules) r = circuit::copy_of(std::move(r));
        return c;
    }

    Answers(const Plan& p, const Question& q): plan(p), of(q), engine(copy_of(q.asked.program))
    {
        Impl& m = *engine.impl_;
        question = m.p().find_rel(q.asked.question);
        answer = m.p().find_rel(q.asked.answer);
        for (size_t t = 0; t < q.tables.size(); t++) rows.push_back(std::make_unique<TableRows>(*p.inputs[t], q.tables[t]));
        for (size_t f = 0; f < q.asked.fetches.size(); f++) {
            const auto& fetch = q.asked.fetches[f];
            const size_t t = fetch.table;
            m.fetches.emplace(m.p().find_rel(fetch.rows), Impl::Fetch{t, [this, f](RowRef asks) { return read(of.asked.fetches[f], *of.reads[f].plan, asks); }});
            if (!m.fetched.contains(int(t))) {
                m.fetched.emplace(int(t), Impl::Fetched{m.p().find_rel(q.tables[t].rel), [this, t] { return read_all(t); }});
            }
        }
    }

    Expected<void> read_all(size_t t)
    {
        Impl& m = *engine.impl_;
        const int rel = m.p().find_rel(of.tables[t].rel);
        LOGOS_TRY(bool all, sql::run(*plan.inputs[t], *ctx, [&](RowRef row) -> Expected<bool> {
            LOGOS_TRY(const RowRef x, rows[t]->of(row));
            LOGOS_TRY_VOID(m.insert(rel, x));
            return true;
        }));
        (void)all;
        return {};
    }

    // A table's rows for one question.
    Expected<int64_t> read(const AskedProgram::Fetch& f, const Plan& by, RowRef asks)
    {
        Impl& m = *engine.impl_;
        TableRows& in = *rows[f.table];
        Relation& to = *m.rels[size_t(m.p().find_rel(f.rows))];
        const size_t strings = ctx->pool.mark();
        std::vector<Value> frame(asks.size());
        for (size_t i = 0; i < asks.size(); i++) {
            LOGOS_TRY(frame[i], from_datalog(in.types[f.columns[i]], asks[i]));
        }
        int64_t n = 0;
        ctx->corr.push_back(frame.data());
        auto done = sql::run(by, *ctx, [&](RowRef row) -> Expected<bool> {
            LOGOS_TRY(const RowRef x, in.of(row));
            LOGOS_TRY(const bool fresh, to.insert(x));
            (void)fresh;
            n++;
            return true;
        });
        ctx->corr.pop_back();
        if (ctx->release_rows) ctx->pool.release(strings);
        LOGOS_TRY_VOID(std::move(done));
        return n;
    }

    Expected<bool> give(RowRef values, Ctx& now, const Sink& sink) override
    {
        Impl& m = *engine.impl_;
        ctx = &now;
        asked.clear();
        texts.clear();
        for (size_t i = 0; i < values.size(); i++) {
            const TypeId t = of.types[plan.bind_cols[i]];
            Value v = values[i];
            if (is_integer(t)) v = Value::of_int(t, v.i);
            LOGOS_TRY(v, to_datalog(t, v, texts));
            asked.push_back(no_minus_zero(v));
        }
        Relation& questions = *m.rels[size_t(question)];
        if (!questions.contains(asked)) {
            if (m.seen.empty()) {
                for (size_t t = 0; t < of.whole.size(); t++) {
                    if (of.whole[t]) { LOGOS_TRY_VOID(read_all(t)); }
                }
                for (auto& [t, f]: m.fetched) f.rows = now.st ? plan_rows(*now.st, *plan.inputs[size_t(t)]) : 0;
            }
            LOGOS_TRY(const bool fresh, questions.insert(asked));
            (void)fresh;
            LOGOS_TRY_VOID(m.more(now));
        }
        // Its rows as they are now: who takes them may ask again.
        Relation& r = *m.rels[size_t(answer)];
        std::vector<uint32_t> found;
        r.lookup(plan.bind_cols, asked, 0, r.size(), [&](uint32_t at) {
            found.push_back(at);
            return true;
        });
        const bool as_is = same_values(of.types);
        Row out(of.types.size());
        for (const uint32_t at: found) {
            if (now.due()) [[unlikely]] { LOGOS_TRY_VOID(now.poll_interrupt()); }
            r.rows().decode(at, out);
            for (size_t c = 0; !as_is && c < out.size(); c++) {
                LOGOS_TRY(const Value v, from_datalog(of.types[c], out[c]));
                out[c] = no_minus_zero(v);
            }
            LOGOS_TRY(const bool on, sql::give(sink, out, now));
            if (!on) return false;
        }
        return true;
    }
};

Expected<std::shared_ptr<ProgramAnswers>> DatalogEngine::Question::start(const Plan& p, Ctx&) const
{
    return std::shared_ptr<ProgramAnswers>(std::make_shared<Answers>(p, *this));
}

Expected<std::shared_ptr<const ProgramQuestion>> DatalogEngine::program_question(const Plan& p, const ProgramRead& read)
{
    LOGOS_TRY(auto v, view_of(p));
    std::map<std::pair<size_t, std::vector<uint32_t>>, PlanP> plans;
    Expected<void> failed{};
    auto asked = ask_program(v, p.bind_cols, [&](size_t table, const std::vector<uint32_t>& cols) {
        auto by = read(table, cols);
        if (!by) {
            if (failed) failed = Unexpected(std::move(by).error());
            return false;
        }
        return *by && plans.emplace(std::pair(table, cols), std::move(*by)).second;
    });
    LOGOS_TRY_VOID(std::move(failed));
    if (!asked) return std::shared_ptr<const ProgramQuestion>();
    auto q = std::make_shared<Question>();
    for (const auto& f: asked->fetches) {
        q->reads.push_back({f.table, f.columns, plans.at({f.table, f.columns})});
    }
    q->whole = asked->whole;
    for (const auto& a: v.program.rels[size_t(v.output)].attrs) q->types.push_back(datalog_column(a));
    q->tables = std::move(v.tables);
    q->asked = std::move(*asked);
    return std::shared_ptr<const ProgramQuestion>(std::move(q));
}

Expected<void> DatalogEngine::run()
{
    const StackAnchor stack;            // an expression's depth is checked by it
    return impl_->run();
}

size_t DatalogEngine::size(std::string_view rel) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    return impl_->rels[size_t(id)]->live();
}

std::vector<std::string> DatalogEngine::lines(std::string_view rel, std::string_view delimiter) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    return impl_->lines(id, delimiter);
}

Expected<void> DatalogEngine::write_outputs(const std::string& dir, std::ostream& out)
{
    const auto& p = impl_->p();
    for (size_t r = 0; r < p.rels.size(); r++) {
        const auto& rel = p.rels[r];
        if (rel.printsize) {
            out << rel.name << "\t" << impl_->rels[r]->live() << "\n";   // as size() (M-R13: dead rows counted)
        }
        if (!rel.output) {
            continue;
        }
        auto param = [&](const char* k, std::string def) {
            auto it = rel.output_params.find(k);
            return it == rel.output_params.end() ? def : it->second;
        };
        const std::string delim = param("delimiter", "\t");
        if (param("IO", "file") == "stdout") {
            out << "---------------\n" << rel.name << "\n===============\n";
            for (const auto& l: impl_->lines(int(r), delim)) {
                out << l << "\n";
            }
            out << "===============\n";
            continue;
        }
        std::filesystem::path path = param("filename", rel.name + ".csv");
        if (path.is_relative()) {
            path = std::filesystem::path(dir) / path;
        }
        std::ofstream f(path);
        if (!f) {
            return make_error(ErrorCode::IO, "{}: cannot write {}", rel.name, path.string());
        }
        for (const auto& l: impl_->lines(int(r), delim)) {
            f << l << "\n";
        }
        // A full disk is an error, not a short file (M-R13).
        f.close();
        if (!f) {
            return make_error(ErrorCode::IO, "{}: cannot write {}", rel.name, path.string());
        }
    }
    return {};
}

Expected<std::vector<DatalogDelta>> DatalogEngine::step(std::span<const DatalogChange> changes)
{
    return impl_->step(changes);
}

Expected<std::vector<DatalogChange>> DatalogEngine::rule_changes(std::string_view rules, int weight)
{
    return impl_->rule_changes(rules, weight);
}

void DatalogEngine::subscribe(std::string_view rel, std::function<void(const DatalogDelta&)> fn)
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    impl_->subs[id].push_back(std::move(fn));
}

std::vector<std::vector<Value>> DatalogEngine::tuples(std::string_view rel) const
{
    const int id = impl_->p().find_rel(rel);
    if (id < 0) {
        panic("relation '{}' is not declared", rel);
    }
    const Relation& r = *impl_->rels[size_t(id)];
    std::vector<std::vector<Value>> out;
    for (size_t i = 0; i < r.size(); i++) {
        if (!r.present(i)) continue;
        out.emplace_back(r.types().size());
        r.rows().decode(i, out.back());
    }
    return out;
}

}
