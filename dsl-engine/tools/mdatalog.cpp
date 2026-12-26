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


// mdatalog: runs a Datalog program (Soufflé's syntax, docs/sql-engine-design.md,
// 5.1) as `souffle` does:
//
//   mdatalog program.dl [-F facts-dir] [-D output-dir | -D- | --expect dir] [--stats] [--fold rules]
//   mdatalog program.dl [-F facts-dir] --circuit-check seed
//   mdatalog program.dl --steps script | -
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
//   - rules         rules or facts taken away
//   ! limits levels 100 work 5000    what a step may do from here on: levels of a recursion, rows put out; either, or none
//   rules           and facts, declarations, phases: added
// A line that is refused prints why, and the script goes on. A step past a limit (100000 levels, 1000000000 rows if the script
// says nothing) prints what went on, and what it was given is taken back.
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
#include <memoria/circuit/program.hpp>
#include <memoria/sql/datalog_engine.hpp>
#include <memoria/sql/datalog.hpp>

#include <algorithm>
#include <set>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <string>

using namespace memoria;

namespace {

sql::DatalogOptions options;   // --fold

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
    LOGOS_TRY(auto program, sql::parse_datalog(text, file));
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

// A circuit's value as text, as DatalogEngine::field_text has it: a record by its type.
template<class Circuit>
std::string circuit_text(Circuit& c, const ee::Program& p, const std::string& type, ee::Kind kind, circuit::Word w, bool nested = false)
{
    auto fields = [&](const std::string& record, size_t from) {
        const auto& fs = p.records.at(record);
        std::string s;
        for (size_t i = from; i < fs.size(); i++) {
            const auto f = c.records().field(w, i);
            s += (i > from ? ", " : "") + (f ? circuit_text(c, p, fs[i].record, f->kind, f->word, true) : "?");
        }
        return s;
    };
    const int64_t n = flow::int_of_word(w);
    if (const auto a = p.adts.find(type); a != p.adts.end()) {
        if (p.is_enum(type)) return "$" + a->second.at(size_t(n));
        const auto tag = c.records().field(w, 0);
        const std::string b = "$" + a->second.at(size_t(flow::int_of_word(tag->word)));
        return p.records.at(b).size() == 1 ? b : b + "(" + fields(b, 1) + ")";
    }
    if (p.records.contains(type)) return n == 0 ? "nil" : "[" + fields(type, 0) + "]";
    switch (kind) {
        case ee::Kind::number: return std::to_string(n);
        case ee::Kind::float_: {
            char s[64];
            std::snprintf(s, sizeof(s), "%.17g", flow::real_of_word(w));
            return s;
        }
        case ee::Kind::symbol: {
            const auto t = c.symbols().text(w);
            if (!nested) return std::string(t);
            std::string s = "\"";
            for (const char ch: t) {
                if (ch == '"' || ch == '\\') s += '\\';
                s += ch;
            }
            return s + '"';
        }
        default: return std::to_string(w);
    }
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
    auto read = sql::parse_datalog(text, name);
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

int run_steps(const std::string& text, const std::string& file, std::istream& script, const std::string& script_name)
{
    circuit::Machine m;
    m.set_limits({.levels = 100'000, .work = 1'000'000'000});
    bool failed = false;
    const auto refused = [&](const Error& e) {
        std::cout << "refused: " << e.message() << "\n";
        failed = true;
    };
    const auto change = [&](const std::string& what, const std::string& where, int weight) {
        auto p = sql::parse_datalog(what, where);
        if (!p) return refused(p.error());
        if (weight > 0) {
            if (auto r = m.declare(*p); !r) return refused(r.error());
        }
        for (const auto& r: p->rules) {
            if (weight < 0) {
                if (auto gone = m.remove(r, where); !gone) refused(gone.error());
                continue;
            }
            auto notes = m.add(r, where);
            if (!notes) refused(notes.error());
            else for (const auto& n: *notes) std::cout << "note: " << n.text << "\n";
        }
    };
    const auto print = [&](size_t rel, std::span<const circuit::Word> row) {
        const auto& d = m.declared().rels[rel];
        std::string s = d.name + "(";
        for (size_t i = 0; i < row.size(); i++) {
            s += (i ? ", " : "") + circuit_text(m, m.declared(), d.attrs[i].record, d.attrs[i].kind, row[i], true);
        }
        return s + ")";
    };
    const auto say = [](std::vector<std::string> lines) {
        std::ranges::sort(lines);
        for (const auto& l: lines) std::cout << "  " << l << "\n";
    };
    size_t number = 0;
    // What `why` and `why not` found, a line a node, down to a depth.
    const auto tree = [&](const circuit::Explanation& e, size_t depth, size_t to_depth) {
        using circuit::Reason;
        const auto cells = [&](const Reason& r, size_t from, size_t to) {
            std::string s;
            for (size_t i = from; i < to; i++) {
                const auto* a = r.relation ? &m.declared().rels[*r.relation].attrs[i] : nullptr;
                std::string open = "_";
                for (const auto& [x, y]: r.equal) {
                    if (x == i || y == i) open = "_" + std::to_string(x);      // equal ones have one name
                }
                s += (i > from ? ", " : "") + (r.cells[i] ? circuit_text(m, m.declared(), a ? a->record : "", a ? a->kind : r.kinds[i], *r.cells[i], true) : open);
            }
            return s;
        };
        std::vector<std::vector<size_t>> kids(e.nodes.size());
        for (size_t i = 1; i < e.nodes.size(); i++) kids[e.nodes[i].parent].push_back(i);
        std::vector<bool> told(e.nodes.size());
        const auto tell = [&](auto& self, size_t i, size_t depth) -> void {
            // A row met more than once is told in full where the text has it first.
            const char change = e.nodes[i].change;
            if (e.nodes[i].kind == Reason::again) i = e.nodes[i].same;
            const Reason& r = e.nodes[i];
            const bool above = told[i] && r.kind == Reason::derived;
            told[i] = true;
            std::string s;
            if (r.relation) s = (change ? std::string(1, change) : "") + m.declared().rels[*r.relation].name + "(" + cells(r, 0, r.cells.size()) + ")";
            if (!r.what.empty() && !r.kinds.empty() && r.kind != Reason::fails) {
                const size_t group = r.cells.size() - 1 - r.witnesses;
                s = r.what + " = " + cells(r, group, r.cells.size()) + (group ? " for " + cells(r, 0, group) : "");
            }
            switch (r.kind) {
                case Reason::given: s += change == '-' ? "" : "  given"; break;
                case Reason::derived: s += above ? "  as above" : "  by " + m.rule(r.rule)->place; break;
                case Reason::again: break;
                case Reason::absent: s = "no " + s; break;
                case Reason::aggregate: s += r.more ? ", of more than these:" : ""; break;
                case Reason::member: s = "of " + (r.cells.empty() ? "a match" : cells(r, 0, r.cells.size())); break;
                case Reason::deeper: s += "  not looked at further"; break;
                case Reason::missing: {
                    s = "no " + s;
                    if (r.what == "no rules") s += "  no rule gives one";
                    if (r.what == "unfinished") s += "  its recursion has not ended yet";
                    if (e.unfit) s += "  rules with other heads: " + std::to_string(e.unfit);
                    if (r.more) s += "  more rules than these";
                    break;
                }
                case Reason::nearly: s = "by " + m.rule(r.rule)->place + (r.more ? "  lacks more than one condition, the first:" : "  lacks one condition:"); break;
                case Reason::holds: break;
                case Reason::lacks: s = "MISSING  " + (r.relation ? s : "that " + s); break;
                case Reason::against: s = "IN THE WAY  " + s; break;
                case Reason::fails: {
                    const auto at = [&](size_t c) { return cells(r, c, c + 1); };
                    s = "FALSE  " + (r.what == "=" && r.cells.size() == 2 ? at(0) + " = " + at(1)
                                     : r.cells.size() == 2 && !std::isalpha(uint8_t(r.what[0])) ? at(0) + " " + r.what + " " + at(1)
                                     : r.what + "(" + cells(r, 0, r.cells.size()) + ")");
                    break;
                }
                case Reason::near: s = "there is " + s; break;
            }
            std::cout << std::string(2 * depth, ' ') << s << "\n";
            if (above || depth == to_depth) return;
            for (const size_t k: kids[i]) self(self, k, depth + 1);
        };
        tell(tell, 0, depth);
    };
    // Why a step was refused.
    const auto diagnose = [&](const circuit::Diagnosis& d) {
        const auto& rels = m.declared().rels;
        const auto rows = [](uint64_t n) { return std::to_string(n) + (n == 1 ? " row" : " rows"); };
        for (const auto& g: d.relations) {
            const std::string is = (g.change ? std::string(1, g.change) : "") + rels[g.relation].name;
            if (g.before == g.rows) std::cout << "  it was at " << is << ", of " << rows(g.rows) << "\n";
            else std::cout << "  " << is << " had " << rows(g.before) << ", and " << g.rows << " when it was stopped\n";
        }
        if (d.level) std::cout << "  the recursion was at level " << *d.level << "\n";
        for (const auto& g: d.grows) {
            const auto& a = rels[g.relation].attrs[g.column];
            std::cout << "  " << rels[g.relation].name << "." << a.name << (a.kind == ee::Kind::symbol ? " gets longer" : g.less ? " gets less" : " gets greater")
                      << " with each level\n";
        }
        if (d.level && d.grows.empty() && !d.way.nodes.empty()) std::cout << "  no value grows on the way: it may end, with more rows\n";
        for (const uint64_t r: d.rules) {
            const auto told = m.rule(r);
            std::cout << "  by " << told->place << "  " << told->text << "\n";
        }
        if (!d.way.nodes.empty()) {
            std::cout << "  one of its last rows:\n";
            tree(d.way, 2, 5);
        }
    };
    // `? r(1, _)`: the rows, derived for this if the relation is on demand.
    const auto ask = [&](const std::string& what, const std::string& where) {
        const auto p = sql::parse_datalog(what, where);
        if (!p) return refused(p.error());
        if (p->rules.size() != 1 || !p->rules[0].body.empty()) {
            std::cout << "refused: " << where << ":" << number << ": ? asks for a relation's rows: ? r, or ? r(1, _)\n";
            return;
        }
        const auto of = m.cells_of(p->rules[0], where);
        if (!of) return refused(of.error());
        std::vector<std::string> rows;
        if (auto r = m.ask(of->first, of->second, [&](auto row) { rows.push_back(print(of->first, row)); }); !r) {
            refused(r.error());
            if (m.diagnosis()) diagnose(*m.diagnosis());
            return;
        }
        std::cout << what.substr(what.find_first_not_of(" \n"), what.size() - 1 - what.find_first_not_of(" \n")) << "\n";
        say(std::move(rows));
    };
    // `? why r(1, "a")`, `? why not r(1, _)`: the tree, a line a node.
    const auto why = [&](const std::string& what, const std::string& where, bool is_not) {
        using circuit::Reason;
        const auto p = sql::parse_datalog(what, where);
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
        tree(*e, 1, 1000);
    };
    change(text, std::filesystem::path(file).filename(), 1);
    if (failed) return 1;
    for (std::string line; std::getline(script, line);) {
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
            m.rows(size_t(rel), [&](auto row) { rows.push_back(print(size_t(rel), row)); });
            say(std::move(rows));
        }
        else if (l[0] == '-' && l.size() > 1 && std::isspace(uint8_t(l[1]))) {
            change(rest(1), script_name, -1);
        }
        else if (l[0] == '!') {
            std::istringstream words{std::string(l.substr(1))};
            std::string word;
            circuit::Limits limits;
            bool good = words >> word && word == "limits";
            while (good && words >> word) {
                uint64_t n = 0;
                good = (word == "levels" || word == "work") && bool(words >> n);
                if (good) (word == "levels" ? limits.levels : limits.work) = n;
            }
            if (!good) {
                std::cout << "refused: " << script_name << ":" << number << ": ! limits [levels N] [work N]\n";
                continue;
            }
            m.set_limits(limits);
        }
        else if (l[0] == '@') {
            // `@@TIME`: one step, whatever waits after it.
            const size_t at = l.starts_with("@@") ? 2 : 1;
            size_t digits = 0;
            int64_t time = 0;
            try {
                time = std::stoll(std::string(l.substr(at)), &digits);
            }
            catch (const std::exception&) {
                std::cout << "refused: " << script_name << ":" << number << ": a step has a time: @TIME [facts]\n";
                continue;
            }
            if (l.find_first_not_of(" \t\r", at + digits) != std::string_view::npos) change(rest(at + digits), script_name, 1);
            constexpr int CHAIN = 1000;
            int steps = 0;
            do {
                if (steps == CHAIN) {
                    std::cout << "  after " << CHAIN << " steps something still waits\n";
                    break;
                }
                if (auto r = m.step(time); !r) {
                    refused(r.error());
                    if (m.diagnosis()) diagnose(*m.diagnosis());
                    if (auto back = m.take_back(); !back) return 1;     // it has said why
                    break;
                }
                std::vector<std::string> lines;
                m.actions([&](size_t rel, auto row) { lines.push_back(print(rel, row)); });
                if (steps == 0 || !lines.empty()) std::cout << "@" << time << (steps ? " +" + std::to_string(steps) : "") << "\n";
                say(std::move(lines));
                steps++;
            } while (at == 1 && m.waiting());
        }
        else {
            change(rest(0), script_name, 1);
        }
    }
    return 0;
}

}

