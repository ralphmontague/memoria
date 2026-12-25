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

// The circuit's laws (docs/datalog-circuit-design.md, 8), against the Datalog engine, which
// evaluates the same program from scratch.

#include <memoria/circuit/circuit.hpp>
#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <random>
#include <set>

using namespace memoria;
using circuit::Circuit;
using circuit::Word;

namespace {

template <typename T>
T must(Expected<T> v)
{
    if (!v) {
        FAIL(to_string(v.error()));
    }
    return std::move(*v);
}

void must(Expected<void> v)
{
    if (!v) {
        FAIL(to_string(v.error()));
    }
}

using Lines = std::set<std::string>;

// A program's text by parts: its rules and facts come and go.
struct Source {
    std::string decls;
    std::multiset<std::string> rules;
    std::set<std::string> facts;

    std::string text() const
    {
        std::string s = decls;
        for (const auto& r: rules) {
            s += r + "\n";
        }
        for (const auto& f: facts) {
            s += f + "\n";
        }
        return s;
    }
};

ee::Analysed analysed(const std::string& text) { return must(ee::analyse(must(sql::parse_datalog(text)))); }

class Subject {
public:
    explicit Subject(const std::string& decls, size_t many = 64):
        decls_(decls), program_(analysed(decls).program), circuit_(relations(), {.many = many})
    {}

    void rule(const std::string& text, int weight) { must(try_rule(text, weight)); }
    Expected<void> try_rule(const std::string& text, int weight)
    {
        const auto a = analysed(decls_ + text);
        return circuit_.change_rule(a.program.rules.at(0), weight);
    }
    void fact(const std::string& text, int weight)
    {
        const auto a = analysed(decls_ + text);
        const auto& head = a.program.rules.at(0).head;
        std::vector<Word> row;
        ee::SymbolTable none;
        for (const auto& x: head.args) {
            row.push_back(x->kind == ee::Kind::symbol ? circuit_.symbols().intern(x->text)
                                                      : circuit::word_of(x->kind, *ee::parse(x->kind, x->text, none)));
        }
        must(circuit_.change(size_t(head.rel_id), row, weight));
    }
    void step() { must(circuit_.step()); }

    std::string line(size_t rel, std::span<const Word> row)
    {
        std::string s = row.empty() ? "()" : "";
        for (size_t c = 0; c < row.size(); c++) {
            const auto kind = program_.rels[rel].attrs[c].kind;
            s += (c ? "\t" : "") + (kind == ee::Kind::symbol ? std::string(circuit_.symbols().text(row[c]))
                                                             : std::to_string(flow::int_of_word(row[c])));
        }
        return s;
    }
    Lines rows(size_t rel)
    {
        Lines l;
        circuit_.rows(rel, [&](auto row) { l.insert(line(rel, row)); });
        CHECK(l.size() == circuit_.size(rel));
        return l;
    }
    const ee::Program& program() const { return program_; }
    Circuit& operator*() { return circuit_; }
    Circuit* operator->() { return &circuit_; }

private:
    std::string decls_;
    ee::Program program_;
    Circuit circuit_;

