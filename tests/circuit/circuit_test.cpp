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
#include <memoria/circuit/program.hpp>
#include <ranks.hpp>
#include <memoria/ee/analysis.hpp>
#include <memoria/sql/datalog.hpp>
#include <memoria/sql/datalog_engine.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "seeds.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <functional>
#include <random>
#include <set>
#include <thread>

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

std::string told(const circuit::TableSizes& s)
{
    return std::format("{} patterns, {} edges, {} kids, {} tokens, {} waiting, {} facts, {} groups", s.patterns, s.edges, s.kids, s.tokens, s.waiting,
                       s.facts, s.groups);
}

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
    explicit Subject(const std::string& decls, size_t many = 64): Subject(decls, circuit::Options{.many = many}) {}
    Subject(const std::string& decls, const circuit::Options& options):
        decls_(decls), program_(analysed(decls).program), circuit_(relations(), options)
    {}
    // One that stands on another (docs/datalog-memory-design.md, 4), which is frozen.
    explicit Subject(const std::unique_ptr<Subject>& base):
        decls_(base->decls_), program_(analysed(decls_).program), circuit_(Circuit::on(base->circuit_)), texts_(base->texts_), numbers_(base->numbers_)
    {}

    void rule(const std::string& text, int weight) { must(try_rule(text, weight)); }
    Expected<circuit::RuleChange> try_rule(const std::string& text, int weight)
    {
        const auto a = analysed(decls_ + text);
        auto change = circuit_.change_rule(a.program.rules.at(0), weight);
        if (change) {
            texts_[change->rule].insert(text);
            numbers_[text] = change->rule;
        }
        return change;
    }
    // The texts that rules of this number had: they may differ in the names of variables.
    uint64_t number_of(const std::string& text) const { return numbers_.at(text); }
    const std::set<std::string>& texts_of(uint64_t rule) const { return texts_.at(rule); }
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
    void step()
    {
        for (int i = 0; refusals_ && i < 2; i++) {
            if (try_step((*refusals_)() % (uint64_t{1} << (*refusals_)() % 13))) {
                return;
            }
        }
        must(circuit_.step());
    }
    // Before each step others that are refused, with some work done: they leave nothing (W5).
    void refuse(uint64_t seed) { refusals_.emplace(seed); }
    size_t refused{};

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
    std::optional<std::mt19937_64> refusals_;

    bool try_step(uint64_t work)
    {
        const auto all = [&] {
            std::vector<Lines> l;
            for (size_t r = 0; r < program_.rels.size(); r++) {
                l.push_back(rows(r));
                l.emplace_back();
                circuit_.changes(r, [&](auto row, int64_t w) { l.back().insert(std::format("{:+} {}", w, line(r, row))); });
            }
            l.emplace_back();
            circuit_.tails([&](size_t r, uint64_t level, uint64_t n) { l.back().insert(std::format("{} {} {}", r, level, n)); });
            circuit_.unfinished([&](size_t r, bool old) { l.back().insert(std::format("{} {}", r, old)); });
            return l;
        };
        const auto before = all();
        const auto sizes = circuit_.sizes();
        circuit_.set_limits({.levels = {}, .work = work});
        const auto st = circuit_.step();
        circuit_.set_limits({});
        INFO("a step of " << work << " rows");
        REQUIRE(circuit_.diagnosis().has_value() == !st);
        if (st) {
            return true;
        }
        REQUIRE(error_code(st.error()) == ErrorCode::REFUSED);
        REQUIRE(circuit_.sizes() == sizes);
        REQUIRE(all() == before);
        refused++;
        return false;
    }

    std::string decls_;
    ee::Program program_;
    Circuit circuit_;
    std::map<uint64_t, std::set<std::string>> texts_;
    std::map<std::string, uint64_t> numbers_;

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
// `wild`: it may read any relation, and so close a circle.
std::string some_rule(Random& r, bool wild = false)
{
    const size_t head = INPUTS + r.below(RELS.size() - INPUTS), limit = wild ? RELS.size() : head;
    std::set<std::string> bound;
    std::vector<std::string> body;
    auto variable = [&](char kind) { return std::string(1, kind == 'n' ? char('x' + r.below(3)) : char('p' + r.below(2))); };
    for (size_t i = 1 + r.below(4); i > 0; i--) {
        const auto& [name, kinds] = RELS[r.one_in(3) ? r.below(limit) : r.below(INPUTS)];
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
        const auto& [name, kinds] = RELS[r.below(limit)];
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
        const auto& [name, kinds] = RELS[r.below(limit)];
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
    // One row chosen by its weight: what it is goes into the head and stands nowhere else.
    size_t chosen = size_t(-1);
    if (const auto& [name, kinds] = RELS[r.below(limit)]; r.one_in(5) && kinds.size() > 1) {
        const std::string& to = RELS[head].second;
        const size_t weight = kinds.find('n'), what = (weight + 1 + r.below(kinds.size() - 1)) % kinds.size();
        if (const size_t at = r.one_in(2) ? to.find(kinds[what]) : to.rfind(kinds[what]); at != std::string::npos) {
            std::string l = name + "(";
            for (size_t c = 0; c < kinds.size(); c++) {
                l += (c ? ", " : "") + (c == weight ? "w" : c == what ? "c" : r.one_in(3) ? "_" : value(kinds[c]));
            }
            const auto by = [&] { return value(r.one_in(3) ? 's' : 'n'); };
            body.push_back(std::format("b = pick w{} by {}{} : {{ {}){} }}", r.one_in(4) ? " + 1" : "", by(), r.one_in(4) ? ", " + by() : "", l,
                                       r.one_in(4) ? ", !u(w)" : ""));
            numbers.push_back("b");
            chosen = at;
        }
    }
    std::string s = RELS[head].first + "(";
    for (size_t c = 0; c < RELS[head].second.size(); c++) {
        const std::string v = c == chosen ? "c" : value(RELS[head].second[c]);
        s += (c ? ", " : "") + (!r.one_in(5) ? v : RELS[head].second[c] == 'n' ? v + " * 3" : "cat(" + v + ", \"!\")");
    }
    s += ") :- ";
    for (size_t i = 0; i < body.size(); i++) {
        s += (i ? ", " : "") + body[i];
    }
    const std::string rule = s + ".";
    // One whose variables have no type, as x in `x = x + 1`, is not a rule: another.
    const auto is = ee::analyse(must(sql::parse_datalog(DECLS + rule)));
    return is || !std::string(is.error().message()).contains("is not known") ? rule : some_rule(r, wild);
}

}

// A rule that may read any relation, its own too, and makes no new values from those of a
// recursion: so all ends.
std::string some_recursive_rule(Random& r)
{
    const size_t head = INPUTS + r.below(RELS.size() - INPUTS);
    std::set<std::string> bound;
    std::string body;
    auto atom = [&](const auto& rel, const auto& arg) {
        std::string l = rel.first + "(";
        for (size_t c = 0; c < rel.second.size(); c++) {
            l += (c ? ", " : "") + arg(rel.second[c]);
        }
        return l + ")";
    };
    for (size_t i = 1 + r.below(3); i > 0; i--) {
        body += (body.empty() ? "" : ", ") + atom(RELS[r.one_in(2) ? r.below(RELS.size()) : r.below(INPUTS)], [&](char kind) {
            const std::string v(1, kind == 'n' ? char('x' + r.below(3)) : char('p' + r.below(2)));
            if (r.one_in(6)) {
                return r.one_in(2) ? constant(r, kind) : std::string("_");
            }
            bound.insert(v);
            return v;
        });
    }
    const auto value = [&](char kind) {
        std::vector<std::string> from;
        for (const auto& v: bound) {
            if ((v[0] >= 'x' || v[0] == 'c') == (kind == 'n')) {
                from.push_back(v);
            }
        }
        return from.empty() || r.one_in(8) ? constant(r, kind) : from[r.below(from.size())];
    };
    if (r.one_in(4)) {
        body += ", " + value('n') + (r.one_in(2) ? " <= " : " != ") + value('n');
    }
    if (r.one_in(4)) {
        body += ", !" + atom(RELS[r.below(RELS.size())], [&](char kind) { return r.one_in(4) ? "_" : value(kind); });
    }
    if (r.one_in(5)) {
        const auto& rel = RELS[r.below(RELS.size())];
        body += ", c = count : { " + atom(rel, [&](char kind) { return r.one_in(2) ? "_" : value(kind); }) + " }";
        bound.insert("c");
    }
    return atom(RELS[head], value) + " :- " + body + ".";
}

// A circuit for others to stand on: some rules, each once, and facts of relations without any, some of both taken back.
// They are in `source` too, and in `times`.
template <typename Make>
std::unique_ptr<Subject> some_base(Random& r, Source& source, std::map<std::string, int>& times, size_t many, const Make& make)
{
    auto b = std::make_unique<Subject>(DECLS, many);
    for (size_t i = r.below(10); i > 0; i--) {
        const std::string t = make(r);
        if (source.rules.contains(t) || !ee::analyse(must(sql::parse_datalog(DECLS + t))) || !b->try_rule(t, 1)) {
            continue;
        }
        if (r.one_in(5)) {
            b->rule(t, -1);
            continue;
        }
        source.rules.insert(t);
        times[t] = 1;
    }
    for (size_t i = r.below(20); i > 0; i--) {
        const auto f = some_fact(r);
        const bool there = source.facts.contains(f);
        there ? void(source.facts.erase(f)) : void(source.facts.insert(f));
        b->fact(f, there ? -1 : 1);
    }
    must((*b)->freeze());
    return b;
}