int main(int argc, char** argv)
{
    std::string file, facts = ".", out = ".", expect, steps;
    bool stats = false;
    int64_t dbsp_seed = -1, circuit_seed = -1;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-F" && i + 1 < argc) facts = argv[++i];
        else if (a.rfind("-F", 0) == 0 && a.size() > 2) facts = a.substr(2);
        else if (a == "-D" && i + 1 < argc) out = argv[++i];
        else if (a.rfind("-D", 0) == 0 && a.size() > 2) out = a.substr(2);
        else if (a == "--stats") stats = true;
        else if (a == "--steps" && i + 1 < argc) steps = argv[++i];
        else if (a == "--expect" && i + 1 < argc) expect = argv[++i];
        else if (a == "--fold" && i + 1 < argc) options.fold_from = std::stoull(argv[++i]);
        else if (a == "--dbsp-check" && i + 1 < argc) dbsp_seed = std::stoll(argv[++i]);
        else if (a == "--circuit-check" && i + 1 < argc) circuit_seed = std::stoll(argv[++i]);
        else if (!a.empty() && a[0] != '-') file = a;
        else {
            std::cerr << "usage: mdatalog program.dl [-F facts-dir] [-D output-dir | -D-] [--stats] [--expect dir] [--dbsp-check seed] [--fold rules] [--steps script]\n";
            return 2;
        }
    }
    if (file.empty()) {
        std::cerr << "usage: mdatalog program.dl [-F facts-dir] [-D output-dir | -D-] [--stats] [--expect dir] [--dbsp-check seed] [--fold rules] [--steps script]\n";
        return 2;
    }
    std::ifstream in(file);
    if (!in) {
        std::cerr << "mdatalog: cannot read " << file << "\n";
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    if (steps == "-") {
        return run_steps(text, file, std::cin, "-");
    }
    if (!steps.empty()) {
        std::ifstream script(steps);
        if (!script) {
            std::cerr << "mdatalog: cannot read " << steps << "\n";
            return 1;
        }
        return run_steps(text, file, script, std::filesystem::path(steps).filename());
    }
    if (circuit_seed >= 0) {
        return circuit_check(text, file, facts, uint64_t(circuit_seed));
    }
    if (dbsp_seed >= 0) {
        return dbsp_check(text, file, facts, uint64_t(dbsp_seed));
    }

    auto program = sql::parse_datalog(text, file);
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