    std::vector<circuit::Relation> relations() const
    {
        std::vector<circuit::Relation> r;
        for (const auto& d: program_.rels) {
            circuit::Relation x{d.name, {}};
            for (const auto& a: d.attrs) {
                x.kinds.push_back(a.kind);
            }
            r.push_back(std::move(x));
        }
        return r;
    }
};

std::vector<Lines> reference(const Source& s)
{
    sql::DatalogEngine e(analysed(s.text()), {.fold_from = 0});
    must(e.run());
    std::vector<Lines> r;
    for (const auto& d: e.program().rels) {
        const auto l = e.lines(d.name);
        r.emplace_back(l.begin(), l.end());
    }
    return r;
}

struct Random {
    std::mt19937_64 rnd;
    size_t below(size_t n) { return rnd() % n; }
    bool one_in(size_t n) { return below(n) == 0; }
};

const std::string DECLS = ".decl e(x: number, y: number)\n.decl s(x: number, t: symbol)\n.decl u(x: number)\n"
                          ".decl d0(x: number, t: symbol)\n.decl d1(x: number, y: number)\n.decl d2(t: symbol, x: number)\n"
                          ".decl d3(x: number, y: number, t: symbol)\n.decl d4()\n";
const std::vector<std::pair<std::string, std::string>> RELS = {
    {"e", "nn"}, {"s", "ns"}, {"u", "n"}, {"d0", "ns"}, {"d1", "nn"}, {"d2", "sn"}, {"d3", "nns"}, {"d4", ""}};
constexpr size_t INPUTS = 3;

std::string constant(Random& r, char kind)
{
    return kind == 'n' ? std::to_string(int(r.below(6)) - 1) : std::format("\"{}\"", char('a' + r.below(4)));
}

std::string some_fact(Random& r)
{
    const auto& [name, kinds] = RELS[r.below(INPUTS)];
    std::string s = name + "(";
    for (size_t i = 0; i < kinds.size(); i++) {
        s += (i ? ", " : "") + constant(r, kinds[i]);
    }
    return s + ").";
}

// A rule without recursion: its head comes after the relations it reads.
std::string some_rule(Random& r)
{
    const size_t head = INPUTS + r.below(RELS.size() - INPUTS);
    std::set<std::string> bound;
    std::vector<std::string> body;
    auto variable = [&](char kind) { return std::string(1, kind == 'n' ? char('x' + r.below(3)) : char('p' + r.below(2))); };
    for (size_t i = 1 + r.below(4); i > 0; i--) {
        const auto& [name, kinds] = RELS[r.one_in(3) ? r.below(head) : r.below(INPUTS)];
        std::string l = name + "(";
        for (size_t c = 0; c < kinds.size(); c++) {
            std::string a = r.one_in(3) ? constant(r, kinds[c]) : r.one_in(5) ? "_" : variable(kinds[c]);
            if (std::isalpha(a[0])) {
                bound.insert(a);
            }
            l += (c ? ", " : "") + a;
        }
        body.push_back(l + ")");
    }
    std::string ranged;
    // Computed values: some fail for some matches, some are bound by a condition too.
    for (size_t i = r.one_in(2) ? 1 + r.below(2) : 0; i > 0; i--) {
        std::vector<std::string> ns, ss;
        for (const auto& v: bound) {
            (v[0] >= 'x' ? ns : ss).push_back(v);
        }
        const auto n = [&] { return ns.empty() || r.one_in(4) ? constant(r, 'n') : ns[r.below(ns.size())]; };
        const auto s = [&] { return ss.empty() || r.one_in(4) ? constant(r, 's') : ss[r.below(ss.size())]; };
        const std::string number[] = {
            std::format("{} / {}", n(), n()), std::format("{} % {}", n(), n()), std::format("{} - {}", n(), n()),
            std::format("strlen({})", s()), std::format("to_number({})", s()), std::format("max({}, {}, {})", n(), n(), n()),
            std::format("range({}, {})", constant(r, 'n'), constant(r, 'n')), std::format("{} band {}", n(), n()), n()};
        const std::string text[] = {std::format("cat({}, {})", s(), s()), std::format("to_string({})", n()),
                                    std::format("substr({}, {}, 1)", s(), n()), std::format("{} + {}", s(), s()), s()};
        const bool is_text = r.one_in(3);
        std::string v = is_text ? variable('s') : variable('n');
        const std::string e = is_text ? text[r.below(std::size(text))] : number[r.below(std::size(number))];
        if (e.starts_with("range")) {
            v = std::format("r{}", i);      // the engine takes it for a variable that nothing else binds
        }
        if (e.contains(v)) {
            continue;               // `x = x + 1` binds nothing
        }
        if (v[0] == 'r') {
            ranged = v;
        }
        else {
            bound.insert(v);
        }
        body.insert(body.begin() + ptrdiff_t(r.below(body.size() + 1)), r.one_in(2) ? v + " = " + e : e + " = " + v);
    }
    if (r.one_in(6) && !bound.empty() && bound.begin()->front() == 'p') {
        body.push_back(r.one_in(2) ? "match(\"[a-b]*\", p)" : "contains(\"a\", p)");
    }
    std::vector<std::string> numbers, symbols;
    for (const auto& v: bound) {
        (v[0] >= 'x' ? numbers : symbols).push_back(v);
    }
    auto value = [&](char kind) {
        const auto& from = kind == 'n' ? numbers : symbols;
        return from.empty() || r.one_in(4) ? constant(r, kind) : from[r.below(from.size())];
    };
    if (!numbers.empty() && r.one_in(2)) {
        const char* const ops[] = {"<", "<=", ">", ">=", "!=", "="};
        const std::string left = numbers[r.below(numbers.size())];
        body.insert(body.begin() + ptrdiff_t(r.below(body.size() + 1)),
                    r.one_in(3) ? std::format("{} + {} {} {} * 2", left, value('n'), ops[r.below(6)], value('n'))
                                : std::format("{} {} {}", left, ops[r.below(6)], value('n')));
    }
    if (!symbols.empty() && r.one_in(4)) {
        body.push_back(symbols[r.below(symbols.size())] + (r.one_in(3) ? " < " : r.one_in(2) ? " != " : " = ") + value('s'));
    }
    for (size_t i = r.one_in(2) ? 1 + r.below(2) : 0; i > 0; i--) {
        const auto& [name, kinds] = RELS[r.below(head)];
        std::string l = "!" + name + "(";
        for (size_t c = 0; c < kinds.size(); c++) {
            l += (c ? ", " : "") + (r.one_in(4) ? "_" : value(kinds[c]) + (kinds[c] == 'n' && r.one_in(6) ? " + 1" : ""));
        }
        body.insert(body.begin() + ptrdiff_t(r.below(body.size() + 1)), l + ")");
    }
    if (!ranged.empty()) {
        numbers.push_back(ranged);
    }
    // Aggregates over the relations before the head, some of groups the rule gives.
    for (size_t i = r.one_in(3) ? 1 + r.below(2) : 0; i > 0; i--) {
        const auto& [name, kinds] = RELS[r.below(head)];
        const std::string own = std::format("k{}", i), text = std::format("l{}", i);
        std::string l = name + "(", target;
        for (size_t c = 0; c < kinds.size(); c++) {
            const bool free = r.one_in(2);
            const std::string a = free ? (kinds[c] == 'n' ? own : text) : r.one_in(3) ? "_" : value(kinds[c]);
            if (free && target.empty()) {
                target = a;
            }
            l += (c ? ", " : "") + a;
        }
        l += ")";
        if (target == own && r.one_in(2)) {
            l += std::format(", {} {} {}", own, r.one_in(2) ? "<" : "!=", value('n'));
        }
        if (target == own && r.one_in(4)) {
            l += std::format(", !u({})", own);
        }
        const std::string v = std::format("a{}", i);
        const char* const fns[] = {"sum", "min", "max", "count"};
        const std::string fn = fns[target == own ? r.below(4) : target == text ? 1 + r.below(3) : 3];
        body.push_back(std::format("{} = {} {}: {{ {} }}", v, fn, fn == "count" ? "" : r.one_in(4) && target == own ? own + " * 2 " : target + " ", l));
        (target == text && fn != "count" ? symbols : numbers).push_back(v);
    }
    std::string s = RELS[head].first + "(";
    for (size_t c = 0; c < RELS[head].second.size(); c++) {
        const std::string v = value(RELS[head].second[c]);
        s += (c ? ", " : "") + (!r.one_in(5) ? v : RELS[head].second[c] == 'n' ? v + " * 3" : "cat(" + v + ", \"!\")");
    }
    s += ") :- ";
    for (size_t i = 0; i < body.size(); i++) {
        s += (i ? ", " : "") + body[i];
    }
    return s + ".";
}

}

