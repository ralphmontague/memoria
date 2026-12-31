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


// deem: runs a Datalog program (Soufflé's syntax, docs/sql-engine-design.md,
// 5.1) as `souffle` does:
//
//   deem program.dl [-F facts-dir] [-D output-dir | -D- | --expect dir] [--stats] [--fold rules]
//   deem program.dl [-F facts-dir] --circuit-check seed
//   deem [program.dl] --steps script | -  [--store file]
//   deem [program.dl] --mcp  [--store file]
//   deem program.dl --steps script | -  --typed  [--store file]
//
// --steps: a program with events, a state, actions (docs/datalog-events-design.md), step by step. The
// script's lines (`-`: from the standard input):
//   @TIME [facts]   the facts for the step, and the step; then steps till nothing waits. Prints the
//                   actions, each step's under its time
//   @@TIME [facts]  that step alone, to ask about what it did
//   ? relation      its rows; of one on demand those that the rules asked for
//   ? r(1, _)       those with these values; of a relation on demand they are derived for the question
//   ? why r(1, "a") the rule and the rows that a row of the last step is there by, and theirs
//   ? why not r(1, _)   how far each rule that could give such a row gets, and what it lacks
//   ? what if @TIME [facts, rules]   what steps with them would hand out, and the rows that would come and go; all stays as it is
//   - rules         rules or facts taken away
//   ! limits levels 100 work 5000    what a step may do from here on: levels of a recursion, rows put out; either, or none
//   ! suppose       what follows is a supposition, until `! drop` or `! keep`; `! differs [r]`: the rows that came and went since
//   ! history 100   so many steps are kept from here on; without a number: those that are kept
//   ! back [2]      to before the last step, or so many; `! forward [2]` makes them again
//   rules           and facts, declarations, phases: added
// A line that is refused prints why, and the script goes on. A step past a limit (100000 levels, 1000000000 rows if the script
// says nothing) prints what went on, and what it was given is taken back.
//
// --mcp: a machine with the program, if there is one, for a model: a server of the Model Context Protocol on the standard input and output
// (docs/datalog-why-design.md, 8). Its instructions and its tools say how to use it.
//
// --store: the machine is in this file (docs/datalog-state-design.md), made if it is not there, and goes on from where it was: rules, states, timers, what
// waits. Each line of a script, each call of a model is on the disk before the next. The program is that of a new machine. What is supposed is not kept, nor are
// limits and the history. A program for a machine that is there is not taken, which is said: its rules are changed by a script or a model.
//
// --typed: the program's rules are a type (docs/datalog-memory-design.md), as for many machines, and the machine is one of it: all is as without. With --store
// the file has what is the machine's own, and is refused with another program.
//
// --circuit-check: the program on the circuit of rules (docs/datalog-circuit-design.md), its rules
// and facts in steps, some taken back and given again, against the engine's relations. Prints
// "equal", or what the circuit does not have yet.
// --fold: rules that differ in constants run as one from so many on (DatalogOptions).
//
// .input relations are read from the facts directory, .output relations written
// into the output directory (-D-: to stdout). --expect compares every output
// relation with <dir>/<name>.csv as a set of lines (the Soufflé corpus' tests,
// tests/datalog), and .printsize relations with <dir>/<program>.out, Soufflé's standard
// output, when it is there. Errors go to stderr, exit code 1.

#include <memoria/circuit/machine.hpp>
#include <memoria/machine/stored_machine.hpp>
#include <memoria/deem/library.hpp>
#include <memoria/circuit/program.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/datalog.hpp>

#include <algorithm>
#include <charconv>
#include <set>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <string>

#include "mcp.hpp"
#include "tell.hpp"

using namespace memoria;
using namespace memoria::deem;