// Whether a rule of a recursion forgets a column of one of its members, as in `d(x) :- d(x, _)`: then the number of partial
// matches, and of rows that wait, depends on the levels of the rows forgotten, and those on the history (docs/datalog-recursion-design.md, 2).
bool forgets(const ee::Analysed& an)
{
    for (const auto& st: an.strata) {
        for (const int i: st.recursive ? st.rules : std::vector<int>{}) {
            const ee::Rule& rule = an.program.rules[size_t(i)];
            std::map<std::string, size_t> times;
            const auto count = [&](auto& self, const ee::ExprPtr& e) -> void {
                if (e->op == ee::ExprOp::var) {
                    times[e->name]++;
                }
                for (const auto& a: e->args) {
                    self(self, a);
                }
            };
            for (const auto& a: rule.head.args) {
                count(count, a);
            }
            for (const auto& l: rule.body) {
                for (const auto& a: l.atom.args) {
                    count(count, a);
                }
            }
            for (const auto& l: rule.body) {
                if (l.kind != ee::LitKind::atom || std::ranges::find(st.rels, l.atom.rel_id) == st.rels.end()) {
                    continue;
                }
                for (const auto& a: l.atom.args) {
                    if (a->op == ee::ExprOp::unnamed || (a->op == ee::ExprOp::var && times[a->name] == 1)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

TEST_CASE("the relations' order: right after each change, a circle found when there is one (P2, P4)", "[circuit]")
{
    for (const uint64_t seed: seeds(200)) {
        Random r{std::mt19937_64(seed)};
        circuit::Ranks ranks;
        const size_t n = 2 + r.below(30);
        std::multiset<std::pair<size_t, size_t>> uses;
        for (size_t i = 0; i < n; i++) {
            ranks.add();
        }
        size_t circles = 0;
        for (int step = 0; step < 200; step++) {
            if (!uses.empty() && r.one_in(3)) {
                const auto u = std::next(uses.begin(), ptrdiff_t(r.below(uses.size())));
                ranks.unuse(u->first, u->second);
                uses.erase(u);
            }
            else {
                const size_t head = r.below(n), read = r.below(n);
                // Whether read follows head already.
                std::set<size_t> seen{read};
                std::vector<size_t> todo{read};
                while (!todo.empty()) {
                    const size_t x = todo.back();
                    todo.pop_back();
                    for (auto i = uses.lower_bound({x, 0}); i != uses.end() && i->first == x; ++i) {
                        if (seen.insert(i->second).second) {
                            todo.push_back(i->second);
                        }
                    }
                }
                // The uses of those between the two ends that follow one, or that the other follows: the fewer of them, twice.
                const auto about = [&](size_t from, bool down) {
                    std::set<size_t> met{from};
                    std::vector<size_t> next{from};
                    size_t n = 0;
                    while (!next.empty()) {
                        const size_t x = next.back();
                        next.pop_back();
                        for (const auto& [to, times]: down ? ranks.reads(x) : ranks.read_by(x)) {
                            n++;
                            if ((down ? ranks[to] >= ranks[head] : ranks[to] <= ranks[read]) && met.insert(to).second) {
                                next.push_back(to);
                            }
                        }
                    }
                    return n;
                };
                const size_t most = ranks[read] > ranks[head] ? 2 * std::min(about(read, true), about(head, false) + 1) + 1 : 0;
                const uint64_t looked = ranks.looked_at();
                ranks.use(head, read);
                CHECK(ranks.looked_at() - looked <= most);
                REQUIRE(ranks.circle().has_value() == seen.contains(head));
                if (ranks.circle()) {
                    circles++;
                    const auto c = *ranks.circle();
                    for (size_t i = 0; i < c.size(); i++) {
                        const std::pair e{c[i], c[(i + 1) % c.size()]};
                        REQUIRE((uses.contains(e) || e == std::pair{head, read}));
                    }
                    ranks.unuse(head, read);
                    ranks.forget_circle();
                }
                else {
                    uses.emplace(head, read);
                }
            }
            std::set<size_t> all;
            for (size_t i = 0; i < n; i++) {
                all.insert(ranks[i]);
            }
            REQUIRE((all.size() == n && *all.rbegin() < circuit::Ranks::SPACE));
            for (const auto& [head, read]: uses) {
                REQUIRE(ranks[read] < ranks[head]);
            }
        }
        CHECK(circles > 0);
    }
}

TEST_CASE("why not: the longest beginning of a match, if more than one condition is not met", "[circuit][why]")
{
    using circuit::Reason;
    Subject c(DECLS);
    c.rule("d4() :- s(x, \"d\"), e(x, y), d1(y, z), d3(z, _, _).", 1);
    for (const char* f: {"s(1, \"d\").", "s(2, \"d\").", "s(3, \"d\").", "e(2, 5)."}) {
        c.fact(f, 1);
    }
    c.step();
    const auto e = must(c->why_not(7, {}));
    std::string kinds;
    for (const auto& n: e.nodes) {
        kinds += std::format("{} {}\n", int(n.kind), n.relation ? RELS[*n.relation].first : "");
    }
    INFO(kinds);
    REQUIRE(e.nodes.size() == 5);
    CHECK((e.nodes[1].kind == Reason::nearly && e.nodes[1].more));
    CHECK((e.nodes[2].kind == Reason::holds && e.nodes[2].cells[0] == flow::word_of_int(2)));
    CHECK((e.nodes[3].kind == Reason::holds && e.nodes[3].cells[1] == flow::word_of_int(5)));
    CHECK((e.nodes[4].kind == Reason::lacks && e.nodes[4].relation == 4 && e.nodes[4].cells[0] == flow::word_of_int(5)));
}

TEST_CASE("why not: of several tests, the one that is false", "[circuit][why]")
{
    using circuit::Reason;
    for (const auto& [tests, what, value]: {std::tuple<std::string, std::string, int>{"x > 1, x < 5", "<", 5}, {"x < 5, x > 1", "<", 5},
                                            {"x > 1, x != 7, x < 5, x > 2", "<", 5}, {"x > 10, x < 20", ">", 10}, {"x < 20, x > 10", ">", 10}}) {
        INFO(tests);
        Subject c(DECLS);
        c.rule("d4() :- u(x), " + tests + ".", 1);
        c.fact("u(9).", 1);
        c.step();
        const auto e = must(c->why_not(7, {}));
        REQUIRE(e.nodes.size() == 4);
        CHECK(e.nodes[2].kind == Reason::holds);
        REQUIRE(e.nodes[3].kind == Reason::fails);
        CHECK(e.nodes[3].what == what);
        CHECK(e.nodes[3].cells == std::vector<std::optional<Word>>{flow::word_of_int(9), flow::word_of_int(value)});
    }
}

TEST_CASE("a step past a limit is refused, with a diagnosis", "[circuit][limits]")
{
    const std::string decls = ".decl n(x: number)\n.decl m(x: number, y: number)\n.decl e(x: number, y: number)\n.decl p(x: number, y: number, z: number)\n"
                              ".decl t(s: symbol)\n.decl seen(x: number)\n";
    const auto grows = [](const circuit::Diagnosis& d) {
        std::set<std::pair<size_t, size_t>> s;
        for (const auto& g: d.grows) {
            s.emplace(g.relation, g.column);
        }
        return s;
    };
    using Grows = std::set<std::pair<size_t, size_t>>;
    {
        // One rule that counts on.
        Subject c(decls);
        c.rule("n(x + 1) :- n(x).", 1);
        c.rule("seen(x) :- n(x), x < 3.", 1);
        c->set_limits({.levels = 100, .work = {}});
        c.fact("e(1, 2).", 1);
        c.step();
        c.fact("n(7).", 1);
        const auto st = c->step();
        REQUIRE_FALSE(st);
        CHECK(std::string(st.error().message()).contains("more than 100 levels, over n"));
        const auto& d = c->diagnosis();
        REQUIRE(d);
        CHECK(d->limit == circuit::Diagnosis::levels);
        CHECK(d->at == 100);
        REQUIRE(d->relations.size() == 1);
        CHECK(d->relations[0].relation == 0);
        CHECK(d->relations[0].before == 0);
        CHECK(d->relations[0].rows == 100);
        CHECK(d->level == 99);
        CHECK(d->rules == std::vector<uint64_t>{c.number_of("n(x + 1) :- n(x).")});
        CHECK(grows(*d) == Grows{{0, 0}});
        CHECK(d->way.nodes.size() > 10);
        CHECK(c.rows(0).empty());
        CHECK(c.rows(2) == Lines{"1\t2"});
        // What was given waits. The rule goes, and the step goes on.
        c.rule("n(x + 1) :- n(x).", -1);
        c.step();
        CHECK(c.rows(0) == Lines{"7"});
        CHECK_FALSE(c->diagnosis());
    }
    {
        // Two rules, one column of which counts; a text that grows.
        Subject c(decls);
        c.rule("m(x, y - 1) :- p(x, y, _).", 1);
        c.rule("p(x, y, 5) :- m(x, y), e(x, _).", 1);
        c.rule("t(cat(s, \"a\")) :- t(s).", 1);
        c->set_limits({.levels = 50, .work = {}});
        c.fact("e(1, 2).", 1);
        c.fact("m(1, 9).", 1);
        REQUIRE_FALSE(c->step());
        CHECK(c->diagnosis()->relations.size() == 2);
        CHECK(std::set<uint64_t>(c->diagnosis()->rules.begin(), c->diagnosis()->rules.end())
              == std::set<uint64_t>{c.number_of("m(x, y - 1) :- p(x, y, _)."), c.number_of("p(x, y, 5) :- m(x, y), e(x, _).")});
        CHECK(grows(*c->diagnosis()) == Grows{{1, 1}, {3, 1}});
        c.fact("m(1, 9).", -1);
        c.fact("t(\"b\").", 1);
        REQUIRE_FALSE(c->step());
        CHECK(grows(*c->diagnosis()) == Grows{{4, 0}});
        c.fact("t(\"b\").", -1);
        c.step();
    }
    {
        // No recursion: all with all.
        Subject c(decls);
        c.rule("seen(x) :- e(x, _).", 1);
        c.rule("p(x, y, z) :- e(x, _), e(y, _), e(z, _).", 1);
        c->set_limits({.levels = {}, .work = 20000});
        for (int i = 0; i < 50; i++) {
            c.fact(std::format("e({}, 0).", i), 1);
        }
        REQUIRE_FALSE(c->step());
        const auto& d = c->diagnosis();
        CHECK(d->limit == circuit::Diagnosis::work);
        CHECK_FALSE(d->level);
        CHECK(d->rules == std::vector<uint64_t>{c.number_of("p(x, y, z) :- e(x, _), e(y, _), e(z, _).")});
        CHECK(d->way.nodes.empty());
        CHECK(c.rows(2).empty());
        c->set_limits({});
        c.step();
        CHECK(c->size(3) == 125000);
    }
    {
        // A recursion that would end: old values, only many rows.
        Subject c(decls);
        c.rule("m(x, y) :- e(x, y).", 1);
        c.rule("m(x, z) :- m(x, y), e(y, z).", 1);
        c->set_limits({.levels = {}, .work = 10000});
        for (int i = 0; i < 60; i++) {
            c.fact(std::format("e({}, {}).", i, (i * 7 + 1) % 60), 1);
            c.fact(std::format("e({}, {}).", i, (i * 11 + 5) % 60), 1);
        }
        REQUIRE_FALSE(c->step());
        CHECK(c->diagnosis()->level);
        CHECK(c->diagnosis()->rules == std::vector<uint64_t>{c.number_of("m(x, z) :- m(x, y), e(y, z).")});
        CHECK(c->diagnosis()->grows.empty());
    }
}

TEST_CASE("a refused step leaves an order that it made as if never, and levels are a step's own", "[circuit][limits]")
{
    // The rule's edges by their constants need an order of e that nothing else has, made when it is first of use.
    const std::string decls = ".decl a(x: number, k: number)\n.decl e(y: number, c: number, x: number)\n.decl out(y: number)\n.decl n(x: number)\n";
    Subject c(decls, 0);
    const std::string rule = "out(y) :- a(x, 7), e(y, 3, x).";
    c.rule(rule, 1);
    c.rule("n(x + 1) :- n(x), x < 10.", 1);
    c.fact("e(1, 3, 1).", 1);
    for (int i = 2; i < 5; i++) {
        c.fact(std::format("e({}, 3, {}).", i, i), 1);
        c.fact(std::format("e({}, 4, {}).", i, i), 1);              // more facts of x than the rule has edges
        c.fact(std::format("e({}, 5, {}).", i, i), 1);
        c.fact(std::format("a({}, 7).", i), 1);
    }
    size_t refused = 0;
    for (uint64_t work = 0;; work++) {
        c->set_limits({.levels = {}, .work = work});
        if (c->step()) {
            break;
        }
        refused++;
    }
    CHECK(refused > 10);
    CHECK(c.rows(2) == Lines{"2", "3", "4"});
    c->set_limits({});
    c.fact("e(2, 3, 2).", -1);
    c.fact("a(3, 7).", -1);
    c.step();
    CHECK(c.rows(2) == Lines{"4"});
    Subject fresh(decls, 0);
    fresh.rule(rule, 1);
    fresh.rule("n(x + 1) :- n(x), x < 10.", 1);
    for (const auto* f: {"e(1, 3, 1).", "e(3, 3, 3).", "e(4, 3, 4).", "a(2, 7).", "a(4, 7)."}) {
        fresh.fact(f, 1);
    }
    for (int i = 2; i < 5; i++) {
        fresh.fact(std::format("e({}, 4, {}).", i, i), 1);
        fresh.fact(std::format("e({}, 5, {}).", i, i), 1);
    }
    fresh.step();
    CHECK(c->sizes() == fresh->sizes());
    // Ten levels a step, and there may be twelve.
    c->set_limits({.levels = 12, .work = {}});
    for (int i = 0; i < 4; i++) {
        c.fact("n(1).", i % 2 ? -1 : 1);
        c.step();
        CHECK(c.rows(3).size() == (i % 2 ? 0 : 10));
    }
}

TEST_CASE("a group asked for and no more in one step leaves nothing", "[circuit][aggregate]")
{
    // u(0) gives d0, whose match asks for the group, and then the negation takes the match back: it comes later here, by the
    // order that the rules give the relations.
    for (const auto& [agg, value]: {std::array<std::string, 2>{"count : { e(z, _) }", "2"}, {"sum y : { e(z, y) }", "12"}, {"max y : { e(z, y) }", "7"}}) {
        std::string other = agg;
        other.replace(other.find("(z"), 2, "(3");
        Subject c(DECLS);
        for (const std::string& r: {std::string("d1(z, 4) :- d3(z, y, \"b\"), u(x), u(y)."), std::string("d1(y, y) :- d4(), s(y, q), s(2, \"d\"), !s(_, q)."),
                                    "d3(-1, c, \"d\") :- u(-1), c = " + other + ".", std::string("d2(q, y) :- d3(x, _, q), s(y, q), s(x, p)."),
                                    "d4() :- d0(z, q), !u(_), c = " + agg + ", c = " + value + ".", std::string("d0(0, \"b\") :- u(y).")}) {
            c.rule(r, 1);
        }
        INFO(agg);
        c.fact("e(0, 5).", 1);
        c.fact("e(0, 7).", 1);
        c.step();
        const auto before = c->sizes();
        c.fact("u(0).", 1);
        c.step();
        CHECK(c.rows(7).empty());
        CHECK(c->sizes().groups == 0);
        c.fact("u(0).", -1);
        c.step();
        CHECK(c->sizes() == before);
        c.fact("d0(0, \"a\").", 1);
        c.step();
        CHECK(c.rows(7).size() == 1);
    }
}

TEST_CASE("random programs and steps: each relation, each change, each table (C1, C2)", "[circuit]")
{
    for (const uint64_t seed: seeds(400)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        // So that small tables take the ways of large ones too.
        const size_t many = std::array<size_t, 3>{64, 0, 2}[seed % 3];
        // On another whose rules and facts are as if its own (docs/datalog-memory-design.md, T1).
        std::map<std::string, int> once_each;
        const auto base = seed / 2 % 2 ? some_base(r, source, once_each, many, [](Random& r) { return some_rule(r); }) : nullptr;
        Subject c = base ? Subject(base) : Subject(DECLS, many);
        if (seed % 2) {
            c.refuse(seed);
        }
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
            // A rule that closes a circle is refused exactly when a negation or an aggregate is on
            // it, by the analysis of the whole, and leaves nothing (P2, P3). One that may be and is
            // taken away before the step leaves nothing either.
            for (size_t i = r.below(3); i > 0; i--) {
                const auto t = some_rule(r, true);
                if (!ee::analyse(must(sql::parse_datalog(DECLS + t)))) {
                    continue;           // a negation of itself: the analysis's to refuse
                }
                const bool may = bool(ee::analyse(must(sql::parse_datalog(source.text() + t))));
                const auto sizes = c->sizes();
                const auto took = c.try_rule(t, 1);
                INFO("wild: " << t << "\nprogram:\n" << source.text());
                REQUIRE(bool(took) == may);
                if (took) {
                    c.rule(t, -1);
                }
                else {
                    REQUIRE(error_code(took.error()) == ErrorCode::INVALID_ARGUMENT);
                    const auto head = analysed(DECLS + t).program.rules.at(0).head.rel_id;
                    REQUIRE(std::ranges::find(c->circle(), size_t(head)) != c->circle().end());
                }
                REQUIRE(c->sizes() == sizes);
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
            REQUIRE(told(c->sizes()) == told(fresh->sizes()));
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
    for (const uint64_t seed: seeds(60)) {
        Random r{std::mt19937_64(seed)};
        Subject c(decls, std::array<size_t, 3>{64, 0, 2}[seed % 3]);
        if (seed % 2) {
            c.refuse(seed);
        }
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

TEST_CASE("random programs with recursions: groups that come, grow and part (R1)", "[circuit]")
{
    size_t recursive = 0, refused = 0, exact = 0;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        const size_t many = std::array<size_t, 3>{64, 0, 2}[seed % 3];
        std::map<std::string, int> times;       // a rule may be there more than once
        const auto base = seed / 2 % 2 ? some_base(r, source, times, many, some_recursive_rule) : nullptr;
        Subject c = base ? Subject(base) : Subject(DECLS, many);
        if (seed % 2) {
            c.refuse(seed);
        }
        std::vector<Lines> before(RELS.size());
        for (int step = 0; step < 8; step++) {
            std::string log;
            for (size_t i = r.below(step ? 4 : 8); i > 0; i--) {
                if (!source.rules.empty() && r.one_in(2)) {
                    const auto it = std::next(source.rules.begin(), ptrdiff_t(r.below(source.rules.size())));
                    log += "-1 " + *it + "\n";
                    c.rule(*it, -1);
                    if (--times[*it] == 0) {
                        source.rules.erase(it);
                    }
                    continue;
                }
                const auto t = some_recursive_rule(r);
                if (!ee::analyse(must(sql::parse_datalog(DECLS + t)))) {
                    continue;
                }
                const bool may = bool(ee::analyse(must(sql::parse_datalog(source.text() + t))));
                INFO("rule: " << t << "\nprogram:\n" << source.text());
                REQUIRE(bool(c.try_rule(t, 1)) == may);
                refused += !may;
                if (may) {
                    log += "+1 " + t + "\n";
                    if (times[t]++ == 0) {
                        source.rules.insert(t);
                    }
                    if (r.one_in(4)) {
                        log += "+1 " + t + "\n";
                        c.rule(t, 1);
                        times[t]++;
                    }
                }
            }
            for (size_t i = r.below(step ? 6 : 20); i > 0; i--) {
                // Facts of any relation: those with rules have both.
                const auto& rel = RELS[r.one_in(3) ? r.below(RELS.size()) : r.below(INPUTS)];
                std::string f = rel.first + "(";
                for (size_t k = 0; k < rel.second.size(); k++) {
                    f += (k ? ", " : "") + constant(r, rel.second[k]);
                }
                f += ").";
                const bool there = source.facts.contains(f);
                there ? void(source.facts.erase(f)) : void(source.facts.insert(f));
                log += (there ? "-1 " : "+1 ") + f + "\n";
                c.fact(f, there ? -1 : 1);
            }
            INFO("step " << step << "\n" << log << "program:\n" << source.text());
            c.step();
            const auto an = analysed(source.text());
            recursive += std::ranges::count_if(an.strata, [](const auto& st) { return st.recursive; });
            const auto want = reference(source);
            Subject fresh(DECLS, many);
            for (const auto& t: source.rules) {
                fresh.rule(t, 1);
            }
            for (const auto& f: source.facts) {
                fresh.fact(f, 1);
            }
            fresh.step();
            for (size_t rel = 0; rel < RELS.size(); rel++) {
                INFO(RELS[rel].first);
                REQUIRE(fresh.rows(rel) == want[rel]);
                REQUIRE(c.rows(rel) == want[rel]);
                c->changes(rel, [&](auto row, int64_t w) {
                    const auto l = c.line(rel, row);
                    REQUIRE((w == 1 ? before[rel].insert(l).second : w == -1 && before[rel].erase(l) == 1));
                });
                REQUIRE(before[rel] == want[rel]);
            }
            auto now = c->sizes(), anew = fresh->sizes();
            if (forgets(an)) {
                now.tokens = anew.tokens = now.waiting = anew.waiting = 0;
            }
            else {
                exact++;
            }
            REQUIRE(told(now) == told(anew));
        }
        for (const auto& t: source.rules) {
            for (; times[t] > 0; times[t]--) {
                c.rule(t, -1);
            }
        }
        for (const auto& f: source.facts) {
            c.fact(f, -1);
        }
        c.step();
        CHECK(c->sizes() == Subject(DECLS)->sizes());
    }
    CHECK(exact > 1000);
    CHECK(recursive > 300);
    CHECK(refused > 30);
}

// Some on one, each with a history of its own, and beside each one that stands alone and is given all of it: they are the same in what
// is there, what changed, how much is kept, and going back; and the one below stays as it was (docs/datalog-memory-design.md, T1).
TEST_CASE("circuits that stand on one are as those that stand alone (T1)", "[circuit][typed]")
{
    size_t backs = 0, drops = 0, taken = 0, refused = 0, before_first = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        const size_t many = std::array<size_t, 3>{64, 0, 2}[seed % 3];
        Source shared{DECLS, {}, {}};
        std::map<std::string, int> times;
        const auto make = [&](Random& r) { return r.one_in(2) ? some_rule(r) : some_recursive_rule(r); };
        const auto base = some_base(r, shared, times, many, make);
        const auto sizes = (*base)->sizes();
        struct Pair {
            Source source;
            Subject on, alone;
            bool stepped{};
        };
        std::vector<Pair> pairs;
        for (int i = 0; i < 3; i++) {
            pairs.push_back({shared, Subject(base), Subject(DECLS, many)});
            Pair& p = pairs.back();
            for (const auto& t: shared.rules) {
                p.alone.rule(t, 1);
            }
            for (const auto& f: shared.facts) {
                p.alone.fact(f, 1);
            }
            for (auto* s: {&p.on, &p.alone}) {
                (*s)->set_history(true);
            }
        }
        const auto same = [&](Pair& p) {
            INFO("program:\n" << p.source.text());
            for (size_t rel = 0; rel < RELS.size(); rel++) {
                INFO(RELS[rel].first);
                REQUIRE(p.on.rows(rel) == p.alone.rows(rel));
                std::array<Lines, 2> changes, since;
                const auto told = [&](Lines& to, Subject& s) {
                    return [&, rel](auto row, int64_t w) { REQUIRE(to.insert(std::format("{:+} {}", w, s.line(rel, row))).second); };
                };
                p.on->changes(rel, told(changes[0], p.on));
                p.alone->changes(rel, told(changes[1], p.alone));
                REQUIRE(changes[0] == changes[1]);
                const auto came = [&](Lines& to, Subject& s) {
                    return [&, rel](size_t of, auto row, int64_t w) { of == rel ? void(to.insert(std::format("{:+} {}", w, s.line(rel, row)))) : void(); };
                };
                for (const size_t steps: {size_t{1}, size_t{3}, p.on->history()}) {
                    p.on->since(steps, came(since[0], p.on));
                    p.alone->since(steps, came(since[1], p.alone));
                    REQUIRE(since[0] == since[1]);
                }
            }
            if (!p.stepped) {
                return;                 // what waits is counted otherwise
            }
            auto a = p.on->sizes(), b = p.alone->sizes();
            const auto an = ee::analyse(must(sql::parse_datalog(p.source.text())));
            if (!an || forgets(*an)) {
                a.tokens = b.tokens = a.waiting = b.waiting = 0;
            }
            REQUIRE(told(a) == told(b));
        };
        const auto change = [&](Pair& p, std::string& log, bool rules = true) {
            for (size_t i = rules ? r.below(3) : 0; i > 0; i--) {
                if (!p.source.rules.empty() && r.one_in(2)) {
                    const auto it = std::next(p.source.rules.begin(), ptrdiff_t(r.below(p.source.rules.size())));
                    log += "-1 " + *it + "\n";
                    p.on.rule(*it, -1);
                    p.alone.rule(*it, -1);
                    p.source.rules.erase(it);
                    taken++;
                    continue;
                }
                const auto t = make(r);
                if (!ee::analyse(must(sql::parse_datalog(DECLS + t)))) {
                    continue;
                }
                const bool may = bool(p.alone.try_rule(t, 1));
                INFO(t);
                REQUIRE(bool(p.on.try_rule(t, 1)) == may);
                refused += !may;
                if (may) {
                    log += "+1 " + t + "\n";
                    p.source.rules.insert(t);
                }
            }
            for (size_t i = r.below(5); i > 0; i--) {
                const auto f = some_fact(r);
                const bool there = p.source.facts.contains(f);
                there ? void(p.source.facts.erase(f)) : void(p.source.facts.insert(f));
                log += (there ? "-1 " : "+1 ") + f + "\n";
                p.on.fact(f, there ? -1 : 1);
                p.alone.fact(f, there ? -1 : 1);
            }
        };
        std::string log;
        for (int step = 0; step < 18; step++) {
            const size_t at = r.below(pairs.size());
            Pair& p = pairs[at];
            log += std::format("circuit {}\n", at);
            if (p.on->history() && r.one_in(4)) {
                // What was given since the step waits on, as it does in the other.
                log += "back\n";
                INFO(log);
                must(p.on->back());
                must(p.alone->back());
                backs++;
                before_first += p.on->history() == 0;
                p.stepped = p.on->history() > 0;
                p.stepped ? same(p) : void();
                continue;
            }
            if (r.one_in(5)) {
                // What is supposed never was: facts, for rules are not of it.
                must(p.on->suppose());
                must(p.alone->suppose());
                const Source was = p.source;
                log += "suppose\n";
                change(p, log, false);
                INFO(log);
                p.on.step();
                p.alone.step();
                const bool stepped = std::exchange(p.stepped, true);
                same(p);
                p.stepped = stepped;
                must(p.on->drop());
                must(p.alone->drop());
                p.source = was;
                log += "drop\n";
                same(p);
                drops++;
                continue;
            }
            change(p, log);
            INFO(log);
            p.on.step();
            p.alone.step();
            p.stepped = true;
            same(p);
        }
        REQUIRE((*base)->sizes() == sizes);
    }
    CHECK(backs > 100);
    CHECK(drops > 100);
    CHECK(taken > 300);
    CHECK(refused > 10);
    CHECK(before_first > 20);
}

// In threads of their own, more circuits than threads: each says what it says when it is alone in the process.
TEST_CASE("circuits that stand on one do not meet in their threads (T2)", "[circuit][typed][threads]")
{
    constexpr size_t THREADS = 8, EACH = 6, STEPS = 6;
    for (const uint64_t seed: seeds(4)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source shared{DECLS, {}, {}};
        std::map<std::string, int> times;
        const auto make = [&](Random& r) { return r.one_in(2) ? some_rule(r) : some_recursive_rule(r); };
        const auto base = some_base(r, shared, times, 2, make);
        // No macro of the test's runs in the threads.
        const auto life = [&](uint64_t of, const std::unique_ptr<Subject>& below) {
            Random r{std::mt19937_64(of)};
            Subject c = below ? Subject(below) : Subject(DECLS, 2);
            if (!below) {
                for (const auto& t: shared.rules) {
                    c.rule(t, 1);
                }
                for (const auto& f: shared.facts) {
                    c.fact(f, 1);
                }
            }
            std::vector<std::string> rules(shared.rules.begin(), shared.rules.end());
            std::set<std::string> facts = shared.facts, said;
            for (size_t step = 0; step < STEPS; step++) {
                for (size_t i = r.below(3); i > 0; i--) {
                    if (!rules.empty() && r.one_in(2)) {
                        const auto it = rules.begin() + ptrdiff_t(r.below(rules.size()));
                        c.rule(*it, -1);
                        rules.erase(it);
                    }
                    else if (const auto t = make(r); ee::analyse(must(sql::parse_datalog(DECLS + t))) && c.try_rule(t, 1)) {
                        rules.push_back(t);
                    }
                }
                for (size_t i = r.below(8); i > 0; i--) {
                    const auto f = some_fact(r);
                    const bool there = facts.contains(f);
                    there ? void(facts.erase(f)) : void(facts.insert(f));
                    c.fact(f, there ? -1 : 1);
                }
                must(c->step());
                for (size_t rel = 0; rel < RELS.size(); rel++) {
                    c->rows(rel, [&](auto row) { said.insert(std::format("{} {} {}", step, rel, c.line(rel, row))); });
                    c->changes(rel, [&](auto row, int64_t w) { said.insert(std::format("{} {} {:+} {}", step, rel, w, c.line(rel, row))); });
                }
            }
            return said;
        };
        std::vector<Lines> want, got(THREADS * EACH);
        for (size_t i = 0; i < THREADS * EACH; i++) {
            want.push_back(life(seed * 1000 + i, nullptr));
        }
        std::vector<std::thread> threads;
        for (size_t t = 0; t < THREADS; t++) {
            threads.emplace_back([&, t] {
                for (size_t i = 0; i < EACH; i++) {
                    got[t * EACH + i] = life(seed * 1000 + t * EACH + i, base);
                }
            });
        }
        for (auto& t: threads) {
            t.join();
        }
        for (size_t i = 0; i < want.size(); i++) {
            INFO("circuit " << i);
            REQUIRE(got[i] == want[i]);
        }
    }
}

TEST_CASE("a circuit that others stand on: what is refused", "[circuit][typed]")
{
    const std::string rule = "d1(x, y) :- e(x, y), u(x).";
    {
        auto base = std::make_unique<Subject>(DECLS);
        base->rule(rule, 1);
        base->fact("e(1, 2).", 1);
        must((*base)->freeze());
        CHECK(error_code((*base)->step().error()) == ErrorCode::CONFLICT);
        CHECK(error_code(base->try_rule("d1(x, y) :- e(x, y).", 1).error()) == ErrorCode::CONFLICT);
        const Word row[] = {flow::word_of_int(1)};
        CHECK(std::string((*base)->change(2, row, 1).error().message()) == "others may stand on the circuit: it does not change any more");
        CHECK(error_code((*base)->freeze().error()) == ErrorCode::CONFLICT);
        // One on it cannot be stood on, and says before its first step that nothing is there.
        Subject on(base);
        CHECK(on.rows(0).empty());
        CHECK(error_code(on->freeze().error()) == ErrorCode::CONFLICT);
        const Word e[] = {flow::word_of_int(1), flow::word_of_int(2)};
        CHECK_FALSE(on->contains(0, e));
        CHECK(must(on->something_waits()));
        CHECK(error_code(on->why(0, e).error()) == ErrorCode::CONFLICT);
        on.fact("u(1).", 1);
        on.step();
        CHECK(on.rows(4) == Lines{"1\t2"});
        CHECK(on->contains(0, e));
        CHECK(must(on->why(4, e)).nodes.size() == 3);
    }
    {
        Subject c(DECLS);
        c.step();
        CHECK(error_code(c->freeze().error()) == ErrorCode::CONFLICT);
    }
    {
        Subject c(DECLS);
        c.rule(rule, 1);
        c.fact("d1(1, 2).", 1);
        CHECK(std::string(c->freeze().error().message()) ==
              "facts were given to d1, which rules fill: they are for the circuits that stand on this one");
        c.fact("d1(1, 2).", -1);
        must(c->freeze());
    }
    {
        auto none = std::make_unique<Subject>(DECLS);
        must((*none)->freeze());
        CHECK_FALSE(must(Subject(none)->something_waits()));
    }
}

// What is kept of a circuit: the numbers, copies of the tables, what was added to them since, the symbols.
struct Kept {
    circuit::Numbers numbers;
    struct Table {
        circuit::Name name;
        std::vector<flow::Arrangement::Sealed> runs;
        size_t columns;
    };
    std::vector<Table> tables;
    struct Added {
        circuit::Name name;
        size_t rows, columns;
        std::vector<Word> cells;                // the weights after them
    };
    std::vector<Added> added;
    std::map<Word, std::string> symbols;

    explicit Kept(Subject& c): numbers(c->numbers())
    {
        c->symbols().watch();
        for (Word n = 0; n < c->symbols().numbers(); n++) {
            if (c->symbols().used(n)) {
                symbols.emplace(n, c->symbols().text(n));
            }
        }
        for (const auto& t: c->state()) {
            Table& to = tables.emplace_back(t.name, std::vector<flow::Arrangement::Sealed>{}, t.rows->columns());
            for (const auto& run: t.rows->runs()) {
                auto b = must(flow::Batch::make(to.columns, run.rows.rows()));
                const auto f = b.frame();
                for (size_t k = 0; k < to.columns; k++) {
                    std::copy_n(run.rows.column(k), run.rows.rows(), f.column(k));
                }
                std::copy_n(run.rows.weights(), run.rows.rows(), f.weights());
                f.set_rows(run.rows.rows());
                to.runs.push_back({run.number, std::move(b)});
            }
        }
    }
    // The steps of the history.
    void add(Subject& c)
    {
        std::map<uint64_t, circuit::Name> names;
        for (const auto& t: c->state()) {
            names.emplace(t.at, t.name);
        }
        must(c->added([&](uint64_t at, size_t n, size_t columns, const Word* cells, const Word*) -> Expected<void> {
            added.push_back({names.at(at), n, columns, {cells, cells + n * (columns + 1)}});
            return {};
        }));
        while (c->history()) {
            c->forget_oldest();
        }
        for (const Word n: c->symbols().touched()) {
            c->symbols().used(n) ? void(symbols[n] = c->symbols().text(n)) : void(symbols.erase(n));
        }
    }
    void restore_symbols(Subject& c) const
    {
        std::vector<std::pair<Word, std::string_view>> texts(symbols.begin(), symbols.end());
        c->symbols().restore(texts);
    }
    void restore(Subject& c)
    {
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> places;
        for (const auto& t: c->state()) {
            REQUIRE(places.emplace(std::pair(t.name.hi, t.name.lo), t.at).second);
        }
        std::vector<std::pair<uint64_t, flow::Arrangement>> rows;
        for (auto& t: tables) {
            const auto at = places.find({t.name.hi, t.name.lo});
            if (at == places.end()) {
                std::map<std::vector<Word>, int64_t> sums;      // of rules that are gone: nothing may be left
                for (const auto& r: t.runs) {
                    for (size_t i = 0; i < r.rows.rows(); i++) {
                        std::vector<Word> row;
                        for (size_t k = 0; k < t.columns; k++) {
                            row.push_back(r.rows.view().column(k)[i]);
                        }
                        sums[row] += r.rows.view().weights()[i];
                    }
                }
                REQUIRE(std::ranges::all_of(sums, [](const auto& x) { return x.second == 0; }));
                continue;
            }
            rows.emplace_back(at->second, must(flow::Arrangement::of(t.columns, std::move(t.runs))));
        }
        must(c->restore(std::move(rows), [&](const circuit::TakeRows& take) -> Expected<void> {
            for (const auto& a: added) {
                LOGOS_TRY_VOID(take(places.at({a.name.hi, a.name.lo}), a.rows, a.columns, a.cells.data(), a.cells.data() + a.rows * a.columns));
            }
            return {};
        }));
    }
};

// The state of one circuit put into another, whose rules came in another order and without those that are gone: it goes on as if it
// were the first.
TEST_CASE("a circuit's state is put back into one made anew (V4)", "[circuit][state]")
{
    size_t restored = 0, with_added = 0, gone = 0;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        const size_t many = std::array<size_t, 3>{64, 0, 2}[seed % 3];
        const auto subject = [&] {
            auto s = std::make_unique<Subject>(DECLS, many);
            for (size_t rel = 0; rel < RELS.size(); rel++) {
                (*s)->set_key(rel, RELS[rel].first);
            }
            return s;
        };
        auto c = subject();
        std::optional<Kept> kept;
        std::map<std::string, int> times;
        const auto step = [&](Subject& s) {
            s->hold();
            s.step();
        };
        for (int i = 0; i < 16; i++) {
            std::string log;
            bool rules = i == 0;
            for (size_t k = i ? r.one_in(3) ? r.below(4) : 0 : 2 + r.below(8); k > 0; k--) {
                if (i && r.one_in(2) && !source.rules.empty()) {
                    const auto it = std::next(source.rules.begin(), ptrdiff_t(r.below(source.rules.size())));
                    log += "-1 " + *it + "\n";
                    c->rule(*it, -1);
                    rules = true;
                    gone++;
                    if (--times[*it] == 0) {
                        source.rules.erase(it);
                    }
                    continue;
                }
                const auto t = r.one_in(2) ? some_rule(r) : some_recursive_rule(r);
                if (ee::analyse(must(sql::parse_datalog(DECLS + t))) && c->try_rule(t, 1)) {
                    log += "+1 " + t + "\n";
                    rules = true;
                    if (times[t]++ == 0) {
                        source.rules.insert(t);
                    }
                }
            }
            (*c)->set_history(!rules);
            for (size_t k = r.below(i ? 6 : 20); k > 0; k--) {
                const auto f = some_fact(r);
                const bool there = source.facts.contains(f);
                there ? void(source.facts.erase(f)) : void(source.facts.insert(f));
                log += (there ? "-1 " : "+1 ") + f + "\n";
                c->fact(f, there ? -1 : 1);
            }
            INFO("step " << i << "\n" << log << "program:\n" << source.text());
            step(*c);
            const auto want = reference(source);
            const auto same = [&](Subject& s) {
                for (size_t rel = 0; rel < RELS.size(); rel++) {
                    INFO(RELS[rel].first);
                    REQUIRE(s.rows(rel) == want[rel]);
                }
            };
            same(*c);
            if (rules) {
                kept.reset();
            }
            if (!kept) {
                (*c)->set_history(false);
                while ((*c)->history()) {
                    (*c)->forget_oldest();
                }
                kept.emplace(*c);
            }
            else {
                kept->add(*c);
                with_added += !kept->added.empty();
            }
            if (!r.one_in(3)) {
                continue;
            }
            auto d = subject();
            kept->restore_symbols(*d);
            must((*d)->expect(kept->numbers));
            std::vector<std::string> all;
            for (const auto& [t, n]: times) {
                all.insert(all.end(), size_t(n), t);
            }
            std::ranges::shuffle(all, r.rnd);
            for (const auto& t: all) {
                d->rule(t, 1);
            }
            step(*d);
            REQUIRE((*d)->as_expected());
            kept->restore(*d);
            kept.reset();
            same(*d);
            REQUIRE((*d)->sizes() == (*c)->sizes());
            REQUIRE((*d)->numbers().edges == (*c)->numbers().edges);
            c = std::move(d);
            restored++;
        }
    }
    CHECK(restored > 1000);
    CHECK(with_added > 200);
    CHECK(gone > 300);
}

// The checker of explanations (docs/datalog-why-design.md, 5): it knows the rules' texts and the facts given. A rule with the
// rows shown for its conditions, and nothing else for them, must give the row by the batch engine; what a negation or an
// aggregate reads is there whole, from the reference.
class Checker {
public:
    Checker(Subject& c, const Source& source, const std::vector<Lines>& want): c_(c), source_(source), want_(want) {}

    size_t rules{}, shared{}, values{}, absences{}, steep{};
    uint64_t few{16};

    std::string cell(ee::Kind kind, Word w)
    {
        return kind == ee::Kind::symbol ? '"' + std::string(c_->symbols().text(w)) + '"' : std::to_string(flow::int_of_word(w));
    }
    std::string fact(size_t rel, const std::vector<std::optional<Word>>& cells, const std::string& suffix)
    {
        std::string s = RELS[rel].first + suffix + "(";
        for (size_t i = 0; i < cells.size(); i++) {
            s += (i ? ", " : "") + (cells[i] ? cell(c_.program().rels[rel].attrs[i].kind, *cells[i]) : "_");
        }
        return s + ")";
    }

    void check(size_t rel, std::span<const Word> row)
    {
        const auto sizes = c_->sizes();
        const auto why = must(c_->why(rel, row, {.few = few}));
        REQUIRE(c_->sizes() == sizes);
        REQUIRE(why.whole);
        std::string all;
        for (const auto& n: why.nodes) {
            all += std::format("{} {} {}\n", n.parent, int(n.kind), n.relation ? fact(*n.relation, n.cells, "") : n.what);
        }
        INFO(all);
        std::vector<std::vector<size_t>> kids(why.nodes.size());
        for (size_t i = 1; i < why.nodes.size(); i++) {
            REQUIRE(why.nodes[i].parent < i);
            kids[why.nodes[i].parent].push_back(i);
        }
        for (size_t i = 0; i < why.nodes.size(); i++) {
            node(why.nodes, kids, i);
        }
        // Nothing rests on itself, over the nodes that are referred to.
        std::vector<int> state(why.nodes.size());
        size_t deepest = 0;
        const auto down = [&](auto& self, size_t i, size_t depth) -> void {
            if (why.nodes[i].kind == circuit::Reason::again) {
                shared++;
                i = why.nodes[i].same;
            }
            REQUIRE(state[i] != 1);
            deepest = std::max(deepest, depth);
            if (state[i] == 2) {
                return;
            }
            state[i] = 1;
            for (const size_t k: kids[i]) {
                self(self, k, depth + 1);
            }
            state[i] = 2;
        };
        down(down, 0, 0);
        steep = std::max(steep, deepest);
    }

    size_t nots{}, alone{}, added{}, taken{}, tests{};

    static bool like(const std::vector<std::optional<Word>>& cells, std::span<const Word> row)
    {
        return std::ranges::equal(cells, row, [](const auto& c, Word w) { return !c || *c == w; });
    }

    // Why no row has these cells. What is said of a rule is true, and where one condition alone is not met, the rule gives such
    // a row when it is.
    void check_not(size_t rel, const std::vector<std::optional<Word>>& cells)
    {
        using circuit::Reason;
        const auto sizes = c_->sizes();
        const auto why = must(c_->why_not(rel, cells, {.rules = 1000, .few = few}));
        REQUIRE(c_->sizes() == sizes);
        REQUIRE(why.whole);
        const auto& nodes = why.nodes;
        std::string all;
        for (const auto& n: nodes) {
            all += std::format("{} {} {}{}\n", n.parent, int(n.kind), n.relation ? fact(*n.relation, n.cells, "") : n.what, n.more ? " and more" : "");
        }
        INFO("why not " << fact(rel, cells, "") << "\n" << all);
        REQUIRE(nodes[0].kind == Reason::missing);
        nots++;
        std::map<size_t, std::vector<std::vector<Word>>> rows;
        const auto rows_of = [&](size_t r) -> const auto& {
            auto [it, fresh] = rows.try_emplace(r);
            if (fresh) {
                c_->rows(r, [&](auto row) { it->second.emplace_back(row.begin(), row.end()); });
            }
            return it->second;
        };
        const auto there = [&](const Reason& n) { return size_t(std::ranges::count_if(rows_of(*n.relation), [&](const auto& row) {
            return like(n.cells, row) && std::ranges::all_of(n.equal, [&](const auto& c) { return row[c.first] == row[c.second]; });
        })); };
        // Each rule is spoken of, or has a head that does not fit.
        std::set<uint64_t> heads;
        for (const auto& t: source_.rules) {
            if (t.starts_with(RELS[rel].first + "(")) {
                heads.insert(c_.number_of(t));
            }
        }
        size_t rules = 0;
        for (size_t i = 1; i < nodes.size(); i++) {
            if (nodes[i].kind != Reason::nearly) {
                continue;
            }
            rules++;
            REQUIRE(heads.contains(nodes[i].rule));
            const auto& texts = c_.texts_of(nodes[i].rule);
            const std::string& text = *std::ranges::find_if(texts, [&](const auto& t) { return source_.rules.contains(t); });
            INFO(text);
            std::vector<std::string> shown;
            std::set<std::pair<size_t, std::string>> gone;
            size_t blocks = 0;
            bool open = false, computed = false;
            for (size_t k = i + 1; k < nodes.size() && nodes[k].kind != Reason::nearly; k++) {
                const Reason& n = nodes[k];
                switch (n.kind) {
                    case Reason::holds: REQUIRE(there(n) == 1); shown.push_back(fact(*n.relation, n.cells, "__")); break;
                    case Reason::absent: REQUIRE(there(n) == 0); break;
                    case Reason::aggregate: break;
                    case Reason::near: REQUIRE((!n.relation || there(n) == 1)); break;
                    case Reason::lacks:
                        blocks++;
                        if (n.relation) {
                            REQUIRE(there(n) == 0);
                            open = std::ranges::any_of(n.cells, [](const auto& c) { return !c; });
                            shown.push_back(fact(*n.relation, n.cells, "__"));
                        }
                        computed |= !n.relation;
                        break;
                    case Reason::against: {
                        blocks++;
                        REQUIRE(there(n) == 1);
                        std::vector<Word> row;
                        for (const auto& x: n.cells) {
                            row.push_back(*x);
                        }
                        gone.emplace(*n.relation, c_.line(*n.relation, row));
                        break;
                    }
                    case Reason::fails:
                        blocks++;
                        computed = true;
                        tests++;
                        REQUIRE_FALSE(holds(n));
                        break;
                    default: FAIL("a node of another kind");
                }
            }
            REQUIRE(blocks == 1);
            if (nodes[i].more || open || computed) {
                continue;
            }
            alone++;
            const auto gives = [&] {
                auto e = run(text, rel, shown, gone);
                for (const auto& line: e.lines("got__")) {
                    for (const auto& row: possible(rel, cells)) {
                        if (line == row) {
                            return true;
                        }
                    }
                }
                return false;
            };
            // Of a negation all the rows in its way must go: the one shown, then the next.
            if (gone.empty()) {
                added++;
                REQUIRE(gives());
            }
            else {
                taken++;
                const size_t r = gone.begin()->first;
                bool given = gives();
                if (!given) {
                    for (const auto& l: want_[r]) {
                        gone.emplace(r, l);
                    }
                    given = gives();
                }
                REQUIRE(given);
            }
        }
        REQUIRE(rules + why.unfit == heads.size());
        REQUIRE((nodes[0].what == "no rules") == heads.empty());
    }

private:
    Subject& c_;
    const Source& source_;

    // A comparison that is said to be false, by its two values.
    bool holds(const circuit::Reason& n) const
    {
        if (n.cells.size() != 2 || n.kinds.size() != 2 || n.what.empty() || !std::string("=!<>").contains(n.what[0])) {
            return false;
        }
        const auto order = n.kinds[0] == ee::Kind::symbol ? c_->symbols().text(*n.cells[0]) <=> c_->symbols().text(*n.cells[1])
                                                         : flow::int_of_word(*n.cells[0]) <=> flow::int_of_word(*n.cells[1]);
        return n.what == "=" ? order == 0 : n.what == "!=" ? order != 0 : n.what == "<" ? order < 0 : n.what == "<=" ? order <= 0
             : n.what == ">" ? order > 0 : order >= 0;
    }

    // The lines that a row with these cells may be: open ones by the few constants there are.
    std::vector<std::string> possible(size_t rel, const std::vector<std::optional<Word>>& cells)
    {
        std::vector<std::string> out{""};
        for (size_t i = 0; i < cells.size(); i++) {
            std::vector<std::string> next;
            for (const auto& s: out) {
                const std::string from = i ? s + "\t" : s;
                if (cells[i]) {
                    const auto w = *cells[i];
                    next.push_back(from + (c_.program().rels[rel].attrs[i].kind == ee::Kind::symbol ? std::string(c_->symbols().text(w))
                                                                                                   : std::to_string(flow::int_of_word(w))));
                    continue;
                }
                for (const auto& v: c_.program().rels[rel].attrs[i].kind == ee::Kind::symbol ? std::vector<std::string>{"a", "b", "c", "d"}
                                                                                            : numbers()) {
                    next.push_back(from + v);
                }
            }
            out = std::move(next);
        }
        return cells.empty() ? std::vector<std::string>{"()"} : out;
    }
    static std::vector<std::string> numbers()
    {
        std::vector<std::string> v;
        for (int i = -30; i <= 30; i++) {
            v.push_back(std::to_string(i));
        }
        return v;
    }
    const std::vector<Lines>& want_;

    // The rule over the rows shown for its conditions, each its own, and for negations and aggregates all there is but `gone`.
    sql::DatalogEngine run(const std::string& text, size_t head, const std::vector<std::string>& shown, const std::set<std::pair<size_t, std::string>>& gone = {})
    {
        const auto decl = [&](const std::string& name, size_t like) {
            std::string d = ".decl " + name + "(";
            for (size_t k = 0; k < RELS[like].second.size(); k++) {
                d += std::format("{}c{}: {}", k ? ", " : "", k, c_.program().rels[like].attrs[k].kind == ee::Kind::symbol ? "symbol" : "number");
            }
            return d + ")\n";
        };
        std::string more = decl("got__", head);
        for (size_t r = 0; r < RELS.size(); r++) {
            more += decl(RELS[r].first + "__", r);
        }
        for (const auto& f: shown) {
            more += f + ".\n";
        }
        ee::Rule rule = must(sql::parse_datalog(DECLS + text)).rules.at(0);
        size_t atoms = 0;
        for (auto& l: rule.body) {
            if (l.kind == ee::LitKind::atom) {
                l.atom.rel += "__";
                atoms++;
            }
        }
        REQUIRE(atoms == shown.size());
        rule.head.rel = "got__";
        for (size_t r = 0; r < RELS.size(); r++) {
            for (const auto& line: want_[r]) {
                if (gone.contains({r, line})) {
                    continue;
                }
                std::string f = RELS[r].first + "(";
                std::istringstream in(line);
                std::string field;
                for (size_t k = 0; k < RELS[r].second.size() && std::getline(in, field, '\t'); k++) {
                    f += (k ? ", " : "") + (c_.program().rels[r].attrs[k].kind == ee::Kind::symbol ? '"' + field + '"' : field);
                }
                more += f + ").\n";
            }
        }
        INFO(text << "\n" << more);
        auto q = must(sql::parse_datalog(DECLS + more));
        q.rules.push_back(rule);
        sql::DatalogEngine e(must(ee::analyse(std::move(q))));
        must(e.run());
        return e;
    }

    void node(const std::vector<circuit::Reason>& nodes, const std::vector<std::vector<size_t>>& kids, size_t i)
    {
        using circuit::Reason;
        const Reason& n = nodes[i];
        INFO("node " << i);
        switch (n.kind) {
            case Reason::given: {
                REQUIRE(source_.facts.contains(fact(*n.relation, n.cells, "") + "."));
                REQUIRE(kids[i].empty());
                break;
            }
            case Reason::derived: {
                rules++;
                const auto& texts = c_.texts_of(n.rule);
                const auto there = std::ranges::find_if(texts, [&](const auto& t) { return source_.rules.contains(t); });
                REQUIRE(there != texts.end());
                const std::string& text = *there;
                std::vector<std::string> shown;
                for (const size_t k: kids[i]) {
                    const Reason& kid = nodes[k];
                    if (kid.kind == Reason::absent) {
                        absences++;
                    }
                    else if (kid.kind != Reason::aggregate) {
                        shown.push_back(fact(*kid.relation, kid.cells, "__"));
                    }
                }
                auto e = run(text, *n.relation, shown);
                std::vector<Word> row;
                for (const auto& x: n.cells) {
                    row.push_back(*x);
                }
                REQUIRE(std::ranges::contains(e.lines("got__"), c_.line(*n.relation, row)));
                break;
            }
            case Reason::again: REQUIRE(nodes[n.same].cells == n.cells); REQUIRE(nodes[n.same].relation == n.relation); break;
            case Reason::absent: REQUIRE(kids[i].empty()); break;
            case Reason::aggregate: {
                values++;
                if (n.what == "count" && !n.more) {
                    REQUIRE(kids[i].size() == size_t(flow::int_of_word(*n.cells.back())));
                }
                if (n.what == "min" || n.what == "max") {
                    REQUIRE(kids[i].size() == 1);
                }
                for (const size_t k: kids[i]) {
                    REQUIRE(nodes[k].kind == Reason::member);
                }
                break;
            }
            case Reason::member: break;
            default: FAIL("not looked at");
        }
    }
};

// Each row that is there has an explanation, and it holds; asking changes nothing.
TEST_CASE("why a row is there, and why another is not: random programs with recursions (W1, W2, W3)", "[circuit][why]")
{
    size_t rows = 0, rules = 0, shared = 0, values = 0, absences = 0, steep = 0, nots = 0, alone = 0, added = 0, taken = 0, tests = 0;
    for (const uint64_t seed: seeds(300)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        const size_t many = std::array<size_t, 3>{64, 0, 2}[seed % 3];
        std::map<std::string, int> once;
        const auto base = seed / 2 % 2 ? some_base(r, source, once, many, some_recursive_rule) : nullptr;
        Subject c = base ? Subject(base) : Subject(DECLS, many);
        if (seed % 2) {
            c.refuse(seed);
        }
        for (int step = 0; step < 4; step++) {
            for (size_t i = 1 + r.below(step ? 4 : 8); i > 0; i--) {
                if (!source.rules.empty() && r.one_in(3)) {
                    const auto it = std::next(source.rules.begin(), ptrdiff_t(r.below(source.rules.size())));
                    c.rule(*it, -1);
                    source.rules.erase(it);
                    continue;
                }
                const auto t = some_recursive_rule(r);
                if (!source.rules.contains(t) && ee::analyse(must(sql::parse_datalog(source.text() + t)))) {
                    c.rule(t, 1);
                    source.rules.insert(t);
                }
            }
            for (size_t i = r.below(step ? 6 : 20); i > 0; i--) {
                const auto& rel = RELS[r.one_in(4) ? r.below(RELS.size()) : r.below(INPUTS)];
                std::string f = rel.first + "(";
                for (size_t k = 0; k < rel.second.size(); k++) {
                    f += (k ? ", " : "") + constant(r, rel.second[k]);
                }
                f += ").";
                const bool there = source.facts.contains(f);
                there ? void(source.facts.erase(f)) : void(source.facts.insert(f));
                c.fact(f, there ? -1 : 1);
            }
            INFO("step " << step << "\nprogram:\n" << source.text());
            c.step();
            const auto want = reference(source);
            Checker checker(c, source, want);
            checker.few = seed % 2 ? 0 : 16;
            for (size_t rel = 0; rel < RELS.size(); rel++) {
                std::vector<std::vector<Word>> all;
                c->rows(rel, [&](auto row) { all.emplace_back(row.begin(), row.end()); });
                for (const auto& row: all) {
                    if (rel >= INPUTS && r.one_in(1 + all.size() / 3)) {
                        INFO(RELS[rel].first << " " << c.line(rel, row));
                        checker.check(rel, row);
                        rows++;
                    }
                }
            }
            for (size_t rel = INPUTS; rel < RELS.size(); rel++) {
                for (int n = 0; n < 4; n++) {
                    std::vector<std::optional<Word>> cells;
                    for (size_t k = 0; k < RELS[rel].second.size(); k++) {
                        cells.emplace_back();
                        if (!r.one_in(4)) {
                            cells.back() = RELS[rel].second[k] == 's' ? c->symbols().intern(std::string(1, char('a' + r.below(4)))) : flow::word_of_int(int64_t(r.below(6)) - 1);
                        }
                    }
                    bool there = false;
                    c->rows(rel, [&](auto row) { there |= Checker::like(cells, row); });
                    if (!there) {
                        checker.check_not(rel, cells);
                    }
                }
            }
            nots += checker.nots;
            alone += checker.alone;
            added += checker.added;
            taken += checker.taken;
            tests += checker.tests;
            // Nothing is left to do: asking gave nothing.
            c.step();
            c->changed([&](size_t) { FAIL("a question changed something"); });
            REQUIRE(c->stats().rows == 0);
            rules += checker.rules;
            shared += checker.shared;
            values += checker.values;
            absences += checker.absences;
            steep = std::max(steep, checker.steep);
        }
    }
    INFO(rows << " rows, " << rules << " rules, " << shared << " shared, " << values << " values, " << absences << " absences, depth " << steep);
    CHECK(rows > 1000);
    CHECK(rules > 1500);
    CHECK(shared > 100);
    CHECK(values > 100);
    CHECK(absences > 100);
    CHECK(steep > 5);
    INFO(nots << " not there, " << alone << " by one condition, " << added << " rows added, " << taken << " taken, " << tests << " tests");
    CHECK(nots > 1000);
    CHECK(added > 300);
    CHECK(taken > 50);
    CHECK(tests > 100);
}

TEST_CASE("why a row is there: what it costs, limits, refusals (W6)", "[circuit][why]")
{
    const std::string decls = ".decl edge(x: number, y: number)\n.decl path(x: number, y: number)\n.decl mark(x: number)\n.decl hit(x: number, y: number)\n";
    const auto made = [&](int size, int others) {
        auto c = std::make_unique<Subject>(decls);
        c->rule("path(x, y) :- edge(x, y).", 1);
        c->rule("path(x, z) :- path(x, y), edge(y, z).", 1);
        c->rule("hit(x, y) :- mark(x), edge(x, y).", 1);
        for (int i = 0; i < size; i++) {
            c->fact(std::format("edge({}, {}).", i, i + 1), 1);
        }
        for (int i = 0; i < others; i++) {
            c->fact(std::format("edge({}, {}).", 1'000'000 + 2 * i, 1'000'001 + 2 * i), 1);
        }
        c->fact("mark(5).", 1);
        c->step();
        return c;
    };
    const auto num = [](int64_t a, int64_t b) { return std::vector<Word>{flow::word_of_int(a), flow::word_of_int(b)}; };
    // A row found by indexes: the same among many.
    const auto small = made(10, 100), large = made(10, 5'000);
    const auto a = must((*small)->why(3, num(5, 6))), b = must((*large)->why(3, num(5, 6)));
    CHECK(a.nodes.size() == 3);
    CHECK(a.looked == b.looked);
    CHECK(b.looked < 5);
    // A long chain: a node a level, and the work grows with it, not with its square.
    const auto chain = made(400, 0);
    const auto all = must((*chain)->why(1, num(0, 400), {.nodes = 10'000}));
    CHECK(all.whole);
    CHECK(all.nodes.size() == 2 * 400);
    CHECK(all.looked < 20 * 400);
    // Fewer nodes, or fewer rows, than it takes: what is there is right, and what is missing is said.
    const auto some = must((*chain)->why(1, num(0, 400), {.nodes = 20}));
    CHECK_FALSE(some.whole);
    CHECK(some.nodes.size() <= 24);
    const auto few = must((*chain)->why(1, num(0, 400), {.rows = 10}));
    CHECK_FALSE(few.whole);
    CHECK(few.looked <= 10);

    CHECK(error_code((*chain)->why(1, num(400, 0)).error()) == ErrorCode::NOT_FOUND);

    // A row that is gone is still in an older run; what the head computes is compared too.
    Subject c(".decl a(x: number, y: number)\n.decl b(y: number)\n.decl p(z: number)\n.decl ask(x: number)\n");
    c.rule("p(y + 1) :- ask(x), a(x, y), b(y).", 1);
    c.rule("p(y * y) :- ask(x), a(x, y).", 1);
    for (int i = 0; i < 3000; i++) {
        c.fact(std::format("a({}, {}).", i % 2 ? 1 : i, i), 1);
    }
    c.fact("ask(1).", 1);
    c.fact("b(24).", 1);
    c.fact("a(1, 24).", 1);
    c.fact("a(1, -5).", 1);
    c.step();
    const Word row[] = {flow::word_of_int(25)};
    // 24 + 1 and 5 * 5 and -5 * -5: as each goes, the next.
    for (int i = 0; i < 3; i++) {
        const auto e = must(c->why(2, row));
        std::set<int64_t> by;
        for (const auto& n: e.nodes) {
            if (n.relation == 0) by.insert(flow::int_of_word(*n.cells[1]));
        }
        CHECK(by.size() == 1);
        const int64_t used = *by.begin();
        CHECK((used == 24 || used == -5 || used == 5));
        c.fact(used == 24 ? "b(24)." : std::format("a(1, {}).", used), -1);
        c.step();
    }
    CHECK(error_code(c->why(2, row).error()) == ErrorCode::NOT_FOUND);
    chain->fact("edge(7, 7).", 1);
    const auto early = (*chain)->why(1, num(0, 400));
    REQUIRE_FALSE(early);
    CHECK(std::string(early.error().message()).contains("a step first"));
}

// docs/datalog-events-design.md, 5: when a stage is done its relations are as the step leaves them, whatever
// the later ones share with them; and what the rules gave accounts for every row.
TEST_CASE("a step in stages, and what each rule gave", "[circuit]")
{
    size_t early = 0, given = 0, rounds = 0;
    for (const uint64_t seed: seeds(400)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        Subject c(DECLS, std::array<size_t, 3>{64, 0, 2}[seed % 3]);
        if (seed % 2) {
            c.refuse(seed);
        }
        c->watch(true);
        std::vector<size_t> stage(RELS.size());
        for (size_t i = INPUTS; i < RELS.size(); i++) {
            stage[i] = stage[i - 1] + r.below(2);
            c->set_stage(i, stage[i]);
        }
        std::map<std::pair<size_t, std::string>, int64_t> support;
        std::map<uint64_t, std::map<std::string, int64_t>> by_rule;
        std::set<uint64_t> there;
        for (int step = 0; step < 8; step++) {
            for (size_t i = r.below(step ? 4 : 8); i > 0; i--) {
                if (!source.rules.empty() && r.one_in(2)) {
                    const auto it = std::next(source.rules.begin(), ptrdiff_t(r.below(source.rules.size())));
                    const auto change = must(c.try_rule(*it, -1));
                    if (change.times == 0) {
                        there.erase(change.rule);
                    }
                    source.rules.erase(it);
                    continue;
                }
                const auto t = r.one_in(2) ? some_rule(r) : some_recursive_rule(r);
                if (!ee::analyse(must(sql::parse_datalog(source.text() + t)))) {
                    continue;
                }
                const auto of = [&](std::string_view text) {
                    size_t last = 0;
                    for (size_t i = 0; i < RELS.size(); i++) {
                        for (size_t at = 0; (at = text.find(RELS[i].first + "(", at)) != text.npos; at++) {
                            if (at == 0 || !std::isalnum(uint8_t(text[at - 1]))) {
                                last = std::max(last, stage[i]);
                            }
                        }
                    }
                    return last;
                };
                const size_t neck = t.find(" :- ");
                if (of(std::string_view(t).substr(neck)) > of(std::string_view(t).substr(0, neck))) {
                    continue;
                }
                if (const auto change = c.try_rule(t, 1)) {
                    source.rules.insert(t);
                    there.insert(change->rule);
                }
            }
            for (size_t i = r.below(step ? 6 : 20); i > 0; i--) {
                const auto& rel = RELS[r.one_in(3) ? r.below(RELS.size()) : r.below(INPUTS)];
                std::string f = rel.first + "(";
                for (size_t k = 0; k < rel.second.size(); k++) {
                    f += (k ? ", " : "") + constant(r, rel.second[k]);
                }
                f += ").";
                const bool is = source.facts.contains(f);
                is ? void(source.facts.erase(f)) : void(source.facts.insert(f));
                c.fact(f, is ? -1 : 1);
            }
            INFO("step " << step << "\nprogram:\n" << source.text());
            const auto want = reference(source);
            must(c->begin());
            for (size_t s = 0; s <= stage.back(); s++) {
                must(c->run(s));
                INFO("stage " << s);
                for (size_t rel = 0; rel < RELS.size() && stage[rel] <= s; rel++) {
                    INFO(RELS[rel].first);
                    REQUIRE(c.rows(rel) == want[rel]);
                    early += s < stage.back();
                }
                circuit::StageWatch w;
                w.gave = [&](uint64_t rule, size_t rel, std::span<const Word> row, int64_t by) {
                    REQUIRE(stage[rel] == s);
                    REQUIRE(by != 0);
                    support[{rel, c.line(rel, row)}] += by;
                    by_rule[rule][c.line(rel, row)] += by;
                    given++;
                };
                w.went_round = [&](size_t rel, uint64_t n) {
                    REQUIRE(stage[rel] == s);
                    REQUIRE(n > 0);
                    rounds++;
                };
                must(c->watched(s, w));
            }
            must(c->end());
            Subject plain(DECLS);
            for (const auto& f: source.facts) {
                plain.fact(f, 1);
            }
            plain.step();
            for (size_t rel = 0; rel < RELS.size(); rel++) {
                INFO(RELS[rel].first);
                Lines rows = plain.rows(rel);
                for (const auto& [at, n]: support) {
                    REQUIRE(n >= 0);
                    if (at.first == rel && n > 0) {
                        rows.insert(at.second);
                    }
                }
                REQUIRE(c.rows(rel) == rows);
                REQUIRE(rows == want[rel]);
            }
            for (const auto& [rule, rows]: by_rule) {
                for (const auto& [row, n]: rows) {
                    REQUIRE((there.contains(rule) ? n >= 0 : n == 0));
                }
            }
        }
    }
    CHECK(early > 1000);
    CHECK(given > 3000);
    CHECK(rounds > 150);
}

// docs/datalog-events-design.md, 6.
TEST_CASE("recursions that are cut by a budget and go on (E6)", "[circuit]")
{
    size_t cuts = 0, apart = 0, sound = 0, old = 0, changed = 0;
    for (const uint64_t seed: seeds(400)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        const circuit::Options options{.many = std::array<size_t, 3>{64, 0, 2}[seed % 3]};
        Subject c(DECLS, options);
        if (seed % 2) {
            c.refuse(seed);
        }
        // Declared before the rules, or when there are some, which may be there twice.
        const int declared = r.one_in(2) ? -1 : int(r.below(4));
        std::map<std::string, int> times;
        bool copies = false;
        const auto declare = [&] {
            for (size_t i = INPUTS; i < RELS.size(); i++) {
                if (!r.one_in(4)) {
                    must(c->set_budget(i, 1 + r.below(2)));
                    copies = true;
                }
            }
        };
        if (declared < 0) {
            declare();
        }
        std::vector<Lines> before(RELS.size());
        bool only_more = true;              // since it was last finished
        // A chain that takes many levels, and who reads it; a third of the programs only grow.
        const bool plain = seed % 3 == 0;
        const auto put = [&](const std::string& t) {
            c.rule(t, 1);
            if (times[t]++ == 0) {
                source.rules.insert(t);
            }
            if (r.one_in(3)) {
                c.rule(t, 1);
                times[t]++;
            }
        };
        put("d1(x, y) :- e(x, y).");
        put("d1(x, z) :- d1(x, y), e(y, z).");
        if (!plain) {
            put(r.one_in(2) ? "d0(x, \"a\") :- u(x), !d1(x, _)." : "d0(x, \"a\") :- e(x, _), c = count : { d1(x, _) }, c < 3.");
            put("d4() :- d0(x, _), d1(_, x).");
        }
        for (int i = 0; i < 12; i++) {
            const auto f = std::format("e({}, {}).", i, i + 1);
            c.fact(f, 1);
            source.facts.insert(f);
        }
        const auto look = [&](const std::vector<Lines>& want) {
            std::set<size_t> part, on_old;
            c->unfinished([&](size_t rel, bool is_old) { (is_old ? on_old : part).insert(rel); });
            REQUIRE(c->finished() == part.empty());
            size_t tails = 0;
            c->tails([&](size_t rel, uint64_t level, uint64_t rows) {
                REQUIRE(part.contains(rel));
                REQUIRE(level > 0);
                REQUIRE(rows > 0);
                tails++;
            });
            REQUIRE((tails > 0) == !c->finished());
            for (size_t rel = 0; rel < RELS.size(); rel++) {
                INFO(RELS[rel].first);
                const auto is = c.rows(rel);
                c->changes(rel, [&](auto row, int64_t w) {
                    const auto l = c.line(rel, row);
                    REQUIRE((w == 1 ? before[rel].insert(l).second : w == -1 && before[rel].erase(l) == 1));
                });
                REQUIRE(before[rel] == is);
                if (!part.contains(rel) && !on_old.contains(rel)) {
                    REQUIRE(is == want[rel]);
                    apart += !c->finished();
                }
                else if (!on_old.contains(rel) && only_more) {
                    REQUIRE(std::ranges::includes(want[rel], is));
                    sound++;
                }
                old += on_old.contains(rel);
            }
            cuts += !c->finished();
        };
        for (int step = 0; step < 10; step++) {
            for (size_t i = r.below(step ? 3 : 8); i > 0; i--) {
                if (!source.rules.empty() && r.one_in(2)) {
                    const auto it = std::next(source.rules.begin(), ptrdiff_t(r.below(source.rules.size())));
                    c.rule(*it, -1);
                    if (--times[*it] > 0) {
                        continue;
                    }
                    source.rules.erase(it);
                    only_more = false;
                    changed += !c->finished();
                    continue;
                }
                const auto t = some_recursive_rule(r);
                if ((plain && (t.contains('!') || t.contains("count"))) || !ee::analyse(must(sql::parse_datalog(source.text() + t)))) {
                    continue;
                }
                INFO("rule: " << t << "\nprogram:\n" << source.text());
                c.rule(t, 1);
                if (times[t]++ == 0) {
                    source.rules.insert(t);
                }
                if (r.one_in(3)) {
                    c.rule(t, 1);
                    times[t]++;
                }
                only_more &= !t.contains('!') && !t.contains("count");
                changed += !c->finished();
            }
            for (size_t i = r.below(step ? 6 : 20); i > 0; i--) {
                const auto& rel = RELS[r.one_in(3) ? r.below(RELS.size()) : r.below(INPUTS)];
                std::string f = rel.first + "(";
                for (size_t k = 0; k < rel.second.size(); k++) {
                    f += (k ? ", " : "") + constant(r, rel.second[k]);
                }
                f += ").";
                if (r.one_in(4)) {
                    const size_t at = r.below(12);
                    f = std::format("e({}, {}).", at, at + 1);
                }
                const bool there = source.facts.contains(f);
                if (there && plain) {
                    continue;
                }
                there ? void(source.facts.erase(f)) : void(source.facts.insert(f));
                only_more &= !there;
                c.fact(f, there ? -1 : 1);
            }
            // A negation that is not cut may take rows away when more come.
            for (const auto& t: source.rules) {
                only_more &= !t.contains('!') && !t.contains("count");
            }
            INFO("step " << step << "\nprogram:\n" << source.text());
            const auto want = reference(source);
            if (step == declared) {
                declare();
            }
            c.step();
            look(want);
            for (int more = 0; !c->finished() && r.one_in(2); more++) {
                c.step();
                look(want);
            }
            only_more |= c->finished();
            if (step % 5 == 4) {
                for (int more = 0; !c->finished(); more++) {
                    REQUIRE(more < 1000);
                    c.step();
                    look(want);
                }
                only_more = true;
                Subject fresh(DECLS, options);
                if (copies) {
                    must(fresh->set_budget(INPUTS, 1));
                    must(fresh->set_budget(INPUTS, {}));
                }
                for (const auto& t: source.rules) {
                    fresh.rule(t, 1);
                }
                for (const auto& f: source.facts) {
                    fresh.fact(f, 1);
                }
                fresh.step();
                auto is = c->sizes(), as = fresh->sizes();
                // `_` leaves one partial match for each level that the rows it stands for have, and
                // levels depend on the history.
                if (std::ranges::any_of(source.rules, [](const auto& t) { return t.contains('_'); })) {
                    is.tokens = as.tokens = is.waiting = as.waiting = 0;
                }
                REQUIRE(is == as);
            }
        }
        // Nothing is left of the rules when all are gone.
        for (const auto& t: source.rules) {
            for (; times[t] > 0; times[t]--) {
                c.rule(t, -1);
            }
        }
        for (const auto& f: source.facts) {
            c.fact(f, -1);
        }
        for (c.step(); !c->finished(); c.step()) {
        }
        REQUIRE(c->sizes() == Subject(DECLS)->sizes());
    }
    INFO(cuts << " cuts, " << apart << " relations apart, " << sound << " sound, " << old << " on old, " << changed << " rules meanwhile");
    CHECK(cuts > 300);
    CHECK(apart > 300);
    CHECK(sound > 100);
    CHECK(old > 100);
    CHECK(changed > 100);
}

// What a negation and an aggregate ask of a recursion that is cut: what it was when last finished.
TEST_CASE("a cut recursion is asked for what it was when it was finished (E6)", "[circuit]")
{
    const std::string decls = ".decl edge(x: number, y: number)\n.decl path(x: number, y: number)\n.decl ask(x: number, y: number)\n"
                              ".decl apart(x: number, y: number)\n.decl ends(x: number, n: number)\n.decl alone(x: number)\n";
    const bool late = GENERATE(false, true);
    Subject c(decls);
    c.rule("path(x, y) :- edge(x, y).", 1);
    c.rule("path(x, z) :- path(x, y), edge(y, z).", 1);
    c.rule("apart(x, y) :- ask(x, y), !path(x, y).", 1);            // the whole row
    c.rule("alone(x) :- ask(x, _), !path(x, _).", 1);               // a part of it
    c.rule("ends(x, n) :- ask(x, _), n = count : { path(x, _) }.", 1);
    if (!late) {
        must(c->set_budget(1, 2));
    }
    for (int i = 1; i < 4; i++) {
        c.fact(std::format("edge({}, {}).", i, i + 1), 1);
    }
    while (c.step(), !c->finished()) {
    }
    c.fact("ask(1, 4).", 1);
    c.fact("ask(1, 9).", 1);
    c.fact("ask(0, 4).", 1);
    c.step();
    const Lines apart{"1\t9", "0\t4"}, alone{"0"}, ends{"1\t3", "0\t0"};
    CHECK(c.rows(3) == apart);
    CHECK(c.rows(5) == alone);
    CHECK(c.rows(4) == ends);
    if (late) {
        must(c->set_budget(1, 2));
        c.step();
        CHECK(c->finished());
        for (size_t rel = 0; rel < 6; rel++) {
            c->changes(rel, [&](auto, int64_t) { FAIL("a budget changes no row"); });
        }
    }
    // Longer on both sides: 0 has paths at once, but nobody hears of them before all are found.
    c.fact("edge(0, 1).", 1);
    for (int i = 4; i < 9; i++) {
        c.fact(std::format("edge({}, {}).", i, i + 1), 1);
    }
    size_t cuts = 0;
    for (c.step(); !c->finished(); c.step(), cuts++) {
        CHECK(c.rows(1).contains("0\t1"));
        CHECK(c.rows(3) == apart);
        CHECK(c.rows(5) == alone);
        CHECK(c.rows(4) == ends);
    }
    CHECK(cuts >= 2);
    CHECK(c.rows(3).empty());
    CHECK(c.rows(5).empty());
    CHECK(c.rows(4) == Lines{"1\t8", "0\t9"});
}

TEST_CASE("a closure: an edge costs what it adds, circles do not hold themselves up (R3)", "[circuit]")
{
    const std::string decls = ".decl edge(x: number, y: number)\n.decl path(x: number)\n";
    // From 0 along a chain of `size`; a shortcut to its middle, then new ends; then a circle cut off.
    const auto rows = [&](int size) {
        Subject c(decls);
        c.rule("path(0).", 1);
        c.rule("path(y) :- path(x), edge(x, y).", 1);
        for (int i = 0; i < size; i++) {
            c.fact(std::format("edge({}, {}).", i, i + 1), 1);
        }
        c.step();
        CHECK(c->size(1) == size_t(size) + 1);
        CHECK(c->stats().rounds >= uint64_t(size));
        c.fact(std::format("edge(0, {}).", size / 2), 1);
        c.step();
        const uint64_t shortcut = c->stats().rows;
        c->changes(1, [&](auto, int64_t) { FAIL("the shortcut changes nothing"); });
        c.fact(std::format("edge({}, {}).", size, 1'000'000), 1);
        c.step();
        const uint64_t end = c->stats().rows;
        CHECK(c->size(1) == size_t(size) + 2);
        // Back to the middle: a circle. Then all ways into it go.
        c.fact(std::format("edge(1000000, {}).", size / 2), 1);
        c.step();
        c.fact(std::format("edge(0, {}).", size / 2), -1);
        c.fact(std::format("edge({}, {}).", size / 2 - 1, size / 2), -1);
        c.step();
        CHECK(c->size(1) == size_t(size / 2));
        return std::pair{shortcut, end};
    };
    const auto small = rows(10), large = rows(1'000);
    INFO(small.first << ", " << small.second << " rows, then " << large.first << ", " << large.second);
    CHECK(large.first <= 2 * small.first);
    CHECK(large.second <= 2 * small.second);
}

TEST_CASE("closures of small graphs whose edges come and go (R1, R2)", "[circuit]")
{
    // Three ways to the same closure: by an edge, by two paths, by two relations in turn. Rows with
    // many derivations of many lengths, most of them on circles.
    const std::string decls = ".decl e(x: number, y: number)\n.decl p(x: number, y: number)\n.decl q(x: number, y: number)\n"
                              ".decl odd(x: number, y: number)\n.decl even(x: number, y: number)\n";
    for (const uint64_t seed: seeds(60)) {
        Random r{std::mt19937_64(seed)};
        Subject c(decls, std::array<size_t, 3>{64, 0, 2}[seed % 3]);
        if (seed % 2) {
            c.refuse(seed);
        }
        for (const char* rule: {"p(x, y) :- e(x, y).", "p(x, z) :- p(x, y), e(y, z).", "q(x, y) :- e(x, y).", "q(x, z) :- q(x, y), q(y, z).",
                                "odd(x, y) :- e(x, y).", "odd(x, z) :- even(x, y), e(y, z).", "even(x, z) :- odd(x, y), odd(y, z), x != 9.",
                                "even(x, z) :- odd(x, y), e(y, z)."}) {
            c.rule(rule, 1);
        }
        const int n = 3 + int(r.below(4));
        std::set<std::pair<int, int>> edges;
        for (int step = 0; step < 60; step++) {
            for (size_t i = 1 + r.below(3); i > 0; i--) {
                const std::pair e{int(r.below(size_t(n))), int(r.below(size_t(n)))};
                // About as many edges as nodes: ways are few, and going, many rows lose theirs.
                const bool there = edges.contains(e) || (int(edges.size()) > n + 1 && !edges.empty());
                const auto x = there && !edges.contains(e) ? *std::next(edges.begin(), ptrdiff_t(r.below(edges.size()))) : e;
                c.fact(std::format("e({}, {}).", x.first, x.second), there ? -1 : 1);
                there ? void(edges.erase(x)) : void(edges.insert(x));
            }
            c.step();
            // By length: odd and even walks, till nothing is new.
            std::set<std::pair<int, int>> walk[2], now(edges);
            for (int len = 1; len <= 2 * n * n; len++) {
                walk[len % 2].insert(now.begin(), now.end());
                std::set<std::pair<int, int>> next;
                for (const auto& [x, y]: now) {
                    for (const auto& [u, v]: edges) {
                        if (u == y) {
                            next.emplace(x, v);
                        }
                    }
                }
                now = std::move(next);
            }
            const auto lines = [](const auto& a, const auto& b) {
                Lines l;
                for (const auto* s: {&a, &b}) {
                    for (const auto& [x, y]: *s) {
                        l.insert(std::format("{}\t{}", x, y));
                    }
                }
                return l;
            };
            INFO("seed " << seed << ", step " << step);
            REQUIRE(c.rows(1) == lines(walk[0], walk[1]));
            REQUIRE(c.rows(2) == lines(walk[0], walk[1]));
            REQUIRE(c.rows(3) == lines(walk[1], walk[1]));
            REQUIRE(c.rows(4) == lines(walk[0], walk[0]));
        }
    }
}

TEST_CASE("a recursion without an end is stopped", "[circuit]")
{
    circuit::Program p({.rounds = 100});
    must(p.declare(must(sql::parse_datalog(".decl n(x: number)\n", "d"))));
    must(p.add(must(sql::parse_datalog("n(0).", "r")).rules.at(0), "r"));
    must(p.add(must(sql::parse_datalog("n(x + 1) :- n(x).", "r")).rules.at(0), "r"));
    const auto r = p.step();
    REQUIRE_FALSE(r);
    CHECK(r.error().message() == "a recursion went on for more than 100 levels, over n");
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
    CHECK(message("d1(x, z) :- d1(x, y), e(y, z).", -1) == "9:1: there is no such rule to take away");
    // Without it the circuit goes on.
    c.rule("d1(x, y) :- e(x, y).", 1);
    c.fact("e(1, 2).", 1);
    c.step();
    CHECK(c.rows(4) == Lines{"1\t2"});
}

// A program changed by texts, as a model does it.
struct Changing {
    circuit::Program p;

    explicit Changing(const std::string& decls = "", size_t many = 64): p({.many = many}) { declare(decls); }
    void declare(const std::string& text) { must(p.declare(must(sql::parse_datalog(text, "decls")))); }
    static ee::Rule read(const std::string& rule) { return must(sql::parse_datalog(rule, "rule")).rules.at(0); }

    // The notes, or the error, a line each.
    static std::string told(const Expected<std::vector<circuit::Note>>& r)
    {
        std::string s = r ? "" : "! " + std::string(r.error().message());
        if (r) {
            for (const auto& n: *r) {
                s += (s.empty() ? "" : "\n") + n.text;
            }
        }
        return s;
    }
    std::string add(const std::string& rule, const std::string& file = "r") { return told(p.add(read(rule), file)); }
    std::string check(const std::string& rule) { return told(p.check(read(rule), "r")); }
    std::string remove(const std::string& rule)
    {
        const auto r = p.remove(read(rule), "r");
        return r ? "" : "! " + std::string(r.error().message());
    }
    std::string notes() const { return told(p.notes()); }
    // A fact as a row, not as a rule without a body.
    void fact(const std::string& text, int weight)
    {
        const auto rule = read(text);
        const auto id = size_t(p.declared().find_rel(rule.head.rel));
        std::vector<Word> row;
        ee::SymbolTable none;
        for (size_t i = 0; i < rule.head.args.size(); i++) {
            const auto kind = p.declared().rels[id].attrs[i].kind;
            const auto& x = *rule.head.args[i];
            const std::string number = x.op == ee::ExprOp::functor ? "-" + x.args[0]->text : x.text;
            row.push_back(kind == ee::Kind::symbol ? p.circuit().symbols().intern(x.text)
                                                   : circuit::word_of(kind, *ee::parse(kind, number, none)));
        }
        must(p.circuit().change(id, row, weight));
    }
    std::string line(size_t id, std::span<const Word> row)
    {
        std::string s = row.empty() ? "()" : "";
        for (size_t c = 0; c < row.size(); c++) {
            s += (c ? "\t" : "") + (p.declared().rels[id].attrs[c].kind == ee::Kind::symbol
                                        ? std::string(p.circuit().symbols().text(row[c])) : std::to_string(flow::int_of_word(row[c])));
        }
        return s;
    }
    Lines rows(const std::string& rel)
    {
        const auto id = size_t(p.declared().find_rel(rel));
        Lines l;
        p.circuit().rows(id, [&](auto row) { l.insert(line(id, row)); });
        return l;
    }
};

TEST_CASE("a program's history does not matter: relations that come late, rules refused (P1)", "[circuit]")
{
    std::vector<std::string> decls;
    for (size_t at = 0; at < DECLS.size();) {
        const size_t end = DECLS.find('\n', at);
        decls.push_back(DECLS.substr(at, end + 1 - at));
        at = end + 1;
    }
    size_t refused = 0;
    for (const uint64_t seed: seeds(150)) {
        INFO("seed " << seed);
        Random r{std::mt19937_64(seed)};
        Source source{DECLS, {}, {}};
        Changing c;
        const bool by_rows = r.one_in(2);       // facts as rows, or as rules
        std::vector<Lines> before(RELS.size());
        const auto change = [&](const std::string& rule, bool in, bool fact = false) {
            for (size_t i = 0; i < RELS.size(); i++) {
                if (rule.contains(RELS[i].first + "(") && c.p.declared().find_rel(RELS[i].first) < 0) {
                    c.declare(decls[i]);
                }
            }
            if (fact && by_rows) {
                c.fact(rule, in ? 1 : -1);
                return std::string();
            }
            return in ? c.add(rule) : c.remove(rule);
        };
        for (int step = 0; step < 6; step++) {
            for (size_t i = 1 + r.below(6); i > 0; i--) {
                const bool fact = r.one_in(2);
                const auto t = fact ? some_fact(r) : some_recursive_rule(r);
                if (fact) {
                    const bool there = source.facts.contains(t);
                    REQUIRE_FALSE(change(t, !there, true).starts_with("!"));
                    there ? void(source.facts.erase(t)) : void(source.facts.insert(t));
                }
                else if (change(t, true).starts_with("!")) {
                    refused++;
                }
                else {
                    source.rules.insert(t);
                }
                if (!source.rules.empty() && r.one_in(3)) {
                    const auto it = std::next(source.rules.begin(), ptrdiff_t(r.below(source.rules.size())));
                    REQUIRE(change(*it, false).empty());
                    source.rules.erase(it);
                }
            }
            must(c.p.step());
            INFO("step " << step << "\n" << source.text());
            const auto want = reference(source);
            Changing fresh(DECLS);
            for (const auto& t: source.rules) {
                fresh.add(t);
            }
            for (const auto& t: source.facts) {
                by_rows ? fresh.fact(t, 1) : void(fresh.add(t));
            }
            must(fresh.p.step());
            for (size_t i = 0; i < RELS.size(); i++) {
                INFO(RELS[i].first);
                const int id = c.p.declared().find_rel(RELS[i].first);
                REQUIRE((id < 0 ? Lines{} : c.rows(RELS[i].first)) == want[i]);
                if (id >= 0) {
                    c.p.circuit().changes(size_t(id), [&](auto row, int64_t w) {
                        const auto l = c.line(size_t(id), row);
                        REQUIRE((w == 1 ? before[i].insert(l).second : w == -1 && before[i].erase(l) == 1));
                    });
                }
                REQUIRE(before[i] == want[i]);
            }
            auto now = c.p.circuit().sizes(), then = fresh.p.circuit().sizes();
            if (forgets(analysed(source.text()))) {
                now.tokens = then.tokens = now.waiting = then.waiting = 0;
            }
            REQUIRE(now == then);
            REQUIRE(c.p.rules() == fresh.p.rules());
        }
    }
    CHECK(refused > 20);
}

TEST_CASE("what a program says of a rule: refusals and notes", "[circuit]")
{
    Changing c(".decl takes(who: symbol, what: symbol)\n.input takes\n.decl person(who: symbol)\n.decl risk(who: symbol)\n"
               ".output risk\n.decl busy(who: symbol)\n.decl free(who: symbol)\n.decl many(n: number)\n");
    const std::string risk = "risk(x) :- takes(x, \"aspirin\"), takes(x, \"warfarin\").";
    SECTION("a good rule is met with silence")
    {
        CHECK(c.add(risk) == "");
        CHECK(c.notes() == "");
    }
    SECTION("a name that is not there")
    {
        CHECK(c.add("risk(x) :- takse(x, _).") == "! r:1:12: relation 'takse' is not declared; did you mean 'takes'?");
        CHECK(c.add("risk(x) :- weather(x, _).") == "! r:1:12: relation 'weather' is not declared");
        CHECK(c.p.rules() == 0);
    }
    SECTION("the same rule again, by other names of variables")
    {
        CHECK(c.add(risk, "first") == "");
        CHECK(c.add("risk(y) :- takes(y, \"aspirin\"), takes(y, \"warfarin\").") == "r:1:1: the rule is there already (first:1:1)");
        CHECK(c.p.rules() == 1);
        CHECK(c.remove(risk) == "");
        CHECK(c.p.rules() == 1);
        CHECK(c.remove(risk) == "");
        CHECK(c.p.rules() == 0);
        CHECK(c.remove(risk) == "! r:1:1: there is no such rule to take away");
    }
    SECTION("a relation that nothing fills, until something does")
    {
        const std::string note = "r:1:1: nothing fills 'person': no rule, no fact, and it is no input";
        CHECK(c.add("risk(x) :- person(x), takes(x, _).") == note);
        CHECK(c.notes() == note);
        CHECK(c.add("person(\"ann\").") == "");
        CHECK(c.notes() == "");
        CHECK(c.remove("person(\"ann\").") == "");
        CHECK(c.notes() == note);
    }
    SECTION("a relation that nothing reads")
    {
        CHECK(c.add("person(x) :- takes(x, _).") == "r:1:1: no rule reads 'person', and it is no output");
        CHECK(c.add("risk(x) :- person(x).") == "");
        CHECK(c.notes() == "");
    }
    SECTION("a product")
    {
        const std::string note = "r:1:1: nothing joins takes(x, \"a\") with takes(y, \"b\"): each match of the one meets each of the other";
        CHECK(c.add("risk(x) :- takes(x, \"a\"), takes(y, \"b\").") == note);
        CHECK(c.notes() == note);
        CHECK(c.remove("risk(x) :- takes(x, \"a\"), takes(y, \"b\").") == "");
        CHECK(c.notes() == "");
        CHECK(c.add("risk(x) :- takes(x, \"a\"), takes(y, \"b\"), x < y.") == "");
        CHECK(c.add("risk(x) :- takes(x, \"a\"), takes(\"ann\", \"b\").") == "");
        CHECK(c.add("risk(x) :- takes(x, a), takes(y, b), takes(a, b).") == "");
    }
    SECTION("a circle through a negation, by way of another file's rule")
    {
        CHECK(c.add("busy(x) :- takes(x, _), free(x).", "old") == "old:1:1: nothing fills 'free': no rule, no fact, and it is no input\n"
                                                                "old:1:1: no rule reads 'busy', and it is no output");
        const auto sizes = c.p.circuit().sizes();
        CHECK(c.add("free(x) :- takes(x, _), !busy(x).") == "! r:1:1: the rule closes a circle through a negation:\n"
                                                           "  free reads busy, negated (r:1:1)\n"
                                                           "  busy reads free (old:1:1)");
        CHECK(c.p.circuit().sizes() == sizes);
        CHECK(c.p.rules() == 1);
    }
    SECTION("circles through an aggregate, and through nothing but rules")
    {
        CHECK(c.add("many(n) :- n = count : { many(_) }.") == "! r:1:1: the rule closes a circle through an aggregate:\n"
                                                             "  many reads many in an aggregate (r:1:1)");
        CHECK(c.add("risk(x) :- risk(x), takes(x, _).") == "");
    }
    SECTION("asked before it is added, and nothing done")
    {
        const auto sizes = c.p.circuit().sizes();
        CHECK(c.check("person(x) :- takes(x, _), y = count : { takes(x, _) }, y > 1.") == "r:1:1: no rule reads 'person', and it is no output");
        CHECK(c.p.circuit().sizes() == sizes);
        CHECK(c.p.rules() == 0);
        CHECK(c.notes() == "");
    }
    SECTION("declarations")
    {
        const auto again = c.p.declare(must(sql::parse_datalog(".decl fresh(x: number)\n.decl risk(x: number)\n", "more")));
        REQUIRE_FALSE(again);
        CHECK(again.error().message() == "more:2:7: relation 'risk' is declared already");
        CHECK(c.p.declared().find_rel("fresh") < 0);
    }
}

TEST_CASE("the relations' order: chains either way, and many moves to one place (P4)", "[circuit]")
{
    const auto right = [](const circuit::Ranks& ranks) {
        std::set<size_t> all;
        for (size_t i = 0; i < ranks.size(); i++) {
            all.insert(ranks[i]);
            for (const auto& [read, times]: ranks.reads(i)) {
                if (ranks[read] >= ranks[i]) {
                    return false;
                }
            }
        }
        return all.size() == ranks.size() && *all.rbegin() < circuit::Ranks::SPACE;
    };
    const size_t n = 50'000;
    for (const bool up: {true, false}) {
        circuit::Ranks chain;
        for (size_t i = 0; i < n; i++) {
            chain.add();
        }
        for (size_t i = 0; i + 1 < n; i++) {
            const size_t at = up ? i : n - 2 - i;
            chain.use(at, at + 1);
        }
        CHECK(right(chain));
        CHECK(chain.looked_at() <= 3 * n);
        chain.use(n - 1, 0);
        REQUIRE(chain.circle());
        CHECK(chain.circle()->size() == n);
    }
    // Each right below the same one, and right above another: the room there is made again and again.
    circuit::Ranks one;
    const size_t first = one.add(), top = one.add();
    size_t changed = 0;
    for (size_t i = 0; i < n; i++) {
        const size_t r = one.add();
        one.use(r, first);
        one.use(top, r);
        changed += one.moved().size();
    }
    CHECK(right(one));
    CHECK(changed < 100 * n);
}

TEST_CASE("a rule in or out costs the same among ten relations and ten thousand (P4)", "[circuit]")
{
    auto looked = [](int relations) {
        std::string decls = ".decl z(x: number)\n.input z\n";
        for (int i = 0; i < relations; i++) {
            decls += std::format(".decl p{}(x: number)\n", i);
        }
        Changing c(decls);
        for (int i = 0; i < relations; i++) {
            c.add(std::format("p{}(x) :- z(x), x > {}.", i, i));
        }
        const uint64_t before = c.p.circuit().ordered();
        // Against the order they were declared in, between the ends of it.
        c.add(std::format("p0(x) :- p{}(x), !p{}(x).", relations - 1, relations / 2));
        c.remove(std::format("p0(x) :- p{}(x), !p{}(x).", relations - 1, relations / 2));
        c.add(std::format("p{}(x) :- p1(x).", relations - 1));
        return c.p.circuit().ordered() - before;
    };
    CHECK(looked(10'000) == looked(10));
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

TEST_CASE("extremes of texts are by their text, witnesses the least of equal rows", "[circuit]")
{
    Subject c(".decl s(x: number, t: symbol)\n.decl r(t: symbol, x: number)\n.decl q(t: symbol, x: number)\n");
    c.rule("r(t, x) :- t = max v : { s(x, v) }.", 1);
    c.rule("q(t, x) :- t = min v : { s(x, v) }.", 1);
    for (const char* f: {"s(1, \"m\").", "s(2, \"z\").", "s(3, \"a\").", "s(4, \"b\").", "s(5, \"a\").", "s(6, \"z\")."}) {
        c.fact(f, 1);
    }
    c.step();
    CHECK(c.rows(1) == Lines{"z\t2"});
    CHECK(c.rows(2) == Lines{"a\t3"});
    c.fact("s(2, \"z\").", -1);
    c.fact("s(3, \"a\").", -1);
    c.step();
    CHECK(c.rows(1) == Lines{"z\t6"});
    CHECK(c.rows(2) == Lines{"a\t5"});
    c.fact("s(6, \"z\").", -1);
    c.fact("s(5, \"a\").", -1);
    c.step();
    CHECK(c.rows(1) == Lines{"m\t1"});
    CHECK(c.rows(2) == Lines{"b\t4"});
}

TEST_CASE("the witnesses of equal extremes are the least, texts by their text", "[circuit]")
{
    // Symbols are made in an order that is not their texts'.
    Subject c(".decl s(k: number, v: number, t: symbol, n: number)\n.decl a(k: number, v: number, t: symbol, n: number)\n"
              ".decl b(k: number, v: number, t: symbol, n: number)\n.decl i(v: number, k: number)\n");
    c.rule("a(k, v, t, n) :- s(k, _, _, _), v = max x : { s(k, x, t, n) }.", 1);
    c.rule("b(k, v, t, n) :- s(k, _, _, _), v = min x : { s(k, x, t, n) }.", 1);
    c.rule("i(v, k) :- v = max x : { s(k, x, _, _) }.", 1);
    for (const char* f: {"s(1, 5, \"z\", 1).", "s(1, 5, \"b\", 9).", "s(1, 5, \"b\", 7).", "s(1, 5, \"y\", 2).", "s(1, 4, \"a\", 0).", "s(2, 5, \"q\", 3)."}) {
        c.fact(f, 1);
    }
    c.step();
    CHECK(c.rows(1) == Lines{"1\t5\tb\t7", "2\t5\tq\t3"});
    CHECK(c.rows(2) == Lines{"1\t4\ta\t0", "2\t5\tq\t3"});
    CHECK(c.rows(3) == Lines{"5\t1"});
    c.fact("s(1, 4, \"a\", 0).", -1);
    c.fact("s(1, 5, \"b\", 7).", -1);
    c.step();
    CHECK(c.rows(1) == Lines{"1\t5\tb\t9", "2\t5\tq\t3"});
    CHECK(c.rows(2) == c.rows(1));
    c.fact("s(1, 5, \"a\", 8).", 1);
    c.step();
    CHECK(c.rows(1) == Lines{"1\t5\ta\t8", "2\t5\tq\t3"});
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

TEST_CASE("a rule that comes again before a step has its number, with a history and without", "[circuit]")
{
    const std::string decls = ".decl e(x: number, y: number)\n.decl r(x: number, y: number)\n.decl s(x: number, y: number)\n";
    const auto rule = [&](const std::string& text) { return analysed(decls + text).program.rules.at(0); };
    for (const bool history: {false, true}) {
        INFO("history " << history);
        Subject c(decls);
        c->set_history(history);
        c.rule("r(x, y) :- e(x, y).", 1);
        c.rule("s(x, y) :- r(x, y).", 1);
        const auto on = rule("r(x, z) :- s(x, y), e(y, z).");
        const uint64_t number = must(c->change_rule(on, 1)).rule;
        for (int x = 0; x < 5; x++) {
            const Word row[] = {flow::word_of_int(x), flow::word_of_int(x + 1)};
            must(c->change(0, row, 1));
        }
        c.step();
        c->revive(true);
        // Its recursion is not closed when it comes, and so its form is another; the rule that closes it comes after.
        must(c->change_rule(on, -1));
        c.rule("s(x, y) :- r(x, y).", -1);
        CHECK(must(c->change_rule(on, 1)).rule == number);
        c.rule("s(x, y) :- r(x, y).", 1);
        // One that somebody gave meanwhile, and that was refused, was never there.
        must(c->change_rule(on, -1));
        c->revive(false);
        const uint64_t other = must(c->change_rule(on, 1)).rule;
        CHECK(other != number);
        must(c->change_rule(on, -1));
        c->never(other);
        c->revive(true);
        CHECK(must(c->change_rule(on, 1)).rule == number);
        const uint64_t rows = c->stats().rows;
        const Lines were = c.rows(1);
        CHECK(were.size() == 15);
        c.step();
        CHECK(c.rows(1) == were);
        CHECK(c->stats().rows <= rows);
        // The step is done: what it took out is gone for good.
        must(c->change_rule(on, -1));
        c.step();
        CHECK(c.rows(1).size() == 5);
        CHECK(must(c->change_rule(on, 1)).rule != number);
        c.step();
        CHECK(c.rows(1) == were);
    }
}

TEST_CASE("a step asks whether to go on, and what the tables take is told", "[circuit]")
{
    Subject c(".decl e(x: number, y: number)\n.decl r(x: number, y: number)\n.decl s(t: symbol)\n");
    c.rule("r(x, y) :- e(x, y).", 1);
    c.rule("r(x, z) :- r(x, y), e(y, z).", 1);
    c->set_history(true);
    const auto road = [&](int64_t x, int64_t weight) {
        const Word row[] = {flow::word_of_int(x), flow::word_of_int(x + 1)};
        must(c->change(0, row, weight));
    };
    for (int x = 0; x < 10; x++) {
        road(x, 1);
    }
    c.step();
    const Lines before = c.rows(1);
    const size_t small = c->bytes();

    size_t asked = 0, rows = 0;
    c->set_poll([&](size_t n) -> Expected<void> {
        rows += n;
        asked += n > 0;
        return asked < 3 ? Expected<void>{} : make_error(ErrorCode::CONFLICT, "enough");
    });
    c->hold();
    for (int x = 10; x < 1000; x++) {
        road(x, 1);
    }
    const auto st = c->step();
    REQUIRE(!st);
    CHECK(to_string(st.error()).find("enough") != std::string::npos);
    CHECK(asked >= 3);
    CHECK(rows >= 3 * 65536);
    CHECK(c.rows(1) == before);
    c.step();                                   // what was given for it went with it
    CHECK(c.rows(1) == before);

    // An error may come wherever it asks, the tables' turns among them: the step does not go on to its end.
    size_t in_all = 0;
    for (size_t at = 1; at == 1 || at <= in_all; at = std::max(at + 1, at * 5 / 4)) {
        INFO("asked for the " << at << "th time, of " << in_all);
        size_t times = 0, turns = 0;
        bool now = at > 1;
        c->set_poll([&](size_t n) -> Expected<void> {
            turns += n == 0;
            return ++times < at || !now ? Expected<void>{} : make_error(ErrorCode::CONFLICT, "enough");
        });
        c->hold();
        for (int x = 10; x < 1000; x++) {
            road(x, 1);
        }
        const auto went = c->step();
        if (!now) {
            REQUIRE(went);
            CHECK(turns > 10);
            in_all = times;
            CHECK(c->size(1) == 1000 * 1001 / 2);
            must(c->back());
        }
        else {
            CHECK(!went);
        }
        now = false;
        CHECK(c.rows(1) == before);
        c.step();
        CHECK(c.rows(1) == before);
    }

    c->set_poll({});
    for (int x = 10; x < 1000; x++) {
        road(x, 1);
    }
    c.step();
    CHECK(c->size(1) == 1000 * 1001 / 2);
    // Two words a row and its weight, in two orders at least: some tens of megabytes, and the history's.
    CHECK(c->bytes() > small + 2 * 24 * c->size(1));
    CHECK(c->bytes() < 40 * 24 * c->size(1));
    while (c->history()) {
        c->forget_oldest();
    }

    // A relation without rules is emptied without a step, and is used again.
    c.rule("r(x, y) :- e(x, y).", -1);
    c.rule("r(x, z) :- r(x, y), e(y, z).", -1);
    c.step();
    CHECK(c->size(0) == 1000);
    CHECK(c->size(1) == 0);
    const size_t full = c->bytes();
    c->clear(0);
    CHECK(c->size(0) == 0);
    CHECK(c->bytes() < full);
    road(5, 1);
    c.rule("r(x, y) :- e(x, y).", 1);
    c.step();
    CHECK(c.rows(1) == Lines{"5\t6"});
    // Long texts are counted with the symbols, and go with them.
    const size_t none = c->symbols().bytes();
    for (int i = 0; i < 100; i++) {
        c->symbols().intern(std::string(10'000, 'x') + std::to_string(i));
    }
    CHECK(c->symbols().bytes() > none + 1'000'000);
}

namespace {

// The functor `name` of the rule is made the function `outside` of the circuit.
void outsource(ee::Expr& e, const std::string& name, size_t outside)
{
    if (e.op == ee::ExprOp::functor && e.name == name) {
        e.name = "@outside";
        e.value = outside;
    }
    for (auto& a: e.args) {
        outsource(*a, name, outside);
    }
}

}

TEST_CASE("functions from outside: values, conditions, errors", "[circuit]")
{
    const std::string decls = ".decl e(x: number, t: symbol)\n.decl r(x: number, y: number)\n.decl s(x: number)\n";
    Subject c(decls);
    c->set_history(true);
    size_t divided = 0, asked = 0;
    // 100 / x, and none for 7; and a condition, x < 50.
    const size_t divide = c->add_function({"divide", [&](std::span<const Word> a, Word& out) -> Expected<bool> {
        divided++;
        const int64_t x = flow::int_of_word(a[0]);
        if (x == 0) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "division by zero");
        }
        out = flow::word_of_int(100 / x);
        return x != 7;
    }});
    const size_t small = c->add_function({"small", [&](std::span<const Word> a, Word& out) -> Expected<bool> {
        asked++;
        out = 1;
        return flow::int_of_word(a[0]) < 50;
    }});
    // `bnot x` and `contains(t, "")` stand for them in the text; the second is given x, as it takes a number as well as a text.
    const auto rule = [&](const std::string& head) {
        auto a = analysed(decls + head + " :- e(x, t), t != \"no\", contains(t, \"\").");
        ee::Rule& is = a.program.rules.at(0);
        for (auto& x: is.head.args) {
            outsource(*x, "bnot", divide);
        }
        ee::Expr& call = *is.body.back().cond;
        outsource(call, "contains", small);
        call.args = {std::make_shared<ee::Expr>(*is.body[0].atom.args[0])};
        return is;
    };
    must(c->change_rule(rule("r(x, bnot x)"), 1));
    for (const char* f: {"e(5, \"a\").", "e(7, \"a\").", "e(20, \"b\").", "e(20, \"no\").", "e(60, \"a\")."}) {
        c.fact(f, 1);
    }
    c.step();
    CHECK(c.rows(1) == Lines{"5\t20", "20\t5"});
    CHECK(asked >= 4);
    CHECK(divided == 3);                        // not of 60, which the condition leaves out

    // The error is the step's, and nothing of it stays.
    c->hold();
    c.fact("e(0, \"a\").", 1);
    c.fact("e(10, \"a\").", 1);
    const auto st = c->step();
    REQUIRE(!st);
    CHECK(to_string(st.error()).find("division by zero") != std::string::npos);
    CHECK(c.rows(1) == Lines{"5\t20", "20\t5"});
    c.fact("e(10, \"a\").", 1);
    c.fact("e(5, \"a\").", -1);
    c.step();
    CHECK(c.rows(1) == Lines{"10\t10", "20\t5"});

    // Another rule with the same calls shares what the first has; one with another function does not.
    const auto before = c->sizes().patterns;
    must(c->change_rule(rule("s(x)"), 1));
    CHECK(c->sizes().patterns == before + 1);
    c.step();
    CHECK(c.rows(2) == Lines{"7", "10", "20"});

    const std::optional<Word> cells[] = {flow::word_of_int(60)};
    const auto no = must(c->why_not(2, cells));
    CHECK(std::ranges::any_of(no.nodes, [](const circuit::Reason& n) { return n.kind == circuit::Reason::fails && n.what == "no small"; }));
}

// A grouping of (g, x) by g that gives how many there are, their sum, the least and the greatest, and the different ones; and a second
// one without a group's columns that has as many rows as there are.
namespace {

circuit::Grouping summary()
{
    circuit::Grouping g;
    g.name = "summary";
    g.group = 1;
    g.values = {ee::Kind::number, ee::Kind::number, ee::Kind::number, ee::Kind::number, ee::Kind::number};
    g.extremes = {0, 1};
    g.parts = [](std::span<const Word> row, circuit::Grouping::Parts& to) -> Expected<void> {
        const int64_t x = flow::int_of_word(row[1]);
        if (x == 13) {
            return make_error(ErrorCode::INVALID_ARGUMENT, "thirteen");
        }
        to.add(0, 0);
        to.add(0, 1, x);
        to.add(1, row[1]);
        if (x % 5) {                            // others are of no extreme
            to.extreme(0, row[1]);
            to.extreme(1, row[1]);
        }
        return {};
    };
    g.rows = [](std::span<const Word>, std::span<const circuit::Grouping::Part> parts, std::span<const std::optional<Word>> extremes,
                circuit::Grouping::Rows& to) -> Expected<void> {
        int64_t n = 0, sum = 0, different = 0;
        for (const auto& p: parts) {
            (p.which == 1 ? different : p.part == 0 ? n : sum) += p.which == 1 ? 1 : p.times;
        }
        const auto end = [&](size_t e) { return extremes[e].value_or(flow::word_of_int(-1)); };
        const Word row[] = {flow::word_of_int(n), flow::word_of_int(sum), end(0), end(1), flow::word_of_int(different)};
        to.row(row);
        return {};
    };
    return g;
}

// Its rows, all numbers: the relation is not of the program's text.
Lines rows_of(const Circuit& c, size_t relation)
{
    Lines out;
    c.rows(relation, [&](std::span<const Word> row) {
        std::string s;
        for (const Word w: row) {
            s += std::format("{}{}", s.empty() ? "" : "\t", flow::int_of_word(w));
        }
        out.insert(std::move(s));
    });
    return out;
}

circuit::Grouping copies()
{
    circuit::Grouping g;
    g.name = "copies";
    g.values = {ee::Kind::number};
    g.parts = [](std::span<const Word>, circuit::Grouping::Parts& to) -> Expected<void> {
        to.add(0, 0);
        return {};
    };
    g.rows = [](std::span<const Word>, std::span<const circuit::Grouping::Part> parts, std::span<const std::optional<Word>>,
                circuit::Grouping::Rows& to) -> Expected<void> {
        for (int64_t i = 0; i < parts[0].times; i++) {
            const Word row[] = {flow::word_of_int(i)};
            to.row(row);
        }
        return {};
    };
    return g;
}

}

TEST_CASE("groupings from outside against a model, with steps taken back", "[circuit]")
{
    std::mt19937_64 rng(26);
    const auto below = [&](int64_t n) { return int64_t(rng() % uint64_t(n)); };
    for (int round = 0; round < 20; round++) {
        Subject c(".decl e(k: number, g: number, x: number)\n.decl f(g: number, x: number)\n.decl out(g: number, n: number, s: number)\n"
                  ".decl one(x: number)\n");
        const size_t groups = c->add_grouping(1, summary()), all = c->add_grouping(3, copies());
        c->set_history(true);
        // Two rows of `e` give one of `f` twice: each counts.
        c.rule("f(g, x) :- e(_, g, x).", 1);
        c.rule("f(g, x + 1) :- e(k, g, x), k < 3.", 1);
        c.rule("one(x) :- e(_, _, x), x > 20.", 1);
        using Facts = std::set<std::array<int64_t, 3>>;
        Facts facts;
        std::vector<Facts> before;
        const auto check = [&] {
            std::map<int64_t, std::multiset<int64_t>> model;
            int64_t large = 0;
            for (const auto& [k, g, x]: facts) {
                model[g].insert(x);
                if (k < 3) {
                    model[g].insert(x + 1);
                }
                large += x > 20;
            }
            Lines want;
            for (const auto& [g, xs]: model) {
                int64_t sum = 0, least = -1, most = -1;
                for (const int64_t x: xs) {
                    sum += x;
                    if (x % 5) {
                        least = least < 0 ? x : least;
                        most = x;
                    }
                }
                want.insert(std::format("{}\t{}\t{}\t{}\t{}\t{}", g, xs.size(), sum, least, most, std::set<int64_t>(xs.begin(), xs.end()).size()));
            }
            CHECK(rows_of(*c.operator->(), groups) == want);
            CHECK(c->size(all) == size_t(large));
            CHECK(c->size(1) == 0);
        };
        for (int step = 0; step < 40; step++) {
            before.push_back(facts);
            for (int64_t i = below(6); i >= 0; i--) {
                const std::array<int64_t, 3> f{below(8), below(4), 14 + below(16)};
                const Word row[] = {flow::word_of_int(f[0]), flow::word_of_int(f[1]), flow::word_of_int(f[2])};
                const bool in = !facts.contains(f);
                must(c->change(0, row, in ? 1 : -1));
                in ? void(facts.insert(f)) : void(facts.erase(f));
            }
            c.step();
            check();
            if (below(8) == 0) {
                // An error in a part is the step's, and nothing of it stays.
                c->hold();
                const Word row[] = {flow::word_of_int(5), flow::word_of_int(0), flow::word_of_int(13)};
                must(c->change(0, row, 1));
                CHECK(!c->step());
                check();
            }
            if (below(5) == 0) {
                // The step's facts wait again: they are taken away by hand.
                for (const auto& f: facts) {
                    if (!before.back().contains(f)) {
                        const Word row[] = {flow::word_of_int(f[0]), flow::word_of_int(f[1]), flow::word_of_int(f[2])};
                        must(c->change(0, row, -1));
                    }
                }
                for (const auto& f: before.back()) {
                    if (!facts.contains(f)) {
                        const Word row[] = {flow::word_of_int(f[0]), flow::word_of_int(f[1]), flow::word_of_int(f[2])};
                        must(c->change(0, row, 1));
                    }
                }
                must(c->back());
                c.step();
                facts = before.back();
                check();
            }
        }
        // All goes, and nothing is left of the groups.
        for (const auto& f: facts) {
            const Word row[] = {flow::word_of_int(f[0]), flow::word_of_int(f[1]), flow::word_of_int(f[2])};
            must(c->change(0, row, -1));
        }
        facts.clear();
        c.step();
        check();
        CHECK(c->sizes().groups == 0);
    }
}

TEST_CASE("a grouping: a recursion through it is refused, why a row is there, what a step costs", "[circuit]")
{
    Subject c(".decl e(g: number, x: number)\n.decl f(g: number, x: number)\n.decl out(g: number, n: number, s: number, a: number, b: number, d: number)\n");
    const size_t groups = c->add_grouping(1, summary());
    c.rule("f(g, x) :- e(g, x).", 1);
    for (int g = 0; g < 2; g++) {
        for (int x = 0; x < (g ? 3 : 20'000); x++) {
            const Word row[] = {flow::word_of_int(g), flow::word_of_int(14 + x % 50)};
            must(c->change(0, row, 1));
        }
    }
    c.step();
    CHECK(rows_of(*c.operator->(), groups).size() == 2);
    // By the parts that a group has, not by its rows.
    const auto cost = [&](int g) {
        const Word row[] = {flow::word_of_int(g), flow::word_of_int(99)};
        must(c->change(0, row, 1));
        c.step();
        const uint64_t rows = c->stats().rows;
        must(c->change(0, row, -1));
        c.step();
        return rows;
    };
    CHECK(cost(0) < cost(1) + 200);

    Word row[6] = {};
    c->rows(groups, [&](std::span<const Word> r) { std::ranges::copy(r, row); });
    const auto why = must(c->why(groups, row));
    REQUIRE(why.nodes.size() > 1);
    CHECK(why.nodes[0].kind == circuit::Reason::aggregate);
    CHECK(why.nodes[0].what == "summary");
    CHECK(why.nodes[1].kind == circuit::Reason::member);

    // out(..) :- the groups; f(g, n) :- out(g, n, ..): its own members.
    ee::Rule read;
    {
        auto a = analysed(".decl e(g: number, x: number)\n.decl out(g: number, n: number, s: number, a: number, b: number, d: number)\n"
                          ".decl f(g: number, x: number)\nf(g, n) :- out(g, n, _, _, _, _).");
        read = a.program.rules.at(0);
        read.head.rel_id = 1;
        read.body[0].atom.rel_id = int(groups);
    }
    CHECK(!c->change_rule(read, 1));
}