TEST_CASE("random programs and steps: each relation, each change, each table (C1, C2)", "[circuit]")
{
    for (uint64_t seed = 1; seed <= 400; seed++) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        // So that small tables take the ways of large ones too.
        const size_t many = std::array<size_t, 3>{64, 0, 2}[seed % 3];
        Subject c(DECLS, many);
        std::vector<Lines> before(RELS.size());
        for (int step = 0; step < 8; step++) {
            std::vector<std::pair<std::string, int>> rules, facts;
            std::map<std::string, int> once;
            for (size_t i = r.below(step ? 4 : 10); i > 0; i--) {
                if (!source.rules.empty() && r.one_in(2)) {
                    auto it = source.rules.begin();
                    std::advance(it, ptrdiff_t(r.below(source.rules.size())));
                    rules.emplace_back(*it, -1);
                    source.rules.erase(it);
                }
                else {
                    const auto t = some_rule(r);
                    rules.emplace_back(t, 1);
                    source.rules.insert(t);
                }
            }
            for (size_t i = r.below(step ? 6 : 30); i > 0; i--) {
                const auto f = some_fact(r);
                const bool there = source.facts.contains(f);
                facts.emplace_back(f, there ? -1 : 1);
                there ? void(source.facts.erase(f)) : void(source.facts.insert(f));
            }
            std::string log;
            for (const auto& [t, w]: rules) {
                log += std::format("{:+} {}\n", w, t);
                c.rule(t, w);
            }
            for (const auto& [t, w]: facts) {
                log += std::format("{:+} {}\n", w, t);
                c.fact(t, w);
            }
            INFO("step " << step << "\n" << log << "program:\n" << source.text());
            c.step();

            const auto want = reference(source);
            for (size_t rel = 0; rel < RELS.size(); rel++) {
                INFO(RELS[rel].first);
                const Lines got = c.rows(rel);
                REQUIRE(got == want[rel]);
                // The step's changes lead from the rows before to those after.
                Lines after = before[rel];
                c->changes(rel, [&](auto row, int64_t w) {
                    const auto l = c.line(rel, row);
                    REQUIRE((w == 1 ? after.insert(l).second : w == -1 && after.erase(l) == 1));
                });
                REQUIRE(after == got);
                before[rel] = got;
            }
            // The tables are those of a circuit that never saw another program.
            Subject fresh(DECLS, many);
            for (const auto& t: source.rules) {
                fresh.rule(t, 1);
            }
            for (const auto& f: source.facts) {
                fresh.fact(f, 1);
            }
            fresh.step();
            REQUIRE(c->sizes() == fresh->sizes());
        }
        // Everything taken back leaves nothing (C2).
        for (const auto& t: source.rules) {
            c.rule(t, -1);
        }
        for (const auto& f: source.facts) {
            c.fact(f, -1);
        }
        c.step();
        CHECK(c->sizes() == Subject(DECLS)->sizes());
    }
}