namespace {

sql::DatalogOptions options;   // --fold
sql::DatalogLibrary components = deem::library();   // --lib

// The relations a rule reads negated: such a relation is often the bound of a
// generator (`gen(x+1) :- gen(x), !lim(x).`), and without its facts the
// program does not end, in batch too. The check leaves their facts alone.
std::set<std::string> negated_relations(const ee::Program& p)
{
    std::set<std::string> negated;
    for (const auto& r: p.rules) {
        for (const auto& l: r.body) {
            if (l.kind == ee::LitKind::negation) negated.insert(l.atom.rel);
        }
    }
    return negated;
}

// The relations whose rules are all facts, but the negated ones.
std::set<std::string> fact_relations(const ee::Program& p)
{
    std::set<std::string> with_body, facts;
    for (const auto& r: p.rules) (r.body.empty() ? facts : with_body).insert(r.head.rel);
    const auto negated = negated_relations(p);
    std::set<std::string> out;
    for (const auto& f: facts) {
        if (!with_body.contains(f) && !negated.contains(f)) out.insert(f);
    }
    return out;
}

// `strip`: without the facts of fact_relations (the check gives them).
Expected<sql::DatalogEngine> make_engine(const std::string& text, const std::string& file, bool strip = false)
{
    LOGOS_TRY(auto program, sql::parse_datalog(text, file, nullptr, &components));
    if (strip) {
        const auto fr = fact_relations(program);
        std::erase_if(program.rules, [&](const ee::Rule& r) { return fr.contains(r.head.rel); });
    }
    LOGOS_TRY(auto analysed, ee::analyse(std::move(program)));
    return sql::DatalogEngine(std::move(analysed), options);
}

// The law of the incremental mode on a program (docs/sql-engine-design.md, 8.2,
// I5): a part of the facts in batch, the rest in steps with deletions of what
// is there and reinsertions of what was deleted; after each step every
// relation equals a batch run over the facts of the moment.
bool has_witness(const ee::ExprPtr& e);

bool body_has_witness(const std::vector<ee::Literal>& body)
{
    for (const auto& l: body) {
        if (l.kind == ee::LitKind::constraint) {
            if (has_witness(l.cond)) return true;
            continue;
        }
        for (const auto& x: l.atom.args) {
            if (has_witness(x)) return true;
        }
    }
    return false;
}

bool has_witness(const ee::ExprPtr& e)
{
    if (!e) return false;
    if (e->op == ee::ExprOp::aggregate && (!e->witnesses.empty() || body_has_witness(e->body))) return true;
    for (const auto& x: e->args) {
        if (has_witness(x)) return true;
    }
    return false;
}

int dbsp_check(const std::string& text, const std::string& file, const std::string& facts, uint64_t seed)
{
    if (text.find("ord(") != std::string::npos || text.find("autoinc(") != std::string::npos) {
        // ord numbers symbols in the order they come, autoinc counts: both
        // depend on the order of the facts, which the check changes.
        std::cout << "dbsp-check: skipped (ord or autoinc)\n";
        return 0;
    }
    if (text.find("choice-domain") != std::string::npos) {
        // A choice keeps the first tuple of a key that comes: not incremental.
        std::cout << "dbsp-check: skipped (choice-domain)\n";
        return 0;
    }
    auto all = make_engine(text, file);
    if (!all) { std::cerr << to_string(all.error()) << "\n"; return 1; }
    if (auto r = all->load_inputs(facts); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
    if (auto r = all->run(); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
    const auto fr = fact_relations(all->program());
    for (const auto& r: all->program().rules) {
        bool w = body_has_witness(r.body);
        for (const auto& x: r.head.args) w = w || has_witness(x);
        if (w) {
            // Of equal extrema the witness is the first met (Soufflé's choice
            // is its own): it depends on the order of the facts.
            std::cout << "dbsp-check: skipped (an aggregate's witness)\n";
            return 0;
        }
    }

    // A tuple with records goes from engine to engine as text: a record is a
    // reference into its engine's table (docs/sql-engine-design.md, 5.2.1, V7.2).
    struct Fact {
        std::string rel;
        std::vector<sql::Value> tuple;
        bool present{};
        std::vector<std::string> text;   // a tuple with records: its fields
    };
    auto has_records = [&](const std::string& rel) {
        const auto& p = all->program();
        const auto& attrs = p.rels[size_t(p.find_rel(rel))].attrs;
        return std::ranges::any_of(attrs, [](const ee::Attr& a) { return !a.record.empty(); });
    };
    auto fact = [&](std::string rel, std::vector<sql::Value> t, bool present) {
        Fact f{rel, std::move(t), present, {}};
        if (has_records(rel)) {
            for (size_t c = 0; c < f.tuple.size(); c++) f.text.push_back(all->field_text(rel, c, f.tuple[c]));
        }
        return f;
    };
    // The fact's values in an engine (a tuple with records parsed there).
    auto in = [&](sql::DatalogEngine& e, const Fact& f) -> Expected<std::vector<sql::Value>> {
        if (f.text.empty()) return f.tuple;
        std::vector<std::string_view> v(f.text.begin(), f.text.end());
        return e.parse_tuple(f.rel, v);
    };
    std::vector<Fact> pool;
    const auto negated = negated_relations(all->program());
    std::vector<Fact> fixed;
    for (const auto& rel: all->program().rels) {
        if (!rel.input && !fr.contains(rel.name)) continue;
        if (rel.input && negated.contains(rel.name)) {
            // Loaded once, not changed (as the negated facts above).
            for (auto& t: all->tuples(rel.name)) fixed.push_back(fact(rel.name, std::move(t), true));
            continue;
        }
        for (auto& t: all->tuples(rel.name)) pool.push_back(fact(rel.name, std::move(t), false));
    }
    uint64_t x = seed * 0x9E3779B97F4A7C15ull + 1;
    auto rnd = [&]() { x = x * 6364136223846793005ull + 1442695040888963407ull; return double(x >> 11) / double(1ull << 53); };

    auto inc = make_engine(text, file, true);
    if (!inc) { std::cerr << to_string(inc.error()) << "\n"; return 1; }
    auto add = [&](sql::DatalogEngine& e, const Fact& f) -> Expected<void> {
        LOGOS_TRY(auto t, in(e, f));
        return e.add_tuple(f.rel, t);
    };
    for (const auto& f: fixed) {
        if (auto r = add(*inc, f); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
    }
    std::vector<size_t> pending;
    for (size_t i = 0; i < pool.size(); i++) {
        if (rnd() < 0.6) {
            pool[i].present = true;
            if (auto r = add(*inc, pool[i]); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
        }
        else {
            pending.push_back(i);
        }
    }
    if (auto r = inc->run(); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }

    const int steps = 4;
    size_t next = 0;
    for (int st = 0; st < steps; st++) {
        std::vector<sql::DatalogChange> ch;
        const size_t upto = st + 1 == steps ? pending.size() : std::min(pending.size(), next + pending.size() / steps + 1);
        std::vector<bool> touched(pool.size(), false);
        for (; next < upto; next++) {
            Fact& f = pool[pending[next]];
            f.present = true;
            touched[pending[next]] = true;
            ch.push_back({f.rel, *in(*inc, f), 1});
        }
        for (size_t i = 0; i < pool.size(); i++) {
            if (touched[i]) continue;
            Fact& f = pool[i];
            const double r = rnd();
            if (f.present && r < 0.15) {
                f.present = false;
                ch.push_back({f.rel, *in(*inc, f), -1});
            }
            else if (!f.present && st > 0 && r < 0.3 && std::find(pending.begin() + long(next), pending.end(), i) == pending.end()) {
                f.present = true;   // a deleted fact again
                ch.push_back({f.rel, *in(*inc, f), 1});
            }
        }
        auto d = inc->step(ch);
        if (!d) { std::cerr << "step " << st << ": " << to_string(d.error()) << "\n"; return 1; }

        auto ref = make_engine(text, file, true);
        if (!ref) { std::cerr << to_string(ref.error()) << "\n"; return 1; }
        for (const auto& f: fixed) {
            if (auto r = add(*ref, f); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
        }
        for (const auto& f: pool) {
            if (f.present) {
                if (auto r = add(*ref, f); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
            }
        }
        if (auto r = ref->run(); !r) { std::cerr << to_string(r.error()) << "\n"; return 1; }
        for (const auto& rel: ref->program().rels) {
            // As text, in its order: the engines' records' references differ.
            auto want = ref->lines(rel.name);
            auto got = inc->lines(rel.name);
            std::ranges::sort(want);
            std::ranges::sort(got);
            if (want != got) {
                std::cerr << "dbsp-check: step " << st << ", relation " << rel.name << ": " << got.size()
                          << " tuples incrementally, " << want.size() << " in batch\n";
                std::vector<std::string> extra, missing;
                std::set_difference(got.begin(), got.end(), want.begin(), want.end(), std::back_inserter(extra));
                std::set_difference(want.begin(), want.end(), got.begin(), got.end(), std::back_inserter(missing));
                for (size_t i = 0; i < extra.size() && i < 5; i++) std::cerr << "  extra   " << extra[i] << "\n";
                for (size_t i = 0; i < missing.size() && i < 5; i++) std::cerr << "  missing " << missing[i] << "\n";
                return 1;
            }
        }
    }
    std::cout << "dbsp-check: " << pool.size() << " facts, " << steps << " steps equal\n";
    return 0;
}

// `at_once`: all in one step. For a program that has no end while a part of it is missing, as
// `n(x + 1) :- n(x), !last(x)` without the fact of last.
int circuit_check(const std::string& text, const std::string& file, const std::string& facts, uint64_t seed, bool at_once = false)
{
    auto fail = [](const Error& e) { std::cerr << to_string(e) << "\n"; return 1; };
    // A program that does not have a part yet is taken out by its first message.
    auto without = [&](const Error& e) {
        std::string s(e.message());
        for (size_t i = 0; (i = s.find("\n ", i)) != std::string::npos;) s[i] = ' ', s.erase(i + 1, 1);
        std::cout << "not taken: " << s << "\n";
        return 0;
    };
    const std::string name = std::filesystem::path(file).filename();
    auto reference = make_engine(text, file);
    if (!reference) return fail(reference.error());
    if (auto r = reference->load_inputs(facts); !r) return fail(r.error());
    auto read = sql::parse_datalog(text, name, nullptr, &components);
    if (!read) return fail(read.error());
    const ee::Program& p = *read;
    // The relations in another order than the program's: a rule is given by names.
    std::mt19937_64 rnd(seed);
    circuit::Options options;
    if (!at_once) options.rounds = 1'000;
    circuit::Program program(options);
    ee::Program types;
    types.file = name;
    types.records = p.records;
    types.adts = p.adts;
    types.types = p.types;
    if (auto r = program.declare(types); !r) return without(r.error());
    std::vector<size_t> order(p.rels.size());
    std::iota(order.begin(), order.end(), size_t{0});
    std::ranges::shuffle(order, rnd);
    std::vector<size_t> id(p.rels.size());
    for (size_t i = 0; i < order.size(); i++) {
        ee::Program one;
        one.file = name;
        one.rels.push_back(p.rels[order[i]]);
        if (auto r = program.declare(one); !r) return without(r.error());
        id[order[i]] = i;
    }
    circuit::Circuit& c = program.circuit();

    // The inputs, before the engine derives more.
    struct Change {
        const ee::Rule* rule{};
        size_t rel{};
        std::vector<circuit::Word> row;
    };
    std::vector<Change> changes;
    for (size_t r = 0; r < p.rels.size(); r++) {
        const auto& attrs = p.rels[r].attrs;
        const bool records = std::ranges::any_of(attrs, [](const ee::Attr& a) { return !a.record.empty(); });
        for (const auto& t: reference->tuples(p.rels[r].name)) {
            if (records) {
                std::cout << "not taken: records in the facts of " << p.rels[r].name << "\n";
                return 0;
            }
            Change ch{nullptr, r, {}};
            for (size_t i = 0; i < t.size(); i++) {
                ch.row.push_back(attrs[i].kind == ee::Kind::symbol ? c.symbols().intern(t[i].s)
                               : attrs[i].kind == ee::Kind::float_ ? flow::word_of_real(t[i].f)
                               : attrs[i].kind == ee::Kind::number ? flow::word_of_int(t[i].i) : circuit::Word(t[i].i));
            }
            changes.push_back(std::move(ch));
        }
    }
    const size_t inputs = changes.size();
    for (const auto& r: p.rules) changes.push_back({&r, 0, {}});
    auto change = [&](const Change& ch, int weight) -> Expected<void> {
        if (!ch.rule) return c.change(id[ch.rel], ch.row, weight);
        if (weight < 0) return program.remove(*ch.rule, name);
        LOGOS_TRY(const auto notes, program.add(*ch.rule, name));
        (void)notes;
        return {};
    };

    if (auto r = reference->run(); !r) return fail(r.error());

    // In: each in one of three steps; out: a part of those that are in; and in again.
    std::vector<int> there(changes.size());
    for (int step = 0; step < 5; step++) {
        for (size_t i = 0; i < changes.size(); i++) {
            const bool in = !there[i] && (at_once || step >= 2 || rnd() % 3 == 0), out = there[i] && !at_once && step < 4 && rnd() % 5 == 0;
            // Rules first of all, for what the circuit does not have to come up at once.
            const bool first = step == 0 && i >= inputs;
            if (first || in || out) {
                if (auto r = change(changes[i], out ? -1 : 1); !r) return without(r.error());
                there[i] = !out;
            }
        }
        if (auto r = c.step(); !r) {
            if (error_code(r.error()) == ErrorCode::REFUSED && !at_once) return circuit_check(text, file, facts, seed, true);
            return error_code(r.error()) == ErrorCode::UNSUPPORTED ? without(r.error()) : fail(r.error());
        }
    }
    int bad = 0;
    for (size_t r = 0; r < p.rels.size(); r++) {
        const auto& rel = p.rels[r];
        std::vector<std::string> want, got;
        for (const auto& t: reference->tuples(rel.name)) {
            std::string l;
            for (size_t i = 0; i < t.size(); i++) l += (i ? "\t" : "") + reference->field_text(rel.name, i, t[i]);
            want.push_back(std::move(l));
        }
        c.rows(id[r], [&](auto row) {
            std::string l;
            for (size_t i = 0; i < row.size(); i++) {
                l += (i ? "\t" : "") + circuit_text(c, p, rel.attrs[i].record, rel.attrs[i].kind, row[i]);
            }
            got.push_back(std::move(l));
        });
        std::ranges::sort(want);
        std::ranges::sort(got);
        if (want != got) {
            bad++;
            std::vector<std::string> extra, missing;
            std::ranges::set_difference(got, want, std::back_inserter(extra));
            std::ranges::set_difference(want, got, std::back_inserter(missing));
            std::cerr << rel.name << ": " << got.size() << " rows in the circuit, " << want.size() << " in the engine\n";
            for (size_t i = 0; i < extra.size() && i < 5; i++) std::cerr << "  extra   " << extra[i] << "\n";
            for (size_t i = 0; i < missing.size() && i < 5; i++) std::cerr << "  missing " << missing[i] << "\n";
        }
    }
    std::cout << (bad ? "differs\n" : at_once ? "equal, in one step\n" : "equal\n");
    return bad ? 1 : 0;
}

// `store`: nothing, or the machine's file.
int run_steps(const std::string& text, const std::string& file, std::istream& script, const std::string& script_name, const std::string& store,
              bool of_type)
{
    std::unique_ptr<machine::StoredMachine> stored;
    std::optional<circuit::Machine> own;
    const std::string source = std::filesystem::path(file).filename();
    deem::Typed of;
    if (of_type) {
        auto t = deem::typed(text, source, components);
        if (!t) {
            std::cout << "refused: " << t.error().message() << "\n";
            return 1;
        }
        of = std::move(*t);
    }
    if (store.empty()) {
        of.type ? own.emplace(of.type) : own.emplace();
    }
    else {
        auto s = machine::StoredMachine::open(store, {.reader = deem::reader(components)}, of.type);
        if (!s) {
            std::cerr << "deem: " << s.error().message() << "\n";
            return 1;
        }
        stored = std::move(*s);
        deem::tell_dropped_point(store, stored->dropped_point());
    }
    circuit::Machine& m = stored ? stored->machine() : *own;
    m.set_reader(deem::reader(components));
    const auto kept = [&] {
        const auto st = stored ? stored->commit() : Expected<void>{};
        if (!st) std::cerr << "deem: what was done is not in " << store << ": " << st.error().message() << "\n";
        return bool(st);
    };
    Teller teller(m);
    m.set_limits({.levels = 100'000, .work = 1'000'000'000});
    bool failed = false;
    const auto refused = [&](const Error& e) {
        std::cout << "refused: " << e.message() << "\n";
        failed = true;
    };
    const auto take = [&](const ee::Program& p, int weight, std::vector<circuit::Note> said) {
        for (const auto& r: p.rules) {
            const std::string& where = p.file_of(r.loc);
            if (weight < 0) {
                if (auto gone = m.remove(r, where); !gone) refused(gone.error());
                continue;
            }
            auto notes = m.add(r, where);
            if (!notes) refused(notes.error());
            else said.insert(said.end(), notes->begin(), notes->end());
        }
        std::set<std::string_view> told;                    // of the alternatives of a rule the same is said
        for (const auto& n: said) {
            if (m.holds(n) && told.insert(n.text).second) std::cout << "note: " << n.text << "\n";       // the rules after may have made it untrue
        }
    };
    const auto change = [&](const std::string& what, const std::string& where, int weight) {
        auto p = sql::parse_datalog(what, where, &m.declared(), &components);
        if (!p) return refused(p.error());
        if (weight > 0) {
            if (auto r = m.declare(*p); !r) return refused(r.error());
        }
        take(*p, weight, {});
    };
    const auto say = [](std::vector<std::string> lines) {
        std::ranges::sort(lines);
        for (const auto& l: lines) std::cout << "  " << l << "\n";
    };
    // Then those that may be so, `?` before each.
    const auto possible = [&](size_t rel, const std::vector<std::optional<circuit::Word>>* cells) {
        std::vector<std::string> rows;
        m.gap(rel, [&](auto row) {
            if (!cells || std::ranges::equal(*cells, row, [](const auto& c, circuit::Word w) { return !c || *c == w; })) rows.push_back("? " + teller.row(rel, row));
        });
        say(std::move(rows));
    };
    size_t number = 0;
    // `? r(1, _)`: the rows, derived for this if the relation is on demand.
    const auto ask = [&](const std::string& what, const std::string& where) {
        const auto p = sql::parse_datalog(what, where, &m.declared(), &components);
        if (!p) return refused(p.error());
        if (p->rules.size() != 1 || !p->rules[0].body.empty()) {
            std::cout << "refused: " << where << ":" << number << ": ? asks for a relation's rows: ? r, or ? r(1, _)\n";
            return;
        }
        const auto of = m.cells_of(p->rules[0], where);
        if (!of) return refused(of.error());
        std::vector<std::string> rows;
        if (auto r = m.ask(of->first, of->second, [&](auto row) {
                if (!m.both_ways(of->first, row)) rows.push_back(teller.row(of->first, row));
            }); !r) {
            refused(r.error());
            if (m.diagnosis()) std::cout << teller.diagnosis(*m.diagnosis());
            return;
        }
        std::cout << what.substr(what.find_first_not_of(" \n"), what.size() - 1 - what.find_first_not_of(" \n")) << "\n";
        say(std::move(rows));
        possible(of->first, &of->second);
    };
    // `? why r(1, "a")`, `? why not r(1, _)`: the tree, a line a node.
    const auto why = [&](const std::string& what, const std::string& where, bool is_not) {
        using circuit::Reason;
        const auto p = sql::parse_datalog(what, where, &m.declared(), &components);
        if (!p) return refused(p.error());
        if (p->rules.size() != 1 || !p->rules[0].body.empty()) {
            std::cout << "refused: " << where << ":" << number << ": ? why asks for one row: ? why r(1, \"a\")\n";
            return;
        }
        const auto of = m.cells_of(p->rules[0], where);
        if (!of) return refused(of.error());
        std::vector<circuit::Word> row;
        for (const auto& c: of->second) {
            if (c) row.push_back(*c);
        }
        if (!is_not && row.size() != of->second.size()) {
            std::cout << "refused: " << where << ":" << number << ": ? why asks for a whole row; `_` may stand in ? why not\n";
            return;
        }
        const auto e = is_not ? m.why_not(of->first, of->second) : m.why(of->first, row);
        if (!e) return refused(e.error());
        std::cout << (is_not ? "why not\n" : "why\n");
        bool cut = false;
        std::cout << teller.tree(*e, 1, 1000, &cut);
        if (cut) std::cout << "  and more, that is not told here: ask about a row of it\n";
    };
    const auto actions = [&](const std::string& under) {
        std::vector<std::string> lines;
        m.actions([&](size_t rel, auto row) { lines.push_back(teller.row(rel, row)); });
        std::cout << "@" << *m.time() << under << "\n";
        say(std::move(lines));
    };
    // Steps at a time till nothing waits, or one; false: the machine is of no use any more.
    const auto steps_at = [&](int64_t time, bool one) {
        constexpr int CHAIN = 1000;
        int steps = 0;
        do {
            if (steps == CHAIN) {
                std::cout << "  after " << CHAIN << " steps something still waits\n";
                break;
            }
            if (auto r = m.step(time); !r) {
                refused(r.error());
                if (m.diagnosis()) std::cout << teller.diagnosis(*m.diagnosis());
                return bool(m.take_back());                 // it has said why
            }
            std::vector<std::string> lines;
            m.actions([&](size_t rel, auto row) { lines.push_back(teller.row(rel, row)); });
            if (steps == 0 || !lines.empty()) std::cout << "@" << time << (steps ? " +" + std::to_string(steps) : "") << "\n";
            say(std::move(lines));
            steps++;
        } while (!one && m.waiting());
        return true;
    };
    const auto differs = [&](const std::string& name) {
        std::optional<size_t> only;
        if (!name.empty()) {
            const int rel = m.declared().find_rel(name);
            if (rel < 0) {
                std::cout << "refused: " << script_name << ":" << number << ": relation '" << name << "' is not declared\n";
                return;
            }
            only = size_t(rel);
        }
        std::vector<std::string> came, went;
        if (auto r = m.differs(only, [&](size_t rel, auto row, bool there) { (there ? came : went).push_back(teller.row(rel, row)); }); !r) {
            return refused(r.error());
        }
        std::cout << "differs\n";
        for (auto* of: {&went, &came}) {
            for (auto& l: *of) l = (of == &went ? "- " : "+ ") + l;
            say(std::move(*of));
        }
    };
    // `! word [n]`; false: it is none of these.
    const auto command = [&](const std::string& word, std::istringstream& words) {
        const bool numbered = word == "history" || word == "back" || word == "forward";
        if (!numbered && word != "suppose" && word != "drop" && word != "keep" && word != "differs") return false;
        std::string next, more;
        words >> next >> more;
        uint64_t n = 1;
        const bool good = next.empty() || word == "differs"
                          || (numbered && std::from_chars(next.data(), next.data() + next.size(), n).ptr == next.data() + next.size() && (n || word == "history"));
        if (!good || !more.empty()) {
            std::cout << "refused: " << script_name << ":" << number << ": ! " << word << (word == "differs" ? " [relation]" : numbered ? " [N]" : "") << "\n";
            return true;
        }
        if (word == "differs") differs(next);
        else if (word == "history" && !next.empty()) m.set_history(n);
        else if (word == "history") {
            std::cout << "history\n";
            for (const auto& s: m.history()) std::cout << "  @" << s.time << ", " << s.given << " given\n";
            if (m.ahead()) std::cout << "  and " << m.ahead() << " to make again\n";
        }
        else if (word == "back") {
            for (; n; n--) {
                if (auto r = m.back(); !r) {
                    refused(r.error());
                    break;
                }
            }
            std::cout << (m.time() ? "back at @" + std::to_string(*m.time()) : "back before the first step") << "\n";
        }
        else if (word == "forward") {
            for (; n; n--) {
                if (auto r = m.forward(); !r) {
                    refused(r.error());
                    if (m.diagnosis()) std::cout << teller.diagnosis(*m.diagnosis());
                    break;
                }
                actions(" again");
            }
        }
        else if (auto r = word == "suppose" ? m.suppose() : word == "drop" ? m.drop() : m.keep(); !r) refused(r.error());
        return true;
    };
    // The time after `@`, and where it ends.
    const auto time_at = [&](std::string_view l) -> std::optional<std::pair<int64_t, size_t>> {
        int64_t time = 0;
        const auto end = std::from_chars(l.data(), l.data() + l.size(), time);
        if (end.ec != std::errc{}) {
            std::cout << "refused: " << script_name << ":" << number << ": a step has a time: @TIME [facts]\n";
            return {};
        }
        return std::pair{time, size_t(end.ptr - l.data())};
    };
    if (!stored || stored->is_new()) of.type ? take(of.facts, 1, std::move(of.notes)) : change(text, source, 1);
    else if (!file.empty() && !of.type) std::cerr << "deem: " << store << " has its machine, and " << file << " is not taken\n";
    if (failed) return 1;
    for (std::string line; kept() && std::getline(script, line);) {
        number++;
        const size_t from = line.find_first_not_of(" \t\r");
        if (from == std::string::npos || line.compare(from, 2, "//") == 0) continue;
        const std::string_view l = std::string_view(line).substr(from);
        // What is read keeps its line and column in the script.
        const auto rest = [&](size_t skip) { return std::string(number - 1, '\n') + std::string(from + skip, ' ') + std::string(l.substr(skip)); };
        if (l[0] == '?') {
            const size_t a = l.find_first_not_of(" \t", 1), b = l.find_last_not_of(" \t\r");
            const std::string name(a == std::string_view::npos ? std::string_view{} : l.substr(a, b + 1 - a));
            if (name.starts_with("why ")) {
                const bool is_not = name.starts_with("why not ");
                why(rest(a + (is_not ? 8 : 4)) + ".", script_name, is_not);
                continue;
            }
            if (name.starts_with("what if ")) {
                const size_t from_at = l.find('@', a);
                if (from_at != l.find_first_not_of(" \t", a + 8)) {
                    std::cout << "refused: " << script_name << ":" << number << ": ? what if @TIME [facts, rules]\n";
                    continue;
                }
                const auto t = time_at(l.substr(from_at + 1));
                if (!t) continue;
                if (auto r = m.suppose(); !r) {
                    refused(r.error());
                    continue;
                }
                std::cout << "what if\n";
                failed = false;
                change(rest(from_at + 1 + t->second), script_name, 1);
                if (!failed) {
                    if (!steps_at(t->first, false)) return 1;
                    if (!failed) differs("");
                }
                if (auto r = m.drop(); !r) {
                    refused(r.error());
                    return 1;
                }
                continue;
            }
            if (name.contains('(')) {
                ask(rest(a) + ".", script_name);
                continue;
            }
            const int rel = m.declared().find_rel(name);
            if (rel < 0) {
                std::cout << "refused: " << script_name << ":" << number << ": relation '" << name << "' is not declared\n";
                continue;
            }
            std::cout << name << "\n";
            std::vector<std::string> rows;
            m.rows(size_t(rel), [&](auto row) {
                if (!m.both_ways(size_t(rel), row)) rows.push_back(teller.row(size_t(rel), row));
            });
            say(std::move(rows));
            possible(size_t(rel), nullptr);
        }
        else if (l[0] == '-' && l.size() > 1 && std::isspace(uint8_t(l[1]))) {
            change(rest(1), script_name, -1);
        }
        else if (l[0] == '!' && l.size() > 1 && !std::isspace(uint8_t(l[1]))) {
            change(rest(0), script_name, 1);            // `!r(..).`, a fact
        }
        else if (l[0] == '!') {
            std::istringstream words{std::string(l.substr(1))};
            std::string word;
            circuit::Limits limits;
            bool good = bool(words >> word);
            if (good && command(word, words)) continue;
            const bool known = word == "limits";
            good = good && known;
            while (good && words >> word) {
                uint64_t n = 0;
                good = (word == "levels" || word == "work") && bool(words >> n);
                if (good) (word == "levels" ? limits.levels : limits.work) = n;
            }
            if (!good) {
                std::cout << "refused: " << script_name << ":" << number
                          << (known ? ": ! limits [levels N] [work N]" : ": ! limits, suppose, drop, keep, differs, history, back or forward") << "\n";
                continue;
            }
            m.set_limits(limits);
        }
        else if (l[0] == '@') {
            // `@@TIME`: one step, whatever waits after it.
            const size_t at = l.starts_with("@@") ? 2 : 1;
            const auto t = time_at(l.substr(at));
            if (!t) continue;
            if (l.find_first_not_of(" \t\r", at + t->second) != std::string_view::npos) change(rest(at + t->second), script_name, 1);
            if (!steps_at(t->first, at == 2)) return 1;
        }
        else {
            change(rest(0), script_name, 1);
        }
    }
    return script.eof() ? 0 : 1;
}

}

int main(int argc, char** argv)
{
    constexpr auto usage = "usage: deem program.dl [-F facts-dir] [-D output-dir | -D-] [--stats] [--expect dir] [--dbsp-check seed] [--fold rules]\n"
                           "       deem [program.dl] --steps script | --mcp  [--store file]\n"
                           "       deem program.dl --steps script --typed  [--store file]\n"
                           "       deem --library [text]\n"
                           "  --lib DIR: texts of components, DIR/NAME.dl for `.use NAME`, before those that are built in\n";
    std::optional<std::string> library;
    std::string file, facts = ".", out = ".", expect, steps, store;
    bool stats = false, mcp = false, typed = false;
    int64_t dbsp_seed = -1, circuit_seed = -1;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-F" && i + 1 < argc) facts = argv[++i];
        else if (a.rfind("-F", 0) == 0 && a.size() > 2) facts = a.substr(2);
        else if (a == "-D" && i + 1 < argc) out = argv[++i];
        else if (a.rfind("-D", 0) == 0 && a.size() > 2) out = a.substr(2);
        else if (a == "--lib" && i + 1 < argc) {
            if (!std::filesystem::is_directory(argv[++i])) {
                std::cerr << "deem: --lib " << argv[i] << ": no such directory\n";
                return 2;
            }
            components = deem::library(argv[i]);
        }
        else if (a == "--library") library = i + 1 < argc && argv[i + 1][0] != '-' ? argv[++i] : "";
        else if (a == "--stats") stats = true;
        else if (a == "--mcp") mcp = true;
        else if (a == "--typed") typed = true;
        else if (a == "--steps" && i + 1 < argc) steps = argv[++i];
        else if (a == "--store" && i + 1 < argc) store = argv[++i];
        else if (a == "--expect" && i + 1 < argc) expect = argv[++i];
        else if (a == "--fold" && i + 1 < argc) options.fold_from = std::stoull(argv[++i]);
        else if (a == "--dbsp-check" && i + 1 < argc) dbsp_seed = std::stoll(argv[++i]);
        else if (a == "--circuit-check" && i + 1 < argc) circuit_seed = std::stoll(argv[++i]);
        else if (!a.empty() && a[0] != '-') file = a;
        else {
            std::cerr << usage;
            return 2;
        }
    }
    if (library && library->empty()) {
        for (const auto& name: components.names) std::cout << name << ": " << deem::about(components.text(name).value_or("")) << "\n";
        return 0;
    }
    if (library) {
        const auto text = components.text(*library);
        if (!text) std::cerr << "deem: " << components.lacks(*library) << "\n";
        std::cout << text.value_or("");
        return text ? 0 : 1;
    }
    if (!store.empty() && !mcp && steps.empty()) {
        std::cerr << "deem: --store is for a machine: --steps or --mcp\n";
        return 2;
    }
    if (typed && (steps.empty() || file.empty())) {
        std::cerr << "deem: --typed is for --steps, with a program\n";
        return 2;
    }
    if (mcp && file.empty()) return run_mcp("", "", store, components);
    if (file.empty() && (steps.empty() || store.empty())) {
        std::cerr << usage;
        return 2;
    }
    std::stringstream ss;
    if (!file.empty()) {
        std::ifstream in(file);
        if (!in) {
            std::cerr << "deem: cannot read " << file << "\n";
            return 1;
        }
        ss << in.rdbuf();
    }
    const std::string text = ss.str();
    if (mcp) return run_mcp(text, std::filesystem::path(file).filename(), store, components);
    if (steps == "-") {
        return run_steps(text, file, std::cin, "-", store, typed);
    }
    if (!steps.empty()) {
        std::ifstream script(steps);
        if (!script) {
            std::cerr << "deem: cannot read " << steps << "\n";
            return 1;
        }
        return run_steps(text, file, script, std::filesystem::path(steps).filename(), store, typed);
    }
    if (circuit_seed >= 0) {
        return circuit_check(text, file, facts, uint64_t(circuit_seed));
    }
    if (dbsp_seed >= 0) {
        return dbsp_check(text, file, facts, uint64_t(dbsp_seed));
    }

    auto program = sql::parse_datalog(text, file, nullptr, &components);
    if (!program) {
        std::cerr << to_string(program.error()) << "\n";
        return 1;
    }
    auto analysed = ee::analyse(std::move(*program));
    if (!analysed) {
        std::cerr << to_string(analysed.error()) << "\n";
        return 1;
    }
    sql::DatalogEngine interp(std::move(*analysed), options);
    if (auto r = interp.load_inputs(facts); !r) {
        std::cerr << to_string(r.error()) << "\n";
        return 1;
    }
    if (auto r = interp.run(); !r) {
        std::cerr << to_string(r.error()) << "\n";
        return 1;
    }
    if (!expect.empty()) {
        int bad = 0;
        // .printsize's lines against Soufflé's standard output (`<program>.out`), when it is there.
        if (std::ifstream f(std::filesystem::path(expect) / (std::filesystem::path(file).stem().string() + ".out")); f) {
            std::set<std::string> printed;
            for (std::string l; std::getline(f, l);) printed.insert(l);
            for (const auto& rel: interp.program().rels) {
                if (!rel.printsize) continue;
                const std::string l = rel.name + "\t" + std::to_string(interp.size(rel.name));
                if (!printed.contains(l)) {
                    std::cerr << "printsize: '" << l << "' is not in the expected output\n";
                    bad++;
                }
            }
        }
        for (const auto& rel: interp.program().rels) {
            if (!rel.output) {
                continue;
            }
            auto it = rel.output_params.find("filename");
            const std::string name = it == rel.output_params.end() ? rel.name + ".csv" : it->second;
            std::ifstream f(std::filesystem::path(expect) / name);
            if (!f) {
                std::cerr << name << ": no expected file\n";
                bad++;
                continue;
            }
            // Every line, an empty one too: a tuple whose text is empty
            // (M-R20, M-R13's open item: empty lines were dropped on both
            // sides, and such a tuple missing or extra was not seen).
            std::vector<std::string> want;
            for (std::string l; std::getline(f, l);) {
                want.push_back(l);
            }
            auto d = rel.output_params.find("delimiter");
            // A symbol may hold a line break: the lines are the text's, as in the file.
            std::vector<std::string> got;
            for (const auto& t: interp.lines(rel.name, d == rel.output_params.end() ? "\t" : d->second)) {
                size_t from = 0;
                for (size_t pos; (pos = t.find('\n', from)) != std::string::npos; from = pos + 1) {
                    got.push_back(t.substr(from, pos - from));
                }
                got.push_back(t.substr(from));
            }
            std::sort(want.begin(), want.end());
            std::sort(got.begin(), got.end());
            if (got != want) {
                bad++;
                std::vector<std::string> miss, extra;
                std::set_difference(want.begin(), want.end(), got.begin(), got.end(), std::back_inserter(miss));
                std::set_difference(got.begin(), got.end(), want.begin(), want.end(), std::back_inserter(extra));
                std::cerr << name << ": " << miss.size() << " missing, " << extra.size() << " extra\n";
                for (size_t i = 0; i < std::min<size_t>(miss.size(), 5); i++) std::cerr << "  - " << miss[i] << "\n";
                for (size_t i = 0; i < std::min<size_t>(extra.size(), 5); i++) std::cerr << "  + " << extra[i] << "\n";
            }
        }
        return bad ? 1 : 0;
    }
    if (out == "-") {
        // As write_outputs: .printsize's count, then .output's rows.
        for (const auto& rel: interp.program().rels) {
            if (rel.printsize) std::cout << rel.name << "\t" << interp.size(rel.name) << "\n";
            if (rel.output) {
                std::cout << "---------------\n" << rel.name << "\n===============\n";
                for (const auto& l: interp.lines(rel.name)) {
                    std::cout << l << "\n";
                }
                std::cout << "===============\n";
            }
        }
    }
    else if (auto r = interp.write_outputs(out, std::cout); !r) {
        std::cerr << to_string(r.error()) << "\n";
        return 1;
    }
    if (stats) {
        std::cerr << "iterations " << interp.stats().iterations << ", derived " << interp.stats().derived
                  << ", compiled " << interp.stats().compiled << ", rules folded " << interp.stats().folded
                  << " into " << interp.stats().shapes << "\n";
    }
    return 0;
}