// The partial matches of rules whose literals are met as written, by nested loops: each prefix
// with the values it gives x, y, z.
struct Prefixes {
    struct Atom { int rel; std::array<int, 2> args; };      // 0 to 2: x, y, z; from 10 on the number less 10
    struct Chain { std::string text; std::vector<Atom> atoms; bool less{}; };      // x < y at the last

    std::set<std::vector<int>> a, d, e;

    void extend(const Chain& c, size_t i, std::string prefix, std::array<int, 3> v, std::set<std::string>& out) const
    {
        if (i == c.atoms.size()) {
            return;
        }
        const Atom& t = c.atoms[i];
        const bool less = c.less && i + 1 == c.atoms.size();
        prefix += std::format("{}({},{}){} ", t.rel, t.args[0], t.args[1], less ? "<" : "");
        for (const auto& row: t.rel == 0 ? a : t.rel == 1 ? d : e) {
            auto to = v;
            bool ok = true;
            for (size_t k = 0; k < row.size() && ok; k++) {
                const int arg = t.args[k];
                if (arg >= 10) {
                    ok = arg - 10 == row[k];
                }
                else {
                    ok = to[size_t(arg)] < 0 || to[size_t(arg)] == row[k];
                    to[size_t(arg)] = row[k];
                }
            }
            if (ok && (!less || to[0] < to[1])) {
                out.insert(std::format("{}: {} {} {}", prefix, to[0], to[1], to[2]));
                extend(c, i + 1, prefix, to, out);
            }
        }
    }
};

TEST_CASE("the partial matches that change are those a plain evaluation finds (C3)", "[circuit]")
{
    const std::string decls = ".decl a(x: number)\n.decl d(x: number, y: number)\n.decl e(x: number, y: number)\n"
                              ".decl out(x: number)\n";
    const std::vector<Prefixes::Chain> chains{
        {"out(z) :- a(x), d(x, y), e(y, z).", {{0, {0, 0}}, {1, {0, 1}}, {2, {1, 2}}}},
        {"out(z) :- a(x), d(x, y), d(y, z).", {{0, {0, 0}}, {1, {0, 1}}, {1, {1, 2}}}},
        {"out(y) :- a(x), d(x, y), a(y).", {{0, {0, 0}}, {1, {0, 1}}, {0, {1, 1}}}},
        {"out(y) :- e(x, 2), d(x, y), a(y).", {{2, {0, 12}}, {1, {0, 1}}, {0, {1, 1}}}},
        {"out(y) :- e(x, 1), a(x), d(x, y).", {{2, {0, 11}}, {0, {0, 0}}, {1, {0, 1}}}},
        {"out(z) :- d(x, y), e(y, z), a(z).", {{1, {0, 1}}, {2, {1, 2}}, {0, {2, 2}}}},
        {"out(y) :- d(x, x), e(x, y).", {{1, {0, 0}}, {2, {0, 1}}}},
        {"out(x) :- e(x, 2), d(x, 1), a(x).", {{2, {0, 12}}, {1, {0, 11}}, {0, {0, 0}}}},
        {"out(x) :- e(x, 1), d(x, 3).", {{2, {0, 11}}, {1, {0, 13}}}},
        {"out(x) :- e(x, 1), d(x, 1).", {{2, {0, 11}}, {1, {0, 11}}}},
        {"out(x) :- d(x, 0), d(x, 1), a(x).", {{1, {0, 10}}, {1, {0, 11}}, {0, {0, 0}}}},
        {"out(y) :- a(x), a(y), x < y.", {{0, {0, 0}}, {0, {1, 1}}}, true},
    };
    for (uint64_t seed = 1; seed <= 60; seed++) {
        Random r{std::mt19937_64(seed)};
        Subject c(decls, std::array<size_t, 3>{64, 0, 2}[seed % 3]);
        Prefixes p;
        std::set<size_t> rules;
        std::set<std::string> before;
        for (int step = 0; step < 60; step++) {
            // One thing a step: with more, a partial match may come by one and go by the next.
            std::string what;
            if (r.one_in(4)) {
                const size_t i = r.below(chains.size());
                const bool there = rules.contains(i);
                there ? void(rules.erase(i)) : void(rules.insert(i));
                what = chains[i].text;
                c.rule(what, there ? -1 : 1);
            }
            else {
                const size_t rel = r.below(3);
                auto& facts = rel == 0 ? p.a : rel == 1 ? p.d : p.e;
                std::vector<int> row{int(r.below(4))};
                if (rel) {
                    row.push_back(int(r.below(4)));
                }
                const bool there = facts.contains(row);
                there ? void(facts.erase(row)) : void(facts.insert(row));
                what = rel ? std::format("{}({}, {}).", rel == 1 ? "d" : "e", row[0], row[1]) : std::format("a({}).", row[0]);
                c.fact(what, there ? -1 : 1);
            }
            c.step();
            std::set<std::string> now;
            for (const size_t i: rules) {
                p.extend(chains[i], 0, "", {-1, -1, -1}, now);
            }
            std::vector<std::string> changed;
            std::ranges::set_symmetric_difference(before, now, std::back_inserter(changed));
            INFO("seed " << seed << ", step " << step << ": " << what);
            REQUIRE(c->sizes().tokens == 1 + now.size());
            REQUIRE(c->stats().tokens == changed.size());
            before = std::move(now);
        }
    }
}

TEST_CASE("an event costs what it meets, whatever the rules and their shapes (C4)", "[circuit]")
{
    std::string decls;
    for (int i = 0; i < 16; i++) {
        decls += std::format(".decl f{}(x: number, k: symbol)\n", i);
    }
    decls += ".decl out(x: number, r: symbol)\n";
    // `shapes` bodies of three relations; the constants are the rule's own.
    auto rows = [&](int shapes, int rules) {
        Random r{std::mt19937_64(7)};
        Subject c(decls);
        std::string text = decls;
        for (int i = 0; i < rules; i++) {
            const int s = i % shapes;
            text += std::format("out(x, \"r{}\") :- f{}(x, \"c{}\"), f{}(x, \"c{}\"), f{}(x, \"c{}\").\n", i, s % 16, i,
                                s / 16 % 16, i + 1, s / 256 % 16, i + 2);
        }
        const auto a = analysed(text);
        for (const auto& rule: a.program.rules) {
            must(c->change_rule(rule, 1));
        }
        for (int x = 0; x < 50; x++) {
            for (int i = 0; i < 16; i++) {
                c.fact(std::format("f{}({}, \"c{}\").", i, x, r.below(size_t(rules))), 1);
            }
        }
        c.step();
        // The event completes rule 0 for one x.
        c.fact("f0(1000, \"c0\").", 1);
        c.fact("f0(1000, \"c1\").", 1);
        c.step();
        c.fact("f0(1000, \"c2\").", 1);
        c.step();
        CHECK(c.rows(16).contains("1000\tr0"));
        return c->stats().rows;
    };
    const auto few = rows(1, 10), many = rows(1000, 3000);
    INFO(few << " rows, then " << many);
    CHECK(many <= 2 * few);
}

TEST_CASE("a key with very many rows costs what its constants leave (C4)", "[circuit]")
{
    const std::string decls = ".decl a(x: number, c: number)\n.decl b(x: number, c: number)\n.decl z(x: number, c: number)\n"
                              ".decl out(x: number, r: number)\n";
    // One x with `size` partial matches, each of a rule of its own, and as many facts.
    auto rows = [&](int size) {
        Subject c(decls);
        std::string text = decls;
        for (int i = 0; i < size; i++) {
            text += std::format("out(x, {}) :- a(x, {}), b(x, {}), z(x, {}).\n", i, i, i, i);
        }
        const auto a = analysed(text);
        for (const auto& rule: a.program.rules) {
            must(c->change_rule(rule, 1));
        }
        for (int i = 0; i < size; i++) {
            const Word row[] = {flow::word_of_int(1), flow::word_of_int(i)};
            must(c->change(0, row, 1));
            if (i % 2) {
                must(c->change(2, row, 1));
            }
        }
        c.step();
        uint64_t most = 0;
        for (int i = 0; i < 4; i++) {
            const int w = i % 2 ? -1 : 1;
            c.fact("b(1, 7).", w);          // a fact to one of its tokens; the token to one of z's facts
            c.step();
            UNSCOPED_INFO("step " << i << ": " << c->stats().rows);
            if (i > 0) {                    // the first makes the tables of the second way
                most = std::max(most, c->stats().rows);
            }
            CHECK(c.rows(3) == (w > 0 ? Lines{"1\t7"} : Lines{}));
        }
        c.rule("out(x, -1) :- b(x, 9), z(x, 9).", 1);
        c.fact("b(1, 9).", 1);
        c.step();
        UNSCOPED_INFO("a rule and a fact: " << c->stats().rows);
        most = std::max(most, c->stats().rows);
        CHECK(c.rows(3) == Lines{"1\t9", "1\t-1"});
        c.rule("out(x, -2) :- b(x, 9), z(x, 11).", 1);     // an edge to one of z's facts
        c.step();
        UNSCOPED_INFO("an edge: " << c->stats().rows);
        CHECK(c.rows(3).contains("1\t-2"));
        return std::max(most, c->stats().rows);
    };
    const auto small = rows(20), large = rows(3'000);
    INFO(small << " rows, then " << large);
    CHECK(large <= 2 * small);
}

TEST_CASE("a pair that fails a match's own condition leaves nothing behind", "[circuit]")
{
    Subject c(".decl a(x: number)\n.decl b(x: number)\n.decl out(x: number, y: number)\n");
    c.rule("out(x, y) :- a(x), b(y), x * 100 <= y.", 1);
    for (int i = 1; i <= 100; i++) {
        c.fact(std::format("a({}).", i), 1);
        c.fact(std::format("b({}).", i), 1);
    }
    c.step();
    CHECK(c.rows(2) == Lines{"1\t100"});
    CHECK(c->sizes().tokens == 1 + 100 + 1);        // the root, a's, the one pair
}

TEST_CASE("a change of a group costs the same in a small group and in a large one (C4)", "[circuit]")
{
    const std::string decls = ".decl owes(x: number, v: number)\n.decl who(x: number)\n"
                              ".decl r(x: number, n: number, s: number, a: number, b: number)\n.decl flag(x: number, r: number)\n";
    auto rows = [&](int size, int rules) {
        Subject c(decls);
        c.rule("r(x, n, s, a, b) :- who(x), n = count : { owes(x, _) }, s = sum v : { owes(x, v) }, "
               "a = min v : { owes(x, v) }, b = max v : { owes(x, v) }.", 1);
        // Rules that differ in constants, the aggregate's too, ask one relation of groups.
        for (int i = 0; i < rules; i++) {
            c.rule(std::format("flag(x, {}) :- who(x), n = count : {{ owes(x, v), v < {} }}, n > {}.", i, i % 100, i), 1);
        }
        c.fact("who(1).", 1);
        c.fact("who(2).", 1);
        for (int v = 0; v < size; v++) {
            const Word row[] = {flow::word_of_int(1), flow::word_of_int(v + 100)};
            must(c->change(0, row, 1));
        }
        c.step();
        c.fact("owes(1, 7).", 1);
        c.step();
        CHECK(c.rows(2).contains(std::format("1\t{}\t{}\t7\t{}", size + 1, int64_t(size) * (size - 1) / 2 + 100 * int64_t(size) + 7,
                                             size + 99)));
        CHECK(c.rows(2).contains("2\t0\t0\t0\t0") == false);        // no least of nothing
        const auto in = c->stats().rows;
        c.fact("owes(1, 7).", -1);
        c.step();
        return std::pair(std::max(in, c->stats().rows), c->sizes().patterns);
    };
    const auto small = rows(10, 10), large = rows(20'000, 10), many = rows(10, 1'000);
    INFO(small.first << " rows, a large group " << large.first << ", many rules " << many.first);
    CHECK(large.first <= small.first + 20);
    CHECK(many.second == small.second);
}

TEST_CASE("what the circuit does not take is refused where it is", "[circuit]")
{
    Subject c(DECLS);
    auto message = [&](const std::string& rule, int weight = 1) {
        const auto r = c.try_rule(rule, weight);
        return r ? std::string("taken") : std::string(r.error().message());
    };
    CHECK(message("u(autoinc()) :- e(_, _).").contains("autoinc() gives another value each time"));
    CHECK(message("u(x) :- e(x, y), y = 1 + range(1, 3).").contains("range(...) gives several values"));
    CHECK(message("u(x) :- e(x, _).", -1) == "9:1: there is no such rule to take away");
    c.rule("d1(x, z) :- d1(x, y), e(y, z).", 1);
    const auto r = c->step();
    REQUIRE_FALSE(r);
    CHECK(r.error().message() == "a recursion, which the circuit does not have yet: d1 <- d1");
    // Without it the circuit goes on.
    c.rule("d1(x, z) :- d1(x, y), e(y, z).", -1);
    c.rule("d1(x, y) :- e(x, y).", 1);
    c.fact("e(1, 2).", 1);
    c.step();
    CHECK(c.rows(4) == Lines{"1\t2"});
}

TEST_CASE("a failing call gives no match, and the step goes on", "[circuit]")
{
    Subject c(DECLS);
    c.rule("d1(x, 10 / x) :- u(x).", 1);
    c.rule("d2(t, to_number(t)) :- s(_, t).", 1);
    c.rule("d0(range(1, x, 0), \"r\") :- u(x).", 1);
    c.rule("d3(x, x, t) :- s(x, t), !match(\"(\", t).", 1);
    c.fact("u(0).", 1);
    c.fact("u(5).", 1);
    c.fact("s(1, \"12\").", 1);
    c.fact("s(1, \"twelve\").", 1);
    c.step();
    CHECK(c.rows(4) == Lines{"5\t2"});
    CHECK(c.rows(5) == Lines{"12\t12"});
    CHECK(c.rows(3).empty());
    CHECK(c.rows(6).empty());
}

TEST_CASE("extremes of texts are by their text, witnesses from the same row", "[circuit]")
{
    Subject c(".decl s(x: number, t: symbol)\n.decl r(t: symbol, x: number)\n.decl q(t: symbol, x: number)\n");
    c.rule("r(t, x) :- t = max v : { s(x, v) }.", 1);
    c.rule("q(t, x) :- t = min v : { s(x, v) }.", 1);
    for (const char* f: {"s(1, \"m\").", "s(2, \"z\").", "s(3, \"a\").", "s(4, \"b\").", "s(5, \"a\").", "s(6, \"z\")."}) {
        c.fact(f, 1);
    }
    c.step();
    CHECK(c.rows(1) == Lines{"z\t6"});
    CHECK(c.rows(2) == Lines{"a\t3"});
    c.fact("s(6, \"z\").", -1);
    c.fact("s(3, \"a\").", -1);
    c.step();
    CHECK(c.rows(1) == Lines{"z\t2"});
    CHECK(c.rows(2) == Lines{"a\t5"});
    c.fact("s(2, \"z\").", -1);
    c.fact("s(5, \"a\").", -1);
    c.step();
    CHECK(c.rows(1) == Lines{"m\t1"});
    CHECK(c.rows(2) == Lines{"b\t4"});
}

TEST_CASE("sums and means of floats are exact, and the same whatever came and went", "[circuit]")
{
    const std::string decls = ".decl f(g: number, i: number, x: float)\n.decl r(g: number, s: float, m: float, n: number)\n";
    const std::string rule = "r(g, s, m, n) :- f(g, _, _), s = sum x : { f(g, _, x) }, m = mean x : { f(g, _, x) }, "
                             "n = count : { f(g, _, _) }.";
    Subject c(decls);
    c.rule(rule, 1);
    std::mt19937_64 rnd(5);
    const double some[] = {1e308, -1e308, 1.7e308, 5e-324, -2.2250738585072014e-308, 0.1, -0.1, 1e16, 1, -1, 3.5, 1e-300, 0};
    std::map<std::pair<int, int>, double> there;
    for (int step = 0; step < 300; step++) {
        for (int k = 0; k < 3; k++) {
            const std::pair<int, int> at{int(rnd() % 4), int(rnd() % 12)};
            const auto old = there.find(at);
            const double v = old != there.end() ? old->second : some[rnd() % std::size(some)];
            const Word row[] = {flow::word_of_int(at.first), flow::word_of_int(at.second), flow::word_of_real(v)};
            must(c->change(0, row, old != there.end() ? -1 : 1));
            old != there.end() ? void(there.erase(old)) : void(there.emplace(at, v));
        }
        c.step();
        std::map<int, std::vector<double>> groups;
        for (const auto& [at, v]: there) {
            groups[at.first].push_back(v);
        }
        size_t seen = 0;
        c->rows(1, [&](auto row) {
            seen++;
            const auto& g = groups.at(int(flow::int_of_word(row[0])));
            __float128 sum = 0;         // 113 bits do not hold 1e308 + 5e-324: only the likes are summed so
            bool wide = false;
            for (const double v: g) {
                wide = wide || (v != 0 && (std::abs(v) > 1e300 || std::abs(v) < 1e-290));
                sum += v;
            }
            CHECK(flow::int_of_word(row[3]) == int64_t(g.size()));
            if (!wide) {
                CHECK(flow::real_of_word(row[1]) == double(sum));
                CHECK(flow::real_of_word(row[2]) == double(sum) / double(g.size()));
            }
            // From the facts alone: the same bits.
            Subject fresh(decls);
            fresh.rule(rule, 1);
            for (const double v: g) {
                const Word f[] = {row[0], flow::word_of_int(int64_t(rnd() >> 1)), flow::word_of_real(v)};
                must(fresh->change(0, f, 1));
            }
            fresh.step();
            fresh->rows(1, [&](auto again) { CHECK(std::ranges::equal(row, again)); });
        });
        REQUIRE(seen == groups.size());
    }
}

TEST_CASE("symbols and records that no table holds are freed", "[circuit]")
{
    Subject c(".decl in(x: number)\n.decl out(t: symbol, r: number)\n");
    c.rule("out(cat(\"value \", to_string(x)), strlen(to_string(x))) :- in(x).", 1);
    size_t most = 0;
    for (int i = 0; i < 20'000; i += 10) {
        for (int k = 0; k < 10; k++) {
            const Word now[] = {flow::word_of_int(i + k)}, old[] = {flow::word_of_int(i + k - 10)};
            must(c->change(0, now, 1));
            if (i) {
                must(c->change(0, old, -1));
            }
            const circuit::Records::Field f[] = {{ee::Kind::number, now[0]}};
            c->records().intern(f);
        }
        c.step();
        most = std::max(most, c->symbols().size() + c->records().size());
        REQUIRE(c.rows(1).contains(std::format("value {}\t{}", i, std::to_string(i).size())));
    }
    CHECK(most < 5'000);
}
